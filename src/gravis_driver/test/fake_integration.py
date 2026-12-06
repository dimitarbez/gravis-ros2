#!/usr/bin/env python3
"""Exercise the real Jazzy launch against fake serial and streamed video."""

import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import signal
import subprocess
import tempfile
import threading
import time
import urllib.parse
import urllib.request

import rclpy
from rclpy.qos import DurabilityPolicy, QoSProfile

from gravis_interfaces.msg import DriveCommand, RobotStatus
from gravis_interfaces.srv import SetCameraAim, SetLights


class Bench:
    def __init__(self, directory):
        self.directory = directory
        self.faults = directory / "faults.json"
        self.log = directory / "serial.jsonl"
        self.status = RobotStatus()
        self.node = rclpy.create_node("fake_integration")
        qos = QoSProfile(depth=1, durability=DurabilityPolicy.TRANSIENT_LOCAL)
        self.sub = self.node.create_subscription(RobotStatus, "/gravis/status", self.update, qos)
        self.drive = self.node.create_publisher(DriveCommand, "/gravis/drive", 16)
        self.aim = self.node.create_client(SetCameraAim, "/gravis/set_camera_aim")
        self.lights = self.node.create_client(SetLights, "/gravis/set_lights")
        self.max_stop_ms = 0

    def update(self, status):
        self.status = status

    def inject(self, **config):
        temporary = self.faults.with_suffix(".tmp")
        temporary.write_text(json.dumps(config))
        temporary.replace(self.faults)

    def wait(self, condition, description, timeout=8):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rclpy.spin_once(self.node, timeout_sec=0.02)
            if condition():
                return
        raise AssertionError(description)

    def lines(self, after=0):
        if not self.log.exists():
            return []
        return [
            item for line in self.log.read_text().splitlines(keepends=True)
            if line.endswith("\n") and (item := json.loads(line))["ns"] >= after
        ]

    def has(self, command, after=0):
        return any(item["line"] == command for item in self.lines(after))

    def command(self, action, hold, generation=None, direction=DriveCommand.FORWARD, pwm=50):
        message = DriveCommand()
        message.action = action
        message.direction = direction
        message.pwm = pwm
        message.generation = self.status.generation if generation is None else generation
        message.hold_id = hold
        message.expires_ns = time.monotonic_ns() + 290_000_000
        self.drive.publish(message)

    def stop(self, hold):
        started = time.monotonic_ns()
        self.command(DriveCommand.STOP, hold)
        self.wait(lambda: self.has("motor:stop", started), "stop did not reach serial", timeout=0.1)
        stopped = next(item["ns"] for item in self.lines(started) if item["line"] == "motor:stop")
        elapsed = (stopped - started) / 1_000_000
        assert elapsed <= 100, f"stop reached serial after {elapsed:.1f} ms"
        self.max_stop_ms = max(self.max_stop_ms, elapsed)
        self.wait(lambda: not self.status.drive_held, "stop left the hold active")

    def rpc(self, client, request):
        result = client.call_async(request)
        self.wait(result.done, "ROS service timed out")
        return result.result()

    def light(self, action, **fields):
        request = SetLights.Request(action=action, **fields)
        assert self.rpc(self.lights, request).accepted, f"lights action {action} rejected"

    def check(self):
        self.wait(lambda: self.status.link == RobotStatus.READY and self.status.dht_state == RobotStatus.FRESH,
                  "fake telemetry never became ready")
        assert self.status.battery_voltage == 12.0
        assert self.status.humidity == 53.0
        assert self.status.temperature == 22.5

        # The gateway has had no browser or control connections since launch.
        initial = self.wait_for_history(lambda history: history["battery"] and history["dht"])
        assert initial["replace"]
        assert [self.status.battery_observed_ns // 1_000_000, 12.0] in initial["battery"]
        assert [self.status.dht_observed_ns // 1_000_000, 22.5, 53.0] in initial["dht"]
        for key in ("battery", "dht"):
            timestamps = [event[0] for event in initial[key]]
            assert len(set(timestamps)) == len(timestamps) and max(timestamps) <= initial["nowMs"]
        invalid = self.telemetry_history("expired-process-0")
        assert invalid["replace"]
        assert invalid["battery"][:len(initial["battery"])] == initial["battery"]

        with urllib.request.urlopen("http://127.0.0.1:8080/", timeout=3) as response:
            assert b"Gravis" in response.read()
        with self.live_stream("application/octet-stream"):
            pass
        with self.live_stream("multipart/x-mixed-replace") as response:
            done = threading.Event()
            stream = threading.Thread(target=self.consume_video, args=(response, done), daemon=True)
            stream.start()
            try:
                self.check_controls()
                self.check_faults()
            finally:
                done.set()
                stream.join(timeout=5)
        print(f"Fake integration passed. Slowest explicit stop reached serial in {self.max_stop_ms:.1f} ms.")

    @staticmethod
    def telemetry_history(after=None):
        query = "" if after is None else "?" + urllib.parse.urlencode({"after": after})
        with urllib.request.urlopen("http://127.0.0.1:8080/telemetry-history" + query, timeout=3) as response:
            assert response.headers.get_content_type() == "application/json"
            return json.load(response)

    def wait_for_history(self, condition, after=None, timeout=8):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            history = self.telemetry_history(after)
            if condition(history):
                return history
            rclpy.spin_once(self.node, timeout_sec=0.05)
        raise AssertionError(f"Telemetry condition not met: {history}")

    @staticmethod
    @contextmanager
    def live_stream(content_type):
        request = urllib.request.Request(
            "http://127.0.0.1:8080/video.mjpg", headers={"Accept": content_type},
        )
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            with urllib.request.urlopen(request, timeout=5) as response:
                payload = response.read(16384)
                if (response.headers.get_content_type() == content_type and
                        b"Content-Length:" in payload and b"\xff\xd8\xff" in payload):
                    yield response
                    return
            time.sleep(0.1)
        raise AssertionError(f"No live {content_type} JPEG stream")

    @staticmethod
    def consume_video(response, done):
        try:
            while not done.is_set() and response.read(16384):
                pass
        except OSError:
            pass

    def check_controls(self):
        started = time.monotonic_ns()
        result = self.rpc(self.aim, SetCameraAim.Request(yaw=250, pitch=80))
        assert (result.accepted, result.yaw, result.pitch) == (True, 180, 80)
        self.light(SetLights.Request.ON)
        self.light(SetLights.Request.SET_FRONT, rgb=[10, 20, 30])
        self.light(SetLights.Request.SET_REAR, rgb=[30, 20, 10])
        self.light(SetLights.Request.START_ANIMATION, animation="blink_left")
        self.light(SetLights.Request.STOP_ANIMATION)
        self.light(SetLights.Request.START_ANIMATION, animation="police")
        self.light(SetLights.Request.ALL_OFF)
        expected = [
            "servo:cam_yaw:180", "servo:cam_pitch:80",
            "lights:front:255:255:255", "lights:back:255:0:0",
            "lights:front:10:20:30", "lights:back:30:20:10",
            "lights:animation:blink_left", "lights:animation:off",
            "lights:animation:police", "lights:animation:off",
            "lights:front:0:0:0", "lights:back:0:0:0",
        ]
        self.wait(lambda: self.has(expected[-1], started), "lighting queue did not drain")
        actual = [item["line"] for item in self.lines(started)
                  if item["line"].startswith(("servo:", "lights:"))]
        assert actual == expected, actual
        assert not self.rpc(self.lights, SetLights.Request(
            action=SetLights.Request.START_ANIMATION, animation="unknown")).accepted

    def check_legacy_camera(self):
        self.wait(lambda: self.status.link == RobotStatus.READY, "fake controller never became ready")

        def aim(yaw, pitch):
            result = self.rpc(self.aim, SetCameraAim.Request(yaw=yaw, pitch=pitch))
            assert (result.accepted, result.yaw, result.pitch) == (True, yaw, pitch)

        started = time.monotonic_ns()
        aim(90, 90)
        self.wait(lambda: self.has("servo:cam_pitch:91", started), "initial center did not complete")
        aim(95, 85)
        self.wait(lambda: self.has("servo:cam_pitch:84", started), "diagonal aim did not complete")
        aim(90, 90)
        self.wait(lambda: sum(item["line"] == "servo:cam_pitch:91" for item in self.lines(started)) == 2,
                  "center did not complete from opposite directions")
        actual = [item["line"] for item in self.lines(started) if item["line"].startswith("servo:")]
        assert actual == ["servo:cam_yaw:86", "servo:cam_yaw:91", "servo:cam_pitch:86",
                          "servo:cam_pitch:91", "servo:cam_yaw:96", "servo:cam_pitch:84",
                          "servo:cam_yaw:89", "servo:cam_pitch:91"], actual

        started = time.monotonic_ns()
        aim(100, 90)
        self.wait(lambda: self.has("servo:cam_yaw:100", started), "yaw did not reach its limit")
        aim(80, 80)
        aim(90, 90)
        self.wait(lambda: self.has("servo:cam_yaw:89", started), "center was delayed behind old targets")
        actual = [item["line"] for item in self.lines(started) if item["line"].startswith("servo:")]
        assert actual == ["servo:cam_yaw:100", "servo:cam_yaw:89"], actual

    def check_camera_pwm(self):
        self.wait(lambda: self.status.link == RobotStatus.READY, "fake controller never became ready")

        def aim(yaw, pitch, expected):
            result = self.rpc(self.aim, SetCameraAim.Request(yaw=yaw, pitch=pitch))
            assert (result.accepted, result.yaw, result.pitch) == (True, *expected)

        started = time.monotonic_ns()
        aim(95, 85, (95, 85))
        self.wait(lambda: self.has("servo:camera:095:085", started), "paired aim did not reach serial")

        aim(120, 60, (100, 80))
        target = "servo:camera:100:080"
        self.wait(lambda: sum(item["line"] == target for item in self.lines(started)) >= 2,
                  "unacknowledged aim was not retried")
        aim(90, 90, (90, 90))
        center = "servo:camera:090:090"
        self.wait(lambda: self.has(center, started), "center did not replace the unacknowledged target")
        self.wait(lambda: self.status.last_reply == center, "center was not acknowledged")
        acknowledged = time.monotonic_ns()
        self.wait(lambda: time.monotonic_ns() - acknowledged >= 300_000_000, "retry window not observed")
        assert not any(item["line"].startswith("servo:") for item in self.lines(acknowledged))
        assert all(item["line"].startswith("servo:camera:") for item in self.lines(started)
                   if item["line"].startswith("servo:"))
        aim(90, 90, (90, 90))
        self.wait(lambda: self.has("servo:camera:refresh", acknowledged),
                  "repeated Center did not refresh the released servos")
        print("Hardware PWM camera protocol passed, including retry, clamping and Center refresh.")

    def check_faults(self):
        before_fault = self.telemetry_history()
        started = time.monotonic_ns()
        self.inject(dht_reply=None, telemetry_delay_ms=600)
        self.wait(lambda: self.has("read:dht", started), "DHT request missing")
        hold = started
        self.command(DriveCommand.PRESS, hold, pwm=100)
        self.wait(lambda: self.has("motor:forward", started), "press did not reach serial")
        assert self.has("motor:speed:100", started)
        self.stop(hold)
        after_stop = time.monotonic_ns()
        self.command(DriveCommand.RENEW, hold)
        self.wait(lambda: self.status.dht_state == RobotStatus.SAMPLE_STALE, "missing DHT was not stale")
        assert not self.has("motor:forward", after_stop)
        fault = self.wait_for_history(
            lambda history: history["battery"] and any(t is None and h is None for _, t, h in history["dht"]),
            after=before_fault["cursor"])
        assert not fault["replace"]
        assert all(voltage == 12.0 for _, voltage in fault["battery"])
        assert self.telemetry_history()["dht"][:len(before_fault["dht"])] == before_fault["dht"]

        self.inject(battery_reply="Battery Voltage: NaN", dht_reply="humidity:140%|temperature:22.50c")
        self.wait(lambda: self.status.battery_state == RobotStatus.SAMPLE_STALE, "malformed battery was not stale")
        self.inject(battery_reply="Battery Voltage: 12.20", telemetry_delay_ms=900)
        started = time.monotonic_ns()
        self.wait(lambda: self.has("read:battery", started), "delayed battery poll missing")
        late_reply = time.monotonic_ns() + 1_100_000_000
        self.wait(lambda: time.monotonic_ns() >= late_reply, "delayed response window failed", timeout=2)
        assert self.status.battery_state == RobotStatus.SAMPLE_STALE
        self.inject()
        self.wait(lambda: self.status.battery_state == self.status.dht_state == RobotStatus.FRESH,
                  "valid telemetry did not recover")

        def recovered(history):
            return (history["battery"] and history["dht"] and
                    history["battery"][-1][1] == 12.0 and history["dht"][-1][1:] == [22.5, 53.0])

        before_battery_fault = self.wait_for_history(recovered)
        self.inject(battery_reply=None)
        self.wait(lambda: self.status.link == RobotStatus.STALE, "missing battery did not make controls stale")
        stale_at = time.monotonic_ns() // 1_000_000
        battery_fault = self.wait_for_history(
            lambda history: history["dht"] and history["dht"][-1][0] >= stale_at,
            after=before_battery_fault["cursor"])
        assert not battery_fault["replace"] and battery_fault["battery"][-1][1] is None
        assert all((temperature, humidity) == (22.5, 53.0) for _, temperature, humidity in battery_fault["dht"])
        self.inject()
        self.wait(lambda: self.status.link == RobotStatus.READY, "battery did not recover after going stale")

        before_disconnect = self.wait_for_history(recovered)
        started = time.monotonic_ns()
        generation = self.status.generation
        self.command(DriveCommand.PRESS, started, direction=DriveCommand.RIGHT)
        self.wait(lambda: self.has("motor:right", started), "second press did not reach serial")
        self.inject(disconnect=True)
        self.wait(lambda: self.status.link == RobotStatus.DISCONNECTED, "missing disconnect status")
        gaps = self.wait_for_history(lambda history: history["battery"] and history["dht"],
                                     after=before_disconnect["cursor"])
        assert not gaps["replace"] and gaps["battery"][-1][1] is None and gaps["dht"][-1][1:] == [None, None]
        self.command(DriveCommand.RENEW, started, generation, direction=DriveCommand.RIGHT)
        self.inject()
        self.wait(lambda: self.status.link == RobotStatus.READY, "reconnect did not become ready")
        assert self.status.generation != generation
        assert not self.status.drive_held
        self.wait_for_history(recovered, after=gaps["cursor"])
        reconnected = time.monotonic_ns()
        self.command(DriveCommand.PRESS, reconnected, generation)
        self.wait(lambda: time.monotonic_ns() > reconnected + 350_000_000, "replay window failed")
        assert not self.has("motor:forward", reconnected)

        started = time.monotonic_ns()
        self.command(DriveCommand.PRESS, started, direction=DriveCommand.LEFT, pwm=255)
        self.wait(lambda: self.has("motor:left", started), "fresh input after reconnect did not drive")
        self.wait(lambda: self.has("motor:stop", started), "expired lease did not stop", timeout=0.4)
        self.inject(battery_low=True)
        self.wait(lambda: self.status.battery_low, "BATTERY_LOW was not reported")
        blocked = time.monotonic_ns()
        self.command(DriveCommand.PRESS, blocked)
        self.wait(lambda: time.monotonic_ns() > blocked + 350_000_000, "battery inhibit window failed")
        assert not self.has("motor:forward", blocked)


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--legacy-servo", action="store_true")
    mode.add_argument("--camera-pwm", action="store_true")
    args = parser.parse_args()
    rclpy.init()
    with tempfile.TemporaryDirectory(prefix="gravis-test-") as temp:
        directory = Path(temp)
        bench = Bench(directory)
        command = [
            "ros2", "launch", "gravis_bringup", "fake.launch.py",
            f"serial_device:={directory / 'mega'}", f"fault_config:={bench.faults}",
            f"command_log:={bench.log}",
        ]
        if args.legacy_servo or args.camera_pwm:
            config = directory / "robot.yaml"
            config.write_text(json.dumps({"gravis_driver": {"ros__parameters": {
                "serial_settle_ms": 0, "yaw_min": 80, "yaw_max": 100,
                "pitch_min": 80, "pitch_max": 100, "legacy_servo_sweep": True,
            }}}))
            command.append(f"robot_config:={config}")
        if args.camera_pwm:
            bench.inject(camera_pwm=True, drop_camera_echo="servo:camera:100:080")
        launch = subprocess.Popen(command)
        try:
            if args.legacy_servo:
                bench.check_legacy_camera()
            elif args.camera_pwm:
                bench.check_camera_pwm()
            else:
                bench.check()
        finally:
            launch.send_signal(signal.SIGINT)
            launch.wait(timeout=15)
            bench.node.destroy_node()
            rclpy.shutdown()


if __name__ == "__main__":
    main()
