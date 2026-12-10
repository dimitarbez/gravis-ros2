"""Start a new, in-memory 2D mapping trajectory."""

import math
from pathlib import Path

import yaml
from ament_index_python.packages import get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, IncludeLaunchDescription, OpaqueFunction
from launch.conditions import IfCondition
from launch.launch_description_sources import PythonLaunchDescriptionSource
from launch.substitutions import LaunchConfiguration as Arg
from launch_ros.actions import Node


def laser_transform(context):
    mount = yaml.safe_load(Path(Arg("lidar_mount").perform(context)).read_text())
    arguments = ["--frame-id", "base_link", "--child-frame-id", "laser_frame"]
    for axis in ("x", "y", "z", "roll", "pitch", "yaw"):
        value = float(mount[axis])
        if not math.isfinite(value):
            raise ValueError(f"Invalid LiDAR mount {axis}")
        arguments.extend([f"--{axis}", str(value)])
    return [Node(
        package="tf2_ros", executable="static_transform_publisher",
        name="laser_mount", arguments=arguments, output="screen",
    )]


def generate_launch_description():
    share = get_package_share_directory("gravis_bringup")
    driver_share = get_package_share_directory("rplidar_driver")
    return LaunchDescription([
        DeclareLaunchArgument("start_lidar", default_value="false"),
        DeclareLaunchArgument("scan_topic", default_value="/scan"),
        DeclareLaunchArgument("lidar_config", default_value=f"{share}/config/a1.yaml"),
        DeclareLaunchArgument("lidar_mount", default_value=f"{share}/config/laser_mount.yaml"),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{driver_share}/launch/rplidar.launch.py"),
            condition=IfCondition(Arg("start_lidar")),
            launch_arguments={"params_file": Arg("lidar_config")}.items(),
        ),
        OpaqueFunction(function=laser_transform),
        Node(
            package="gravis_bringup", executable="mapping_session.py", output="screen",
            arguments=[f"{share}/config", Arg("scan_topic")],
        ),
    ])
