#!/usr/bin/env python3
"""Local-server test: no shell, token stays out of argv, fields arrive intact."""
import http.server
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

TOKEN = "SECRETTOKEN123:abc_DEF"
seen = []
token_in_argv = []


def scan_argv():
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmd = f.read()
        except OSError:
            continue
        if TOKEN.encode() in cmd and b"test_transport" not in cmd:
            token_in_argv.append((pid, cmd))


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, body, ctype="application/json"):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        seen.append((self.path, self.headers.get("Content-Type", ""), body))
        scan_argv()
        time.sleep(0.05)
        scan_argv()
        if self.path.endswith("/getFile"):
            self.reply(b'{"ok":true,"result":{"file_path":"photos/file_1.jpg"}}')
        else:
            self.reply(b'{"ok":true,"result":{}}')

    def do_GET(self):
        seen.append((self.path, "", b""))
        scan_argv()
        self.reply(b"JPEGDATA", "application/octet-stream")


def main():
    client = sys.argv[1]
    srv = http.server.HTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as td:
        photo = os.path.join(td, "my photo'$(id).jpg")
        with open(photo, "wb") as f:
            f.write(b"PHOTOBYTES")
        save = os.path.join(td, "saved '$(id).jpg")
        for marker in ("/tmp/wtg_pwned", "/tmp/wtg_pwned2"):
            if os.path.exists(marker):
                os.unlink(marker)
        env = dict(os.environ, WIND_TG_API_BASE=f"http://127.0.0.1:{srv.server_port}")
        r = subprocess.run([client, photo, save], env=env,
                           capture_output=True, text=True, timeout=30)
        print(r.stdout, r.stderr)
        assert r.returncode == 0, r.stdout + r.stderr
        with open(save, "rb") as f:
            assert f.read() == b"JPEGDATA"
    assert not os.path.exists("/tmp/wtg_pwned"), "shell injection via text"
    assert not os.path.exists("/tmp/wtg_pwned2"), "shell injection via caption"
    assert not token_in_argv, f"token visible in argv: {token_in_argv}"
    paths = [p for p, _, _ in seen]
    assert paths[0] == f"/bot{TOKEN}/sendMessage", paths
    send = json.loads(seen[0][2])
    assert send["chat_id"] == 42
    assert "touch /tmp/wtg_pwned" in send["text"] and "$(id)" in send["text"]
    assert send["text"].endswith("\nsecond")
    photo_body = seen[1][2]
    assert b"PHOTOBYTES" in photo_body
    assert b"touch /tmp/wtg_pwned2" in photo_body
    assert paths[2].endswith("/sendMediaGroup"), paths
    album_body = seen[2][2]
    assert b"PHOTOBYTES" in album_body
    assert b"attach://file0" in album_body and b"FILEID2" in album_body
    assert b"first" in album_body and b"second" in album_body
    assert paths[3].endswith("/editMessageMedia"), paths
    edit = json.loads(seen[3][2])
    assert edit["media"] == {"type": "video", "media": "VID1", "caption": "new cap"}, edit
    assert paths[4].endswith("/sendMessage"), paths
    quote = json.loads(seen[4][2])
    assert quote["reply_parameters"] == {"message_id": 7, "quote": "quoted part"}, quote
    assert paths[5].endswith("/forwardMessages"), paths
    fwd = json.loads(seen[5][2])
    assert fwd["message_ids"] == [10, 11, 12], fwd
    assert paths[6].endswith("/copyMessage"), paths
    copyq = json.loads(seen[6][2])
    assert copyq["reply_parameters"]["quote"] == "quoted part", copyq
    assert copyq["reply_parameters"]["chat_id"] == -100, copyq
    get_file = json.loads(seen[7][2])
    assert get_file["file_id"] == "file';id", get_file
    assert paths[8] == f"/file/bot{TOKEN}/photos/file_1.jpg", paths
    print("transport checks passed")


if __name__ == "__main__":
    main()
