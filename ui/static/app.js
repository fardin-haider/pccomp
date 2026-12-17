const processForm = document.querySelector("#process-form");
const modeInput = document.querySelector("#mode");
const compressionOptions = document.querySelector("#compression-options");
const processStatus = document.querySelector("#process-status");
const processButton = document.querySelector("#process-button");
const resultBox = document.querySelector("#result");
const eventLog = document.querySelector("#event-log");
const replaySpeed = document.querySelector("#replay-speed");
const speedValue = document.querySelector("#speed-value");
const pendingEvents = [];
let replaying = false;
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

function resetPipeline() {
  document.querySelectorAll(".stage").forEach((stage) => stage.classList.remove("active"));
  document.querySelector("#producer-stage span").textContent = "waiting";
  document.querySelector("#worker-count").textContent = "waiting";
  document.querySelector("#writer-stage span").textContent = "waiting";
  document.querySelector("#buffer-count").textContent = "0 queued";
  document.querySelector("#window-progress").value = 0;
  document.querySelector("#window-count").textContent = "0 / 0";
  document.querySelector("#window-progress").max =
    modeInput.value === "compress"
      ? Number(processForm.elements.namedItem("window").value) : 1;
  eventLog.replaceChildren();
  pendingEvents.length = 0;
  previousEventTime = 0;
}

function enqueueEvent(event) {
  pendingEvents.push(event);
  if (!replaying) replayEvents();
}

async function replayEvents() {
  replaying = true;
  while (pendingEvents.length) {
    const event = pendingEvents.shift();
    const speed = Number(replaySpeed.value);
    if (previousEventTime && event.time_ms >= previousEventTime) {
      await new Promise((resolve) => setTimeout(
        resolve, Math.min(1200, Math.max(30, (event.time_ms - previousEventTime) / speed)),
      ));
    }
    previousEventTime = event.time_ms;
    showEvent(event);
  }
  replaying = false;
}

function showEvent(event) {
  const buffer = document.querySelector("#buffer-stage");
  const windowBar = document.querySelector("#window-progress");
  const windowCount = document.querySelector("#window-count");
  const windowSize = Math.max(1, Number(windowBar.max));
  document.querySelector("#buffer-count").textContent = `${event.buffer_used} queued`;
  windowBar.value = Math.min(event.window_used, windowSize);
  windowCount.textContent = `${event.window_used} / ${windowSize}`;
  document.querySelectorAll(".stage").forEach((stage) => stage.classList.remove("active"));
  const labels = {
    chunk_read: `read chunk ${event.chunk}`,
    worker_started: `worker ${event.worker} started`,
    worker_finished: `worker ${event.worker} finished chunk ${event.chunk}`,
    chunk_written: `wrote chunk ${event.chunk}`,
  };
  if (event.event === "chunk_read") {
    document.querySelector("#producer-stage").classList.add("active");
    buffer.classList.add("active");
    document.querySelector("#producer-stage span").textContent = `chunk ${event.chunk}`;
  } else if (event.event.startsWith("worker")) {
    document.querySelector("#workers-stage").classList.add("active");
    document.querySelector("#worker-count").textContent = `worker ${event.worker}`;
  } else if (event.event === "chunk_written") {
    document.querySelector("#writer-stage").classList.add("active");
    document.querySelector("#writer-stage span").textContent = `chunk ${event.chunk}`;
  }
  const item = document.createElement("li");
  item.textContent = `${event.time_ms.toFixed(1)} ms · ${labels[event.event] || event.event} · buffer ${event.buffer_used} · window ${event.window_used}`;
  eventLog.prepend(item);
  while (eventLog.children.length > 100) eventLog.lastElementChild.remove();
}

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
  try {
    const response = await fetch("/api/process", { method: "POST", body: new FormData(processForm) });
    const result = await readEventStream(response);
    if (!result.ok) throw new Error(result.error || `pccomp exited with code ${result.exit_code}`);
    showMetrics(result.metrics, result.download_url, result.download_name);
    setStatus(processStatus, "Finished successfully.");
  } catch (error) {
    setStatus(processStatus, error.message, true);
  } finally {
    processButton.disabled = false;
  }
});

function drawChart(results) {
  const canvas = document.querySelector("#benchmark-chart");
  const ctx = canvas.getContext("2d");
  const width = canvas.clientWidth || 760;
  lastBenchmarkResults = results;
  const height = 300;
  const scale = window.devicePixelRatio || 1;
  canvas.width = width * scale;
  canvas.height = height * scale;
  ctx.scale(scale, scale);
  ctx.clearRect(0, 0, width, height);
  const margin = { left: 58, right: 16, top: 20, bottom: 46 };
  const chartWidth = width - margin.left - margin.right;
  const chartHeight = height - margin.top - margin.bottom;
  const max = Math.max(...results.map((result) => result.elapsed_seconds), 0.001);
  ctx.font = "12px system-ui, sans-serif";
  ctx.fillStyle = "#65728a";
  ctx.strokeStyle = "#dfe5ef";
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
    ctx.fillStyle = index === 0 ? "#8996ad" : "#5272c5";
    ctx.fillRect(x, y, barWidth, barHeight);
    ctx.fillStyle = "#33415c";
    ctx.textAlign = "center";
    ctx.fillText(`${result.elapsed_seconds.toFixed(3)} s`, x + barWidth / 2, y - 5);
    ctx.fillText(result.label, x + barWidth / 2, margin.top + chartHeight + 20);
  });
  ctx.textAlign = "right";
  ctx.fillStyle = "#65728a";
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
