import { webSocketUrl } from "./mic.js";

const panel = document.querySelector("#room-map");
const workspace = panel.closest(".workspace");
const expandButton = panel.querySelector("#expand-map");
const canvas = panel.querySelector("canvas");
const context = canvas.getContext("2d");
const status = document.querySelector("#mapping-status");
const colors = {
  unknown: "#202b25",
  dots: "#398b54",
  heading: "#f1ad64",
};
const labels = {
  resetting: "Resetting map",
  reset_failed: "Map reset failed",
  paused: "Paused",
  waiting_lidar: "Waiting for LiDAR",
  lidar_stale: "LiDAR offline",
  waiting_match: "Finding position",
  tracking_stale: "Tracking stale",
  live: "Live",
};

let socket;
let reconnect;
let expire;
let session;
let grid;
let live;
let redraw = 0;

function setStatus(label, fresh = false) {
  if (status.textContent !== label) status.textContent = label;
  if (status.dataset.live !== String(fresh)) status.dataset.live = fresh;
}

function redrawMap() {
  if (!redraw) {
    redraw = requestAnimationFrame(() => {
      redraw = 0;
      draw();
    });
  }
}

function clearLive() {
  clearTimeout(expire);
  live = undefined;
  redrawMap();
}

async function decodeGrid(buffer) {
  const bytes = new Uint8Array(buffer);
  const headerEnd = bytes.subarray(0, 512).indexOf(10);
  if (headerEnd < 0) throw new Error("Missing map header");
  const header = JSON.parse(new TextDecoder().decode(bytes.subarray(0, headerEnd)));
  const { width, height, resolution, origin, encoding } = header;
  if (encoding !== "deflate-int8" || !Number.isInteger(width) || !Number.isInteger(height) ||
      width < 1 || height < 1 || width > 4096 || height > 4096 || width * height > 4 * 1024 * 1024 ||
      !Number.isFinite(resolution) || resolution <= 0 || origin.length !== 3 || !origin.every(Number.isFinite)) {
    throw new Error("Invalid map header");
  }
  const source = new Blob([bytes.subarray(headerEnd + 1)]).stream();
  const decoded = source.pipeThrough(new DecompressionStream("deflate"));
  const cells = new Int8Array(await new Response(decoded).arrayBuffer());
  if (cells.length !== width * height) throw new Error("Invalid cell count");

  const bitmap = document.createElement("canvas");
  bitmap.width = width;
  bitmap.height = height;
  const pixels = bitmap.getContext("2d");
  const image = pixels.createImageData(width, height);
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const occupancy = cells[y * width + x];
      const offset = ((height - 1 - y) * width + x) * 4;
      const shade = Math.round(235 - occupancy * 2);
      image.data[offset] = occupancy < 0 ? 32 : shade - 7;
      image.data[offset + 1] = occupancy < 0 ? 43 : shade;
      image.data[offset + 2] = occupancy < 0 ? 37 : shade - 10;
      image.data[offset + 3] = 255;
    }
  }
  pixels.putImageData(image, 0, 0);
  return { ...header, bitmap };
}

function draw() {
  const { width, height } = canvas.getBoundingClientRect();
  if (!width || !height) return;
  const density = Math.min(2, window.devicePixelRatio || 1);
  const pixelWidth = Math.round(width * density);
  const pixelHeight = Math.round(height * density);
  if (canvas.width !== pixelWidth) canvas.width = pixelWidth;
  if (canvas.height !== pixelHeight) canvas.height = pixelHeight;
  context.setTransform(density, 0, 0, density, 0, 0);
  context.fillStyle = colors.unknown;
  context.fillRect(0, 0, width, height);
  if (!grid) return;

  const scale = Math.min((width - 12) / grid.width, (height - 12) / grid.height);
  const left = (width - grid.width * scale) / 2;
  const top = (height - grid.height * scale) / 2;
  context.imageSmoothingEnabled = false;
  context.drawImage(grid.bitmap, left, top, grid.width * scale, grid.height * scale);
  if (!live) return;

  const [originX, originY, originYaw] = grid.origin;
  const cosine = Math.cos(originYaw);
  const sine = Math.sin(originYaw);
  const pixelsPerMetre = scale / grid.resolution;
  const toCanvas = (x, y) => [
    left + ((x - originX) * cosine + (y - originY) * sine) * pixelsPerMetre,
    top + grid.height * scale - ((y - originY) * cosine - (x - originX) * sine) * pixelsPerMetre,
  ];

  context.fillStyle = colors.dots;
  for (let i = 0; i < live.points.length; i += 2) {
    const [x, y] = toCanvas(live.points[i], live.points[i + 1]);
    context.fillRect(x - 1, y - 1, 2, 2);
  }
  const [x, y] = toCanvas(live.pose[0], live.pose[1]);
  context.save();
  context.translate(x, y);
  context.rotate(originYaw - live.pose[2]);
  context.beginPath();
  context.moveTo(8, 0);
  context.lineTo(-5, -5);
  context.lineTo(-3, 0);
  context.lineTo(-5, 5);
  context.closePath();
  context.fillStyle = colors.heading;
  context.strokeStyle = "#18201c";
  context.lineWidth = 1.5;
  context.stroke();
  context.fill();
  context.restore();
}

function connect() {
  const connection = new WebSocket(webSocketUrl("/mapping"));
  socket = connection;
  connection.binaryType = "arraybuffer";
  let gridVersion = 0;
  let clockOffset;
  connection.addEventListener("message", async ({ data }) => {
    if (socket !== connection) return;
    if (typeof data !== "string") {
      const version = ++gridVersion;
      try {
        const decoded = await decodeGrid(data);
        if (socket !== connection || gridVersion !== version) return;
        grid = decoded;
        redrawMap();
      } catch {
        if (socket === connection && gridVersion === version) setStatus("Map unavailable");
      }
      return;
    }
    const message = JSON.parse(data);
    if (message.type === "session") {
      // Compare elapsed time on the two monotonic clocks, even after a
      // delayed frame arrives or the system clock changes.
      clockOffset = performance.now() - message.clockMs;
      if (session !== message.id) {
        session = message.id;
        ++gridVersion;
        grid = undefined;
        clearLive();
        setStatus("Waiting for map");
      }
    } else if (message.type === "status") {
      if (message.state !== "live") {
        clearLive();
        setStatus(labels[message.state]);
      }
    } else if (message.type === "live") {
      const remaining = Math.min(1000, 1000 + message.receivedMs + clockOffset - performance.now());
      if (!(remaining > 0)) {
        clearLive();
        setStatus(labels.tracking_stale);
        return;
      }
      live = message;
      setStatus(labels.live, true);
      redrawMap();
      clearTimeout(expire);
      expire = setTimeout(() => {
        clearLive();
        setStatus(labels.tracking_stale);
      }, remaining);
    }
  });
  connection.addEventListener("close", () => {
    if (socket !== connection) return;
    socket = undefined;
    clearLive();
    setStatus("Map link offline");
    reconnect = setTimeout(connect, 750);
  });
}

new ResizeObserver(redrawMap).observe(canvas);

function setExpanded(expanded) {
  workspace.toggleAttribute("data-map-expanded", expanded);
  expandButton.setAttribute("aria-expanded", String(expanded));
  expandButton.setAttribute("aria-label", expanded ? "Collapse room map" : "Expand room map");
  expandButton.textContent = expanded ? "Collapse" : "Expand";
}

expandButton.addEventListener("click", () => {
  setExpanded(!workspace.hasAttribute("data-map-expanded"));
  panel.scrollIntoView({ block: "nearest" });
});

export function setRoomMapEnabled(enabled) {
  if (enabled === !panel.hidden) return;
  panel.hidden = !enabled;
  if (enabled) {
    setStatus("Connecting");
    connect();
    redrawMap();
  } else {
    setExpanded(false);
    clearTimeout(reconnect);
    const connection = socket;
    socket = undefined;
    connection?.close();
    session = undefined;
    grid = undefined;
    clearLive();
  }
}
