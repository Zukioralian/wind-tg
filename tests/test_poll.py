#!/usr/bin/env python3
"""Local-server poll test: scoped JSON fields, unknown update types."""
import http.server
import json
import os
import subprocess
import sys
import threading

UPDATES = [
    # reply_to_message carries its own text/from before the real fields;
    # a first-match parser returns those instead of the message's own.
    {"update_id": 10, "message": {
        "message_id": 5,
        "reply_to_message": {"message_id": 4, "text": "чужой текст",
                             "from": {"id": 999, "username": "other"}},
        "from": {"id": 7, "username": "real_user", "first_name": "Real"},
        "chat": {"id": -100, "type": "supergroup", "username": "chatname"},
        "text": "свой \"текст\" A\U0001F600",
        "photo": [{"file_id": "small"}, {"file_id": "big"}]}},
    {"update_id": 11, "poll_answer": {"poll_id": "p1", "option_ids": [0]}},
    {"update_id": 12, "callback_query": {
        "id": "cb1", "from": {"id": 8, "username": "clicker"},
        "data": "buy:42",
        "message": {"message_id": 6, "chat": {"id": 42, "type": "private"},
                    "text": "меню"}}},
    {"update_id": 13, "edited_message": {
        "message_id": 5, "from": {"id": 7, "username": "real_user"},
        "chat": {"id": -100, "type": "supergroup"}, "text": "правка"}},
]
requests = []


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        requests.append(body)
        offset = body.get("offset", 0)
        limit = body.get("limit", 1)
        batch = [u for u in UPDATES if u["update_id"] >= offset][:limit]
        payload = json.dumps({"ok": True, "result": batch},
                             ensure_ascii=False).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def run_client(client, env, state, ack, max_polls):
    r = subprocess.run([client, state, str(ack), str(max_polls)], env=env,
                       capture_output=True, text=True, timeout=30)
    print(r.stdout, r.stderr)
    assert r.returncode == 0, r.stdout + r.stderr
    return r.stdout.strip().splitlines()


def main():
    client = sys.argv[1]
    srv = http.server.HTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    env = dict(os.environ, WIND_TG_API_BASE=f"http://127.0.0.1:{srv.server_port}")
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        state = os.path.join(td, "offset")
        lines = run_client(client, env, state, ack=1, max_polls=8)
        assert lines[-1].startswith("empty"), lines
        rows = [line.split("|") for line in lines[:-1]]
        assert len(rows) == 4, rows
        assert rows[0][:8] == ["message", "10", "-100", "7", "real_user",
                                "свой \"текст\" A\U0001F600", "", "big"], rows[0]
        assert json.loads(rows[0][8])["update_id"] == 10
        # Unknown type is delivered, not dropped.
        assert rows[1][0] == "poll_answer" and rows[1][1] == "11", rows[1]
        assert json.loads(rows[1][8])["poll_answer"]["poll_id"] == "p1"
        assert rows[2][:8] == ["callback_query", "12", "42", "8", "clicker",
                                "меню", "buy:42", ""], rows[2]
        assert rows[3][0] == "edited_message" and rows[3][5] == "правка", rows[3]
        # One batch request for all four, then one empty poll at offset 14.
        assert len(requests) == 2, requests
        assert requests[0]["limit"] == 100
        assert requests[0]["allowed_updates"] == [
            "message", "callback_query", "poll_answer", "edited_message"]
        assert requests[1]["offset"] == 14, requests
        # Acked updates stay gone after a restart.
        lines = run_client(client, env, state, ack=1, max_polls=8)
        assert len(lines) == 1 and lines[0].startswith("empty"), lines
        # Without ack the same updates come back after a restart.
        state2 = os.path.join(td, "offset2")
        lines = run_client(client, env, state2, ack=0, max_polls=2)
        assert len(lines) == 2, lines
        lines = run_client(client, env, state2, ack=1, max_polls=8)
        rows = [line.split("|") for line in lines[:-1]]
        assert [r[1] for r in rows] == ["10", "11", "12", "13"], rows
    print("poll checks passed")


if __name__ == "__main__":
    main()
