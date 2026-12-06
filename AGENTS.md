# Gravis ROS 2

This repository runs the Gravis browser dashboard and ROS 2 Jazzy control stack on the Raspberry Pi 4. The Arduino Mega firmware is in [GravisMicrocontroller](https://github.com/dimitarbez/GravisMicrocontroller). The legacy keyboard map is in [GravisRaspberry](https://github.com/dimitarbez/GravisRaspberry).

## Code map

| Package | Responsibility |
| --- | --- |
| [gravis_bringup](src/gravis_bringup/) | [Real](src/gravis_bringup/launch/real.launch.py) and [fake](src/gravis_bringup/launch/fake.launch.py) launch configurations, robot settings, and the fake Mega and camera. |
| [gravis_interfaces](src/gravis_interfaces/) | ROS messages and services for drive commands, camera aim, lighting, and robot status. |
| [gravis_driver](src/gravis_driver/) | The [C++ driver](src/gravis_driver/src/driver.cpp) owns the Mega USB serial port. It handles command scheduling, stop priority, telemetry, and reconnect behavior. |
| [gravis_web](src/gravis_web/) | The [gateway](src/gravis_web/src/gateway.cpp) serves the [browser UI](src/gravis_web/public/), translates WebSocket requests into ROS calls, and relays the MJPEG stream. |

Trace a control change from the browser through the gateway and ROS interface to the driver and firmware. Keep video independent of control and telemetry. The camera node publishes `/camera/image_raw`, which `web_video_server` serves as MJPEG.

The Mega accepts newline-terminated commands at 115200 baud. It advertises `CAMERA_PWM_V1` for paired camera targets. Preserve the legacy servo path when changing camera commands and check the Mega's firmware before exposing a legacy shortcut. Dashboard aim shows requested offsets from the configured center.

## Local verification

Use the fake launch for software checks. It provides a serial PTY and test video without the Pi or Mega.

```sh
docker build -t gravis-ros2:local .
docker run --rm --init -p 127.0.0.1:8080:8080 gravis-ros2:local
```

Open the [local dashboard](http://127.0.0.1:8080/). Run the [integration test](src/gravis_driver/test/fake_integration.py) in a separate container.

```sh
docker run --rm --init gravis-ros2:local python3 /ws/src/gravis_driver/test/fake_integration.py
```

For camera protocol changes, also run that command once with `--camera-pwm` and once with `--legacy-servo`. The fake configuration can inject serial disconnects and missing or malformed telemetry. [Fake hardware instructions](README.md#fake-hardware)

## Pi deployment and bench checks

- The Pi serves the [dashboard](http://10.42.0.1:8080/) over its **Gravis** hotspot. [`gravis.service`](deploy/pi/gravis.service) starts the container using deployment files in `/opt/gravis-ros2`. Live mount limits, centers, and allowed animations are in `/etc/gravis/robot.yaml`. Runtime settings are in `/etc/gravis/runtime.env`. [Pi deployment instructions](README.md#raspberry-pi-deployment)
- Use the stable Mega device `/dev/serial/by-id/usb-1a86_USB_Serial-if00-port0` on the Pi. The container sees it under `/host-dev/serial/by-id/`. Stop the service before using the [direct serial probe](deploy/pi/probe-mega.py).
- Keep browser driving disabled until the electrical stop and reconnect tests pass. Isolate motor power for camera, lighting, and telemetry bench checks. A stop reaching fake serial measures software latency. The hardware acceptance check measures until motor output becomes inactive. [Bench instructions](README.md#motor-disabled-bench-and-stop-tests) · [Task checklist](tasks.md)
