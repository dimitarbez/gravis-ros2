#!/bin/bash
set -euo pipefail

country=${GRAVIS_WIFI_COUNTRY:-MK}
ssid=${GRAVIS_WIFI_SSID:-Gravis}
wifi_device=${GRAVIS_WIFI_DEVICE:-wlan0}
profile=gravis-hotspot
keyfile="/etc/NetworkManager/system-connections/${profile}.nmconnection"

if [[ $EUID != 0 ]]; then
  echo "Run this script with sudo." >&2
  exit 1
fi
if [[ ! $country =~ ^[A-Z]{2}$ || ! $wifi_device =~ ^[[:alnum:]_-]+$ ||
  ! $ssid =~ ^[[:alnum:]_.\ -]{1,32}$ ]]; then
  echo "Check the Wi-Fi country, interface and SSID." >&2
  exit 1
fi

raspi-config nonint do_wifi_country "$country"
nmcli radio wifi on

if [[ ! -f $keyfile ]]; then
  if [[ ${1:-} == --prompt ]]; then
    read -rsp "Hotspot passphrase (8 to 63 letters, digits, hyphens or underscores): " passphrase
    echo
    if [[ ! $passphrase =~ ^[a-zA-Z0-9_-]{8,63}$ ]]; then
      echo "Invalid passphrase." >&2
      exit 1
    fi
  else
    passphrase=$(openssl rand -hex 16)
  fi
  umask 077
  temp=$(mktemp)
  trap 'rm -f "$temp"' EXIT
  cat > "$temp" <<KEYFILE
[connection]
id=$profile
type=wifi
interface-name=$wifi_device
autoconnect=true
autoconnect-priority=100

[wifi]
mode=ap
band=bg
ssid=$ssid

[wifi-security]
key-mgmt=wpa-psk
proto=rsn;
psk=$passphrase

[ipv4]
method=shared
address1=10.42.0.1/24

[ipv6]
method=disabled
KEYFILE
  install -m 600 "$temp" "$keyfile"
fi

nmcli connection load "$keyfile"
nmcli --wait 30 connection up "$profile"
echo "Hotspot dashboard: http://10.42.0.1:8080"
echo "Read the passphrase locally with sudo nmcli --show-secrets -g 802-11-wireless-security.psk connection show $profile"
