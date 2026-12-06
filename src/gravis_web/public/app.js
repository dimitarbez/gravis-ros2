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
const previewButton = byId("toggle-preview");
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
let videoController;
let videoRetry;
let previewPaused = false;
let lastStatus = 0;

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
  aimHold = { input, timer: setInterval(() => requestedAim(direction), 150) };
}

function stopAiming(input = aimHold?.input) {
  if (aimHold && aimHold.input === input) {
    clearInterval(aimHold.timer);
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

function sample(value, freshness, units) {
  if (!freshness) return "—";
  return value.toFixed(1) + units + (freshness === 2 ? " · stale" : "");
}

function render() {
  const link = byId("link");
  const ready = Boolean(state?.ready);
  link.textContent = state?.batteryLow ? "Low battery" : state?.controller ?? "Connecting";
  link.dataset.live = ready && !state.batteryLow;
  link.dataset.alarm = Boolean(state?.batteryLow);
  byId("battery").textContent = sample(state?.battery, state?.batteryState, " V");
  byId("temperature").textContent = sample(state?.temperature, state?.dhtState, " °C");
  byId("humidity").textContent = sample(state?.humidity, state?.dhtState, "%");
  byId("aim").textContent = state?.aimRequested ?
    `${state.yaw - state.yawCenter}° / ${state.pitch - state.pitchCenter}°` : "—";
  const enabled = Boolean(state?.driveEnabled && !state.driveBusy);
  byId("drive-state").textContent = state?.driveBusy ? "Another device is driving" :
    enabled ? (active ? "Driving" : "Hold a direction to drive") : "Driving disabled";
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
  socket = new WebSocket("ws://" + location.host + "/control");
  socket.addEventListener("message", (event) => {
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
    release(true);
    return;
  }
  if (event.ctrlKey || event.metaKey || event.altKey) return;
  if (event.target.closest("input:not([type=radio]), select, textarea, [contenteditable]")) return;
  if (aimKeys[event.code] && !event.target.matches('input[type="radio"]')) {
    event.preventDefault();
    if (!event.repeat) startAiming(aimKeys[event.code], event.code);
    return;
  }
  if (event.repeat) return;
  if (event.target.matches("[data-drive]") && ["Space", "Enter"].includes(event.code)) {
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
  if (active?.key === event.code) release();
  stopAiming(event.code);
});
function releaseInputs() {
  release();
  stopAiming();
}
window.addEventListener("blur", releaseInputs);
window.addEventListener("pagehide", releaseInputs);
document.addEventListener("visibilitychange", () => { if (document.hidden) releaseInputs(); });
byId("stop").addEventListener("click", () => release(true));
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
  } else if (!videoController) {
    video();
  }
  renderVideo();
}

function renderVideo() {
  const fresh = lastFrame > 0 && performance.now() - lastFrame < 2000 && state?.video !== "Video stale";
  const label = previewPaused ? "Paused" : fresh ? "Live" : lastFrame ? "Video stale" : "Waiting for video";
  byId("video-status").textContent = label;
  byId("video-status").dataset.live = fresh;
  byId("video-message").textContent = label;
  byId("video-message").hidden = fresh;
  byId("preview").hidden = !fresh;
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
        const nextUrl = URL.createObjectURL(new Blob([pending.subarray(0, length)], { type: "image/jpeg" }));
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

connect();
video();
setInterval(renderVideo, 250);
setInterval(() => {
  if (lastStatus && socket.readyState === WebSocket.OPEN && performance.now() - lastStatus > 1000) {
    release();
    socket.close();
  }
}, 250);
