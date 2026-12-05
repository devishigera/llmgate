#!/usr/bin/env python3
"""A tiny fake Ollama for chaos tests. It answers POST /api/chat like Ollama does.

  python3 tools/fake_ollama.py [port]            (default port 11999)

Change its behaviour while it runs:
  curl 'localhost:11999/control?mode=ok'                  normal, instant answers
  curl 'localhost:11999/control?mode=fail'                every call answers 500
  curl 'localhost:11999/control?mode=slow&delay_ms=6000'  every call waits 6 s first
To make it "die", stop the process: the gateway then gets "connection refused".
"""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

state = {"mode": "ok", "delay_ms": 0, "calls": 0}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"  # every answer closes the connection: simple and enough

    def log_message(self, *args):
        pass

    def _reply(self, code, text, ctype="application/json"):
        data = text.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        url = urlparse(self.path)
        if url.path == "/control":
            q = parse_qs(url.query)
            state["mode"] = q.get("mode", [state["mode"]])[0]
            state["delay_ms"] = int(q.get("delay_ms", [0])[0])
            self._reply(200, json.dumps(state))
        else:
            self._reply(200, json.dumps(state))

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length).decode() if length else ""
        state["calls"] += 1
        if state["mode"] == "slow" and state["delay_ms"] > 0:
            time.sleep(state["delay_ms"] / 1000.0)
        if state["mode"] == "fail":
            self._reply(500, '{"error":"fake ollama is broken on purpose"}')
            return
        if '"stream":true' in body.replace(" ", ""):
            lines = [
                {"message": {"role": "assistant", "content": piece}, "done": False}
                for piece in ("Hello", " from", " the", " fake", " model")
            ]
            lines.append({"message": {"role": "assistant", "content": ""}, "done": True,
                          "prompt_eval_count": 11, "eval_count": 5})
            self._reply(200, "".join(json.dumps(x) + "\n" for x in lines), "application/x-ndjson")
            return
        self._reply(200, json.dumps({
            "model": "fake", "message": {"role": "assistant", "content": "hello from the fake model"},
            "done": True, "prompt_eval_count": 11, "eval_count": 7}))


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 11999
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
