cmake_minimum_required(VERSION 3.16)
project(gravis_interfaces)
find_package(ament_cmake REQUIRED)
find_package(rosidl_default_generators REQUIRED)
rosidl_generate_interfaces(${PROJECT_NAME}
  "msg/DriveCommand.msg"
  "msg/RobotStatus.msg"
  "srv/SetCameraAim.srv"
  "srv/SetLights.srv"
)
ament_export_dependencies(rosidl_default_runtime)
ament_package()
