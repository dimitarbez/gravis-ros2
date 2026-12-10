import { setTalkEnabled, webSocketUrl } from "./mic.js";
import { setRoomMapEnabled } from "./mapping.js";
import { createAudioControls } from "./music.js";
import { createPictureControls } from "./picture.js";
import { batteryEstimate, setupTelemetryHistory } from "./telemetry.js";

const byId = (id) => document.getElementById(id);
const driveButtons = [...document.querySelectorAll("[data-drive]")];
const aimButtons = [...document.querySelectorAll("[data-aim]")];
const lightButtons = [...document.querySelectorAll("[data-light]")];
const colorInputs = [byId("front"), byId("rear")];
const speedInputs = [...document.querySelectorAll('[name="speed"]')];
const driveKeys = { KeyW: 1, KeyS: 2, KeyA: 3, KeyD: 4 };
const aimKeys = { ArrowLeft: "left", ArrowUp: "up", ArrowDown: "down", ArrowRight: "right" };
const animations = {
  blink_left: { label: "Left indicator", key: "B" },
  blink_right: { label: "Right indicator", key: "N" },
  blink_all: { label: "Hazards", key: "V" },
  police: { label: "Police", key: "M" },
  wave: { label: "Wave", key: "K" },
};
const animationKeys = Object.fromEntries(
  Object.entries(animations).map(([name, { key }]) => [`Key${key}`, name]),
);
const animationSelect = byId("animation");
const animationShortcuts = byId("animation-shortcuts");
const shortcuts = byId("shortcuts");
const previewButton = byId("toggle-preview");
const mappingButton = byId("toggle-mapping");
const resetMapButton = byId("reset-map");
const resetMapConfirmation = byId("reset-map-confirmation");
const cancelMapReset = byId("cancel-map-reset");
const picture = createPictureControls();
const audio = createAudioControls(send);
const cameraModel = byId("camera-model").getContext("2d");
const reducedMotion = matchMedia("(prefers-reduced-motion: reduce)");
const lightsOn = 3;
const lightsOff = 4;
const startAnimation = 5;
const stopAnimation = 6;
let socket;
let state;
let active;
let aimHold;
let pendingAim;
let animationOptions;
let lastFrame = 0;
let videoUrl;
let videoBlob;
let videoController;
let videoRetry;
let previewPaused = false;
let lastStatus = 0;
let controlOffline = false;
let modelPose = { yaw: 0, pitch: 0 };
let modelTarget;
let modelAnimation;

function send(message) {
  if (socket?.readyState !== WebSocket.OPEN || socket.bufferedAmount > 2048) return false;
  socket.send(JSON.stringify(message));
  return true;
}

function speed() {
  return Number(speedInputs.find((input) => input.checked).value);
}

function press(direction, key) {
  if (active || !state?.driveEnabled || state.driveBusy || document.hidden) return;
  const input = { direction, key, generation: state.generation, pressed: performance.now() };
  if (send({ type: "press", direction, generation: input.generation, pwm: speed(), ticket: state.ticket })) {
    active = input;
    driveButtons.find((button) => Number(button.dataset.drive) === direction).dataset.held = "true";
  }
}

function release(global = false) {
  if (active || global) send({ type: "stop", global });
  if (active) {
    driveButtons.find((button) => Number(button.dataset.drive) === active.direction).dataset.held = "false";
    active = undefined;
  }
}

function requestedAim(direction) {
  if (!state?.ready || document.hidden) return;
  const requested = pendingAim ?? (state.aimRequested ? state : { yaw: state.yawCenter, pitch: state.pitchCenter });
  let { yaw, pitch } = requested;
  if (direction === "center") {
    stopAiming();
    yaw = state.yawCenter;
    pitch = state.pitchCenter;
  } else {
    if (direction === "left") yaw += state.yawLeftStep;
    if (direction === "right") yaw -= state.yawLeftStep;
    if (direction === "up") pitch += state.pitchUpStep;
    if (direction === "down") pitch -= state.pitchUpStep;
  }
  yaw = Math.min(state.yawMax, Math.max(state.yawMin, yaw));
  pitch = Math.min(state.pitchMax, Math.max(state.pitchMin, pitch));
  if (direction !== "center" && yaw === requested.yaw && pitch === requested.pitch) return;
  if (send({ type: "aim", yaw, pitch })) pendingAim = { yaw, pitch, sent: performance.now() };
}

function startAiming(direction, input) {
  if (!state?.ready || document.hidden || aimHold?.input === input) return;
  stopAiming();
  requestedAim(direction);
  const button = aimButtons.find((control) => control.dataset.aim === direction);
  button.dataset.held = "true";
  aimHold = { input, button, timer: setInterval(() => requestedAim(direction), 150) };
}

function stopAiming(input = aimHold?.input) {
  if (aimHold && aimHold.input === input) {
    clearInterval(aimHold.timer);
    aimHold.button.dataset.held = "false";
    aimHold = undefined;
  }
}

function setLights(action, animation = animationSelect.value) {
  if (!state?.ready) return;
  if (action === startAnimation) {
    if (!state.animations.includes(animation)) return;
    animationSelect.value = animation;
  }
  send({ type: "lights", action, animation });
}

function toggleLights() {
  if (!state?.ready) return;
  const lit = state.animation || (state.lightsRequested && [...state.front, ...state.rear].some(Boolean));
  setLights(lit ? lightsOff : lightsOn);
}

function describeAnimationShortcuts(options) {
  const available = [];
  const unavailable = [];
  for (const [name, { key, label }] of Object.entries(animations)) {
    const group = options.includes(name) ? available : unavailable;
    group.push(`${key} ${label.toLowerCase()}`);
  }
  return [
    available.join(" · "),
    unavailable.length && `${unavailable.join(" · ")} (unavailable)`,
  ].filter(Boolean).join(" · ");
}

function updateText(element, label) {
  if (element.textContent !== label) element.textContent = label;
}

function renderSample(id, value, freshness, units, freshSuffix = "") {
  const element = byId(id);
  const available = freshness && Number.isFinite(value);
  updateText(element, available ? value.toFixed(1) + units + (freshness === 2 ? " · stale" : freshSuffix) : "—");
  element.dataset.freshness = available ? freshness : 0;
}

function drawCamera(yaw, pitch, requested) {
  if (!cameraModel) return;
  const context = cameraModel;
  context.setTransform(2, 0, 0, 2, 0, 0);
  context.clearRect(0, 0, 180, 108);
  const project = ([x, y, z]) => [90 + 1.08 * x + .7 * z, 52 - .97 * y - .23 * x + .33 * z];
  const cosYaw = Math.cos(yaw);
  const sinYaw = Math.sin(yaw);
  const cosPitch = Math.cos(pitch);
  const sinPitch = Math.sin(pitch);
  const turn = ([x, y, z]) => {
    const tilted = z * cosPitch - y * sinPitch;
    return [x * cosYaw + tilted * sinYaw, 26 + y * cosPitch + z * sinPitch, tilted * cosYaw - x * sinYaw];
  };
  const path = (points, color, fill) => {
    context.beginPath();
    points.map(project).forEach(([x, y], index) => {
      if (index === 0) context.moveTo(x, y);
      else context.lineTo(x, y);
    });
    if (fill) {
      context.closePath();
      context.fillStyle = fill;
      context.fill();
    }
    context.strokeStyle = color;
    context.stroke();
  };

  const circle = Array.from({ length: 24 }, (_, index) => {
    const angle = index * Math.PI / 12;
    return [Math.cos(angle), Math.sin(angle)];
  });
  const tread = [[-11, -38], [-8, -31], [-8, 30], [-13, 40], [-22, 38], [-26, 29], [-26, -30], [-21, -38]];
  const drawTrack = (outerX, innerX) => {
    const outer = tread.map(([y, z]) => [outerX, y, z]);
    const inner = tread.map(([y, z]) => [innerX, y, z]);
    path(inner, "#465c43", "#172019");
    path([inner[1], inner[2], inner[3], outer[3], outer[2], outer[1]], "#557150", "#283b28");
    path(outer, "#64825c", "#18271c");
    for (const axle of [-25, -8, 9, 26]) {
      path(circle.map(([up, forward]) => [outerX, -17 + 5.5 * up, axle + 6.5 * forward]), "#587653", "#213323");
    }
    path([outer[3], inner[3], inner[4], outer[4]], "#557150", "#233126");
  };

  // The hull and tracks are fixed. Only the camera above the roof uses the aim transform.
  context.lineWidth = 1;
  drawTrack(40, 28);
  const roof = [[-24, -3, -27], [24, -3, -27], [24, -3, 25], [-24, -3, 25]];
  const hull = [[-28, -17, -36], [28, -17, -36], [28, -17, 39], [-28, -17, 39]];
  path([roof[0], roof[3], hull[3], hull[0]], "#68845e", "#243627");
  path([roof[3], roof[2], hull[2], hull[3]], "#78956a", "#2c412c");
  path(roof, "#76966a", "#25382a");
  path([[-18, -3, -21], [18, -3, -21]], "#4d694a");
  path([[-14, -9, 31], [14, -9, 31]], "#88a571");
  drawTrack(-40, -28);

  const mount = (height, radius, fill) => {
    path(circle.map(([x, z]) => [x * radius, height, z * radius]), "#8ebc7a", fill);
  };
  mount(-2, 10, "#243627");
  mount(2, 9, "#314b34");
  path([[-3, 2, 0], [3, 2, 0], [3, 26, 0], [-3, 26, 0]], "#89b575", "#263e2d");

  const box = (width, height, back, front, color) => {
    const outline = (depth) => [
      [-width, -height, depth], [width, -height, depth], [width, height, depth], [-width, height, depth],
    ];
    const rear = outline(back);
    const face = outline(front);
    path(rear.map(turn), color, "#26462e");
    face.forEach((corner, index) => path([rear[index], corner].map(turn), color));
    path(face.map(turn), color, "#26462e");
  };
  const frame = requested ? "#abdf8b" : "#759569";
  const lens = requested ? "#d0f6b0" : "#8ca881";
  context.lineWidth = 1.2;
  box(16, 8, -10, 12, frame);
  box(8, 5, 12, 17, lens);
  path([[0, 0, 17], [0, 0, 26]].map(turn), lens);
  path([[-2.5, 0, 23], [0, 0, 26], [2.5, 0, 23]].map(turn), lens);
}

function renderAim() {
  const hasAim = Boolean(state?.aimRequested);
  const yaw = hasAim ? state.yaw - state.yawCenter : 0;
  const pitch = hasAim ? state.pitch - state.pitchCenter : 0;
  const requested = hasAim && state.ready;
  const aim = byId("aim");
  updateText(aim, hasAim ? `${yaw}° / ${pitch}°` : "—");
  aim.dataset.ready = requested;
  // The step signs convert servo offsets to the directions seen by the operator.
  const target = {
    yaw: -yaw * Math.sign(state?.yawLeftStep ?? 1) * Math.PI / 180,
    pitch: pitch * Math.sign(state?.pitchUpStep ?? 1) * Math.PI / 180,
    requested,
  };
  if (modelTarget?.yaw === target.yaw && modelTarget.pitch === target.pitch &&
      modelTarget.requested === requested) return;
  cancelAnimationFrame(modelAnimation);
  const animate = modelTarget && requested && !reducedMotion.matches;
  modelTarget = target;
  if (!animate) {
    modelPose = target;
    drawCamera(target.yaw, target.pitch, requested);
    return;
  }
  const from = modelPose;
  const start = performance.now();
  function frame(now) {
    const t = Math.min(1, Math.max(0, (now - start) / 140));
    const progress = 1 - (1 - t) ** 2;
    modelPose = {
      yaw: from.yaw + (target.yaw - from.yaw) * progress,
      pitch: from.pitch + (target.pitch - from.pitch) * progress,
    };
    drawCamera(modelPose.yaw, modelPose.pitch, requested);
    if (t < 1) modelAnimation = requestAnimationFrame(frame);
  }
  modelAnimation = requestAnimationFrame(frame);
}

function render() {
  setTalkEnabled(Boolean(state?.talkEnabled));
  setRoomMapEnabled(Boolean(state?.mappingEnabled));
  mappingButton.disabled = controlOffline || !state?.mappingEnabled ||
    typeof state.mappingRunning !== "boolean";
  const mapAction = state?.mappingRunning === false ? "Resume" : "Pause";
  updateText(mappingButton, mapAction);
  mappingButton.setAttribute("aria-label", `${mapAction} room mapping`);
  resetMapButton.disabled = controlOffline || !state?.mappingResetAvailable;
  if (resetMapButton.disabled && !resetMapConfirmation.hidden) setMapResetConfirmation(false);
  const link = byId("link");
  const ready = Boolean(state?.ready);
  updateText(link, controlOffline ? "Control offline" :
    state?.batteryLow ? "Low battery" : state?.controller ?? "Connecting");
  link.dataset.live = ready && !state.batteryLow;
  link.dataset.alarm = Boolean(state?.batteryLow);
  const estimate = state?.batteryState === 1 && Number.isFinite(state.battery) ?
    ` · Est. ${batteryEstimate(state.battery)}%` : "";
  renderSample("battery", state?.battery, state?.batteryState, " V", estimate);
  byId("battery").dataset.alarm = Boolean(state?.batteryLow);
  renderSample("temperature", state?.temperature, state?.dhtState, " °C");
  renderSample("humidity", state?.humidity, state?.dhtState, "%");
  renderAim();
  const enabled = Boolean(state?.driveEnabled && !state.driveBusy);
  const driveState = byId("drive-state");
  updateText(driveState, state?.driveBusy ? "Another device is driving" :
    enabled ? (active ? "Driving" : "Hold to drive") : "Driving disabled");
  driveState.dataset.live = enabled;
  driveState.dataset.alarm = Boolean(state?.driveBusy);
  driveButtons.forEach((button) => { button.disabled = !enabled; });
  [...aimButtons, ...lightButtons, ...colorInputs].forEach((control) => { control.disabled = !ready; });
  const options = state?.animations ?? [];
  if (options.join(",") !== animationOptions) {
    animationOptions = options.join(",");
    const selected = animationSelect.value;
    animationSelect.replaceChildren(...options.map((name) => new Option(animations[name]?.label ?? name, name)));
    if (options.includes(selected)) animationSelect.value = selected;
    animationShortcuts.textContent = describeAnimationShortcuts(options);
  }
  byId("animations").hidden = options.length === 0;
  animationSelect.disabled = !ready;
  const lit = ready && state.lightsRequested && [...state.front, ...state.rear].some(Boolean);
  updateText(byId("light-state"), ready && state.animation ?
    animations[state.animation]?.label ?? state.animation : ready ? (lit ? "On" : "Off") : "—");
  if (state?.lightsRequested) {
    for (const side of ["front", "rear"]) {
      const input = byId(side);
      if (document.activeElement !== input) {
        input.value = "#" + state[side].map((channel) => channel.toString(16).padStart(2, "0")).join("");
      }
    }
  }
  renderVideo();
}

function connect() {
  lastStatus = 0;
  socket = new WebSocket(webSocketUrl("/control"));
  socket.addEventListener("open", refreshHistory);
  socket.addEventListener("message", (event) => {
    controlOffline = false;
    lastStatus = performance.now();
    const next = JSON.parse(event.data);
    if (!next.ready || next.generation !== state?.generation) {
      stopAiming();
      pendingAim = undefined;
    } else if (pendingAim && ((next.aimRequested && next.yaw === pendingAim.yaw &&
        next.pitch === pendingAim.pitch) || lastStatus - pendingAim.sent > 450)) {
      pendingAim = undefined;
    }
    state = next;
    if (next.audio) audio.receive(next.audio, next.ticket);
    if (active) {
      if (!state.driveEnabled || state.generation !== active.generation || state.driveBusy ||
          (!state.ownsDrive && (active.confirmed || performance.now() - active.pressed > 350))) {
        release();
      } else if (state.ownsDrive) {
        active.confirmed = true;
        send({
          type: "renew", direction: active.direction, pwm: speed(),
          ticket: state.ticket, generation: active.generation,
        });
      }
    }
    render();
  });
  socket.addEventListener("close", () => {
    controlOffline = true;
    audio.update(undefined, false);
    release();
    stopAiming();
    pendingAim = undefined;
    if (state) {
      state = {
        ...state, ready: false, driveEnabled: false, ownsDrive: false, driveBusy: false,
        batteryState: state.batteryState ? 2 : 0, dhtState: state.dhtState ? 2 : 0,
        controller: "Control offline",
      };
    }
    render();
    setTimeout(connect, 750);
  });
}

mappingButton.addEventListener("click", () => {
  if (!mappingButton.disabled) send({ type: "mapping", running: !state.mappingRunning });
});

function setMapResetConfirmation(open) {
  resetMapConfirmation.hidden = !open;
  resetMapButton.setAttribute("aria-expanded", String(open));
  (open ? cancelMapReset : resetMapButton).focus();
}

resetMapButton.addEventListener("click", () => setMapResetConfirmation(resetMapConfirmation.hidden));
cancelMapReset.addEventListener("click", () => setMapResetConfirmation(false));
byId("confirm-map-reset").addEventListener("click", () => {
  if (send({ type: "reset_map" })) setMapResetConfirmation(false);
});

for (const button of driveButtons) {
  button.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 || active) return;
    event.preventDefault();
    button.setPointerCapture(event.pointerId);
    press(Number(button.dataset.drive), event.pointerId);
  });
  for (const name of ["pointerup", "pointercancel", "lostpointercapture"]) {
    button.addEventListener(name, (event) => {
      if (active?.key === event.pointerId) release();
    });
  }
  button.addEventListener("blur", () => {
    if (active?.key === "Space" || active?.key === "Enter") release();
  });
}

window.addEventListener("keydown", (event) => {
  if (event.code === "Escape") {
    audio.release();
    release(true);
    return;
  }
  if (document.querySelector("dialog[open]")) return;
  if (event.ctrlKey || event.metaKey || event.altKey) return;
  if (event.target.closest("input:not([type=radio]), select, textarea, [contenteditable]")) return;
  if (aimKeys[event.code] && !event.target.matches('input[type="radio"]')) {
    event.preventDefault();
    if (!event.repeat) startAiming(aimKeys[event.code], event.code);
    return;
  }
  if (event.repeat) return;
  if (event.code === "KeyH" || (event.target.id === "horn" && ["Space", "Enter"].includes(event.code))) {
    event.preventDefault();
    audio.press(event.code);
  } else if (event.target.matches("[data-drive]") && ["Space", "Enter"].includes(event.code)) {
    event.preventDefault();
    press(Number(event.target.dataset.drive), event.code);
  } else if (driveKeys[event.code]) {
    event.preventDefault();
    press(driveKeys[event.code], event.code);
  } else if (/^Digit[1-5]$/.test(event.code)) {
    speedInputs[Number(event.code.at(-1)) - 1].checked = true;
  } else if (event.code === "KeyL") {
    event.preventDefault();
    toggleLights();
  } else if (event.code === "KeyX") {
    event.preventDefault();
    setLights(stopAnimation);
  } else if (animationKeys[event.code]) {
    event.preventDefault();
    setLights(startAnimation, animationKeys[event.code]);
  } else if (event.code === "KeyQ") {
    event.preventDefault();
    togglePreview();
  }
});

window.addEventListener("keyup", (event) => {
  audio.release(event.code);
  if (active?.key === event.code) release();
  stopAiming(event.code);
});
function releaseInputs() {
  audio.release();
  release();
  stopAiming();
}

byId("show-shortcuts").addEventListener("click", () => {
  releaseInputs();
  shortcuts.showModal();
});
window.addEventListener("blur", releaseInputs);
window.addEventListener("pagehide", releaseInputs);
window.addEventListener("offline", releaseInputs);
document.addEventListener("visibilitychange", () => { if (document.hidden) releaseInputs(); });
byId("stop").addEventListener("click", () => {
  audio.release();
  release(true);
});
previewButton.addEventListener("click", togglePreview);
for (const button of aimButtons) {
  const direction = button.dataset.aim;
  button.addEventListener("click", (event) => {
    if (direction === "center" || (event.detail === 0 && !event.pointerType)) requestedAim(direction);
  });
  if (direction === "center") continue;
  button.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 || !event.isPrimary) return;
    event.preventDefault();
    button.setPointerCapture(event.pointerId);
    startAiming(direction, event.pointerId);
  });
  for (const name of ["pointerup", "pointercancel", "lostpointercapture"]) {
    button.addEventListener(name, (event) => stopAiming(event.pointerId));
  }
}
lightButtons.forEach((button) => button.addEventListener("click", () => setLights(Number(button.dataset.light))));
colorInputs.forEach((input, index) => input.addEventListener("change", () => {
  const channels = input.value.match(/[0-9a-f]{2}/gi).map((value) => parseInt(value, 16));
  send({ type: "lights", action: index + 1, r: channels[0], g: channels[1], b: channels[2] });
}));

function togglePreview() {
  previewPaused = !previewPaused;
  previewButton.textContent = previewPaused ? "Resume preview" : "Pause preview";
  if (previewPaused) {
    release();
    clearTimeout(videoRetry);
    videoController?.abort();
    lastFrame = 0;
    byId("preview").removeAttribute("src");
    if (videoUrl) URL.revokeObjectURL(videoUrl);
    videoUrl = undefined;
    videoBlob = undefined;
  } else if (!videoController) {
    video();
  }
  renderVideo();
}

function renderVideo() {
  const fresh = lastFrame > 0 && performance.now() - lastFrame < 2000 && state?.video !== "Video stale";
  const label = previewPaused ? "Paused" : fresh ? "Live" : lastFrame ? "Video stale" : "Waiting for video";
  updateText(byId("video-status"), label);
  byId("video-status").dataset.live = fresh;
  byId("video-status").dataset.alarm = label === "Video stale";
  updateText(byId("video-message"), label);
  byId("video-placeholder").hidden = fresh;
  byId("preview").hidden = !fresh;
  picture.setFrame(fresh && !previewPaused ? videoBlob : undefined, lastFrame + 2000);
}

function headerEnd(bytes) {
  for (let i = 0; i + 3 < bytes.length; i++) {
    if (bytes[i] === 13 && bytes[i + 1] === 10 && bytes[i + 2] === 13 && bytes[i + 3] === 10) {
      return i;
    }
  }
  return -1;
}

async function video() {
  const controller = new AbortController();
  videoController = controller;
  let deadline = setTimeout(() => controller.abort(), 6000);
  const decoder = new TextDecoder();
  try {
    const response = await fetch("/video.mjpg", {
      headers: { Accept: "application/octet-stream" },
      cache: "no-store",
      signal: controller.signal,
    });
    if (!response.ok || !response.body) throw new Error("Video unavailable");
    const reader = response.body.getReader();
    let pending = new Uint8Array();
    let length = 0;
    while (true) {
      const { done, value } = await reader.read();
      if (done || controller.signal.aborted) break;
      const bytes = new Uint8Array(pending.length + value.length);
      bytes.set(pending);
      bytes.set(value, pending.length);
      pending = bytes;
      while (pending.length) {
        if (!length) {
          const end = headerEnd(pending);
          if (end < 0) {
            if (pending.length > 8192) throw new Error("Invalid MJPEG header");
            break;
          }
          length = Number(decoder.decode(pending.subarray(0, end)).match(/^content-length:\s*(\d+)\s*$/im)?.[1]);
          if (!length || length > 8 * 1024 * 1024) throw new Error("Invalid MJPEG frame");
          pending = pending.subarray(end + 4);
        }
        if (pending.length < length) break;
        videoBlob = new Blob([pending.subarray(0, length)], { type: "image/jpeg" });
        const nextUrl = URL.createObjectURL(videoBlob);
        byId("preview").src = nextUrl;
        if (videoUrl) URL.revokeObjectURL(videoUrl);
        videoUrl = nextUrl;
        lastFrame = performance.now();
        pending = pending.subarray(length);
        length = 0;
        clearTimeout(deadline);
        deadline = setTimeout(() => controller.abort(), 6000);
        renderVideo();
      }
    }
  } catch {
    controller.abort();
  } finally {
    clearTimeout(deadline);
    videoController = undefined;
    if (!previewPaused) videoRetry = setTimeout(video, 850);
  }
}

const refreshHistory = setupTelemetryHistory(releaseInputs);
render();
connect();
video();
setInterval(renderVideo, 250);
setInterval(() => {
  if (lastStatus && socket.readyState === WebSocket.OPEN && performance.now() - lastStatus > 1000) {
    release();
    socket.close();
  }
}, 250);
