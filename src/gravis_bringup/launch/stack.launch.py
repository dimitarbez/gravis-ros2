"""Shared driver, dashboard and video configuration."""

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument
from launch.substitutions import LaunchConfiguration as Arg
from launch_ros.actions import Node
from launch_ros.parameter_descriptions import ParameterValue


def generate_launch_description():
    return LaunchDescription([
        DeclareLaunchArgument("serial_device"),
        DeclareLaunchArgument("robot_config"),
        DeclareLaunchArgument("drive_enabled"),
        Node(
            package="gravis_driver", executable="driver", output="screen",
            parameters=[Arg("robot_config"), {
                "serial_device": Arg("serial_device"),
                "drive_enabled": ParameterValue(Arg("drive_enabled"), value_type=bool),
            }],
        ),
        Node(
            package="gravis_web", executable="gateway", output="screen",
            parameters=[{"http_port": 8080, "video_port": 8081}],
        ),
        Node(
            package="web_video_server", executable="web_video_server", output="screen",
            parameters=[{
                "address": "127.0.0.1", "port": 8081, "publish_rate": -1.0,
                "default_qos_profile": "sensor_data", "server_threads": 2,
            }],
        ),
    ])
