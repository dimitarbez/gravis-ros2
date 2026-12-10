FROM ros:jazzy-ros-base AS dependencies
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential libasound2-dev libboost-system-dev nlohmann-json3-dev \
    python3-colcon-common-extensions zlib1g-dev \
    ros-jazzy-camera-ros ros-jazzy-web-video-server \
    ros-jazzy-rplidar-driver ros-jazzy-cartographer-ros \
    && rm -rf /var/lib/apt/lists/*

FROM dependencies AS lidar
WORKDIR /lidar-ws
# 1.4.2 reports Standard for A-series but requests the SDK's typical mode.
COPY deploy/pi/rplidar-a1-standard.patch /tmp/rplidar-a1-standard.patch
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
RUN python3 -c 'from urllib.request import urlretrieve; urlretrieve("https://codeload.github.com/frozenreboot/rplidar_driver/tar.gz/refs/tags/v1.4.2", "/tmp/rplidar.tar.gz")' \
    && echo 'bee8713f12a261decfca57a15ee3b9829ad251f02c060daff6129f696ec546c5  /tmp/rplidar.tar.gz' | sha256sum -c - \
    && mkdir -p src/rplidar_driver \
    && tar -xzf /tmp/rplidar.tar.gz --strip-components=1 -C src/rplidar_driver \
    && patch -d src/rplidar_driver -p1 < /tmp/rplidar-a1-standard.patch \
    && source /opt/ros/jazzy/setup.bash \
    && MAKEFLAGS=-j1 CMAKE_BUILD_PARALLEL_LEVEL=1 colcon build --merge-install \
      --install-base /opt/gravis-lidar --cmake-args -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=Release \
    && install -m 644 src/rplidar_driver/LICENSE /opt/gravis-lidar/share/rplidar_driver/

FROM dependencies AS workspace
ENV ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST
WORKDIR /ws
COPY --from=lidar /opt/gravis-lidar /opt/gravis-lidar
COPY src/ src/
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
# Compile one C++ translation unit at a time on the Pi 4.
RUN source /opt/ros/jazzy/setup.bash && MAKEFLAGS=-j1 CMAKE_BUILD_PARALLEL_LEVEL=1 \
    colcon build --executor sequential --cmake-args -DCMAKE_BUILD_TYPE=Release
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg \
    && rm -rf /var/lib/apt/lists/*
COPY docker-entrypoint.sh /usr/local/bin/gravis-entrypoint
ENTRYPOINT ["/usr/local/bin/gravis-entrypoint"]
CMD ["ros2", "launch", "gravis_bringup", "fake.launch.py"]
