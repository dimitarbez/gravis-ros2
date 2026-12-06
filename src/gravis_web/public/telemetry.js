const fiveMinutes = 5 * 60_000;
const oneHour = 60 * 60_000;
const batteryAnchors = [[9.90, 0], [10.68, 10], [11.07, 20], [11.46, 50], [11.94, 80], [12.60, 100]];
const series = {
  battery: { source: "battery", column: 1, unit: " V", minRange: 0.4, decimals: 2 },
  temperature: { source: "dht", column: 1, unit: " °C", minRange: 1, decimals: 1 },
  humidity: { source: "dht", column: 2, unit: "%", minRange: 4, decimals: 0 },
};

export function batteryEstimate(voltage) {
  if (!Number.isFinite(voltage)) return null;
  if (voltage <= batteryAnchors[0][0]) return 0;
  for (let i = 1; i < batteryAnchors.length; i++) {
    const [upperVoltage, upperPercent] = batteryAnchors[i];
    if (voltage <= upperVoltage) {
      const [lowerVoltage, lowerPercent] = batteryAnchors[i - 1];
      const fraction = (voltage - lowerVoltage) / (upperVoltage - lowerVoltage);
      return Math.round(lowerPercent + fraction * (upperPercent - lowerPercent));
    }
  }
  return 100;
}

function axisRange(points, settings) {
  const values = points.map((point) => point[settings.column]).filter(Number.isFinite);
  if (values.length === 0) return undefined;
  const minimum = Math.min(...values);
  const maximum = Math.max(...values);
  const halfRange = Math.max((maximum - minimum) * 0.6, settings.minRange / 2);
  const midpoint = (minimum + maximum) / 2;
  return [midpoint - halfRange, midpoint + halfRange];
}

function elapsedLabel(ms) {
  const seconds = Math.round(ms / 1000);
  if (seconds === 0) return "Now";
  if (seconds < 60) return `−${seconds} s`;
  const minutes = Math.round(seconds / 6) / 10;
  return `−${minutes} min`;
}

function drawChart(canvas, settings, history, now, start, detailed) {
  const width = canvas.clientWidth;
  const height = canvas.clientHeight;
  if (width < 40 || height < 12) return;
  const scale = window.devicePixelRatio || 1;
  const pixelsWide = Math.round(width * scale);
  const pixelsHigh = Math.round(height * scale);
  if (canvas.width !== pixelsWide) canvas.width = pixelsWide;
  if (canvas.height !== pixelsHigh) canvas.height = pixelsHigh;
  const ctx = canvas.getContext("2d");
  ctx.setTransform(pixelsWide / width, 0, 0, pixelsHigh / height, 0, 0);
  ctx.clearRect(0, 0, width, height);
  const style = getComputedStyle(canvas);
  const left = detailed ? 56 : 4;
  const right = width - 5;
  const top = detailed ? 10 : 4;
  const bottom = height - (detailed ? 24 : 4);
  const plotWidth = right - left;
  const plotHeight = bottom - top;
  if (plotWidth <= 0 || plotHeight <= 0) return;

  const points = history[settings.source].filter(([at]) => at >= start);
  const range = axisRange(points, settings);
  ctx.strokeStyle = style.getPropertyValue("--line").trim() || "#364239";
  ctx.fillStyle = style.getPropertyValue("--muted").trim() || "#b2beb1";
  ctx.lineWidth = 1;
  ctx.textBaseline = "middle";
  ctx.font = "11px system-ui, sans-serif";

  const yTicks = detailed ? [0, 0.5, 1] : [0.5];
  for (const tick of yTicks) {
    const y = top + tick * plotHeight;
    ctx.beginPath();
    ctx.moveTo(left, y);
    ctx.lineTo(right, y);
    ctx.stroke();
    if (detailed && range) {
      const value = range[1] - tick * (range[1] - range[0]);
      ctx.textAlign = "right";
      ctx.fillText(`${value.toFixed(settings.decimals)}${settings.unit}`, left - 6, y);
    }
  }
  if (detailed) {
    for (const [tick, align] of [[0, "left"], [0.5, "center"], [1, "right"]]) {
      ctx.textAlign = align;
      ctx.fillText(elapsedLabel((now - start) * (1 - tick)), left + tick * plotWidth, height - 8);
    }
  }
  if (!range) {
    if (detailed) {
      ctx.textAlign = "center";
      ctx.fillText("No readings in this window", left + plotWidth / 2, (top + bottom) / 2 - 11);
    }
    return;
  }

  const color = style.getPropertyValue("--telemetry-trace").trim() || "#b3e298";
  const endpoints = [];
  let previous;
  ctx.strokeStyle = color;
  ctx.lineWidth = detailed ? 2 : 1.5;
  ctx.lineJoin = "round";
  ctx.beginPath();
  for (const point of points) {
    const at = point[0];
    const value = point[settings.column];
    if (!Number.isFinite(value)) {
      if (previous) endpoints.push(previous);
      previous = undefined;
      continue;
    }
    const x = left + (at - start) / (now - start) * plotWidth;
    const y = bottom - (value - range[0]) / (range[1] - range[0]) * plotHeight;
    if (previous) ctx.lineTo(x, y);
    else ctx.moveTo(x, y);
    previous = [x, y];
  }
  ctx.stroke();
  if (previous) endpoints.push(previous);
  ctx.fillStyle = color;
  ctx.beginPath();
  for (const [x, y] of endpoints) {
    ctx.moveTo(x + 2, y);
    ctx.arc(x, y, 2, 0, Math.PI * 2);
  }
  ctx.fill();
}

export function setupTelemetryHistory(beforeOpen = () => {}) {
  const canvases = [...document.querySelectorAll("[data-telemetry-series]")];
  const dialog = document.getElementById("telemetry-history-dialog");
  const history = { battery: [], dht: [] };
  let cursor;
  let serverNow;
  let synchronizedAt;
  let pending = false;

  function render() {
    const now = serverNow === undefined ? 0 : serverNow + performance.now() - synchronizedAt;
    const timestamps = Object.values(history).flatMap((points) => points.map(([at]) => at));
    const oldest = Math.min(now, ...timestamps);
    for (const canvas of canvases) {
      const detailed = canvas.dataset.telemetryWindow === "hour";
      const duration = detailed ? oneHour : fiveMinutes;
      const start = Math.max(now - duration, Math.min(now - 10_000, oldest));
      drawChart(canvas, series[canvas.dataset.telemetrySeries], history, now, start, detailed);
    }
  }

  async function refresh() {
    if (document.hidden || pending) return;
    const query = cursor === undefined ? "" : `?${new URLSearchParams({ after: cursor })}`;
    pending = true;
    const controller = new AbortController();
    const timeout = setTimeout(() => controller.abort(), 5_000);
    try {
      const response = await fetch(`/telemetry-history${query}`, { signal: controller.signal });
      if (!response.ok) return;
      const update = await response.json();
      for (const name of Object.keys(history)) {
        const points = update.replace ? update[name] : history[name].concat(update[name]);
        history[name] = points.filter(([at]) => at >= update.nowMs - oneHour);
      }
      cursor = update.cursor;
      serverNow = update.nowMs;
      synchronizedAt = performance.now();
    } catch {
      // Keep the last cursor so the next successful poll can fill missed readings.
    } finally {
      clearTimeout(timeout);
      pending = false;
      render();
    }
  }

  document.getElementById("open-telemetry-history").addEventListener("click", () => {
    beforeOpen();
    dialog.showModal();
    render();
  });
  document.addEventListener("visibilitychange", refresh);
  const resize = new ResizeObserver(render);
  for (const canvas of canvases) resize.observe(canvas);
  setInterval(refresh, 2_000);
  refresh();
  return refresh;
}
