const form = document.querySelector("#inspect-form");
const fileInput = document.querySelector("#inspect-file");
const inspectButton = document.querySelector("#inspect-button");
const status = document.querySelector("#inspect-status");
const errorBox = document.querySelector("#inspect-error");
const results = document.querySelector("#inspection-results");
const corruptionResult = document.querySelector("#corruption-result");
const actions = document.querySelectorAll("[data-action]");
const displayLimit = 500;
let inspection = null;

const setStatus = (message, isError = false) => {
  status.textContent = message;
  status.classList.toggle("error", isError);
};

const formatBytes = (value) => {
  if (value < 1024) return `${value} B`;
  const units = ["KiB", "MiB", "GiB"];
  let amount = value / 1024;
  let unit = 0;
  while (amount >= 1024 && unit < units.length - 1) {
    amount /= 1024;
    unit += 1;
  }
  return `${amount.toFixed(2)} ${units[unit]}`;
};

function showError(message) {
  inspection = null;
  actions.forEach((button) => { button.disabled = true; });
  errorBox.textContent = message;
  errorBox.hidden = false;
  results.hidden = true;
  setStatus("The file could not be inspected.", true);
}

function renderInspection(data) {
  inspection = data;
  errorBox.hidden = true;
  results.hidden = false;
  const summaryValues = [
    ["Magic", data.magic],
    ["Chunks", data.total_chunks.toLocaleString()],
    ["Original size", formatBytes(data.total_original_size)],
    ["Stored size", formatBytes(data.total_stored_size)],
    ["File / original", `${data.ratio.toFixed(3)}×`],
    ["RLE / RAW", `${data.rle_chunks.toLocaleString()} / ${data.raw_chunks.toLocaleString()}`],
  ];
  const summary = document.querySelector("#summary-card");
  summary.replaceChildren();
  summaryValues.forEach(([label, value]) => {
    const item = document.createElement("div");
    item.className = "summary-item";
    const caption = document.createElement("span");
    caption.textContent = label;
    const strong = document.createElement("strong");
    strong.textContent = value;
    item.append(caption, strong);
    summary.append(item);
  });

  const shownChunks = data.chunks.slice(0, displayLimit);
  const grid = document.querySelector("#chunk-grid");
  grid.replaceChildren();
  const fragment = document.createDocumentFragment();
  shownChunks.forEach((chunk) => {
    const cell = document.createElement("span");
    cell.className = `chunk-cell ${chunk.method.toLowerCase()}`;
    cell.title = `Chunk ${chunk.index}: ${chunk.method}, ${formatBytes(chunk.original_length)} → ${formatBytes(chunk.stored_length)} (${chunk.ratio.toFixed(3)}×)`;
    cell.setAttribute("aria-label", cell.title);
    fragment.append(cell);
  });
  grid.append(fragment);
  document.querySelector("#chunk-grid-note").textContent = data.total_chunks > displayLimit
    ? `Showing the first ${displayLimit} of ${data.total_chunks.toLocaleString()} chunks.`
    : `${data.total_chunks.toLocaleString()} chunks shown. Hover a chunk for its stored/original ratio.`;

  const tableBody = document.querySelector("#chunk-table");
  tableBody.replaceChildren();
  const tableFragment = document.createDocumentFragment();
  shownChunks.forEach((chunk) => {
    const row = document.createElement("tr");
    [
      chunk.index.toLocaleString(),
      chunk.method,
      formatBytes(chunk.original_length),
      formatBytes(chunk.stored_length),
      `${chunk.ratio.toFixed(3)}×`,
    ].forEach((value) => {
      const cell = document.createElement("td");
      cell.textContent = value;
      row.append(cell);
    });
    tableFragment.append(row);
  });
  tableBody.append(tableFragment);
  document.querySelector("#chunk-table-note").textContent = data.total_chunks > displayLimit
    ? `Showing the first ${displayLimit} of ${data.total_chunks.toLocaleString()} records.`
    : "";
  actions.forEach((button) => { button.disabled = false; });
  corruptionResult.hidden = true;
  setStatus("Valid PCC2 file.");
}

async function postFile(action) {
  const file = fileInput.files[0];
  if (!file) throw new Error("Choose a .pcc file first.");
  const body = new FormData();
  body.append("file", file);
  if (action) body.append("action", action);
  const response = await fetch("/api/inspect", { method: "POST", body });
  const payload = await response.json();
  if (!response.ok) throw new Error(payload.error || "The request failed.");
  return payload;
}

form.addEventListener("submit", async (event) => {
  event.preventDefault();
  inspectButton.disabled = true;
  results.hidden = true;
  errorBox.hidden = true;
  setStatus("Inspecting file…");
  try {
    renderInspection(await postFile());
  } catch (error) {
    showError(error.message);
  } finally {
    inspectButton.disabled = false;
  }
});

actions.forEach((button) => button.addEventListener("click", async () => {
  if (!inspection) return;
  actions.forEach((item) => { item.disabled = true; });
  corruptionResult.hidden = true;
  setStatus("Creating a temporary damaged copy and running decompression…");
  try {
    const result = await postFile(button.dataset.action);
    corruptionResult.replaceChildren();
    const heading = document.createElement("strong");
    heading.textContent = `Exit code: ${result.exit_code} · ${result.rejected ? "Rejected as corrupt" : result.decompressed ? "Decompressed successfully" : "Other error"}`;
    const message = document.createElement("pre");
    message.textContent = result.error_message || "The program printed no error message.";
    corruptionResult.append(heading, message);
    corruptionResult.hidden = false;
    setStatus("Corruption test complete.");
  } catch (error) {
    showError(error.message);
  } finally {
    actions.forEach((item) => { item.disabled = false; });
  }
}));

actions.forEach((button) => { button.disabled = true; });
