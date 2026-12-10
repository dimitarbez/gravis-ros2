export function createAudioControls(send) {
  const byId = (id) => document.getElementById(id);
  const hornButton = byId("horn");
  const speakerStatus = byId("speaker-status");
  const music = byId("music");
  const nowPlaying = byId("now-playing");
  const timeline = byId("music-timeline");
  const seek = byId("music-seek");
  const elapsed = byId("music-elapsed");
  const duration = byId("music-duration");
  const tracksElement = byId("music-tracks");
  const stop = byId("stop-music");
  const form = byId("music-upload");
  const file = byId("music-file");
  const uploadButton = byId("upload-music");
  const progress = byId("music-progress");
  const feedback = byId("music-feedback");
  let state;
  let online = false;
  let hold;
  let uploading = false;
  let working = false;
  let seekPreview;
  let observedRevision;
  let requestNumber = 0;
  let tracks = [];

  function show(element, value) {
    if (element.textContent !== value) element.textContent = value;
  }

  function timeLabel(seconds) {
    const whole = Math.floor(seconds);
    return `${Math.floor(whole / 60)}:${String(whole % 60).padStart(2, "0")}`;
  }

  function renderTimeline() {
    const available = online && Boolean(state?.track) && state.duration > 0;
    if (!available || (seekPreview &&
        (seekPreview.track !== state.track || state.playback >= seekPreview.accepted))) {
      seekPreview = undefined;
    }
    timeline.hidden = seek.disabled = !available;
    if (!available) return;

    // Keep the final fraction of a second reachable with the slider's fixed step.
    const maximum = String(Math.ceil(state.duration * 10) / 10);
    if (seek.max !== maximum) seek.max = maximum;
    const position = Math.min(seekPreview?.position ?? state.position, state.duration);
    if (!seekPreview || seekPreview.submitted) seek.value = position;
    const current = timeLabel(position);
    const total = timeLabel(state.duration);
    show(elapsed, current);
    show(duration, total);
    const accessible = `${current} of ${total}`;
    if (seek.getAttribute("aria-valuetext") !== accessible) seek.setAttribute("aria-valuetext", accessible);
  }

  function press(key) {
    if (hold || hornButton.disabled || document.hidden) return;
    if (send({ type: "horn_press", ticket: state.ticket })) {
      hold = { key, started: performance.now(), confirmed: false };
      hornButton.dataset.held = "true";
    }
  }

  function release(key) {
    if (!hold || (key !== undefined && key !== hold.key)) return;
    hold = undefined;
    hornButton.dataset.held = "false";
    send({ type: "horn_release" });
  }

  function renderControls() {
    const unavailable = !state?.enabled || !online;
    hornButton.disabled = unavailable || state.mic || state.hornBusy;
    const speaker = !online ? "Control offline" : !state?.enabled ? "Speaker disabled" :
      state.mic ? "Speaker in use by the live mic" : state.error ? state.error :
      state.horn ? "Horn sounding" : "";
    show(speakerStatus, speaker);
    const activity = { paused: "Paused for the live mic", opening: "Starting", playing: "Playing" };
    const label = state?.track ? `${activity[state.state]} · ${state.trackName}` : "No track playing";
    show(nowPlaying, online ? label : "Control offline");
    renderTimeline();
    stop.disabled = !online || !state?.track || working;
    uploadButton.disabled = !online || uploading || !file.files.length;
    for (const { track, play, remove } of tracks) {
      play.disabled = unavailable || state.mic || state.track === track.id || working;
      remove.disabled = !online || state?.track === track.id || working;
    }
  }

  function update(next, connected) {
    state = next;
    if (!connected) {
      if (online) requestNumber++;
      observedRevision = undefined;
      release();
    }
    online = connected;
    renderControls();
  }

  function receive(next, ticket) {
    update({ ...next, ticket }, true);
    if (hold) {
      if (!next.enabled || next.mic || next.hornBusy || next.error ||
          (!next.ownsHorn && (hold.confirmed || performance.now() - hold.started > 350))) {
        release();
      } else if (next.ownsHorn) {
        hold.confirmed = true;
        send({ type: "horn_renew", ticket });
      }
    }
    if (observedRevision !== next.revision) {
      observedRevision = next.revision;
      refresh();
    }
  }

  async function request(path, options) {
    const response = await fetch(path, options);
    const data = await response.json();
    if (!response.ok) throw new Error(data.error ?? "Music request failed");
    return data;
  }

  function actionButton(text, name, handler) {
    const button = document.createElement("button");
    button.type = "button";
    button.textContent = text;
    button.setAttribute("aria-label", `${text} ${name}`);
    button.addEventListener("click", handler);
    return button;
  }

  async function refresh() {
    const requestId = ++requestNumber;
    try {
      const data = await request("/music/tracks");
      if (requestId !== requestNumber) return;
      tracks = data.tracks.sort((a, b) => a.name.localeCompare(b.name)).map((track) => {
        const row = document.createElement("li");
        const name = document.createElement("span");
        name.textContent = track.name;
        const play = actionButton("Play", track.name, () => action("/music/play", {
          method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ id: track.id }),
        }));
        const remove = actionButton("Delete", track.name, () => action(
          `/music/tracks/${track.id}`, { method: "DELETE" },
        ));
        row.append(name, play, remove);
        return { track, row, play, remove };
      });
      tracksElement.replaceChildren(...tracks.map(({ row }) => row));
      byId("music-empty").hidden = tracks.length > 0;
      renderControls();
    } catch (error) {
      if (requestId === requestNumber) show(feedback, error.message);
    }
  }

  async function action(path, options) {
    working = true;
    show(feedback, "");
    renderControls();
    try {
      await request(path, options);
    } catch (error) {
      show(feedback, error.message);
    } finally {
      working = false;
      renderControls();
    }
  }

  stop.addEventListener("click", () => action("/music/stop", { method: "POST", body: "" }));
  seek.addEventListener("input", () => {
    seekPreview = { track: state.track, position: seek.valueAsNumber };
    renderTimeline();
  });
  seek.addEventListener("change", async () => {
    if (seek.disabled) return;
    const target = {
      track: state.track, position: seekPreview?.position ?? seek.valueAsNumber, submitted: true,
    };
    seekPreview = target;
    show(feedback, "");
    try {
      const result = await request("/music/seek", {
        method: "POST", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ id: target.track, position: Math.min(target.position, state.duration) }),
      });
      target.accepted = result.playback;
    } catch (error) {
      if (seekPreview === target) {
        seekPreview = undefined;
        show(feedback, error.message);
      }
    }
    renderTimeline();
  });
  for (const event of ["blur", "pointercancel"]) {
    seek.addEventListener(event, () => {
      if (seekPreview && !seekPreview.submitted) seekPreview = undefined;
      renderTimeline();
    });
  }
  music.addEventListener("toggle", () => {
    if (online && music.open) refresh();
  });
  file.addEventListener("change", renderControls);
  form.addEventListener("submit", (event) => {
    event.preventDefault();
    const track = file.files[0];
    if (!track || uploading || !online) return;
    if (track.size > 64 * 1024 * 1024) {
      show(feedback, "Uploads must be 64 MiB or smaller");
      return;
    }
    uploading = true;
    file.disabled = true;
    progress.value = 0;
    progress.hidden = false;
    show(feedback, "Uploading…");
    renderControls();
    const xhr = new XMLHttpRequest();
    xhr.open("POST", "/music/tracks");
    xhr.responseType = "json";
    xhr.setRequestHeader("Content-Type", "application/octet-stream");
    xhr.setRequestHeader("X-Track-Name", encodeURIComponent(track.name));
    xhr.upload.addEventListener("progress", (event) => {
      if (event.lengthComputable) progress.value = event.loaded / event.total;
    });
    xhr.upload.addEventListener("load", () => {
      progress.removeAttribute("value");
      show(feedback, "Converting audio…");
    });
    xhr.addEventListener("loadend", () => {
      uploading = false;
      file.disabled = false;
      progress.hidden = true;
      if (xhr.status === 201) {
        file.value = "";
        show(feedback, "Track added");
        refresh();
      } else {
        show(feedback, xhr.response?.error ?? "Upload failed. Check the connection and try again");
      }
      renderControls();
    });
    xhr.send(track);
  });

  hornButton.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 || hold) return;
    event.preventDefault();
    hornButton.setPointerCapture(event.pointerId);
    press(event.pointerId);
  });
  for (const name of ["pointerup", "pointercancel", "lostpointercapture"]) {
    hornButton.addEventListener(name, (event) => release(event.pointerId));
  }
  hornButton.addEventListener("blur", () => {
    if (hold?.key === "Space" || hold?.key === "Enter") release();
  });

  return { press, release, update, receive };
}
