#!/usr/bin/env python3
"""QAConanChat test stub server -- the contract double for the ark-agent.

Speaks the REAL #759 plugin-ingress dialect (what the P3 plugin talks), and keeps the
P2 dev-stub routes alive so an older DLL still works against the same process:

  #759 dialect (P3):
    POST /v1/plugin/events        body {"events":[<envelope>,...]} -> 204 No Content.
                                  Prints `[ingest] <kind> <name>: <text>` per envelope
                                  (heartbeats print their counters instead; a T9
                                  link.request prints uid/char_name/code + its payload keys).
    GET  /v1/plugin/outbox?wait=N long-poll -> {"commands":[{id,kind,...}]} (or an empty
                                  list on timeout).

  legacy dev-stub (P2, kept for old builds):
    POST /ingest                  body [{name,text,...}] -> 200 {"ok":true}
    GET  /outbox?wait=N           long-poll -> [{"from","text"}]

  both:
    POST /enqueue                 {"from","text"} -> queues ONE chat.send command
    console                       type `from|text` on stdin to queue the same

The queue holds real command objects; the legacy /outbox renders them back down to
{"from","text"} so either client sees the same messages. Bearer token required on every
route (401 otherwise). stdlib only.
"""
import argparse
import json
import sys
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

TOKEN = None
_outbox = deque()
_lock = threading.Lock()
_seq = 0


def _queue_chat_send(frm, text):
    """Wrap a Discord-style line as the #759 chat.send command the plugin expects."""
    global _seq
    with _lock:
        _seq += 1
        cmd = {
            "id": "stub-{}".format(_seq),
            "kind": "chat.send",
            "audience": "server",
            "text": text,
            "structured": True,
            "sender_name": frm,
            "origin_map": "Discord",
        }
        _outbox.append(cmd)
    print("[queued] {} {}: {}".format(cmd["id"], frm, text), flush=True)


def _drain(wait_s):
    """Long-poll drain: return every queued command, or [] once `wait_s` elapses."""
    deadline = time.time() + wait_s
    out = []
    while True:
        with _lock:
            while _outbox:
                out.append(_outbox.popleft())
        if out or time.time() >= deadline:
            return out
        time.sleep(0.1)


def _legacy_line(cmd):
    """Render a command back to the P2 {"from","text"} shape for the legacy /outbox."""
    frm = cmd.get("sender_name") or "Discord"
    return {"from": frm, "text": cmd.get("text", "")}


def _print_event(ev):
    if not isinstance(ev, dict):
        print("[ingest] <non-object event>", flush=True)
        return
    kind = ev.get("kind", "?")
    payload = ev.get("payload") if isinstance(ev.get("payload"), dict) else {}
    if kind == "link.request":
        # T9: the /link submission. The contract is {code, uid, char_name} -- printed in full
        # because this stub is the DEV double (the real agent hands the code to qabot's
        # SelfLinkService, which validates it; the plugin never validates format).
        print("[ingest] link.request uid={} char_name={} code={} (payload keys: {})".format(
            payload.get("uid", "?"), payload.get("char_name", "?"),
            payload.get("code", "?"), ",".join(sorted(payload.keys()))), flush=True)
        return
    if kind == "server.heartbeat":
        print("[ingest] server.heartbeat build={} captured={} ok={} failed={} "
              "depth={} dropped={} poll={}".format(
                  payload.get("plugin_build", "?"), payload.get("captured", "?"),
                  payload.get("sent_ok", "?"), payload.get("sent_failed", "?"),
                  payload.get("queue_depth", "?"), payload.get("queue_dropped", "?"),
                  payload.get("poll_state", "?")), flush=True)
        return
    print("[ingest] {} {}: {}".format(kind, payload.get("name", "?"),
                                      payload.get("text", "")), flush=True)


class Handler(BaseHTTPRequestHandler):
    def _authed(self):
        if self.headers.get("Authorization", "") == "Bearer " + TOKEN:
            return True
        self.send_response(401)
        self.end_headers()
        return False

    def _send_json(self, code, obj):
        body = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _send_empty(self, code):
        self.send_response(code)
        self.end_headers()

    def _body_json(self, default):
        length = int(self.headers.get("Content-Length", 0) or 0)
        raw = self.rfile.read(length) if length else b""
        try:
            return json.loads(raw.decode("utf-8")) if raw else default
        except Exception:
            return default

    def _wait_arg(self, parsed):
        try:
            return int(parse_qs(parsed.query).get("wait", ["25"])[0])
        except Exception:
            return 25

    def do_POST(self):
        path = urlparse(self.path).path

        if path == "/v1/plugin/events":
            # Real dialect: a strict {"events":[...]} batch, answered 204 like the agent.
            if not self._authed():
                return
            obj = self._body_json(None)
            if not isinstance(obj, dict) or not isinstance(obj.get("events"), list):
                print("[ingest] REJECTED: body is not an object with an \"events\" array",
                      flush=True)
                self._send_empty(400)
                return
            for ev in obj["events"]:
                _print_event(ev)
            self._send_empty(204)
            return

        if path == "/ingest":
            # Legacy P2 dev-stub sink: a bare array of chat rows.
            if not self._authed():
                return
            data = self._body_json([])
            if isinstance(data, list):
                for line in data:
                    if isinstance(line, dict):
                        print("[ingest] {}: {}".format(line.get("name", "?"),
                                                       line.get("text", "")), flush=True)
            self._send_json(200, {"ok": True})
            return

        if path == "/enqueue":
            # headless way to push an outbox line: {"from": "...", "text": "..."}
            if not self._authed():
                return
            obj = self._body_json({})
            if not isinstance(obj, dict):
                obj = {}
            _queue_chat_send(str(obj.get("from", "Console")), str(obj.get("text", "")))
            self._send_json(200, {"ok": True})
            return

        self._send_empty(404)

    def do_GET(self):
        parsed = urlparse(self.path)

        if parsed.path == "/v1/plugin/outbox":
            if not self._authed():
                return
            self._send_json(200, {"commands": _drain(self._wait_arg(parsed))})
            return

        if parsed.path == "/outbox":
            if not self._authed():
                return
            self._send_json(200, [_legacy_line(c) for c in _drain(self._wait_arg(parsed))])
            return

        self._send_empty(404)

    def log_message(self, fmt, *args):
        pass  # suppress the default per-request access log


def _stdin_reader():
    for raw in sys.stdin:
        line = raw.rstrip("\n")
        if not line:
            continue
        frm, text = line.split("|", 1) if "|" in line else ("Console", line)
        _queue_chat_send(frm, text)


def main():
    global TOKEN
    ap = argparse.ArgumentParser(description="QAConanChat test stub server")
    ap.add_argument("--port", type=int, default=8899)
    ap.add_argument("--token", required=True)
    args = ap.parse_args()
    TOKEN = args.token

    threading.Thread(target=_stdin_reader, daemon=True).start()
    srv = ThreadingHTTPServer(("0.0.0.0", args.port), Handler)
    print("[stub] listening on :{} (POST /v1/plugin/events, GET /v1/plugin/outbox?wait=N; "
          "legacy /ingest + /outbox kept)".format(args.port), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
