// ksim web UI shell: API helper, state polling, tabs and the status bar.
// Every server-provided string goes into the DOM through textContent (el() below), never innerHTML.
"use strict";

const MAX_BODY = 50 * 1024 * 1024;  // the server refuses request bodies over 50 MB

// One place for every request. Writes always carry Content-Type: application/json, even body-less
// ones: the server refuses any POST/PUT/DELETE without it (CSRF guard).
async function api(method, path, body) {
  const opts = { method, headers: {} };
  if (method !== "GET") {
    opts.headers["Content-Type"] = "application/json";
    opts.body = body === undefined ? "{}" : (typeof body === "string" ? body : JSON.stringify(body));
  }
  let res;
  try {
    res = await fetch(path, opts);
  } catch (e) {
    throw new Error("cannot reach the ksim server (" + e.message + ")");
  }
  if (res.status === 304) return null;
  const text = await res.text();
  let data = null;
  try { data = text ? JSON.parse(text) : null; } catch (e) { data = null; }
  if (!res.ok) throw Object.assign(new Error((data && data.error) || ("HTTP " + res.status)), { status: res.status });
  return data;
}

// el("td", {className: "x", onclick: f}, "text", childNode, ...): strings become text nodes.
function el(tag, props, ...children) {
  const node = document.createElement(tag);
  if (props) {
    for (const [k, v] of Object.entries(props)) {
      if (v === undefined || v === null || v === false) continue;
      if (k.startsWith("on")) node.addEventListener(k.slice(2), v);
      else if (k in node && k !== "list") node[k] = v;
      else node.setAttribute(k, v === true ? "" : v);
    }
  }
  for (const c of children.flat()) {
    if (c === null || c === undefined || c === false) continue;
    node.append(c instanceof Node ? c : document.createTextNode(String(c)));
  }
  return node;
}

function showMsg(msgEl, text, kind) {
  msgEl.textContent = text || "";
  msgEl.className = "msg" + (kind ? " " + kind : "");
}

// Runs an action; its error (or success text) shows inline next to the control that started it.
async function run(msgEl, fn, okText) {
  showMsg(msgEl, "");
  try {
    const r = await fn();
    if (okText) showMsg(msgEl, okText, "ok");
    await refresh();
    return r;
  } catch (e) {
    showMsg(msgEl, e.message, "error");
    return undefined;
  }
}

function fmtTime(ms) {
  return ms ? new Date(ms).toLocaleTimeString() : "never";
}

// ---- polling ----

let state = null;
const listeners = [];
const syncListeners = [];
function onState(fn) { listeners.push(fn); }
// Also called when only the sync status and agreement changed (the server's "unchanged" answer).
function onSync(fn) { syncListeners.push(fn); }

let polling = null;
async function refresh() {
  // One request at a time; a refresh during a poll waits for it, then asks again.
  while (polling) await polling;
  polling = (async () => {
    try {
      const since = state ? "?since=" + state.version : "";
      const next = await api("GET", "/api/state" + since);
      document.getElementById("st-error").textContent = "";
      if (next && next.unchanged) {  // a sync runs but the playground is the same: keep nodes and pods
        state = { ...state, sync: next.sync, agreement: next.agreement };
        for (const fn of syncListeners) fn(state);
      } else if (next) {  // null (304, no sync): unchanged, keep the last state
        state = next;
        for (const fn of listeners) fn(state);
      }
    } catch (e) {
      document.getElementById("st-error").textContent = "Server: " + e.message;
    }
  })();
  try { await polling; } finally { polling = null; }
}

async function pollLoop() {
  await refresh();
  setTimeout(pollLoop, 1000);
}

// ---- tabs ----

function initTabs() {
  const tabs = [...document.querySelectorAll('[role="tab"]')];
  function select(tab) {
    for (const t of tabs) {
      const on = t === tab;
      t.setAttribute("aria-selected", on ? "true" : "false");
      t.tabIndex = on ? 0 : -1;
      document.getElementById(t.getAttribute("aria-controls")).hidden = !on;
    }
    tab.focus();
  }
  for (const t of tabs) {
    t.addEventListener("click", () => select(t));
    t.addEventListener("keydown", (e) => {
      const i = tabs.indexOf(t);
      if (e.key === "ArrowRight") select(tabs[(i + 1) % tabs.length]);
      else if (e.key === "ArrowLeft") select(tabs[(i - 1 + tabs.length) % tabs.length]);
    });
  }
}

// ---- status bar ----

function renderStatus(s) {
  const sync = s.sync || { state: "disconnected" };
  const syncEl = document.getElementById("st-sync");
  const parts = ["Sync: " + sync.state];
  if (sync.state !== "disconnected") {
    parts.push("last event " + fmtTime(sync.last_event_wall_ms));
    parts.push("reconnects " + sync.reconnects);
  }
  syncEl.replaceChildren(el("span", { className: "dot " + sync.state }), parts.join(" · "));
  if (sync.last_error) syncEl.append(el("span", { className: "err" }, " · last error: " + sync.last_error));

  const a = s.agreement || { decided: 0, exact: 0, tie: 0 };
  document.getElementById("st-agree").textContent = a.decided
    ? `ksim vs kube: ${a.exact}/${a.decided} agree, ${a.tie}/${a.decided} within a tie`
    : "ksim vs kube: no decided pods yet";

  const total = a.decided - a.exact;  // the server sends only the newest 500, newest first
  const dis = s.disagreements || [];
  document.getElementById("st-dis-count").textContent = "(" + total + ")";
  const box = document.getElementById("st-dis");
  if (!dis.length) {
    box.replaceChildren(el("p", { className: "note" }, "None."));
    return;
  }
  const rows = dis.map((p) => el("tr", null,
    el("td", { title: "UID " + p.pod_uid }, p.pod_name || p.pod_uid),
    el("td", null, p.predicted_node === null ? "(no feasible node)" : p.predicted_node),
    el("td", { className: "num" }, p.predicted_score),
    el("td", null, p.real_node),
    el("td", { className: "num" }, p.real_node_score === null ? "infeasible or unscored" : p.real_node_score),
    el("td", null, p.real_node_score === p.predicted_score ? "tie" : "")));
  box.replaceChildren(el("table", null,
    el("thead", null, el("tr", null,
      el("th", { scope: "col" }, "Pod"), el("th", { scope: "col" }, "ksim node"),
      el("th", { scope: "col", className: "num" }, "ksim score"), el("th", { scope: "col" }, "Real node"),
      el("th", { scope: "col", className: "num" }, "ksim score of real node"), el("th", { scope: "col" }, "Tie"))),
    el("tbody", null, rows)));
  if (total > dis.length) box.append(el("p", { className: "note" }, `Showing the newest ${dis.length} of ${total}.`));
}

document.addEventListener("DOMContentLoaded", () => {
  initTabs();
  // The status bar is fixed and grows when Disagreements opens: pad the page so nothing stays hidden under it.
  const bar = document.querySelector("footer.status");
  new ResizeObserver(() => { document.body.style.paddingBottom = bar.offsetHeight + "px"; }).observe(bar);
  onState(renderStatus);
  onSync(renderStatus);
  pollLoop();
});
