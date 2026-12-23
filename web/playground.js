// Playground tab: nodes, pods, Schedule/Explain, explanation table, history, strategy, snapshot and sync.
// Uses api(), el(), run(), onState(), onSync(), refresh() and state from app.js.
"use strict";

const ROW_CAP = 300;  // shortcut: lists show the first 300 matches; filter to narrow. Virtualize if live clusters need more.

const $ = (id) => document.getElementById(id);

// Demo scenarios: snapshot files in web/scenarios/, each with what to try after loading it.
const SCENARIOS = [
  { file: "1-filter-and-score", title: "1. Filter and score",
    hint: "Press Schedule on web-1. node-c fails TaintToleration (dedicated=gpu); node-a and node-b pass and are scored. node-b wins: it is emptier, so LeastAllocated gives it more points." },
  { file: "2-constraints", title: "2. Selectors, taints, anti-affinity",
    hint: "Explain each pending pod. db-1: only node-1 has disk=ssd. gpu-job: tolerating the taint only allows node-3, it does not force it. web-2: node-1 already runs app=web (hostname anti-affinity). web-3: zone a already has app=web, so only node-3 in zone b is left." },
  { file: "3-spread-vs-pack", title: "3. Spread vs pack",
    hint: "Explain pod-a: kube-default spreads it to the empty node-3. Then set Placement to first-fit or best-fit, Apply strategy, and Explain again: it packs onto the busiest node-1." },
  { file: "4-preemption", title: "4. Preemption: greedy vs DP",
    hint: "node-1 is full. Explain vip (priority 1000): dp-knapsack evicts only cache (cost 51). Switch Preemption to greedy and Explain again: it evicts batch-a and batch-b (cost 82). With none, vip stays pending." },
  { file: "5-no-feasible-node", title: "5. No node fits",
    hint: "Explain huge: every node fails NodeResourcesFit (16000m CPU asked, 4000m per node). Explain needs-nvme: every node fails NodeSelector (no disk=nvme). Both stay pending." },
];

// "a=b, c=d" -> {a: "b", c: "d"}
function parseLabels(text, what) {
  const out = {};
  for (const part of text.split(",").map((s) => s.trim()).filter(Boolean)) {
    const i = part.indexOf("=");
    if (i <= 0) throw new Error(`${what}: "${part}" is not key=value`);
    out[part.slice(0, i).trim()] = part.slice(i + 1).trim();
  }
  return out;
}
const parseKVList = (text, what) => Object.entries(parseLabels(text, what)).map(([key, value]) => ({ key, value }));

function intField(form, name, what) {
  const v = form.elements[name].value.trim();
  const n = Number(v);
  if (v === "" || !Number.isInteger(n)) throw new Error(`${what} must be a whole number`);
  return n;
}

const fmtLabels = (obj) => Object.entries(obj || {}).map(([k, v]) => `${k}=${v}`).join(", ");
const fmtKV = (list) => (list || []).map((t) => `${t.key}=${t.value}`).join(", ");
const fmtRes = (r) => `${r.cpu_m}m / ${r.mem_mib}Mi${r.gpu ? ` / ${r.gpu} GPU` : ""}`;
const badge = (text, kind, title) => el("span", { className: "badge " + kind, title }, text);
const originBadge = (o) => badge(o, o, o === "live" ? "From the real cluster; read-only" : "Made here; editable");

// Re-rendering a table every poll (always, while sync runs) must not steal focus or move the
// caret: remember the focused element by its data-key, then restore focus and selection.
function keepFocus(fn) {
  const a = document.activeElement;
  const key = a && a.dataset ? a.dataset.key : undefined;
  const sel = a && typeof a.selectionStart === "number" ? [a.selectionStart, a.selectionEnd, a.selectionDirection] : null;
  fn();
  if (key) {
    const again = document.querySelector(`[data-key="${CSS.escape(key)}"]`);
    if (again) {
      again.focus();
      if (sel && typeof again.setSelectionRange === "function") again.setSelectionRange(...sel);
    }
  }
}

// ---- nodes ----

const priceDrafts = new Map();  // node name -> text typed but not saved yet

function bar(kind, used, total) {
  const pct = total > 0 ? Math.min(100, (used / total) * 100) : (used > 0 ? 100 : 0);
  const over = used > total;
  const unit = { cpu: "m", mem: "Mi", gpu: "" }[kind];
  return el("div", null,
    el("div", { className: `bar ${kind}${over ? " over" : ""}`, role: "img", "aria-label": `${{ cpu: "CPU", mem: "Memory", gpu: "GPU" }[kind]} ${used} of ${total}${unit}` },
      el("span", { style: `width:${pct.toFixed(1)}%` })),
    el("div", { className: "bartext" }, `${used} / ${total}${unit}${kind === "gpu" ? " GPU" : ""}`));
}

function renderNodes(s) {
  const q = $("filter-nodes").value.trim().toLowerCase();
  const podsOn = new Map();
  for (const p of s.pods) if (p.node !== null) podsOn.set(p.node, (podsOn.get(p.node) || 0) + 1);
  const match = s.nodes.filter((n) => !q || n.name.toLowerCase().includes(q) || fmtLabels(n.labels).toLowerCase().includes(q));
  $("node-count").textContent = `(${s.nodes.length})`;
  $("node-more").textContent = match.length > ROW_CAP ? `Showing ${ROW_CAP} of ${match.length}; filter to narrow.` : "";
  const msg = $("msg-nodes");

  const rows = match.slice(0, ROW_CAP).map((n) => {
    const over = n.allocated.cpu_m > n.allocatable.cpu_m || n.allocated.mem_mib > n.allocatable.mem_mib || n.allocated.gpu > n.allocatable.gpu;
    const draft = priceDrafts.has(n.name) ? priceDrafts.get(n.name) : (n.hourly_cost_cents === null ? "" : String(n.hourly_cost_cents));
    const priceInput = el("input", {
      // text, not number: number inputs expose no caret position, and keepFocus must restore it
      type: "text", inputMode: "numeric", pattern: "[0-9]*", value: draft, placeholder: "unpriced", name: "price-" + n.name,
      "aria-label": `Price of ${n.name} in cents per hour`, "data-key": "price:" + n.name,
      oninput: (e) => priceDrafts.set(n.name, e.target.value),
    });
    const savePrice = () => run(msg, async () => {
      const v = (priceDrafts.has(n.name) ? priceDrafts.get(n.name) : priceInput.value).trim();
      const cents = v === "" ? null : Number(v);
      if (cents !== null && !Number.isInteger(cents)) throw new Error("price must be a whole number of cents");
      await api("PUT", `/api/nodes/${encodeURIComponent(n.name)}/price`, { hourly_cost_cents: cents });
      priceDrafts.delete(n.name);
    }, `Price of ${n.name} saved.`);
    priceInput.addEventListener("keydown", (e) => { if (e.key === "Enter") savePrice(); });
    return el("tr", null,
      el("th", { scope: "row" }, n.name, originBadge(n.origin),
        n.schedulable ? null : badge("cordoned", "warn", "spec.unschedulable: no new pods"),
        over ? badge("over-committed", "bad", "Real bindings exceed allocatable; every new pod fails NodeResourcesFit here") : null),
      el("td", null, bar("cpu", n.allocated.cpu_m, n.allocatable.cpu_m)),
      el("td", null, bar("mem", n.allocated.mem_mib, n.allocatable.mem_mib),
        n.allocatable.gpu ? bar("gpu", n.allocated.gpu, n.allocatable.gpu) : null),
      el("td", { className: "num" }, podsOn.get(n.name) || 0),
      el("td", { className: "tags" },
        n.labels && Object.keys(n.labels).length ? el("div", null, "labels: " + fmtLabels(n.labels)) : null,
        n.taints && n.taints.length ? el("div", null, "taints: " + fmtKV(n.taints)) : null),
      el("td", null, el("div", { className: "price" }, priceInput,
        el("button", { type: "button", className: "small secondary", onclick: savePrice, "data-key": "save:" + n.name, "aria-label": `Save price of ${n.name}` }, "Save"))),
      el("td", null, n.origin === "local"
        ? el("button", { type: "button", className: "small danger", "data-key": "del-node:" + n.name, "aria-label": `Delete node ${n.name}`,
            onclick: () => run(msg, () => api("DELETE", `/api/nodes/${encodeURIComponent(n.name)}`)) }, "Delete")
        : null));
  });
  keepFocus(() => $("node-table").tBodies[0].replaceChildren(...rows));
}

let lastTypes = "";
function renderNodeTypes(s) {
  const key = JSON.stringify(s.node_types);
  if (key === lastTypes) return;
  lastTypes = key;
  $("sel-node-type").replaceChildren(...s.node_types.map((t) =>
    el("option", { value: t.name }, `${t.name} (${fmtRes(t.allocatable)}, ${t.hourly_cost_cents === null || t.hourly_cost_cents === undefined ? "unpriced" : t.hourly_cost_cents + "¢/h"})`)));
}

// ---- pods ----

function podActions(p, msg) {
  const local = p.origin === "local";
  const pending = p.state === "pending";
  const b = (label, key, onclick, cls) => el("button", { type: "button", className: "small " + (cls || ""), "data-key": `${key}:${p.id}`, "aria-label": `${label} ${p.name}`, onclick }, label);
  return el("div", { className: "actions" },
    pending && local ? b("Schedule", "sched", () => explainPod(p, "schedule", msg)) : null,
    pending ? b("Explain", "explain", () => explainPod(p, "explain", msg), "secondary") : null,
    b("History", "hist", () => openHistory(p), "secondary"),
    local ? b("Delete", "del-pod", () => run(msg, () => api("DELETE", `/api/pods/${p.id}`)), "danger") : null);
}

function renderPods(s) {
  const q = $("filter-pods").value.trim().toLowerCase();
  const msg = $("msg-pods");
  const match = s.pods.filter((p) => !q || p.name.toLowerCase().includes(q) || (p.node || "").toLowerCase().includes(q));
  const pending = match.filter((p) => p.state === "pending");
  const running = match.filter((p) => p.state === "running");
  const all = s.pods.filter((p) => p.state === "pending").length;
  $("pending-count").textContent = `(${all}${pending.length > ROW_CAP ? `, showing ${ROW_CAP}` : ""})`;
  $("running-count").textContent = `(${s.pods.length - all}${running.length > ROW_CAP ? `, showing ${ROW_CAP}` : ""})`;
  const nameCell = (p) => el("th", { scope: "row" }, p.name, originBadge(p.origin),
    p.waiting_for_node !== null ? badge("waiting for node " + p.waiting_for_node, "warn", "Bound in the real cluster to a node ksim has not seen yet") : null,
    Object.keys(p.node_selector || {}).length ? el("div", { className: "tags" }, "selector: " + fmtLabels(p.node_selector)) : null,
    p.tolerations && p.tolerations.length ? el("div", { className: "tags" }, "tolerates: " + fmtKV(p.tolerations)) : null,
    p.anti_affinity ? el("div", { className: "tags" }, `anti-affinity: ${p.anti_affinity.key}=${p.anti_affinity.value} per ${p.anti_affinity.topology_key}`) : null);
  keepFocus(() => {
    $("pending-table").tBodies[0].replaceChildren(...pending.slice(0, ROW_CAP).map((p) => el("tr", null,
      nameCell(p), el("td", null, fmtRes(p.requests)), el("td", { className: "num" }, p.priority), el("td", null, podActions(p, msg)))));
    $("running-table").tBodies[0].replaceChildren(...running.slice(0, ROW_CAP).map((p) => el("tr", null,
      nameCell(p), el("td", null, fmtRes(p.requests)), el("td", null, p.node), el("td", null, podActions(p, msg)))));
  });
}

async function explainPod(p, action, msg) {
  const ex = await run(msg, () => api("POST", `/api/pods/${p.id}/${action}`));
  if (!ex) return;
  renderExplanation($("explain-out"), ex, `${action === "schedule" ? "Scheduled" : "Explained"} pod ${p.name}`);
  $("explain-panel").scrollIntoView({ block: "nearest" });
}

// ---- explanation table ----

function renderExplanation(box, ex, title) {
  const summary = el("p", { className: "summary" }, title + " with strategy " + ex.strategy + ": ");
  if (ex.chosen !== null) summary.append(el("strong", null, "chosen node " + (ex.chosen_name ?? `#${ex.chosen} (removed)`)));
  else summary.append(el("span", { className: "fail" }, "no node: " + ex.failure));

  let preempt = null;
  if (ex.preemption) {
    const p = ex.preemption;
    preempt = el("div", { className: "preempt" },
      `Preemption on node ${p.node_name ?? "#" + p.node} (cost ${p.cost}). Victims:`,
      el("ul", null, p.victims.map((v) => el("li", null, v.name ?? `pod #${v.id} (gone)`))));
  }

  // Columns come from the answer itself, so a new plugin shows up without a change here.
  const FILTERS = ex.nodes.length ? ex.nodes[0].filters.map((f) => f.plugin) : [];
  const SCORES = (ex.nodes.find((n) => n.scores.length)?.scores || []).map((s) => s.plugin);
  const anyScores = SCORES.length > 0;
  const note = anyScores
    ? "Score plugins already return 0–100, so there is no separate normalize step: weighted = raw × weight; total = sum of weighted."
    : !ex.nodes.some((n) => n.feasible)
      ? "No node passed every filter, so no node was scored."
      : "No scores for this strategy: feasible nodes show the placement rule in the Note column instead.";

  const head = el("tr", null, el("th", { scope: "col" }, "Node"),
    FILTERS.map((f) => el("th", { scope: "col" }, f)),
    anyScores ? SCORES.map((sc) => el("th", { scope: "col", className: "num", title: "raw × weight = weighted" }, sc)) : null,
    anyScores ? el("th", { scope: "col", className: "num" }, "Total") : null,
    el("th", { scope: "col" }, "Note"));

  const rows = ex.nodes.map((n) => {
    const chosen = ex.chosen === n.node;
    const skipped = n.sampled_out;
    const byName = new Map(n.filters.map((f) => [f.plugin, f]));
    const scores = new Map(n.scores.map((sc) => [sc.plugin, sc]));
    const noteText = [chosen ? (ex.preemption ? "chosen after preemption" : "chosen") : "", skipped ? "skipped by sampling" : "",
      n.placement_note, !n.feasible && !chosen ? "infeasible" : ""]
      .filter(Boolean).filter((t, i, a) => a.indexOf(t) === i).join(" · ");
    return el("tr", { className: (chosen ? "chosen" : "") + (skipped ? " skipped" : "") },
      el("th", { scope: "row" }, n.name ?? `#${n.node} (removed)`),
      FILTERS.map((f) => {
        const r = byName.get(f);
        if (!r) return el("td", null, "–");
        return r.passed ? el("td", { className: "pass" }, el("span", { "aria-hidden": "true" }, "✓"), el("span", { className: "sr" }, "pass"))
          : el("td", { className: "fail" }, r.reason || "failed");
      }),
      anyScores ? SCORES.map((name) => {
        const sc = scores.get(name);
        return el("td", { className: "num" }, sc ? `${sc.raw} × ${sc.weight} = ${sc.weighted}` : "–");
      }) : null,
      anyScores ? el("td", { className: "num total" }, n.scored ? n.total : "–") : null,
      el("td", { className: "notecell" }, noteText));
  });

  box.replaceChildren(...[summary, preempt, el("p", { className: "note" }, note),
    el("div", { className: "scroll" }, el("table", { className: "explain" }, el("thead", null, head), el("tbody", null, rows)))].filter(Boolean));
}

// ---- history drawer ----

async function openHistory(p) {
  const dlg = $("history");
  $("h-history").textContent = `History of pod ${p.name}`;
  $("history-list").replaceChildren();
  $("history-out").replaceChildren();
  if (!dlg.open) dlg.showModal();
  try {
    const attempts = await api("GET", `/api/pods/${p.id}/history`);
    if (!attempts.length) {
      $("history-list").replaceChildren(el("li", null, "No attempts yet. Explain does not record one; Schedule does."));
      return;
    }
    const show = (a) => renderExplanation($("history-out"), a.explanation, `Attempt at ${new Date(a.wall_ms).toLocaleTimeString()}`);
    $("history-list").replaceChildren(...attempts.map((a) => el("li", null,
      `${new Date(a.wall_ms).toLocaleString()} · ${a.strategy} · `,
      a.explanation.chosen !== null ? "chose " + (a.explanation.chosen_name ?? "a removed node") : "failed: " + a.explanation.failure,
      el("button", { type: "button", className: "small secondary", onclick: () => show(a) }, "Show"))));
    show(attempts[attempts.length - 1]);
  } catch (e) {
    $("history-out").replaceChildren(el("p", { className: "msg error" }, e.message));
  }
}

// ---- strategy ----

let lastStrategy = "";
function renderStrategy(s) {
  const key = JSON.stringify(s.strategy);
  const form = $("form-strategy");
  if (key === lastStrategy || form.contains(document.activeElement)) return;  // never overwrite edits in progress
  lastStrategy = key;
  const st = s.strategy;
  for (const f of ["placement", "search", "sample_percent", "preemption", "name"]) form.elements[f].value = st[f];
  form.dataset.placement = st.placement;
  for (const w of ["least_allocated", "most_allocated", "balanced_allocation", "node_affinity"]) form.elements[w].value = st.score_weights[w];
}

// ---- sync panel ----

function renderSync(s) {
  const sync = s.sync;
  const on = sync.state !== "disconnected";
  $("btn-connect").disabled = on;
  $("btn-disconnect").disabled = !on;
  const rows = [["State", sync.state]];
  if (on) {
    rows.push(["Last event", fmtTime(sync.last_event_wall_ms)], ["Node / pod resourceVersion", `${sync.node_rv || "–"} / ${sync.pod_rv || "–"}`],
      ["Reconnects", sync.reconnects], ["Live nodes / pods", `${sync.nodes} / ${sync.pods}`], ["Last error", sync.last_error || "none"]);
  }
  $("sync-fields").replaceChildren(...rows.flatMap(([k, v]) => [el("dt", null, k), el("dd", null, v)]));
  const ign = on ? sync.ignored : [];
  $("sync-ignored").replaceChildren(...(ign.length ? [el("h3", null, `Ignored rules (${ign.length})`),
    el("ul", { className: "tags" }, ign.slice(0, ROW_CAP).map((r) => el("li", null, r)))] : []));
}

// ---- file uploads ----

async function upload(input, path, msg, okText) {
  const file = input.files[0];
  input.value = "";  // so choosing the same file again fires change
  if (!file) return;
  if (file.size > MAX_BODY) {
    showMsg(msg, `${file.name} is ${(file.size / 1048576).toFixed(1)} MB; the server accepts at most 50 MB.`, "error");
    return;
  }
  await run(msg, async () => api("POST", path, await file.text()), okText + " " + file.name + ".");
}

// ---- wiring ----

document.addEventListener("DOMContentLoaded", () => {
  onState((s) => { renderNodeTypes(s); renderNodes(s); renderPods(s); renderStrategy(s); renderSync(s); });
  onSync(renderSync);
  $("filter-nodes").addEventListener("input", () => state && renderNodes(state));
  $("filter-pods").addEventListener("input", () => state && renderPods(state));

  $("form-node").addEventListener("submit", (e) => {
    e.preventDefault();
    const f = e.target;
    run($("msg-node"), async () => {
      const price = f.elements.price.value.trim();
      const body = {
        name: f.elements.name.value.trim(), cpu_m: intField(f, "cpu_m", "CPU"), mem_mib: intField(f, "mem_mib", "Memory"),
        gpu: intField(f, "gpu", "GPUs"),
        labels: parseLabels(f.elements.labels.value, "Labels"), taints: parseKVList(f.elements.taints.value, "Taints"),
        hourly_cost_cents: price === "" ? null : intField(f, "price", "Price"),
      };
      await api("POST", "/api/nodes", body);
      f.elements.name.value = "";
    }, "Node added.");
  });
  $("form-node-type").addEventListener("submit", (e) => {
    e.preventDefault();
    run($("msg-node"), () => api("POST", "/api/nodes", { type: e.target.elements.type.value }), "Node added.");
  });

  $("form-pod").addEventListener("submit", (e) => {
    e.preventDefault();
    const f = e.target;
    run($("msg-pod"), async () => {
      const body = {
        name: f.elements.name.value.trim(), cpu_m: intField(f, "cpu_m", "CPU"), mem_mib: intField(f, "mem_mib", "Memory"),
        priority: intField(f, "priority", "Priority"), labels: parseLabels(f.elements.labels.value, "Labels"),
        gpu: intField(f, "gpu", "GPUs"), node_affinity: f.elements.node_affinity.value.trim(),
        node_selector: parseLabels(f.elements.node_selector.value, "Node selector"),
        tolerations: parseKVList(f.elements.tolerations.value, "Tolerations"), anti_affinity: null,
      };
      const aa = parseKVList(f.elements.aa.value, "Anti-affinity");
      if (aa.length > 1) throw new Error("Anti-affinity takes one key=value");
      if (aa.length) body.anti_affinity = { ...aa[0], topology: f.elements.aa_topology.value };
      await api("POST", "/api/pods", body);
      f.elements.name.value = "";
    }, "Pod added.");
  });

  const sf = $("form-strategy");
  sf.elements.placement.addEventListener("change", () => {
    // keep the strategy name in step with the placement unless the user named it; the previous
    // placement is kept on the form, as a select is not always focused before it changes
    if (sf.elements.name.value === sf.dataset.placement) sf.elements.name.value = sf.elements.placement.value;
    sf.dataset.placement = sf.elements.placement.value;
  });
  sf.addEventListener("submit", (e) => {
    e.preventDefault();
    run($("msg-strategy"), async () => {
      const body = {
        ...state.strategy, name: sf.elements.name.value.trim() || sf.elements.placement.value,
        placement: sf.elements.placement.value, search: sf.elements.search.value,
        sample_percent: intField(sf, "sample_percent", "Sample percent"), preemption: sf.elements.preemption.value,
        score_weights: {
          least_allocated: intField(sf, "least_allocated", "LeastAllocated weight"),
          most_allocated: intField(sf, "most_allocated", "MostAllocated weight"),
          balanced_allocation: intField(sf, "balanced_allocation", "BalancedAllocation weight"),
          node_affinity: intField(sf, "node_affinity", "NodeAffinity weight"),
        },
      };
      await api("PUT", "/api/strategy", body);
      lastStrategy = "";  // show what the server now holds
      document.activeElement.blur();
    }, "Strategy applied.");
  });

  $("btn-export").addEventListener("click", () => run($("msg-cluster"), async () => {
    const snap = await api("GET", "/api/snapshot");
    const url = URL.createObjectURL(new Blob([JSON.stringify(snap, null, 2)], { type: "application/json" }));
    el("a", { href: url, download: "ksim-snapshot.json" }).click();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  }, "Snapshot downloaded as ksim-snapshot.json."));
  for (const s of SCENARIOS) $("sel-scenario").append(el("option", { value: s.file }, s.title));
  $("btn-scenario").addEventListener("click", () => {
    const s = SCENARIOS.find((x) => x.file === $("sel-scenario").value);
    if (!confirm(`Load "${s.title}"? It replaces every local node and pod and the strategy.`)) return;
    run($("msg-cluster"), async () => {
      const r = await fetch(`scenarios/${s.file}.json`);
      if (!r.ok) throw new Error(`scenario file missing (HTTP ${r.status})`);
      await api("POST", "/api/snapshot", await r.text());
      $("scenario-hint").textContent = s.hint;
    }, `Loaded "${s.title}".`);
  });
  $("file-snapshot").addEventListener("change", (e) => upload(e.target, "/api/snapshot", $("msg-cluster"), "Imported snapshot"));
  $("file-kubectl").addEventListener("change", (e) => upload(e.target, "/api/import/kubectl", $("msg-cluster"), "Imported kubectl JSON"));
  $("btn-reset").addEventListener("click", () => {
    if (!confirm("Remove every local node and pod? Live objects stay. Export a snapshot first if you want to keep them.")) return;
    run($("msg-cluster"), () => api("POST", "/api/reset"), "Local objects cleared.");
  });

  $("form-sync").addEventListener("submit", (e) => {
    e.preventDefault();
    run($("msg-sync"), () => api("POST", "/api/sync/start", { proxy_url: e.target.elements.proxy_url.value.trim() }), "Sync started.");
  });
  $("btn-disconnect").addEventListener("click", () => run($("msg-sync"), () => api("POST", "/api/sync/stop"), "Sync stopped; live objects dropped."));

  $("btn-history-close").addEventListener("click", () => $("history").close());
});
