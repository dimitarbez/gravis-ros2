#!/bin/bash
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
repo=/opt/gravis-ros2
if [[ $EUID != 0 ]]; then
  echo "Run this script with sudo." >&2
  exit 1
fi
if [[ $source_dir != "$repo" ]]; then
  install -d -o root -g root -m 755 "$repo"
  cp -a --no-preserve=ownership "$source_dir"/{.dockerignore,Dockerfile,docker-entrypoint.sh,src,deploy} "$repo/"
fi

apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends iw rfkill dnsmasq-base
docker build -t gravis-ros2:pi-base "$repo"
docker build -f "$repo/deploy/pi/Dockerfile.camera" -t gravis-ros2:pi "$repo"

install -d /etc/gravis
install -d -o root -g root -m 700 /var/lib/gravis/tls
if [[ ! -e /etc/gravis/robot.yaml ]]; then
  install -m 644 "$repo/src/gravis_bringup/config/pi.yaml" /etc/gravis/robot.yaml
fi
"$repo/deploy/pi/configure-hotspot.sh" "$@"
install -m 644 "$repo/deploy/pi/gravis.service" /etc/systemd/system/gravis.service
systemctl daemon-reload
systemctl enable gravis.service
systemctl restart gravis.service
