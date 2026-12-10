#!/usr/bin/env python3
"""Run the fake dashboard and replay scans through the actual Jazzy Cartographer."""

from contextlib import closing, contextmanager
import json
import math
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
from threading import Event, Thread
import time
from urllib.error import URLError
from urllib.request import urlopen
import zlib

import rclpy
from rclpy.qos import qos_profile_sensor_data
from sensor_msgs.msg import LaserScan
import websocket

FIXTURE = Path(__file__).resolve().parents[2] / "gravis_bringup" / "test" / "scan_fixture.py"
sys.path.insert(0, str(FIXTURE.parent))
from scan_fixture import BEAMS, START, WALLS, scan_at  # noqa: E402

ORIGIN = "http://127.0.0.1:8080"


@contextmanager
def process(command, log):
    child = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        yield child
    finally:
        if child.poll() is None:
            child.send_signal(signal.SIGINT)
            try:
                child.wait(timeout=8)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def connect(path="/mapping", **kwargs):
    return closing(websocket.create_connection(f"ws://127.0.0.1:8080{path}", timeout=3, **kwargs))


def dashboard_ready():
    until = time.monotonic() + 15
    while time.monotonic() < until:
        try:
            with urlopen(ORIGIN, timeout=1) as page:
                assert b'id="room-map"' in page.read()
                return
        except URLError:
            time.sleep(0.1)
    raise AssertionError("Dashboard did not start")


def read_message(ws):
    payload = ws.recv()
    if isinstance(payload, bytes):
        header, compressed = payload.split(b"\n", 1)
        grid = json.loads(header)
        assert grid["encoding"] == "deflate-int8"
        grid["cells"] = zlib.decompress(compressed)
        assert len(grid["cells"]) == grid["width"] * grid["height"]
        assert math.isclose(grid["resolution"], 0.05, abs_tol=1e-6)
        return {**grid, "type": "grid"}
    assert payload, "Mapping socket closed"
    return json.loads(payload)


def receive(ws, kind, timeout=8, state=None):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        message = read_message(ws)
        if message["type"] == kind and (state is None or message.get("state") == state):
            return message
    raise AssertionError(f"Missing mapping message {kind} {state or ''}")


def read_only():
    try:
        with connect(origin="http://other.invalid"):
            raise AssertionError("Mapping accepted a cross-origin upgrade")
    except websocket.WebSocketBadStatusException as error:
        assert error.status_code == 403
    with connect() as client:
        receive(client, "session")
        client.send("unexpected application input")
        try:
            while client.recv():
                pass
        except (websocket.WebSocketConnectionClosedException, ConnectionResetError):
            pass


def nearest_wall(x, y):
    x += START[0]
    y += START[1]
    return min(
        math.hypot(x - min(max(x, min(x1, x2)), max(x1, x2)),
                   y - min(max(y, min(y1, y2)), max(y1, y2)))
        for x1, y1, x2, y2 in WALLS
    )


def grid_hit(grid, x, y):
    ox, oy, yaw = grid["origin"]
    scale = grid["resolution"]
    column = math.floor(((x - ox) * math.cos(yaw) + (y - oy) * math.sin(yaw)) / scale)
    row = math.floor(((y - oy) * math.cos(yaw) - (x - ox) * math.sin(yaw)) / scale)
    for dy in range(-2, 3):
        for dx in range(-2, 3):
            if 0 <= row + dy < grid["height"] and 0 <= column + dx < grid["width"]:
                cell = grid["cells"][(row + dy) * grid["width"] + column + dx]
                if 55 <= cell <= 100:
                    return True
    return False


def wait_for_scan_reader(node, publisher, present):
    until = time.monotonic() + 4
    while time.monotonic() < until:
        if bool(publisher.get_subscription_count()) == present:
            return
        rclpy.spin_once(node, timeout_sec=0.1)
    raise AssertionError(f"Expected /scan subscriber presence {present}")


def check_tracking_stale(ws):
    node = rclpy.create_node("gravis_scan_without_returns")
    publisher = node.create_publisher(LaserScan, "/scan", qos_profile_sensor_data)
    try:
        wait_for_scan_reader(node, publisher, True)
        for _ in range(8):
            scan = scan_at(*START, node.get_clock().now().to_msg())
            scan.ranges = [math.inf] * BEAMS
            publisher.publish(scan)
            time.sleep(0.12)
        receive(ws, "status", state="tracking_stale")
    finally:
        node.destroy_node()


def check_pause(ws, session):
    node = rclpy.create_node("gravis_mapping_pause_test")
    publisher = node.create_publisher(LaserScan, "/scan", qos_profile_sensor_data)

    def send_scans():
        for _ in range(8):
            publisher.publish(scan_at(*START, node.get_clock().now().to_msg()))
            time.sleep(0.12)

    try:
        wait_for_scan_reader(node, publisher, True)
        send_scans()
        before = receive(ws, "live")
        with connect("/control") as control:
            assert json.loads(control.recv())["mappingRunning"]
            control.send(json.dumps({"type": "mapping", "running": False}))
        receive(ws, "status", state="paused")
        wait_for_scan_reader(node, publisher, False)
        with connect("/control") as control, connect() as reloaded:
            assert json.loads(control.recv())["mappingRunning"] is False
            assert receive(reloaded, "session")["id"] == session
            receive(reloaded, "status", state="paused")
            assert any(cell <= 100 for cell in receive(reloaded, "grid")["cells"])
            control.send(json.dumps({"type": "mapping", "running": True}))
            wait_for_scan_reader(node, publisher, True)
            send_scans()
            assert int(receive(reloaded, "live")["stamp"]) > int(before["stamp"])
    finally:
        node.destroy_node()


def assert_map_empty(ws):
    ws.settimeout(0.4)
    try:
        message = read_message(ws)
    except websocket.WebSocketTimeoutException:
        return
    finally:
        ws.settimeout(3)
    raise AssertionError(f"Reset sent unexpected {message['type']} data")


def check_reset(ws, session):
    node = rclpy.create_node("gravis_mapping_reset_test")
    publisher = node.create_publisher(LaserScan, "/scan", qos_profile_sensor_data)
    try:
        with connect() as observer, connect("/control") as control:
            assert receive(observer, "session")["id"] == session
            old_map = receive(observer, "grid")
            assert json.loads(control.recv())["mappingResetAvailable"]
            control.send(json.dumps({"type": "reset_map"}))
            fresh = receive(ws, "session")["id"]
            assert fresh != session and receive(observer, "session")["id"] == fresh
            for client in (ws, observer):
                receive(client, "status", state="waiting_lidar")
                assert_map_empty(client)

            wait_for_scan_reader(node, publisher, True)
            stop_scans = Event()

            def send_scans():
                pose = (START[0] + 0.5, START[1], 0.4)
                while not stop_scans.is_set():
                    publisher.publish(scan_at(*pose, node.get_clock().now().to_msg()))
                    stop_scans.wait(0.12)

            scan_worker = Thread(target=send_scans)
            scan_worker.start()
            try:
                ws.settimeout(12)
                assert math.hypot(*receive(ws, "live", timeout=12)["pose"][:2]) < 0.10
                assert receive(observer, "grid") != old_map
                with connect() as reloaded:
                    assert receive(reloaded, "session")["id"] == fresh
                    assert receive(reloaded, "grid") != old_map
            finally:
                stop_scans.set()
                scan_worker.join()
                ws.settimeout(3)

            control.send(json.dumps({"type": "mapping", "running": False}))
            receive(ws, "status", state="paused")
            wait_for_scan_reader(node, publisher, False)
            control.send(json.dumps({"type": "reset_map"}))
            paused = receive(ws, "session")["id"]
            assert paused != fresh
            receive(ws, "status", state="paused")
            assert_map_empty(ws)
            with connect() as reloaded:
                assert receive(reloaded, "session")["id"] == paused
                receive(reloaded, "status", state="paused")
                assert_map_empty(reloaded)
            wait_for_scan_reader(node, publisher, False)
    finally:
        node.destroy_node()


def replay(ws, log):
    ws.settimeout(8)
    maps = []
    frames = []
    until = time.monotonic() + 80
    # Apply TCP backpressure on a dedicated mapping socket throughout the replay.
    with connect(sockopt=((socket.SOL_SOCKET, socket.SO_RCVBUF, 1024),)), \
            process([sys.executable, str(FIXTURE)], log) as fixture:
        while time.monotonic() < until:
            message = read_message(ws)
            if message["type"] == "live":
                frames.append(message)
            if message["type"] == "grid":
                maps.append(message)
            if message.get("state") == "lidar_stale" and fixture.poll() is not None:
                break
        assert fixture.wait(timeout=3) == 0
        with connect("/control") as control:
            statuses = [json.loads(control.recv()) for _ in range(10)]
            assert all(state["mappingEnabled"] and not state["driveEnabled"] for state in statuses)
            assert all(state["video"] == "Live" for state in statuses)
            assert len({state["ticket"] for state in statuses}) == len(statuses)
        with urlopen(ORIGIN + "/video.mjpg", timeout=2) as video:
            assert b"Content-Length:" in video.read(8192)
    assert len(maps) > 5 and len(frames) > 60
    initial, current = maps[0], maps[-1]
    known = lambda grid: len(grid["cells"]) - grid["cells"].count(b"\xff")
    assert known(current) > 1.3 * known(initial)
    stamps = [int(frame["stamp"]) for frame in frames]
    assert stamps == sorted(set(stamps)), "Scan timestamps must advance"
    assert (len(stamps) - 1) * 1e9 / (stamps[-1] - stamps[0]) <= 5.05
    assert abs(max(frame["pose"][2] for frame in frames) - math.pi / 2) < 0.25
    loop_error = math.hypot(*frames[-1]["pose"][:2])
    assert loop_error < 0.35, f"Loop returned {loop_error:.2f} m from the start"
    points = frames[-1]["points"]
    returns = list(zip(points[::2], points[1::2]))
    assert sum(nearest_wall(x, y) < 0.16 for x, y in returns) > 0.8 * len(returns)
    assert sum(grid_hit(current, x, y) for x, y in returns) > 0.65 * len(returns)
    print(f"{len(maps)} changed grids, {len(frames)} paired scan frames, "
          f"{known(initial)} to {known(current)} observed cells, "
          f"{loop_error:.2f} m loop return error", flush=True)
    return current


def check(log):
    launch = ["ros2", "launch", "gravis_bringup", "fake.launch.py",
              "mapping_enabled:=true", "drive_enabled:=false"]
    with process(launch, log):
        dashboard_ready()
        read_only()
        with connect() as ws:
            session = receive(ws, "session")["id"]
            receive(ws, "status", state="waiting_lidar")
            current = replay(ws, log)
            check_tracking_stale(ws)
        with connect() as reconnected:
            assert receive(reconnected, "session")["id"] == session
            assert receive(reconnected, "grid") == current
            check_pause(reconnected, session)
            check_reset(reconnected, session)
    with process(launch, log):
        dashboard_ready()
        with connect() as restarted:
            assert receive(restarted, "session")["id"] != session
            receive(restarted, "status", state="waiting_lidar")
            restarted.settimeout(1)
            try:
                raise AssertionError(f"New session sent old data: {read_message(restarted)}")
            except websocket.WebSocketTimeoutException:
                pass


if __name__ == "__main__":
    rclpy.init()
    try:
        with tempfile.TemporaryFile(mode="w+t") as output:
            try:
                check(output)
            except Exception:
                output.seek(0)
                print(output.read()[-12000:], file=sys.stderr)
                raise
        print("Mapping integration passed.")
    finally:
        rclpy.try_shutdown()
