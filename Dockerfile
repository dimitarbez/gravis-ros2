FROM ros:jazzy-ros-base AS dependencies
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential libasound2-dev libboost-system-dev nlohmann-json3-dev \
    python3-colcon-common-extensions ros-jazzy-camera-ros ros-jazzy-web-video-server \
    && rm -rf /var/lib/apt/lists/*

FROM dependencies AS workspace
ENV ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST
WORKDIR /ws
COPY src/ src/
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
# Compile one C++ translation unit at a time on the Pi 4.
RUN source /opt/ros/jazzy/setup.bash && MAKEFLAGS=-j1 CMAKE_BUILD_PARALLEL_LEVEL=1 \
    colcon build --executor sequential --cmake-args -DCMAKE_BUILD_TYPE=Release
COPY docker-entrypoint.sh /usr/local/bin/gravis-entrypoint
ENTRYPOINT ["/usr/local/bin/gravis-entrypoint"]
CMD ["ros2", "launch", "gravis_bringup", "fake.launch.py"]
