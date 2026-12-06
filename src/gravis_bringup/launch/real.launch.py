"""Run the Gravis dashboard on the Pi. The default profile disables driving."""

from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, IncludeLaunchDescription, OpaqueFunction
from launch.launch_description_sources import PythonLaunchDescriptionSource
from launch.substitutions import LaunchConfiguration as Arg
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
        DeclareLaunchArgument("width", default_value="640"),
        DeclareLaunchArgument("height", default_value="480"),
        DeclareLaunchArgument("fps", default_value="24"),
        OpaqueFunction(function=camera),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{share}/launch/stack.launch.py"),
            launch_arguments={key: Arg(key) for key in ("serial_device", "robot_config", "drive_enabled")}.items(),
        ),
    ])
