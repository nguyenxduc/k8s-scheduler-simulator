// Simulate tab: run a strategy comparison as a background job, poll it, and show the compare table
// and the two charts. Uses api(), el(), run(), showMsg(), onState() and state from app.js,
// $ and intField() from playground.js, and lineChart() from charts.js.
"use strict";

// Fixed order means a fixed colour: a strategy keeps its slot whatever else is ticked.
// Colours are the dataviz default categorical slots 1-6, in order.
const SIM_STRATEGIES = [
  { key: "strategy-default", checked: true },
  { key: "strategy-firstfit", checked: true },
  { key: "strategy-ffd", checked: true },
  { key: "strategy-dp", checked: true },
  { key: "strategy-scale", checked: false },
  { key: "playground", checked: false },
];
const SERIES_COLORS = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17"];
const colorOf = (key) => SERIES_COLORS[SIM_STRATEGIES.findIndex((s) => s.key === key)];
// The same columns, in the same order and number format, as `ksim compare`.
const COMPARE_COLUMNS = ["strategy", "scheduled", "unschedulable", "preemptions", "pending_p99_ms", "cpu_util",
  "mem_util", "nodes_peak", "cost_usd", "decision_p99_us", "dp_fallbacks"];
const UNPRICED_SHOWN = 50;

let simJob = null;      // {id, keys: strategy keys in request order, status: last JobStatus or null, lost}
const JOB_KEY = "ksim-simulate-job";  // sessionStorage: {id, keys} of a running job, so a reload can pick it up
let simTimer = null;
let simShown = "";      // "state:rows" the table and charts were last drawn for
let simResult = null;   // {s, keys}: the last run with rows; shown until a newer run has rows of its own

const simLabel = (key, row) => row.strategy + (key === "playground" ? " (playground)" : "");

function renderStrategyChoices() {
  $("sim-strategies").append(...SIM_STRATEGIES.map((s) => el("label", { className: "inline" },
    el("input", { type: "checkbox", name: "strategy", value: s.key, checked: s.checked }),
    el("span", { className: "key", style: "background:" + colorOf(s.key), "aria-hidden": "true" }),
    s.key === "playground" ? el("span", { id: "sim-playground-name" }, "Current playground strategy") : s.key)));
}

let simBusy = false;    // a GET is in flight; it schedules the next poll itself
let simPollError = false;
async function pollJob() {
  clearTimeout(simTimer);
  simTimer = null;
  const job = simJob;
  // Hidden tab: no polling (it resumes when shown), except the first read of a job resumed after a reload.
  if (simBusy || !job || job.lost || ($("simulate").hidden && job.status)) return;
  if (job.status && job.status.state !== "running") return;
  simBusy = true;
  try {
    job.status = await api("GET", "/api/jobs/" + encodeURIComponent(job.id));
    if (simPollError) showMsg($("msg-sim"), "");
    simPollError = false;
  } catch (e) {
    if (e.status === 404) {  // the server restarted (job ids are per process) or dropped the job: stop polling
      job.lost = true;
      showMsg($("msg-sim"), `Job ${job.id} is gone: the server restarted or dropped it. Run the comparison again.`, "error");
    } else {
      showMsg($("msg-sim"), e.message, "error");
      simPollError = true;
    }
  } finally {
    simBusy = false;
  }
  if (job.lost || (job.status && job.status.state !== "running")) sessionStorage.removeItem(JOB_KEY);
  if (job !== simJob) return pollJob();  // a new job started meanwhile
  renderJob();
  if (!job.lost && (!job.status || job.status.state === "running")) simTimer = setTimeout(pollJob, 700);
}

function renderJob() {
  const s = simJob.status;
  const running = !simJob.lost && (!s || s.state === "running");
  $("btn-sim-run").disabled = running;
  $("btn-sim-cancel").disabled = !running;
  $("sim-progress").value = s ? s.progress : 0;
  const pct = Math.floor((s ? s.progress : 0) * 100);
  const done = s ? s.rows.length : 0;
  const of = `${done} of ${simJob.keys.length} strategies finished`;
  $("sim-state").textContent = simJob.lost ? "Job lost"
    : !s ? "Starting…"
    : s.state === "running" ? (s.progress >= 1 ? `100%, finishing… (${of})` : `Running: ${pct}% (${of})`)
    : s.state === "done" ? `Done: ${of}`
    : s.state === "cancelled" ? `Cancelled (${of})`
    : `Failed: ${s.error}`;

  const key = s ? `${s.state}:${s.rows.length}` : "";
  if (key === simShown) return;
  simShown = key;
  if (s && s.rows.length) simResult = { s, keys: simJob.keys };
  // A new run (or one cancelled before its first strategy finished) keeps the last results up.
  const shown = simResult ?? { s, keys: simJob.keys };
  renderCompare(shown.s, shown.keys);
  renderCharts(shown.s, shown.keys);
  if (shown.s !== s) {
    $("sim-empty").textContent = "Showing the previous run's results: this run "
      + (running ? "has none yet." : s && s.state === "cancelled" ? "was cancelled before any strategy finished."
        : simJob.lost ? "was lost before any strategy finished." : "failed before any strategy finished.");
  }
}

function renderCompare(s, keys) {
  const rows = s ? s.rows : [];
  const priced = rows.length > 1 && rows.every((r) => r.cost_usd !== null);
  const cheapest = priced ? Math.min(...rows.map((r) => r.cost_usd)) : null;
  $("sim-table").tBodies[0].replaceChildren(...rows.map((r, i) => {
    const m = r.summary;
    const best = cheapest !== null && r.cost_usd === cheapest;
    return el("tr", { className: best ? "cheapest" : "" },
      el("th", { scope: "row" }, el("span", { className: "key", style: "background:" + colorOf(keys[i]), "aria-hidden": "true" }),
        simLabel(keys[i], r), best ? el("span", { className: "badge ok" }, "cheapest") : null),
      [m.pods_scheduled, m.pods_unschedulable, m.preemptions, Math.trunc(m.pending_ms_p99), m.cpu_util_avg.toFixed(3),
        m.mem_util_avg.toFixed(3), m.nodes_peak, r.cost_usd === null ? "N/A" : r.cost_usd.toFixed(2),
        m.wall.decision_us_p99, m.dp_fallbacks].map((v) => el("td", { className: "num" }, v)));
  }));
  $("sim-empty").textContent = rows.length ? "" : (!s || s.state === "running" ? "The first strategy is still running." : "No results.");

  const unpriced = s ? s.unpriced_nodes : [];
  $("sim-unpriced").replaceChildren(...(unpriced.length ? [
    `Cost is N/A: ${unpriced.length} node${unpriced.length === 1 ? "" : "s"} in the starting cluster ${unpriced.length === 1 ? "has" : "have"} no price. Set prices in the Playground. Unpriced: `,
    el("span", { className: "names" }, unpriced.slice(0, UNPRICED_SHOWN).join(", ")),
    unpriced.length > UNPRICED_SHOWN ? ` and ${unpriced.length - UNPRICED_SHOWN} more.` : "."] : []));
}

function renderCharts(s, keys) {
  const rows = s ? s.rows : [];
  if (!rows.length) {
    $("sim-charts").replaceChildren();
    return;
  }
  const series = (pick) => rows.map((r, i) => ({ name: simLabel(keys[i], r), color: colorOf(keys[i]),
    points: r.timeline.map((t) => [t.time_ms, pick(t)]) }));
  $("sim-charts").replaceChildren(
    lineChart({ id: "cpu", title: "CPU allocated (%) over simulated time", series: series((t) => t.cpu_util * 100),
      yMax: 100, fmtY: (v) => v.toFixed(1) + "%", fmtTick: (v) => v + "%" }),
    lineChart({ id: "pending", title: "Pending pods over simulated time", series: series((t) => t.pending_pods),
      yMax: null, integer: true, fmtY: (v) => v.toLocaleString("en-US"),
      fmtTick: (v) => (v >= 10000 ? v / 1000 + "K" : v.toLocaleString("en-US")) }));
}

document.addEventListener("DOMContentLoaded", () => {
  renderStrategyChoices();
  onState((s) => { $("sim-playground-name").textContent = `Current playground strategy (${s.strategy.name})`; });

  const form = $("form-sim");
  const syncGenerate = () => { form.elements.generate_pods.disabled = form.elements.trace.value !== "generate"; };
  for (const r of form.elements.trace) r.addEventListener("change", syncGenerate);
  syncGenerate();

  form.addEventListener("submit", (e) => {
    e.preventDefault();
    $("sim-state").textContent = "";  // the last run's state would sit next to this run's error
    run($("msg-sim"), async () => {
      const keys = [...form.querySelectorAll('input[name="strategy"]:checked')].map((c) => c.value);
      if (!keys.length) throw new Error("Pick at least one strategy.");
      if (keys.includes("playground") && !state) throw new Error("The playground strategy has not loaded yet; try again.");
      const body = {
        trace: form.elements.trace.value,
        use_playground_nodes: form.elements.use_playground_nodes.checked,
        strategies: keys.map((k) => (k === "playground" ? state.strategy : k)),
      };
      if (body.trace === "generate") {
        body.generate_pods = intField(form, "generate_pods", "Pods to generate");
        if (body.generate_pods < 1 || body.generate_pods > 100000) throw new Error("Pods to generate must be between 1 and 100,000");
      }
      const { id } = await api("POST", "/api/simulate", body);
      simJob = { id, keys, status: null };
      sessionStorage.setItem(JOB_KEY, JSON.stringify({ id, keys }));
      simShown = null;
      renderJob();
      pollJob();
    });
  });
  $("btn-sim-cancel").addEventListener("click", () => {
    if (simJob) run($("msg-sim"), () => api("DELETE", "/api/jobs/" + encodeURIComponent(simJob.id))).then(pollJob);
  });

  // A job started before a reload is still running on the server: show it again, with Cancel.
  try {
    const saved = JSON.parse(sessionStorage.getItem(JOB_KEY));
    if (saved && typeof saved.id === "string" && Array.isArray(saved.keys) && saved.keys.every(colorOf)) {
      simJob = { id: saved.id, keys: saved.keys, status: null };
      renderJob();
      pollJob();
    }
  } catch (e) {
    sessionStorage.removeItem(JOB_KEY);
  }

  // Poll only while the tab is visible: app.js toggles the panel's hidden attribute.
  new MutationObserver(pollJob).observe($("simulate"), { attributes: true, attributeFilter: ["hidden"] });
});
