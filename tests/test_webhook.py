#!/usr/bin/env python3
"""Webhook receiver test: wrong secret is refused, right one delivers."""
import http.client
import json
import socket
import subprocess
import sys
import time


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def post(port, path, secret, payload):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    body = json.dumps(payload)
    conn.request("POST", path, body, {
        "Content-Type": "application/json",
        "X-Telegram-Bot-Api-Secret-Token": secret,
    })
    resp = conn.getresponse()
    resp.read()
    conn.close()
    return resp.status


def main():
    client = sys.argv[1]
    port = free_port()
    proc = subprocess.Popen([client, str(port)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True)
    update = {"update_id": 77, "message": {
        "message_id": 5, "from": {"id": 7, "first_name": "Real"},
        "chat": {"id": 42, "type": "private"}, "text": "via webhook"}}
    deadline = time.time() + 10
    while True:
        try:
            assert post(port, "/hook", "wrong", update) == 403
            break
        except (ConnectionRefusedError, http.client.HTTPException):
            assert time.time() < deadline, "receiver never listened"
            time.sleep(0.05)
    assert post(port, "/other", "s3cret", update) == 403
    assert post(port, "/hook", "s3cret", update) == 200
    out, _ = proc.communicate(timeout=15)
    print(out)
    assert proc.returncode == 0, out
    assert "r=1 type=message text=via webhook chat=42" in out, out
    assert "timeout=0" in out, out
    print("webhook checks passed")


if __name__ == "__main__":
    main()
