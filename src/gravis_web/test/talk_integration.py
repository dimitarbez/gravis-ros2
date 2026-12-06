#!/usr/bin/env python3
"""Test the speaker WebSocket against the fake launch using python3-websocket."""

import argparse
import json
import time
from contextlib import closing
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

import websocket


def check(base, unavailable):
    url = urlsplit(base)
    ws_base = f"ws://{url.netloc}"

    def connect(path="/talk", **options):
        return closing(websocket.create_connection(ws_base + path, timeout=2, **options))

    def state(socket):
        return json.loads(socket.recv())["state"]

    try:
        with connect(origin="http://other.invalid"):
            raise AssertionError("Cross-origin microphone upgrade succeeded")
    except websocket.WebSocketBadStatusException as error:
        assert error.status_code == 403

    if unavailable:
        with connect() as talk:
            assert state(talk) == "unavailable"
        return

    frame = bytes(640)
    with connect() as talk, connect("/control") as control:
        assert state(talk) == "ready"
        assert json.loads(control.recv())["talkEnabled"]
        talk.send_binary(frame)
        with connect() as second:
            assert state(second) == "busy"
        # Confirm that the gateway continues serving MJPEG and controls during playback.
        request = Request(base + "/video.mjpg", headers={"Accept": "application/octet-stream"})
        with urlopen(request, timeout=2) as video:
            assert video.read(1024)
            for _ in range(15):
                talk.send_binary(frame)
                time.sleep(0.02)
            assert state(talk) == "live"
            assert json.loads(control.recv())["video"] == "Live"

    for size in (639, 641):
        with connect() as talk:
            assert state(talk) == "ready"
            talk.send_binary(bytes(size))
            try:
                assert talk.recv() == ""
            except websocket.WebSocketConnectionClosedException:
                pass

    with connect() as talk:
        assert state(talk) == "ready"
        talk.send_binary(frame)
        started = time.monotonic()
        while (notice := state(talk)) == "live":
            pass
        assert notice == "timeout"
        assert time.monotonic() - started < 0.5

    with connect() as talk:
        assert state(talk) == "ready"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default="http://127.0.0.1:8080")
    parser.add_argument("--unavailable", action="store_true", help="Launch with an invalid talk_pcm")
    args = parser.parse_args()
    check(args.base, args.unavailable)
    print("Microphone gateway checks passed.")
