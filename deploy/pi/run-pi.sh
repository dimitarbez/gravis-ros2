#!/bin/bash
set -euo pipefail

image=${GRAVIS_IMAGE:-gravis-ros2:pi}
config=${GRAVIS_ROBOT_CONFIG:-/etc/gravis/robot.yaml}
serial=${GRAVIS_SERIAL_ID:-usb-1a86_USB_Serial-if00-port0}
width=${GRAVIS_WIDTH:-640}
height=${GRAVIS_HEIGHT:-480}
fps=${GRAVIS_FPS:-24}
talk=${GRAVIS_TALK_ENABLED:-false}
talk_pcm=${GRAVIS_TALK_PCM:-plughw:CARD=Headphones,DEV=0}
mapping=${GRAVIS_MAPPING_ENABLED:-true}
lidar_mount=${GRAVIS_LIDAR_MOUNT:-/etc/gravis/laser_mount.yaml}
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

ports=(-p 10.42.0.1:8080:8080)
tls=()
shopt -s nullglob
devices=()
sound=()
mapping_mount=()
mapping_args=()
case "$mapping" in
  true)
    mapping_args=(mapping_enabled:=true)
    if [[ -f $lidar_mount ]]; then
      mapping_mount=(--mount "type=bind,src=$lidar_mount,dst=/etc/gravis/laser_mount.yaml,readonly")
      mapping_args+=(lidar_mount:=/etc/gravis/laser_mount.yaml)
    fi
    ;;
  false) ;;
  *) echo "GRAVIS_MAPPING_ENABLED must be true or false" >&2; exit 2 ;;
esac
case "$talk" in
  true)
    ports=(-p 10.42.0.1:443:8443 -p 10.42.0.1:8080:8082)
    tls=(--mount type=bind,src=/var/lib/gravis/tls,dst=/var/lib/gravis)
    sound=(/dev/snd/controlC* /dev/snd/pcmC*D*p)
    ;;
  false) ;;
  *) echo "GRAVIS_TALK_ENABLED must be true or false" >&2; exit 2 ;;
esac
for device in /dev/media* /dev/video* /dev/v4l-subdev* /dev/dma_heap/* "${sound[@]}"; do
  if [[ -c $device ]]; then
    devices+=(--device "$device")
  fi
done

install -d -m 700 /var/lib/gravis/music

exec docker run --rm --init --name gravis-ros2 \
  "${ports[@]}" "${tls[@]}" "${mapping_mount[@]}" \
  --mount type=bind,src=/var/lib/gravis/music,dst=/var/lib/gravis/music \
  --device-cgroup-rule "c 188:* rw" \
  --mount type=bind,src=/dev,dst=/host-dev,readonly \
  --mount type=bind,src=/run/udev,dst=/run/udev,readonly \
  --mount "type=bind,src=$config,dst=/etc/gravis/robot.yaml,readonly" \
  "${devices[@]}" "$image" ros2 launch gravis_bringup real.launch.py \
  "serial_device:=/host-dev/serial/by-id/$serial" robot_config:=/etc/gravis/robot.yaml \
  "drive_enabled:=$drive" "talk_enabled:=$talk" "talk_pcm:=$talk_pcm" \
  "width:=$width" "height:=$height" "fps:=$fps" "${mapping_args[@]}"
