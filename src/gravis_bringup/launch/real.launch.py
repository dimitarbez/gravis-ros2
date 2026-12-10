"""Run the Gravis dashboard on the Pi. The default profile disables driving."""

from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, ExecuteProcess, IncludeLaunchDescription, OpaqueFunction
from launch.conditions import IfCondition
from launch.launch_description_sources import PythonLaunchDescriptionSource
from launch.substitutions import IfElseSubstitution, LaunchConfiguration as Arg
from launch_ros.actions import Node


def camera(context):
    width, height, fps = (int(Arg(name).perform(context)) for name in ("width", "height", "fps"))
    if not (1 <= width <= 1920 and 1 <= height <= 1080 and 1 <= fps <= 60):
        raise ValueError("Invalid camera dimensions or frame rate")
    duration_us = round(1_000_000 / fps)
    return [Node(
        package="camera_ros", executable="camera_node", name="camera", output="screen",
        parameters=[{
            "width": width, "height": height, "role": "video", "format": "BGR888",
            "FrameDurationLimits": [duration_us, duration_us],
        }],
    )]


def generate_launch_description():
    share = get_package_share_directory("gravis_bringup")
    return LaunchDescription([
        DeclareLaunchArgument(
            "serial_device", default_value="/host-dev/serial/by-id/usb-1a86_USB_Serial-if00-port0",
        ),
        DeclareLaunchArgument("robot_config", default_value=f"{share}/config/pi.yaml"),
        DeclareLaunchArgument("drive_enabled", default_value="false"),
        DeclareLaunchArgument("talk_enabled", default_value="false"),
        DeclareLaunchArgument("talk_pcm", default_value="plughw:CARD=Headphones,DEV=0"),
        DeclareLaunchArgument("music_directory", default_value="/var/lib/gravis/music"),
        DeclareLaunchArgument("mapping_enabled", default_value="false"),
        DeclareLaunchArgument("lidar_config", default_value=f"{share}/config/a1.yaml"),
        DeclareLaunchArgument("lidar_mount", default_value=f"{share}/config/laser_mount.yaml"),
        DeclareLaunchArgument("width", default_value="640"),
        DeclareLaunchArgument("height", default_value="480"),
        DeclareLaunchArgument("fps", default_value="24"),
        OpaqueFunction(function=camera),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{share}/launch/mapping.launch.py"),
            condition=IfCondition(Arg("mapping_enabled")),
            launch_arguments={
                "scan_topic": "/gravis/mapping/scan",
                "start_lidar": "true", "lidar_config": Arg("lidar_config"),
                "lidar_mount": Arg("lidar_mount"),
            }.items(),
        ),
        ExecuteProcess(
            name="dashboard_https", condition=IfCondition(Arg("talk_enabled")),
            cmd=["caddy", "run", "--config", f"{share}/config/Caddyfile", "--adapter", "caddyfile"],
            additional_env={"XDG_DATA_HOME": "/var/lib/gravis"},
            output="screen", respawn=True, respawn_delay=2.0,
        ),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{share}/launch/stack.launch.py"),
            launch_arguments={
                **{key: Arg(key) for key in (
                    "serial_device", "robot_config", "drive_enabled", "talk_enabled", "talk_pcm",
                    "mapping_enabled", "music_directory",
                )},
                "http_address": IfElseSubstitution(Arg("talk_enabled"), "127.0.0.1", "0.0.0.0"),
                "public_origin": IfElseSubstitution(Arg("talk_enabled"), "https://10.42.0.1", ""),
            }.items(),
        ),
    ])
