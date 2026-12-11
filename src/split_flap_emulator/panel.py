"""The live panel: a small local web server that follows a running scenario.

The server binds the loopback interface only and serves two things: the viewer
page (viewer.py) and a server-sent-event stream of what the runner publishes
(one record per finished step, then the final report). The stream keeps the
whole history, so a browser that connects late sees every step from the
start. The runner can wait for a first browser before it begins, so a short
scenario is not over before anyone is watching.
"""

from __future__ import annotations

import json
import threading
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from split_flap_emulator import viewer

KEEPALIVE_S = 10.0


class _Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, panel: Panel, port: int):
        self.panel = panel
        super().__init__(("127.0.0.1", port), _Handler)


class _Handler(BaseHTTPRequestHandler):
    server: _Server

    def log_message(self, format: str, *args: object) -> None:  # noqa: A002
        """Stay quiet: the runner's own output is the only console output."""

    def _reply(self, status: HTTPStatus, body: bytes, kind: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:  # noqa: N802
        panel = self.server.panel
        # A page on another origin could point a victim's browser at this
        # port by name; only the names this server answers to are served.
        if self.headers.get("Host") not in {f"127.0.0.1:{panel.port}", f"localhost:{panel.port}"}:
            self._reply(HTTPStatus.FORBIDDEN, b"unexpected host\n", "text/plain")
        elif self.path in {"/", "/index.html"}:
            body = viewer.page({"live": True, "scenario": panel.scenario, "events": []})
            self._reply(HTTPStatus.OK, body.encode("utf-8"), "text/html; charset=utf-8")
        elif self.path == "/events":
            self._stream(panel)
        else:
            self._reply(HTTPStatus.NOT_FOUND, b"not found\n", "text/plain")

    def _stream(self, panel: Panel) -> None:
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        panel._client_connected()
        sent = 0
        try:
            while True:
                messages, done = panel._wait_for_messages(sent)
                for message in messages:
                    self.wfile.write(f"data: {message}\n\n".encode())
                sent += len(messages)
                if not messages:
                    if done:
                        return
                    self.wfile.write(b": keepalive\n\n")
                self.wfile.flush()
        except (BrokenPipeError, ConnectionError):
            return


class Panel:
    """Publish a run's steps to browsers on 127.0.0.1."""

    def __init__(self, scenario: str, port: int = 0):
        self.scenario = scenario
        self._condition = threading.Condition()
        self._messages: list[str] = []
        self._finished = False
        self._closed = False
        self._clients = 0
        self._server = _Server(self, port)
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)

    @property
    def port(self) -> int:
        return self._server.server_address[1]

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.port}/"

    def start(self) -> None:
        self._thread.start()
        self._append({"type": "hello", "scenario": self.scenario})

    def publish(self, event: dict) -> None:
        """Send one finished step to every browser, now and in future."""
        self._append({"type": "event", "event": event})

    def finish(self, report: dict, state: dict) -> None:
        """Send the final report; browsers stop following after it."""
        self._append({"type": "report", "report": report, "state": state})
        with self._condition:
            self._finished = True
            self._condition.notify_all()

    def wait_for_client(self, timeout_s: float) -> bool:
        """Block until a browser has connected to the stream; False on timeout."""
        with self._condition:
            return self._condition.wait_for(lambda: self._clients > 0, timeout_s)

    def close(self) -> None:
        with self._condition:
            if self._closed:
                return
            self._closed = True
            self._condition.notify_all()
        self._server.shutdown()
        self._server.server_close()

    def _append(self, message: dict) -> None:
        text = json.dumps(message, allow_nan=False, separators=(",", ":"))
        with self._condition:
            self._messages.append(text)
            self._condition.notify_all()

    def _client_connected(self) -> None:
        with self._condition:
            self._clients += 1
            self._condition.notify_all()

    def _wait_for_messages(self, sent: int) -> tuple[list[str], bool]:
        """The messages after the first `sent`, and whether the run is over."""
        with self._condition:
            self._condition.wait_for(
                lambda: len(self._messages) > sent or self._finished or self._closed, KEEPALIVE_S
            )
            return self._messages[sent:], self._finished or self._closed
