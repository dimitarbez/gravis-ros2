const button = document.getElementById("toggle-mic");
const label = document.getElementById("mic-label");
const status = document.getElementById("mic-status");
const volumeControl = document.getElementById("mic-volume-control");
const volume = document.getElementById("mic-volume");
const volumeValue = document.getElementById("mic-volume-value");
const volumeKey = "gravis.micVolume";
const maxBufferedBytes = 4 * 640;
let session;
let enabled = false;

export function webSocketUrl(path) {
  return `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}${path}`;
}

export function setTalkEnabled(available) {
  if (enabled === available) return;
  enabled = available;
  button.hidden = !enabled;
  volumeControl.hidden = !enabled;
  if (!enabled) stop();
}

function showVolume() {
  const percent = `${volume.value}%`;
  volumeValue.value = percent;
  volume.setAttribute("aria-valuetext", percent);
}

function show(message, live = false) {
  status.textContent = message;
  status.dataset.live = live;
  button.dataset.live = live;
  label.textContent = session ? "Stop mic" : "Start mic";
}

function stop(message = "") {
  const previous = session;
  session = undefined;
  if (previous) {
    clearTimeout(previous.deadline);
    previous.stream?.getTracks().forEach((track) => track.stop());
    previous.worklet?.port.close();
    previous.context?.close().catch(() => {});
    previous.socket?.close();
  }
  show(message);
}

function watchConnection(active, delay) {
  clearTimeout(active.deadline);
  active.deadline = setTimeout(() => {
    if (session === active) stop("Mic connection lost");
  }, delay);
}

async function start() {
  if (!window.isSecureContext) {
    show("Open Gravis over HTTPS to use the mic");
    return;
  }
  if (!navigator.mediaDevices?.getUserMedia || !window.AudioContext || !window.AudioWorkletNode) {
    show("Microphone capture is unavailable in this browser");
    return;
  }

  const active = {};
  session = active;
  show("Starting mic…");
  try {
    const context = new AudioContext();
    active.context = context;
    const capture = navigator.mediaDevices.getUserMedia({ audio: {
      channelCount: 1, echoCancellation: true, noiseSuppression: true,
    }, video: false }).then((stream) => {
      if (session !== active) stream.getTracks().forEach((track) => track.stop());
      else active.stream = stream;
      return stream;
    });
    const [stream] = await Promise.all([
      capture, context.resume(), context.audioWorklet.addModule("/mic-worklet.js"),
    ]);
    if (session !== active) return;

    stream.getAudioTracks()[0].addEventListener("ended", () => {
      if (session === active) stop("Microphone disconnected");
    });
    const worklet = new AudioWorkletNode(context, "gravis-mic", { outputChannelCount: [1] });
    active.worklet = worklet;
    const gain = context.createGain();
    gain.gain.value = volume.valueAsNumber / 100;
    active.gain = gain.gain;
    context.createMediaStreamSource(stream).connect(gain).connect(worklet).connect(context.destination);
    const socket = new WebSocket(webSocketUrl("/talk"));
    active.socket = socket;
    watchConnection(active, 5000);
    socket.addEventListener("message", (event) => {
      if (session !== active) return;
      const { state } = JSON.parse(event.data);
      if (state === "ready") {
        active.live = true;
        show("Mic live", true);
        worklet.port.postMessage("start");
        watchConnection(active, 650);
      } else if (state === "live") {
        watchConnection(active, 650);
      } else {
        stop({ busy: "Another operator is using the speaker", unavailable: "Robot speaker unavailable" }[state] ??
          "Mic connection lost");
      }
    });
    socket.addEventListener("close", () => {
      if (session === active) stop("Mic connection lost");
    });
    worklet.port.onmessage = ({ data: { frame, time } }) => {
      if (session !== active || !active.live || socket.readyState !== WebSocket.OPEN) return;
      if (socket.bufferedAmount + frame.byteLength > maxBufferedBytes) {
        stop("Mic connection too slow");
        return;
      }
      if (context.currentTime - time <= 0.08) socket.send(frame);
      worklet.port.postMessage("credit");
    };
    worklet.addEventListener("processorerror", () => {
      if (session === active) stop("Microphone capture stopped");
    });
  } catch (error) {
    if (session !== active) return;
    const messages = {
      NotAllowedError: "Microphone permission denied",
      NotFoundError: "No microphone found",
      NotReadableError: "Microphone unavailable",
    };
    stop(messages[error.name] ?? "Could not start the mic");
  }
}

try {
  const saved = localStorage.getItem(volumeKey);
  if (saved !== null) volume.value = saved;
} catch {
  // The current volume still works when storage is unavailable.
}
showVolume();

volume.addEventListener("input", () => {
  showVolume();
  if (session?.gain) {
    const now = session.context.currentTime;
    const target = volume.valueAsNumber / 100;
    session.gain.cancelScheduledValues(now);
    session.gain.setTargetAtTime(target, now, 0.005);
    // Land on exact silence after the exponential ramp has settled.
    if (target === 0) session.gain.setValueAtTime(0, now + 0.065);
  }
  try {
    localStorage.setItem(volumeKey, volume.value);
  } catch {
    // The current volume still works when storage is unavailable.
  }
});

button.addEventListener("click", () => {
  if (session) stop();
  else if (enabled && !document.hidden) start();
});
window.addEventListener("pagehide", () => { if (session) stop(); });
window.addEventListener("offline", () => { if (session) stop("Mic connection lost"); });
document.addEventListener("visibilitychange", () => { if (session && document.hidden) stop(); });
