#!/usr/bin/env python3
"""Replay deterministic scans through an asymmetric indoor loop."""

import argparse
from math import cos, inf, pi, sin
import rclpy
from rclpy.executors import ExternalShutdownException
from rclpy.qos import qos_profile_sensor_data
from sensor_msgs.msg import LaserScan
from std_msgs.msg import Header


# A room with two projecting partitions and an offset rectangular column.
WALLS = (
    (0, 0, 11, 0), (11, 0, 11, 7), (11, 7, 0, 7), (0, 7, 0, 0),
    (4, 0, 4, 3.5), (7, 7, 7, 4.2), (8.9, 1.4, 9.5, 1.4),
    (9.5, 1.4, 9.5, 2.5), (9.5, 2.5, 8.9, 2.5), (8.9, 2.5, 8.9, 1.4),
)
START = (2.0, 2.0, 0.0)
ROUTE = (
    (12, START), (16, (2.0, 4.7, 0.0)), (20, (5.5, 4.7, 0.0)),
    (14, (5.5, 3.0, 0.0)), (16, (8.0, 3.0, 0.0)),
    (18, (8.0, 3.0, pi / 2)), (12, (8.0, 4.7, pi / 2)),
    (18, (8.0, 4.7, 0.0)), (22, (5.5, 3.0, 0.0)),
    (14, (5.5, 4.7, 0.0)), (20, (2.0, 4.7, 0.0)), (16, START),
)
RATE = 7.0
BEAMS = 360


def trajectory():
    origin = START
    for steps, goal in ROUTE:
        if origin != goal:
            steps *= 2
        for step in range(1, steps + 1):
            fraction = step / steps
            yield tuple(start + (end - start) * fraction for start, end in zip(origin, goal))
        origin = goal
    for _ in range(12):
        yield START


def ray_distance(x, y, angle):
    dx, dy = cos(angle), sin(angle)
    distance = inf
    for x1, y1, x2, y2 in WALLS:
        if x1 == x2 and abs(dx) > 1e-9:
            ray = (x1 - x) / dx
            hit = y + ray * dy
            if 0 < ray <= 8.0 and min(y1, y2) <= hit <= max(y1, y2):
                distance = min(distance, ray)
        elif y1 == y2 and abs(dy) > 1e-9:
            ray = (y1 - y) / dy
            hit = x + ray * dx
            if 0 < ray <= 8.0 and min(x1, x2) <= hit <= max(x1, x2):
                distance = min(distance, ray)
    return distance


def scan_at(x, y, yaw, stamp):
    step = 2 * pi / BEAMS
    return LaserScan(
        header=Header(stamp=stamp, frame_id="laser_frame"),
        angle_min=-pi, angle_max=pi - step, angle_increment=step,
        # The fixture samples an instantaneous scene at each known pose.
        time_increment=0.0, scan_time=1.0 / RATE, range_min=0.15, range_max=8.0,
        ranges=[ray_distance(x, y, yaw - pi + i * step) for i in range(BEAMS)],
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hold", action="store_true", help="Keep scanning at the start after the loop")
    args = parser.parse_args()
    rclpy.init()
    node = rclpy.create_node("gravis_scan_fixture")
    publisher = node.create_publisher(LaserScan, "/scan", qos_profile_sensor_data)
    route = iter(trajectory())
    done = False

    def publish():
        nonlocal done
        if publisher.get_subscription_count() == 0:
            return
        pose = next(route, START if args.hold else None)
        if pose is None:
            done = True
            return
        publisher.publish(scan_at(*pose, node.get_clock().now().to_msg()))

    node.create_timer(1 / RATE, publish)
    try:
        while rclpy.ok() and not done:
            rclpy.spin_once(node, timeout_sec=0.2)
    except (KeyboardInterrupt, ExternalShutdownException):
        pass
    finally:
        node.destroy_node()
        rclpy.try_shutdown()


if __name__ == "__main__":
    main()
