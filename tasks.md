# Gravis ROS 2 port tasks

See the [deployment and bench instructions](README.md) for setup. The original port spec and bench journal are in the parent Gravis workspace. The hardware checks in milestone 1 can run alongside fake hardware development in milestone 2. Complete the browser bench milestone and the stop tests before enabling browser driving on the robot. Set up the Pi hotspot in T024 before the phone and laptop check in T017.

## 1. Verify the Pi and attached hardware

- [x] T001 Boot the Pi 4 on 64-bit Raspberry Pi OS Desktop and verify `aarch64` and `arm64` over SSH.
- [x] T002 Run the ARM64 `ros:jazzy-ros-base` image in Docker and verify a ROS 2 publisher and subscriber exchange a message.
- [x] T003 Capture a 640×480 image from the OV5647 on the host and verify the Mega’s USB serial device is visible in a Jazzy container.
- [x] T004 With motor power disabled, map `/dev/serial/by-id/usb-1a86_USB_Serial-if00-port0` into the container and verify the installed Mega firmware replies to `read:battery` and `read:dht` at 115200 baud. Record the observed replies and any differences from the checked-in firmware.
- [x] T005 Run `camera_ros` with the container’s `libcamera` build and Pi camera device mappings. Verify that the OV5647 publishes live frames on `/camera/image_raw` at 640×480.

## 2. Build and test with fake hardware

- [x] T006 Initialize the `gravis-ros2` repository and build `gravis_interfaces`, `gravis_driver`, `gravis_web`, and `gravis_bringup` with `colcon` in the Jazzy image.
- [x] T007 Define typed interfaces for drive direction and PWM, camera aim, lights, and robot status. Track requested settings alongside observed link state, telemetry, and firmware replies.
- [x] T008 Give the C++ `gravis_driver` node sole ownership of a configurable serial device. Serialize newline-terminated writes, parse incoming lines, and clear pending drive commands on reconnect.
- [x] T009 Poll battery voltage, temperature, and humidity with bounded deadlines independent of video. Handle echoes, generic `ACK` lines, and `BATTERY_LOW`. Publish stale or unavailable telemetry when replies are missing or invalid.
- [x] T010 Add separate real and fake hardware launch configurations in `gravis_bringup`. Document how to start the fake serial device and test image locally and how to pass the serial and camera devices into Docker on the Pi.
- [x] T011 Test the exact serial commands and reply parsing against fake serial. Exercise delayed, malformed, and missing telemetry, disconnects, reconnects, and queued commands. Verify a stop reaches serial promptly while telemetry or video is active and reconnect discards queued drive input.

## 3. Deliver the browser bench demo

- [x] T012 Build the C++ `gravis_web` gateway and dashboard at one local address. Validate browser input before calling typed ROS interfaces. Give control and status their own connection and serve video on a separate HTTP stream.
- [x] T013 Serve the MJPEG preview through `web_video_server`. Start at 640×480, expose resolution and frame rate as settings, and check that video and telemetry remain responsive together.
- [ ] T014 Add keyboard and touch controls for pan, tilt, and **Center** beside the preview. Confirm directions and mechanical limits with the installed mount, then configure the implemented limits and verify the displayed requested angles.
- [x] T015 Add independent front and rear RGB controls, white and red defaults for **On**, and animations confirmed on the installed firmware. Verify **Stop animation** restores the saved colors and **All off** leaves both strips black, including during an animation.
- [x] T016 Display battery voltage, temperature, humidity, and camera aim alongside the video. Show stale video and an unavailable or stale controller link independently.
- [x] T024 Configure the Pi to start its own WPA2-protected Gravis hotspot at boot. Join it from a phone and laptop and open `http://10.42.0.1:8080` with Ethernet unplugged. Verify the dashboard is available after a reboot.
- [ ] T017 With motor power disabled, use the dashboard from a phone and laptop on the Gravis hotspot. Verify live video, camera directions and limits, light colors and animations, and stale telemetry. Record which firmware features were confirmed on the bench.

The Pi hotspot, dashboard, and live preview restarted successfully after a reboot. The Wi-Fi-only dashboard check passed. The four available animations and both strips passed on the installed Mega. The camera controls work, and the mount's mechanical travel still needs calibration.

## 4. Verify stop behavior and enable driving

- [x] T018 Implement keyboard and touch hold-to-drive for the four directions and five PWM presets (`50`, `100`, `150`, `200`, `255`). Keep the speed and **Stop** visible. Stop on release of the active input, cancellation, focus loss, or **Stop**.
- [x] T019 Allow one active driver session. Stop on missing drive messages, start stopped after browser or USB reconnect, and require a fresh press before moving again.
- [ ] T020 Verify that the Mega has an independent movement timeout that stops the motors if USB is lost or the Pi crashes. Implement the timeout in `GravisMicrocontroller` if the installed firmware lacks it.
- [ ] T021 Measure whether servo motion delays processing a stop. Make servo stepping nonblocking if the flashed firmware postpones the stop, then repeat the measurement.
- [ ] T022 With the wheels raised, record stop timings for input release, cancellation, focus loss, **Stop**, Wi-Fi loss, USB loss, Pi failure, and a stop during servo movement. Verify that reconnect leaves the robot stopped until a fresh drive input. Measure from the initiating event to motor output inactive. Targets are 150 ms for explicit stops including during servo movement, 400 ms for Wi-Fi loss, and 600 ms for USB loss or Pi failure.
- [ ] T023 Enable browser driving for normal operation after the browser bench demo and stop tests pass. Record the results in the journal.

## 5. Verify and enable the A1 room map

- [x] Replay the moving scan fixture through Cartographer. Verify map growth, wall and heading alignment, reconnect, stale states, slow-client isolation, and a fresh mapping session after restart.
- [x] Verify map display, stale marks, and map restoration in desktop Chromium and portrait and landscape mobile WebKit.
- [x] Verify dashboard pause and resume across browsers and reloads. Check retained maps, fresh matching after resume, and automatic standby using the packaged A1 driver in dummy mode.
- [x] Verify Standard-mode `/scan` and the 5 cm `/map` on the stationary Pi. The patched driver delivered 40 sweeps at 7.18 Hz, and Cartographer produced six occupancy grids and 39 matched scans.
- [x] Enable the mapping toggle on the Pi, preserve the previous image for rollback, and verify the live dashboard controls with browser driving disabled.
- [x] Move the map beside the camera and verify Expand and Collapse on desktop and mobile. Verify live map data and pause/resume on the deployed layout.
- [ ] Measure and verify the A1 mount. Hand-push a measured loop with drive power isolated and confirm return alignment, known target orientation, and stationary USB hot-plug recovery.
- [x] Compare camera and control rates with mapping off and on in two five-minute samples. Confirm the camera slowdown in a shorter paired comparison with the same preview connections.
