const settingsKey = "gravis.picture";
const neutral = 100;

function downloadJpeg(blob, filename) {
  const link = document.createElement("a");
  const url = URL.createObjectURL(blob);
  link.href = url;
  link.download = filename;
  document.body.append(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 10_000);
}

async function adjustedJpeg(frame, brightness, contrast) {
  const image = new Image();
  const url = URL.createObjectURL(frame);
  try {
    image.src = url;
    await image.decode();
    const canvas = document.createElement("canvas");
    canvas.width = image.naturalWidth;
    canvas.height = image.naturalHeight;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    context.drawImage(image, 0, 0);
    // Apply the CSS filter formulas in sRGB, including clipping after brightness.
    // CanvasRenderingContext2D.filter is unavailable in some WebKit versions.
    const lookup = new Uint8ClampedArray(256);
    for (let channel = 0; channel < lookup.length; channel++) {
      const bright = Math.min(255, channel * brightness / 100);
      lookup[channel] = (bright - 127.5) * contrast / 100 + 127.5;
    }
    const pixels = context.getImageData(0, 0, canvas.width, canvas.height);
    const { data } = pixels;
    for (let i = 0; i < data.length; i += 4) {
      data[i] = lookup[data[i]];
      data[i + 1] = lookup[data[i + 1]];
      data[i + 2] = lookup[data[i + 2]];
    }
    context.putImageData(pixels, 0, 0);
    return await new Promise((resolve, reject) => {
      canvas.toBlob((blob) => {
        if (blob?.type === "image/jpeg") resolve(blob);
        else reject(new Error("Could not encode screenshot"));
      }, "image/jpeg", 0.92);
    });
  } finally {
    URL.revokeObjectURL(url);
  }
}

export function createPictureControls() {
  const byId = (id) => document.getElementById(id);
  const preview = byId("preview");
  const button = byId("screenshot");
  const status = byId("screenshot-status");
  const brightness = byId("brightness");
  const contrast = byId("contrast");
  const brightnessValue = byId("brightness-value");
  const contrastValue = byId("contrast-value");
  let latestFrame;
  let expiresAt = 0;
  let saving = false;

  try {
    const saved = JSON.parse(localStorage.getItem(settingsKey));
    if (Number.isFinite(saved?.brightness)) brightness.value = saved.brightness;
    if (Number.isFinite(saved?.contrast)) contrast.value = saved.contrast;
  } catch {
    // The default picture settings work when storage is unavailable.
  }

  function showSettings() {
    brightnessValue.value = `${brightness.value}%`;
    contrastValue.value = `${contrast.value}%`;
    brightness.setAttribute("aria-valuetext", brightnessValue.value);
    contrast.setAttribute("aria-valuetext", contrastValue.value);
    preview.style.filter = brightness.valueAsNumber === neutral && contrast.valueAsNumber === neutral
      ? ""
      : `brightness(${brightness.value}%) contrast(${contrast.value}%)`;
  }

  function saveSettings() {
    showSettings();
    try {
      localStorage.setItem(settingsKey, JSON.stringify({
        brightness: brightness.valueAsNumber,
        contrast: contrast.valueAsNumber,
      }));
    } catch {
      // The current picture settings still apply.
    }
  }

  function updateCapture() {
    const disabled = saving || !latestFrame || performance.now() >= expiresAt;
    if (button.disabled !== disabled) button.disabled = disabled;
  }

  brightness.addEventListener("input", saveSettings);
  contrast.addEventListener("input", saveSettings);
  byId("reset-picture").addEventListener("click", () => {
    brightness.value = neutral;
    contrast.value = neutral;
    saveSettings();
  });
  showSettings();

  button.addEventListener("click", async () => {
    updateCapture();
    if (button.disabled) return;
    const frame = latestFrame;
    const capturedAt = new Date().toISOString().replace(/[:.]/g, "-");
    const brightnessLevel = brightness.valueAsNumber;
    const contrastLevel = contrast.valueAsNumber;
    saving = true;
    updateCapture();
    status.value = "";
    try {
      const jpeg = brightnessLevel === neutral && contrastLevel === neutral
        ? frame
        : await adjustedJpeg(frame, brightnessLevel, contrastLevel);
      downloadJpeg(jpeg, `gravis-${capturedAt}.jpg`);
    } catch {
      status.value = "Could not save screenshot";
    } finally {
      saving = false;
      updateCapture();
    }
  });

  return {
    setFrame(frame, deadline = Infinity) {
      latestFrame = frame;
      expiresAt = deadline;
      updateCapture();
    },
  };
}
