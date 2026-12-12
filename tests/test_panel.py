import http.client
import json
import threading

import pytest

from split_flap_emulator.panel import Panel


@pytest.fixture
def panel():
    panel = Panel("Example run")
    panel.start()
    yield panel
    panel.close()


def get(panel, path, host=None):
    connection = http.client.HTTPConnection("127.0.0.1", panel.port, timeout=5)
    connection.request("GET", path, headers={"Host": host or f"127.0.0.1:{panel.port}"})
    return connection, connection.getresponse()


def stream_messages(panel, sink, ready):
    connection, response = get(panel, "/events")
    ready.set()
    assert response.status == 200
    assert response.getheader("Content-Type") == "text/event-stream"
    for raw in response:
        line = raw.decode().strip()
        if line.startswith("data: "):
            sink.append(json.loads(line[len("data: ") :]))
    connection.close()


def test_serves_the_live_viewer_on_loopback_only(panel):
    assert panel.url.startswith("http://127.0.0.1:")
    assert panel._server.server_address[0] == "127.0.0.1"
    connection, response = get(panel, "/")
    body = response.read().decode()
    connection.close()
    assert response.status == 200 and response.getheader("Content-Type").startswith("text/html")
    assert '"live":true' in body and "Example run" in body


def test_unknown_paths_and_foreign_hosts_are_refused(panel):
    connection, response = get(panel, "/missing")
    assert response.status == 404
    connection.close()
    connection, response = get(panel, "/", host="evil.example")
    assert response.status == 403
    connection.close()
    connection, response = get(panel, "/events", host=f"evil.example:{panel.port}")
    assert response.status == 403
    connection.close()


def test_a_late_browser_sees_the_whole_history_and_the_end(panel):
    panel.publish({"step": 1, "action": "send"})
    panel.publish({"step": 2, "action": "wait_for"})
    panel.finish({"status": "passed"}, {"modules": []})
    seen, ready = [], threading.Event()
    reader = threading.Thread(target=stream_messages, args=(panel, seen, ready))
    reader.start()
    reader.join(5)
    assert not reader.is_alive(), "the stream must end after the report"
    assert [m["type"] for m in seen] == ["hello", "event", "event", "report"]
    assert seen[0]["scenario"] == "Example run"
    assert seen[2]["event"]["step"] == 2 and seen[3]["report"]["status"] == "passed"


def test_a_connected_browser_follows_the_run(panel):
    seen, ready = [], threading.Event()
    reader = threading.Thread(target=stream_messages, args=(panel, seen, ready))
    reader.start()
    assert ready.wait(5) and panel.wait_for_client(5)
    panel.publish({"step": 1, "action": "send"})
    panel.finish({"status": "failed"}, {"modules": []})
    reader.join(5)
    assert not reader.is_alive()
    assert [m["type"] for m in seen] == ["hello", "event", "report"]


def test_waiting_for_a_browser_times_out(panel):
    assert panel.wait_for_client(0.05) is False


def test_close_releases_a_waiting_stream(panel):
    seen, ready = [], threading.Event()
    reader = threading.Thread(target=stream_messages, args=(panel, seen, ready))
    reader.start()
    assert ready.wait(5) and panel.wait_for_client(5)
    panel.close()
    reader.join(5)
    assert not reader.is_alive()
