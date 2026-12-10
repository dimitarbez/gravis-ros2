#!/usr/bin/env python3
"""Manage the two Cartographer processes that own the in-memory room map."""

import signal
import subprocess
import sys
from pathlib import Path

from ament_index_python.packages import get_package_prefix
import rclpy
from rclpy.executors import ExternalShutdownException
from std_srvs.srv import Trigger


class MappingSession:
    def __init__(self, node, config, scan_topic):
        self.node = node
        programs = Path(get_package_prefix("cartographer_ros")) / "lib/cartographer_ros"
        self.commands = [
            [str(programs / "cartographer_node"),
             "-configuration_directory", config, "-configuration_basename", "gravis_2d.lua",
             "--ros-args", "-r", "__node:=cartographer", "-r", f"scan:={scan_topic}"],
            [str(programs / "cartographer_occupancy_grid_node"),
             "-resolution", "0.05", "-publish_period_sec", "1.0",
             "--ros-args", "-r", "__node:=gravis_occupancy_grid"],
        ]
        self.processes = []
        self.service = node.create_service(Trigger, "/gravis/mapping/reset", self.reset)

    def start(self):
        for command in self.commands:
            self.processes.append(subprocess.Popen(command, start_new_session=True))

    def stop(self):
        for process in self.processes:
            process.send_signal(signal.SIGINT)
        for process in self.processes:
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        self.processes.clear()

    def reset(self, _request, response):
        self.stop()
        try:
            self.start()
        except OSError as error:
            self.stop()
            self.node.get_logger().error(f"Could not restart Cartographer: {error}")
            response.message = "Could not restart Cartographer"
        else:
            response.success = True
        return response


def main():
    config, scan_topic = rclpy.utilities.remove_ros_args(sys.argv)[1:]
    rclpy.init()
    node = rclpy.create_node("gravis_mapping_session")
    mapping = MappingSession(node, config, scan_topic)
    try:
        mapping.start()
        rclpy.spin(node)
    except (KeyboardInterrupt, ExternalShutdownException):
        pass
    finally:
        mapping.stop()
        node.destroy_node()
        rclpy.try_shutdown()


if __name__ == "__main__":
    main()
