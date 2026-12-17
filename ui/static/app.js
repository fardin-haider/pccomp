const processForm = document.querySelector("#process-form");
const modeInput = document.querySelector("#mode");
const compressionOptions = document.querySelector("#compression-options");
const processStatus = document.querySelector("#process-status");
const processButton = document.querySelector("#process-button");
const resultBox = document.querySelector("#result");
const replaySpeed = document.querySelector("#replay-speed");
const speedValue = document.querySelector("#speed-value");
const pipelineStatus = document.querySelector("#pipeline-status");
const pendingEvents = [];
const chunkNodes = new Map();
let replaying = false;
let replayPaused = false;
let stepBudget = 0;
let playbackWaiters = [];
let previousEventTime = 0;
let lastBenchmarkResults = null;

const setStatus = (element, text, isError = false) => {
  element.textContent = text;
  element.classList.toggle("error", isError);
};

const fmtBytes = (value) => {
  if (value === null || value === undefined) return "—";
  const units = ["B", "KiB", "MiB", "GiB"];
  let amount = value;
  let unit = 0;
  while (amount >= 1024 && unit < units.length - 1) {
    amount /= 1024;
    unit += 1;
  }
  return `${amount.toFixed(unit ? 2 : 0)} ${units[unit]}`;
};

const workerColor = (worker) => `hsl(${(worker * 67 + 150) % 360} 68% 58%)`;

function updatePlaybackStatus() {
  pipelineStatus.textContent = replayPaused ? "PAUSED" : (replaying || pendingEvents.length ? "RUNNING" : "READY");
  pipelineStatus.classList.toggle("running", !replayPaused && (replaying || pendingEvents.length > 0));
  pipelineStatus.classList.toggle("paused", replayPaused);
}

function notifyPlaybackWaiters() {
  playbackWaiters.forEach((resolve) => resolve());
  playbackWaiters = [];
}

function createWorkerLanes() {
  const laneRoot = document.querySelector("#worker-lanes");
  laneRoot.replaceChildren();
  const count = modeInput.value === "compress"
    ? Math.max(1, Math.min(64, Number(processForm.elements.namedItem("threads").value) || 4))
    : 0;
  document.querySelector("#worker-count").textContent = count;
  for (let worker = 0; worker < count; worker += 1) {
    const lane = document.createElement("div");
    lane.className = "worker-lane";
    lane.dataset.worker = worker;
    lane.style.setProperty("--worker-color", workerColor(worker));
    const label = document.createElement("span");
    label.className = "worker-label";
    label.textContent = `W${worker}`;
    const track = document.createElement("div");
    track.className = "chunk-track";
    track.setAttribute("aria-label", `Worker ${worker} chunks`);
    lane.append(label, track);
    laneRoot.append(lane);
  }
}

function resetPipeline() {
  chunkNodes.clear();
  document.querySelector("#input-chunks").replaceChildren();
  document.querySelector("#buffer-chunks").replaceChildren();
  document.querySelector("#results-chunks").replaceChildren();
  document.querySelector("#output-chunks").replaceChildren();
  document.querySelector("#buffer-count").textContent = "0";
  document.querySelector("#output-count").textContent = "0";
  const windowSize = modeInput.value === "compress"
    ? Math.max(1, Number(processForm.elements.namedItem("window").value) || 1) : 1;
  document.querySelector("#window-count").textContent = `0 / ${windowSize} in flight`;
  document.querySelector("#window-slots").replaceChildren(
    ...Array.from({ length: 12 }, () => {
      const slot = document.createElement("span");
      slot.className = "window-slot";
      return slot;
    }),
  );
  createWorkerLanes();
  pendingEvents.length = 0;
  previousEventTime = 0;
  stepBudget = 0;
  replayPaused = false;
  updatePlaybackStatus();
}

function moveChunk(node, target, worker) {
  if (!node || !target) return;
  const before = node.getBoundingClientRect();
  if (worker !== undefined && worker >= 0) {
    node.classList.add("known-worker");
    node.style.setProperty("--worker-color", workerColor(worker));
  }
  target.append(node);
  const after = node.getBoundingClientRect();
  if (typeof node.animate === "function" && before.width && after.width) {
    node.animate(
      [
        { transform: `translate(${before.left - after.left}px, ${before.top - after.top}px)` },
        { transform: "translate(0, 0)" },
      ],
      { duration: 360, easing: "cubic-bezier(.2,.8,.2,1)" },
    );
  }
}

function updateWindow(event) {
  const windowSize = Math.max(1, Number(processForm.elements.namedItem("window").value) || 1);
  const used = Math.max(0, Number(event.window_used) || 0);
  const slots = document.querySelectorAll(".window-slot");
  const visibleFilled = used === 0 ? 0 : Math.max(1, Math.round(used / windowSize * slots.length));
  slots.forEach((slot, index) => slot.classList.toggle("filled", index < visibleFilled));
  document.querySelector("#window-count").textContent = `${used} / ${windowSize} in flight`;
}

function showEvent(event) {
  const chunkId = String(event.chunk);
  const input = document.querySelector("#input-chunks");
  const buffer = document.querySelector("#buffer-chunks");
  const results = document.querySelector("#results-chunks");
  const output = document.querySelector("#output-chunks");
  const bufferCount = document.querySelector("#buffer-count");
  updateWindow(event);
  bufferCount.textContent = event.buffer_used;

  if (event.event === "chunk_read") {
    const chunk = document.createElement("span");
    chunk.className = "chunk";
    chunk.textContent = `#${event.chunk}`;
    chunk.setAttribute("aria-label", `Chunk ${event.chunk}`);
    chunkNodes.set(chunkId, chunk);
    input.append(chunk);
    moveChunk(chunk, buffer);
  } else if (event.event === "worker_started") {
    const lane = document.querySelector(`.worker-lane[data-worker="${event.worker}"]`);
    if (lane) lane.classList.add("active");
  } else if (event.event === "worker_finished") {
    const lane = document.querySelector(`.worker-lane[data-worker="${event.worker}"]`);
    const chunk = chunkNodes.get(chunkId);
    if (lane) {
      lane.classList.add("active");
      if (chunk) moveChunk(chunk, lane.querySelector(".chunk-track"), event.worker);
      if (chunk) window.setTimeout(() => {
        if (chunkNodes.get(chunkId) === chunk) moveChunk(chunk, results, event.worker);
      }, 280);
    } else if (chunk) {
      moveChunk(chunk, results, event.worker);
    }
  } else if (event.event === "chunk_written") {
    const chunk = chunkNodes.get(chunkId);
    if (chunk) {
      moveChunk(chunk, output);
      chunkNodes.delete(chunkId);
      while (output.children.length > 30) output.firstElementChild.remove();
      output.scrollTop = output.scrollHeight;
    }
    document.querySelector("#output-count").textContent =
      Number(document.querySelector("#output-count").textContent) + 1;
  }

  document.querySelectorAll(".worker-lane").forEach((lane) => lane.classList.remove("active"));
  if (event.event.startsWith("worker")) {
    const lane = document.querySelector(`.worker-lane[data-worker="${event.worker}"]`);
    if (lane) lane.classList.add("active");
  }
}

async function replayEvents() {
  if (replaying) return;
  replaying = true;
  updatePlaybackStatus();
  while (pendingEvents.length) {
    let stepped = false;
    if (replayPaused) {
      while (replayPaused && stepBudget === 0) {
        await new Promise((resolve) => playbackWaiters.push(resolve));
      }
      if (stepBudget > 0) {
        stepBudget -= 1;
        stepped = true;
      }
    }
    const event = pendingEvents[0];
    if (!stepped && previousEventTime && event.time_ms >= previousEventTime) {
      let remaining = Math.min(1200, Math.max(30, (event.time_ms - previousEventTime) / Number(replaySpeed.value)));
      await new Promise((resolve) => {
        let lastTick = Date.now();
        const timer = window.setInterval(() => {
          const now = Date.now();
          if (!replayPaused) remaining -= now - lastTick;
          lastTick = now;
          if (replayPaused && stepBudget > 0) remaining = 0;
          if (remaining <= 0) {
            window.clearInterval(timer);
            resolve();
          }
        }, 20);
      });
      if (replayPaused) continue;
    }
    pendingEvents.shift();
    previousEventTime = event.time_ms;
    showEvent(event);
  }
  replaying = false;
  updatePlaybackStatus();
}

function enqueueEvent(event) {
  pendingEvents.push(event);
  if (!replaying) replayEvents();
  updatePlaybackStatus();
}

document.querySelector("#play-replay").addEventListener("click", () => {
  replayPaused = false;
  stepBudget = 0;
  notifyPlaybackWaiters();
  updatePlaybackStatus();
  if (!replaying) replayEvents();
});

document.querySelector("#pause-replay").addEventListener("click", () => {
  replayPaused = true;
  updatePlaybackStatus();
});

document.querySelector("#step-replay").addEventListener("click", () => {
  replayPaused = true;
  stepBudget += 1;
  notifyPlaybackWaiters();
  updatePlaybackStatus();
  if (!replaying) replayEvents();
});

function showMetrics(metrics, downloadUrl, downloadName) {
  resultBox.replaceChildren();
  const metricsGrid = document.createElement("div");
  metricsGrid.className = "metrics";
  const values = [
    ["Input", fmtBytes(metrics.input_bytes)],
    ["Output", fmtBytes(metrics.output_bytes)],
    ["Output / input", metrics.ratio === null ? "—" : `${metrics.ratio.toFixed(3)}×`],
    ["Time", `${metrics.elapsed_seconds.toFixed(3)} s`],
    ["Peak memory", metrics.peak_memory_mib === null ? "—" : `${metrics.peak_memory_mib.toFixed(1)} MiB`],
  ];
  values.forEach(([label, value]) => {
    const cell = document.createElement("div");
    cell.className = "metric";
    const caption = document.createElement("span");
    caption.textContent = label;
    const strong = document.createElement("strong");
    strong.textContent = value;
    cell.append(caption, strong);
    metricsGrid.append(cell);
  });
  resultBox.append(metricsGrid);
  const link = document.createElement("a");
  link.className = "download";
  link.href = downloadUrl;
  link.download = downloadName;
  link.textContent = `Download ${downloadName}`;
  resultBox.append(link);
  resultBox.hidden = false;
}

async function readEventStream(response) {
  if (!response.ok) {
    const error = await response.json();
    throw new Error(error.error || "Request failed.");
  }
  const reader = response.body.getReader();
  const decoder = new TextDecoder();
  let buffer = "";
  let complete = null;
  while (true) {
    const { value, done } = await reader.read();
    buffer += decoder.decode(value || new Uint8Array(), { stream: !done });
    const messages = buffer.split("\n\n");
    buffer = messages.pop();
    for (const message of messages) {
      const line = message.split("\n").find((entry) => entry.startsWith("data: "));
      if (!line) continue;
      const payload = JSON.parse(line.slice(6));
      if (payload.type === "event") enqueueEvent(payload.event);
      if (payload.type === "complete") complete = payload;
    }
    if (done) break;
  }
  while (replaying || pendingEvents.length) {
    await new Promise((resolve) => setTimeout(resolve, 25));
  }
  if (!complete) throw new Error("The server ended without a result.");
  return complete;
}

modeInput.addEventListener("change", () => {
  compressionOptions.hidden = modeInput.value !== "compress";
  createWorkerLanes();
});

replaySpeed.addEventListener("input", () => {
  speedValue.value = `${Number(replaySpeed.value).toFixed(2).replace(/0+$/, "").replace(/\.$/, "")}×`;
});

processForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  processButton.disabled = true;
  resultBox.hidden = true;
  resetPipeline();
  setStatus(processStatus, "Processing…");
  pipelineStatus.textContent = "RUNNING";
  pipelineStatus.classList.add("running");
  try {
    const response = await fetch("/api/process", { method: "POST", body: new FormData(processForm) });
    const result = await readEventStream(response);
    if (!result.ok) throw new Error(result.error || `pccomp exited with code ${result.exit_code}`);
    showMetrics(result.metrics, result.download_url, result.download_name);
    setStatus(processStatus, "Finished successfully.");
    pipelineStatus.textContent = "COMPLETE";
    pipelineStatus.classList.remove("running", "paused");
  } catch (error) {
    setStatus(processStatus, error.message, true);
    pipelineStatus.textContent = "ERROR";
    pipelineStatus.classList.remove("running", "paused");
  } finally {
    processButton.disabled = false;
  }
});

function drawChart(results) {
  const canvas = document.querySelector("#benchmark-chart");
  const ctx = canvas.getContext("2d");
  const width = canvas.clientWidth || 760;
  lastBenchmarkResults = results;
  const height = 220;
  const scale = window.devicePixelRatio || 1;
  canvas.width = width * scale;
  canvas.height = height * scale;
  ctx.scale(scale, scale);
  ctx.clearRect(0, 0, width, height);
  const margin = { left: 58, right: 12, top: 20, bottom: 42 };
  const chartWidth = width - margin.left - margin.right;
  const chartHeight = height - margin.top - margin.bottom;
  const max = Math.max(...results.map((result) => result.elapsed_seconds), 0.001);
  ctx.font = "11px system-ui, sans-serif";
  ctx.fillStyle = "#8290a4";
  ctx.strokeStyle = "#344357";
  ctx.beginPath();
  ctx.moveTo(margin.left, margin.top);
  ctx.lineTo(margin.left, margin.top + chartHeight);
  ctx.lineTo(width - margin.right, margin.top + chartHeight);
  ctx.stroke();
  results.forEach((result, index) => {
    const slot = chartWidth / results.length;
    const barWidth = slot * 0.56;
    const barHeight = (result.elapsed_seconds / max) * (chartHeight - 22);
    const x = margin.left + slot * index + (slot - barWidth) / 2;
    const y = margin.top + chartHeight - barHeight;
    ctx.fillStyle = index === 0 ? "#67768a" : "#56cba8";
    ctx.fillRect(x, y, barWidth, barHeight);
    ctx.fillStyle = "#c5d0df";
    ctx.textAlign = "center";
    ctx.fillText(`${result.elapsed_seconds.toFixed(3)} s`, x + barWidth / 2, y - 5);
    ctx.fillText(result.label, x + barWidth / 2, margin.top + chartHeight + 20);
  });
  ctx.textAlign = "right";
  ctx.fillStyle = "#8290a4";
  ctx.fillText("elapsed seconds", margin.left - 8, margin.top + 10);
}

document.querySelector("#benchmark-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const button = document.querySelector("#benchmark-button");
  const status = document.querySelector("#benchmark-status");
  button.disabled = true;
  setStatus(status, "Running serial and threaded comparisons…");
  document.querySelector("#benchmark-results").replaceChildren();
  try {
    const response = await fetch("/api/benchmark", { method: "POST", body: new FormData(form) });
    const payload = await response.json();
    if (!response.ok) throw new Error(payload.error || "Benchmark failed.");
    drawChart(payload.results);
    const table = document.createElement("table");
    table.innerHTML = "<thead><tr><th>Mode</th><th>Time</th><th>Output</th><th>Peak memory</th></tr></thead>";
    const body = document.createElement("tbody");
    payload.results.forEach((result) => {
      const row = document.createElement("tr");
      [result.label, `${result.elapsed_seconds.toFixed(3)} s`, fmtBytes(result.output_bytes),
        result.peak_memory_mib === null ? "—" : `${result.peak_memory_mib.toFixed(1)} MiB`]
        .forEach((value) => {
          const cell = document.createElement("td");
          cell.textContent = value;
          row.append(cell);
        });
      body.append(row);
    });
    table.append(body);
    document.querySelector("#benchmark-results").append(table);
    setStatus(status, "Benchmark complete.");
  } catch (error) {
    setStatus(status, error.message, true);
  } finally {
    button.disabled = false;
  }
});

window.addEventListener("resize", () => {
  if (lastBenchmarkResults) drawChart(lastBenchmarkResults);
});

createWorkerLanes();
resetPipeline();
