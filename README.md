# Gravis ROS 2

Gravis runs four ROS 2 Jazzy packages in Docker on the Raspberry Pi 4. The C++
driver owns the Mega USB serial link. The C++ gateway serves the browser
dashboard and relays a separate MJPEG stream from `web_video_server`.
`camera_ros` publishes the OV5647 feed on `/camera/image_raw`.

## Fake hardware

```sh
docker build -t gravis-ros2:local .
docker run --rm --init -p 127.0.0.1:8080:8080 gravis-ros2:local
```

Open [the local dashboard](http://127.0.0.1:8080). The fake configuration
includes a PTY simulator, moving test pattern, and enabled drive controls.
See the transmitted commands in `/tmp/gravis-fake-commands.jsonl` inside the
container. Override `width`, `height`, and `fps` as launch arguments.

Run the fake serial and simultaneous video integration test in a separate
container.

```sh
docker run --rm --init gravis-ros2:local python3 /ws/src/gravis_driver/test/fake_integration.py
```

The fake launch accepts `fault_config:=/path/to/faults.json`. Write JSON
with `battery_reply` or `dht_reply` to replace the corresponding reply.
Use a JSON `null` for silence, `telemetry_delay_ms` for delayed replies,
`disconnect: true` to unplug the virtual Mega, or `battery_low: true` to
emit the low-battery event. Restore `{}` to resume normal replies.

## Raspberry Pi deployment

Run the installer from an Ethernet SSH session or the Pi terminal on
64-bit Raspberry Pi OS with Docker installed.

```sh
sudo ./deploy/pi/install.sh
```

The installer builds the native ARM64 image and the Raspberry Pi VC4
camera runtime, creates a NetworkManager hotspot, and starts the dashboard
at boot. The Wi-Fi country defaults to
Macedonia (`MK`). To configure a Pi elsewhere, set `GRAVIS_WIFI_COUNTRY`
to its local country code when running the installer. The first installation
generates a WPA2 passphrase. Use `--prompt` to supply a passphrase locally.
Read the saved passphrase on the Pi.

```sh
sudo nmcli --show-secrets -g 802-11-wireless-security.psk connection show gravis-hotspot
```

Join **Gravis** on a phone or laptop using the saved Wi-Fi passphrase,
then open [the robot dashboard](http://10.42.0.1:8080). Wi-Fi clients use DHCP and
can connect with Ethernet unplugged. For maintenance, use the existing
Ethernet SSH connection. The dashboard listens on the hotspot address.

The service uses `/etc/gravis/robot.yaml` for mount calibration and allowed
animations. Both axes use the Mega's 0–180° command range by default. Set
narrower limits in that file if the mount has less travel. Tap an arrow to
nudge the camera by 5°, or hold it
to keep moving within the configured limits. The dashboard displays offsets
from `yaw_center` and `pitch_center`, so **Center** requests 0° / 0°. Calibrate
those raw servo angles to line up with the mount. The hardware PWM
firmware controls acceleration and braking, then releases each servo about
300 ms after it reaches its target. Press **Center** again to briefly
reapply the centered position. The Pi sends both targets together when the
Mega advertises support. The
`legacy_servo_sweep` setting paces older firmware and compensates for its
skipped endpoint.
During calibration, isolate motor power and expand the approved travel in
small steps. After changing the file, restart
with `sudo systemctl restart gravis`. Read logs with
`sudo journalctl -u gravis -f`.

Set `GRAVIS_WIDTH`, `GRAVIS_HEIGHT`, or `GRAVIS_FPS` in
`/etc/gravis/runtime.env` to change the default 640×480 at 24 fps. The
Pi launch maps media, video, and DMA heap devices into Docker and mounts
udev metadata for camera discovery. The USB driver resolves the CH340
by-id path under a host device bind mount after each reconnect. The Pi image builds Raspberry Pi libcamera `v0.8.0+rpt20261104` with
its signed VC4 image processing module and builds `camera_ros` 0.8.1
against it. This keeps the OV5647 camera path compatible with Docker’s
default process restrictions. If enumeration fails, check that the host
sees the OV5647 and that the container has the corresponding devices and
udev files.

## Talk through the robot speaker

Set `GRAVIS_TALK_ENABLED=true` in `/etc/gravis/runtime.env` after installing
the current Pi image, then restart `gravis.service`. The dashboard moves to
[https://10.42.0.1](https://10.42.0.1), and the old HTTP address redirects there.
The Pi creates its own certificate authority for the hotspot. Export its public
root certificate over the existing maintenance SSH connection.

```sh
ssh -o HostKeyAlias=gravis-pi pi@PI_ETHERNET_IP \
  'sudo cat /var/lib/gravis/tls/caddy/pki/authorities/local/root.crt' > gravis-root.crt
```

Import `gravis-root.crt` as a trusted root on each operator device. On an iPhone
or iPad, open the certificate to install its profile, then enable full trust in
**Settings → General → About → Certificate Trust Settings**. The certificate
and dashboard work on the Gravis hotspot with Ethernet disconnected. Preserve
`/var/lib/gravis/tls` across upgrades so devices retain trust.

Open the HTTPS dashboard, tap **Start mic**, and allow microphone access. Speak
while **Mic live** is visible. Tap **Stop mic** to end playback. Returning to the
tab or reconnecting requires a new tap to start. One operator can use the
speaker at a time, and audio stays on the local connection. The Pi uses the
analog `Headphones` output. Set `GRAVIS_TALK_PCM` in `runtime.env` to select
another ALSA playback device from `aplay -L` on the Pi. **Robot speaker
unavailable** also appears when ALSA cannot open the device. Set
`GRAVIS_TALK_ENABLED=false` and restart the service to restore the HTTP dashboard.

For local browser checks, run the fake launch with `talk_enabled:=true` and
open `http://127.0.0.1:8080`. The fake launch uses the ALSA `null` sink.

```sh
docker run --rm --init -p 127.0.0.1:8080:8080 gravis-ros2:local \
  ros2 launch gravis_bringup fake.launch.py talk_enabled:=true
```

With `python3-websocket` installed on the host, run
`python3 src/gravis_web/test/talk_integration.py`. To exercise a missing
speaker, launch with `talk_pcm:=missing` and pass `--unavailable` to the test.

## Motor-disabled bench and stop tests

With motor power isolated, power the Mega and battery sensing, then run
the serial probe with the dashboard service stopped. This opens the stable
host USB device inside a fresh Jazzy container at 115200 baud.

```sh
sudo systemctl stop gravis
sudo docker run --rm \
  --device /dev/serial/by-id/usb-1a86_USB_Serial-if00-port0:/dev/gravis-mega \
  -v "$PWD/deploy/pi/probe-mega.py:/tmp/probe-mega.py:ro" \
  ros:jazzy-ros-base python3 /tmp/probe-mega.py /dev/gravis-mega
sudo systemctl start gravis
```

Verify the camera topic on the Pi while the dashboard is running.

```sh
sudo docker exec gravis-ros2 /usr/local/bin/gravis-entrypoint \
  ros2 topic echo /camera/image_raw --field width --once --qos-reliability best_effort
sudo docker exec gravis-ros2 /usr/local/bin/gravis-entrypoint \
  ros2 topic echo /camera/image_raw --field height --once --qos-reliability best_effort
```

Test the dashboard on a phone and laptop after a Pi reboot, using the
hotspot with Ethernet unplugged. Verify the aim limits, both strips,
animation stop, and stale status. Then flash and verify the Mega movement
watchdog with motor power isolated before applying motor power for the
wheels-raised tests.

For those tests, stop the service and run
`sudo /opt/gravis-ros2/deploy/pi/run-pi.sh drive-test` with the wheels
raised. Use W/A/S/D or hold a direction button. Use 1–5 or the speed
selector for PWM and use **Stop** or Escape to stop. Record motor-output
stop latency from release, cancellation, focus loss, **Stop**, Wi-Fi loss,
USB loss, and Pi failure. Repeat while aiming the camera and verify a fresh
press is needed after reconnect. Use the acceptance targets in the
[task list](tasks.md). After the bench and stop checks pass, set
`GRAVIS_DRIVING_ENABLED=true` in `/etc/gravis/runtime.env` and start the
service for normal operation. The default Pi configuration starts stopped.
