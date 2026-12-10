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
        DeclareLaunchArgument("talk_enabled", default_value="false"),
        DeclareLaunchArgument("talk_pcm", default_value="null"),
        DeclareLaunchArgument("music_directory", default_value="/var/lib/gravis/music"),
        DeclareLaunchArgument("mapping_enabled", default_value="false"),
        DeclareLaunchArgument("http_address", default_value="0.0.0.0"),
        DeclareLaunchArgument("public_origin", default_value=""),
        Node(
            package="gravis_driver", executable="driver", output="screen",
            parameters=[Arg("robot_config"), {
                "serial_device": Arg("serial_device"),
                "drive_enabled": ParameterValue(Arg("drive_enabled"), value_type=bool),
            }],
        ),
        Node(
            package="gravis_web", executable="gateway", output="screen",
            parameters=[{
                "http_port": 8080, "video_port": 8081,
                "talk_enabled": ParameterValue(Arg("talk_enabled"), value_type=bool),
                "talk_pcm": ParameterValue(Arg("talk_pcm"), value_type=str),
                "music_directory": ParameterValue(Arg("music_directory"), value_type=str),
                "mapping_enabled": ParameterValue(Arg("mapping_enabled"), value_type=bool),
                "http_address": ParameterValue(Arg("http_address"), value_type=str),
                "public_origin": ParameterValue(Arg("public_origin"), value_type=str),
            }],
        ),
        Node(
            package="web_video_server", executable="web_video_server", output="screen",
            parameters=[{
                "address": "127.0.0.1", "port": 8081, "publish_rate": -1.0,
                "default_qos_profile": "sensor_data", "server_threads": 2,
            }],
        ),
    ])
