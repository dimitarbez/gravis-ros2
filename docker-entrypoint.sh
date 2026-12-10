#!/bin/bash
set -e
source /opt/ros/jazzy/setup.bash
source /ws/install/setup.bash
if [[ -f /opt/gravis-lidar/local_setup.bash ]]; then
  source /opt/gravis-lidar/local_setup.bash
fi
if [[ -f /opt/gravis-camera-ros/local_setup.bash ]]; then
  source /opt/gravis-camera-ros/local_setup.bash
  export LD_LIBRARY_PATH="/opt/gravis-camera/lib:${LD_LIBRARY_PATH:-}"
fi
exec "$@"
