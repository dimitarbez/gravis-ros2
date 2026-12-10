#!/usr/bin/env python3
"""Exercise the music API and speaker arbitration against the fake launch."""

import argparse
import array
import http.client
import io
import json
import math
from contextlib import closing, contextmanager
from pathlib import Path
import socket
from threading import Event, Thread
import time
from urllib.error import HTTPError
from urllib.parse import quote, urlsplit
from urllib.request import Request, urlopen
import wave

import websocket


def tone(seconds, change_at=None):
    content = io.BytesIO()
    frame_count = round(seconds * 48000)
    boundary = frame_count if change_at is None else round(change_at * 48000)
    samples = array.array("h")
    for i in range(frame_count):
        frequency = 400 if i < boundary else 660
        samples.append(round(6000 * math.sin(math.tau * frequency * i / 48000)))
    with wave.open(content, "wb") as wav:
        wav.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        wav.writeframes(samples.tobytes())
    return content.getvalue()


def snapshot(connection, test=lambda _: True):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        state = json.loads(connection.recv())
        if test(state):
            return state
    raise AssertionError(f"Last state: {state}")


def audio(connection, **expected):
    return snapshot(connection, lambda state: all(state["audio"][key] == value
                                                  for key, value in expected.items()))


def command(connection, kind, state=None):
    message = {"type": kind}
    if state:
        message["ticket"] = state["ticket"]
    connection.send(json.dumps(message))


@contextmanager
def microphone(connection):
    assert json.loads(connection.recv()) == {"state": "ready"}
    stop = Event()

    def stream():
        while not stop.wait(0.02):
            connection.send_binary(bytes(640))

    thread = Thread(target=stream)
    thread.start()
    try:
        yield
    finally:
        stop.set()
        thread.join()


def signal(path, start, end, frequency):
    # Read the middle of the window to exclude a state change or an ALSA period.
    with path.open("rb") as stream:
        stream.seek((start + 7680) // 4 * 4)
        data = array.array("h", stream.read(max(0, end - start - 15360) // 4 * 4))[::2]
    assert len(data) >= 2000, (start, end)
    sine = sum(value * math.sin(math.tau * frequency * i / 48000) for i, value in enumerate(data))
    cosine = sum(value * math.cos(math.tau * frequency * i / 48000) for i, value in enumerate(data))
    return 2 * math.hypot(sine, cosine) / len(data)


def check(base, unavailable, pcm_file, persistence_check):
    url = urlsplit(base)
    ws_base = f"ws://{url.netloc}"

    def connect(path):
        return closing(websocket.create_connection(ws_base + path, timeout=3))

    def request(path, method="GET", body=None, headers=None, status=200):
        req = Request(base + path, data=body, method=method, headers={"Origin": base, **(headers or {})})
        try:
            response = urlopen(req, timeout=10)
        except HTTPError as error:
            response = error
        with response:
            data = json.load(response)
            assert response.status == status, (response.status, status, data)
            return data

    def upload(body, name="Тест tone.wav", status=201, **headers):
        return request("/music/tracks", "POST", body, {
            "Content-Type": "application/octet-stream", "X-Track-Name": quote(name), **headers,
        }, status)

    def play(id, status=202):
        return request("/music/play", "POST", json.dumps({"id": id}).encode(), status=status)

    def seek(id, position, status=200):
        body = json.dumps({"id": id, "position": position}).encode()
        return request("/music/seek", "POST", body, status=status)

    def stop():
        request("/music/stop", "POST", b"")

    def delete(id, status=200):
        request(f"/music/tracks/{id}", "DELETE", status=status)

    if persistence_check:
        assert persistence_check in [track["id"] for track in request("/music/tracks")["tracks"]]
        with connect("/control") as control:
            audio(control, state="idle", horn=False, mic=False)
        return

    if unavailable:
        track = upload(tone(1))
        with connect("/control") as control:
            command(control, "horn_press", audio(control, state="idle"))
            audio(control, error="Speaker unavailable", horn=False, ownsHorn=False)
            play(track["id"])
            audio(control, error="Speaker unavailable", state="idle")
        with connect("/talk") as talk:
            assert json.loads(talk.recv())["state"] == "unavailable"
        delete(track["id"])
        return

    upload(tone(0.1), status=403, Origin="http://other.invalid")
    upload(b"broken", status=422)
    upload(tone(0.1), name="unsupported.txt", status=415)
    request("/music/play", "POST", b"{}", {"Origin": "http://other.invalid"}, status=403)
    request("/music/seek", "POST", b"{}", {"Origin": "http://other.invalid"}, status=403)
    request("/music/stop", "POST", b"", {"Origin": "http://other.invalid"}, status=403)
    request("/music/tracks/unknown", "DELETE", headers={"Origin": "http://other.invalid"}, status=403)

    # Check declared and chunked limits at the header/first chunk, without sending 64 MiB.
    for length in ("Content-Length: 67108865\r\n", "Transfer-Encoding: chunked\r\n"):
        with socket.create_connection((url.hostname, url.port), timeout=4) as upload_socket:
            upload_socket.sendall((
                f"POST /music/tracks HTTP/1.1\r\nHost: {url.netloc}\r\nOrigin: {base}\r\n"
                f"X-Track-Name: big.wav\r\n{length}\r\n"
                + ("4000001\r\n" if length.startswith("Transfer") else "")
            ).encode())
            assert b"413" in upload_socket.recv(512)

    stop()
    with connect("/control") as first, connect("/control") as second:
        command(second, "horn_renew", audio(second, horn=False))
        command(first, "horn_press", audio(first, horn=False, state="idle"))
        command(first, "horn_renew", audio(first, horn=True, ownsHorn=True))
        other = audio(second, hornBusy=True)
        command(second, "horn_press", other)
        command(second, "horn_renew", other)
        command(second, "horn_release")
        command(first, "horn_renew", audio(first, horn=True, ownsHorn=True))
        idle = audio(first, horn=False, ownsHorn=False)
        command(first, "horn_renew", idle)
        audio(first, horn=False)
        command(first, "horn_press", audio(first, horn=False))
        audio(second, horn=True)
        command(first, "horn_release")
        audio(second, horn=False)
        command(first, "horn_press", audio(first, horn=False))
        audio(second, horn=True)
    with connect("/control") as control:
        audio(control, horn=False)

    with connect("/control") as control:
        snapshot(control, lambda state: state["ready"] and state["video"] == "Live")
        with socket.create_connection((url.hostname, url.port), timeout=4) as pending:
            body = tone(12, change_at=5)
            pending.sendall((
                f"POST /music/tracks HTTP/1.1\r\nHost: {url.netloc}\r\nOrigin: {base}\r\n"
                f"X-Track-Name: Slow%20upload.wav\r\nContent-Length: {len(body)}\r\n\r\n"
            ).encode())
            pending.sendall(body[:10000])
            time.sleep(0.2)
            upload(tone(0.1), status=409)
            request_video = Request(base + "/video.mjpg", headers={"Accept": "application/octet-stream"})
            with urlopen(request_video, timeout=2) as video:
                assert video.read(2048)
                snapshot(control, lambda state: state["ready"] and state["video"] == "Live")
                assert video.read(2048)
            pending.sendall(body[10000:])
            result = http.client.HTTPResponse(pending)
            result.begin()
            assert result.status == 201, result.read()
            track = json.load(result)
        assert audio(control, state="idle")
        assert track["name"] == "Slow upload.wav"
        assert track in request("/music/tracks")["tracks"]
        play(track["id"])
        audio(control, state="playing", track=track["id"])
        delete(track["id"], 409)
        time.sleep(0.18)
        mark1 = pcm_file.stat().st_size if pcm_file else 0
        command(control, "horn_press", audio(control, state="playing"))
        for _ in range(6):
            command(control, "horn_renew", audio(control, horn=True))
        mark2 = pcm_file.stat().st_size if pcm_file else 0
        command(control, "horn_release")
        audio(control, horn=False, state="playing")
        time.sleep(0.18)
        mark3 = pcm_file.stat().st_size if pcm_file else 0
        if pcm_file:
            assert 4200 < signal(pcm_file, 0, mark1, 400) < 7800
            assert 900 < signal(pcm_file, mark1, mark2, 400) < 2300
            assert signal(pcm_file, mark1, mark2, 540) > 5800
            assert signal(pcm_file, mark1, mark2, 675) > 4200
            assert signal(pcm_file, mark1, mark2, 1080) > 1500
            assert 4200 < signal(pcm_file, mark2, mark3, 400) < 7800

        seek("different-track", 0, 409)
        seek(track["id"], -1, 400)
        seek(track["id"], track["duration"] + 0.1, 400)
        seek_start = pcm_file.stat().st_size if pcm_file else 0
        with connect("/control") as observer:
            jumped = seek(track["id"], 7.25)["playback"]
            for browser in (control, observer):
                state = audio(browser, playback=jumped, state="playing")["audio"]
                assert state["duration"] == 12 and 7.25 <= state["position"] < 8
            time.sleep(0.3)
            if pcm_file:
                assert signal(pcm_file, seek_start, pcm_file.stat().st_size, 660) > 4200
        rewind = seek(track["id"], 2)["playback"]
        state = audio(control, playback=rewind, state="playing")["audio"]
        assert 2 <= state["position"] < 2.5

        command(control, "horn_press", audio(control, state="playing"))
        audio(control, horn=True)
        with connect("/talk") as talk, microphone(talk):
            state = audio(control, mic=True, horn=False, state="paused")
            command(control, "horn_press", state)
            audio(control, mic=True, horn=False, ownsHorn=False)
            play(track["id"], 409)
            delete(track["id"], 409)
            mark4 = pcm_file.stat().st_size if pcm_file else 0
            time.sleep(0.4)
            if pcm_file:
                mark5 = pcm_file.stat().st_size
                assert signal(pcm_file, mark4, mark5, 400) < 50
            paused_seek = seek(track["id"], 5.5)["playback"]
            audio(control, mic=True, state="paused", position=5.5, playback=paused_seek)
        state = audio(control, mic=False, horn=False, state="playing", playback=paused_seek)["audio"]
        assert 5.5 <= state["position"] < 6
        with connect("/talk") as talk, microphone(talk):
            audio(control, state="paused")
            stop()
            audio(control, mic=True, state="idle")
        audio(control, mic=False, state="idle")
        play(track["id"])
        audio(control, state="playing")

    with connect("/control") as control:
        audio(control, state="playing", track=track["id"])
        stop()
        audio(control, state="idle")
        delete(track["id"])
        short = upload(tone(1.25))
        play(short["id"])
        audio(control, state="playing", track=short["id"])
        time.sleep(0.25)
        with connect("/talk") as talk, microphone(talk):
            audio(control, state="paused")
            time.sleep(0.65)
        audio(control, state="playing", track=short["id"])
        audio(control, state="idle")
        if pcm_file:
            samples = array.array("h", pcm_file.read_bytes())[::2]
            tone_samples = sum(abs(value) > 250 for value in samples)
            assert 57000 <= tone_samples <= 59500, tone_samples
        delete(short["id"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default="http://127.0.0.1:8080")
    parser.add_argument("--unavailable", action="store_true")
    parser.add_argument("--pcm-file", type=Path, help="Raw 48 kHz stereo ALSA capture from fake launch")
    parser.add_argument("--persistence-check", help="Confirm a saved track survives a restart")
    args = parser.parse_args()
    check(args.base, args.unavailable, args.pcm_file, args.persistence_check)
    print("Music gateway checks passed.")
