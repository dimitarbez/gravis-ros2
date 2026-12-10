"""Run the Gravis dashboard with a pseudo-terminal Mega and generated video."""

from ament_index_python.packages import get_package_prefix, get_package_share_directory
from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, ExecuteProcess, IncludeLaunchDescription
from launch.conditions import IfCondition
from launch.launch_description_sources import PythonLaunchDescriptionSource
from launch.substitutions import LaunchConfiguration as Arg
from launch_ros.actions import Node
from launch_ros.parameter_descriptions import ParameterValue


def generate_launch_description():
    share = get_package_share_directory("gravis_bringup")
    prefix = get_package_prefix("gravis_bringup")
    return LaunchDescription([
        DeclareLaunchArgument("serial_device", default_value="/tmp/gravis-fake-mega"),
        DeclareLaunchArgument("robot_config", default_value=f"{share}/config/fake.yaml"),
        DeclareLaunchArgument("drive_enabled", default_value="true"),
        DeclareLaunchArgument("talk_enabled", default_value="false"),
        DeclareLaunchArgument("talk_pcm", default_value="null"),
        DeclareLaunchArgument("music_directory", default_value="/tmp/gravis-music"),
        DeclareLaunchArgument("mapping_enabled", default_value="false"),
        DeclareLaunchArgument("start_simulator", default_value="true"),
        DeclareLaunchArgument("fault_config", default_value="/tmp/gravis-fake-faults.json"),
        DeclareLaunchArgument("command_log", default_value="/tmp/gravis-fake-commands.jsonl"),
        DeclareLaunchArgument("width", default_value="640"),
        DeclareLaunchArgument("height", default_value="480"),
        DeclareLaunchArgument("fps", default_value="24"),
        ExecuteProcess(
            name="fake_mega", output="screen",
            condition=IfCondition(Arg("start_simulator")),
            cmd=[
                f"{prefix}/lib/gravis_bringup/fake_mega.py",
                "--serial", Arg("serial_device"), "--faults", Arg("fault_config"),
                "--log", Arg("command_log"),
            ],
        ),
        Node(
            package="gravis_bringup", executable="test_image", output="screen",
            parameters=[{key: ParameterValue(Arg(key), value_type=int) for key in ("width", "height", "fps")}],
        ),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{share}/launch/mapping.launch.py"),
            condition=IfCondition(Arg("mapping_enabled")),
            launch_arguments={"scan_topic": "/gravis/mapping/scan"}.items(),
        ),
        IncludeLaunchDescription(
            PythonLaunchDescriptionSource(f"{share}/launch/stack.launch.py"),
            launch_arguments={key: Arg(key) for key in (
                "serial_device", "robot_config", "drive_enabled", "talk_enabled", "talk_pcm",
                "mapping_enabled", "music_directory",
            )}.items(),
        ),
    ])
