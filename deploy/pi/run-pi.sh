#!/bin/bash
set -euo pipefail

image=${GRAVIS_IMAGE:-gravis-ros2:pi}
config=${GRAVIS_ROBOT_CONFIG:-/etc/gravis/robot.yaml}
serial=${GRAVIS_SERIAL_ID:-usb-1a86_USB_Serial-if00-port0}
width=${GRAVIS_WIDTH:-640}
height=${GRAVIS_HEIGHT:-480}
fps=${GRAVIS_FPS:-24}
drive=false

case "${1:-bench}" in
  bench) ;;
  drive-test) drive=true ;;
  normal) drive=${GRAVIS_DRIVING_ENABLED:-false} ;;
  *) echo "Usage: $0 [bench|drive-test|normal]" >&2; exit 2 ;;
esac

if [[ ! -f $config ]]; then
  echo "Robot configuration is missing: $config" >&2
  exit 1
fi

shopt -s nullglob
devices=()
for device in /dev/media* /dev/video* /dev/v4l-subdev* /dev/dma_heap/*; do
  if [[ -c $device ]]; then
    devices+=(--device "$device")
  fi
done

exec docker run --rm --init --name gravis-ros2 \
  -p 10.42.0.1:8080:8080 \
  --device-cgroup-rule "c 188:* rw" \
  --mount type=bind,src=/dev,dst=/host-dev,readonly \
  --mount type=bind,src=/run/udev,dst=/run/udev,readonly \
  --mount "type=bind,src=$config,dst=/etc/gravis/robot.yaml,readonly" \
  "${devices[@]}" "$image" ros2 launch gravis_bringup real.launch.py \
  "serial_device:=/host-dev/serial/by-id/$serial" robot_config:=/etc/gravis/robot.yaml \
  "drive_enabled:=$drive" "width:=$width" "height:=$height" "fps:=$fps"
