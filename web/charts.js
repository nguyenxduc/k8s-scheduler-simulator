// Hand-written SVG line charts for the Simulate tab, after the dataviz method: one y axis per chart,
// colours fixed by the caller, a legend, a crosshair with every series' value on hover or keyboard,
// and a "Show as table" twin. Series names reach the DOM through textContent only (el() and svg()).
// Uses el() from app.js.
"use strict";

const SVGNS = "http://www.w3.org/2000/svg";
const MIN_MS = 60000, HOUR_MS = 3600000, DAY_MS = 86400000;
const TABLE_PAGE = 100;
const LABEL_GAP = 16, LABEL_CHARS = 26;  // end-label spacing (viewBox px) and the longest name drawn in full
const openTables = new Set();  // chart ids whose table view is open; survives re-renders while a job runs

function svg(tag, attrs, ...children) {
  const n = document.createElementNS(SVGNS, tag);
  for (const [k, v] of Object.entries(attrs || {})) n.setAttribute(k, v);
  for (const c of children) n.append(c instanceof Node ? c : document.createTextNode(String(c)));
  return n;
}

// At most about 2 * buckets points: each bucket keeps its min and its max in time order, so peaks survive.
function downsample(pts, buckets) {
  if (pts.length <= buckets * 2) return pts;
  const out = [pts[0]];
  const size = pts.length / buckets;
  for (let b = 0; b < buckets; b++) {
    const lo = Math.floor(b * size), hi = Math.floor((b + 1) * size);
    let mn = lo, mx = lo;
    for (let i = lo + 1; i < hi; i++) {
      if (pts[i][1] < pts[mn][1]) mn = i;
      if (pts[i][1] > pts[mx][1]) mx = i;
    }
    if (mn === mx) out.push(pts[mn]);
    else out.push(pts[Math.min(mn, mx)], pts[Math.max(mn, mx)]);
  }
  out.push(pts[pts.length - 1]);
  return out;
}

// The value of a series at time t: its last sample at or before t; null before its first or after its last.
function valueAt(pts, t) {
  if (!pts.length || t < pts[0][0] || t > pts[pts.length - 1][0]) return null;
  let lo = 0, hi = pts.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (pts[mid][0] <= t) lo = mid; else hi = mid - 1;
  }
  return pts[lo][1];
}

function nearestIndex(sorted, t) {
  let lo = 0, hi = sorted.length - 1;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (sorted[mid] < t) lo = mid + 1; else hi = mid;
  }
  return lo > 0 && t - sorted[lo - 1] < sorted[lo] - t ? lo - 1 : lo;
}

function niceStep(span, count) {
  const raw = span / count;
  const p = 10 ** Math.floor(Math.log10(raw));
  const m = raw / p;
  return (m <= 1 ? 1 : m <= 2 ? 2 : m <= 5 ? 5 : 10) * p;
}

function fmtDuration(ms) {
  if (ms > 0 && ms < MIN_MS) return `${Math.round(ms / 1000)} s`;
  const d = Math.floor(ms / DAY_MS), h = Math.floor((ms % DAY_MS) / HOUR_MS), m = Math.floor((ms % HOUR_MS) / MIN_MS);
  return [d ? d + " d" : "", h ? h + " h" : "", m || (!d && !h) ? m + " min" : ""].filter(Boolean).join(" ");
}

// o: {id, title, series: [{name, color, points: [[time_ms, value], ...]}], yMax (fixed, or null to fit),
//     integer (y steps are whole numbers), fmtY (tooltip and table values), fmtTick (y axis labels)}
function lineChart(o) {
  // The right margin is the end-label column, sized to the longest name (about 6.3 viewBox px per 11px character).
  const longest = Math.min(LABEL_CHARS, Math.max(0, ...o.series.map((s) => s.name.length)));
  const W = 660, H = 240, L = 52, R = Math.max(18, Math.ceil(36 + longest * 6.3)), T = 12, B = 40, pw = W - L - R, ph = H - T - B;
  const grid = [...new Set(o.series.flatMap((s) => s.points.map((p) => p[0])))].sort((a, b) => a - b);
  const tMax = Math.max(1, grid.length ? grid[grid.length - 1] : 0);

  let yMax = o.yMax, yStep;
  if (yMax) {
    yStep = yMax / 4;
  } else {
    let m = 0;
    for (const s of o.series) for (const p of s.points) if (p[1] > m) m = p[1];
    yStep = m > 0 ? niceStep(m, 4) : 1;
    if (o.integer) yStep = Math.max(1, Math.round(yStep));
    yMax = Math.max(yStep, Math.ceil(m / yStep) * yStep);
  }
  const x = (t) => L + (t / tMax) * pw;
  const y = (v) => T + ph - (v / yMax) * ph;

  const titleId = `chart-${o.id}-title`, descId = `chart-${o.id}-desc`, tableId = `chart-${o.id}-table`;
  const root = svg("svg", { viewBox: `0 0 ${W} ${H}`, class: "chart", role: "img", tabindex: "0",
    "aria-labelledby": titleId, "aria-describedby": descId });

  for (let i = 0; i * yStep <= yMax + 1e-9; i++) {
    const v = i * yStep;
    root.append(svg("line", { x1: L, x2: W - R, y1: y(v), y2: y(v), class: i === 0 ? "axis" : "gridline" }),
      svg("text", { x: L - 8, y: y(v), class: "tick", "text-anchor": "end", "dominant-baseline": "middle" }, o.fmtTick(v)));
  }
  const [unit, uname] = tMax <= 3 * HOUR_MS ? [MIN_MS, "min"] : tMax <= 3 * DAY_MS ? [HOUR_MS, "h"] : [DAY_MS, "d"];
  const xStep = niceStep(tMax / unit, 6);
  for (let i = 0; i * xStep * unit <= tMax + 1e-9; i++) {
    const px = x(i * xStep * unit);
    root.append(svg("text", { x: px, y: T + ph + 16, class: "tick", "text-anchor": i === 0 ? "start" : px > W - R - 24 ? "end" : "middle" },
      `${+(i * xStep).toFixed(2)} ${uname}`));
  }
  root.append(svg("text", { x: W - R, y: H - 4, class: "tick", "text-anchor": "end" }, "simulated time"));

  for (const s of o.series) {
    const pts = downsample(s.points, 500);
    if (pts.length === 1) root.append(svg("circle", { cx: x(pts[0][0]), cy: y(pts[0][1]), r: 4, fill: s.color }));
    else root.append(svg("polyline", { class: "series", stroke: s.color,
      points: pts.map((p) => `${x(p[0]).toFixed(1)},${y(p[1]).toFixed(1)}`).join(" ") }));
  }

  // Direct end labels (dataviz: mandatory from 4 series; the light slots need a relief channel). Each name sits in
  // the column right of the plot, nudged apart where lines end close together, and a hairline leader ties it
  // back to its line's end dot.
  const ends = o.series.map((s, k) => {
    const p = s.points[s.points.length - 1];
    return p && { s, ex: x(p[0]), ey: y(p[1]), k };
  }).filter(Boolean).sort((a, b) => a.ey - b.ey || a.k - b.k);
  ends.forEach((e, i) => { e.ly = Math.max(e.ey, i ? ends[i - 1].ly + LABEL_GAP : T); });
  for (let i = ends.length - 2; i >= 0; i--) ends[i].ly = Math.min(ends[i].ly, ends[i + 1].ly - LABEL_GAP);
  if (ends.length) {
    const last = ends[ends.length - 1];
    if (last.ly > T + ph + 8) {  // pushed below the plot: shift the whole stack up
      const up = last.ly - (T + ph + 8);
      for (const e of ends) e.ly -= up;
    }
  }
  const lx = W - R + 14;
  for (const e of ends) {
    const name = e.s.name.length > LABEL_CHARS ? e.s.name.slice(0, LABEL_CHARS - 1) + "…" : e.s.name;
    root.append(
      svg("polyline", { class: "leader", points: `${e.ex},${e.ey} ${lx - 4},${e.ly}` }),
      svg("circle", { cx: e.ex, cy: e.ey, r: 3.5, fill: e.s.color, class: "dot" }),
      svg("line", { x1: lx, x2: lx + 12, y1: e.ly, y2: e.ly, stroke: e.s.color, class: "endkey" }),
      svg("text", { x: lx + 17, y: e.ly, class: "endlabel", "dominant-baseline": "middle" }, svg("title", null, e.s.name), name));
  }

  const cross = svg("line", { y1: T, y2: T + ph, class: "crosshair" });
  const dots = o.series.map((s) => svg("circle", { r: 4, fill: s.color, class: "dot" }));
  const hover = svg("g", { display: "none" }, cross, ...dots);
  root.append(hover, svg("rect", { x: L, y: T, width: pw, height: ph, fill: "transparent" }));

  const tip = el("div", { className: "tooltip", hidden: true, role: "status" });
  const box = el("div", { className: "chart-box" }, root, tip);
  let at = -1;  // index into grid shown by the crosshair

  function show(i) {
    if (!grid.length) return;
    at = Math.max(0, Math.min(grid.length - 1, i));
    const t = grid[at], px = x(t);
    cross.setAttribute("x1", px);
    cross.setAttribute("x2", px);
    o.series.forEach((s, k) => {
      const v = valueAt(s.points, t);
      dots[k].setAttribute("visibility", v === null ? "hidden" : "visible");
      if (v !== null) { dots[k].setAttribute("cx", px); dots[k].setAttribute("cy", y(v)); }
    });
    hover.removeAttribute("display");
    tip.replaceChildren(el("div", { className: "tt-time" }, "t = " + fmtDuration(t)),
      ...o.series.map((s) => {
        const v = valueAt(s.points, t);
        return el("div", { className: "tt-row" }, el("span", { className: "key", style: "background:" + s.color }),
          el("strong", null, v === null ? "ended" : o.fmtY(v)), " ", s.name);
      }));
    tip.hidden = false;
    const scale = root.getBoundingClientRect().width / W;
    const left = px * scale;
    const flip = left > box.clientWidth / 2;
    tip.style.left = (flip ? left - 12 : left + 12) + "px";
    tip.style.transform = flip ? "translateX(-100%)" : "";
  }
  function hide() {
    hover.setAttribute("display", "none");
    tip.hidden = true;
  }
  root.addEventListener("pointermove", (e) => {
    const r = root.getBoundingClientRect();
    const t = (((e.clientX - r.left) * (W / r.width)) - L) / pw * tMax;
    show(nearestIndex(grid, t));
  });
  root.addEventListener("pointerleave", () => { if (document.activeElement !== root) hide(); });
  root.addEventListener("focus", () => show(at < 0 ? 0 : at));
  root.addEventListener("blur", hide);
  root.addEventListener("keydown", (e) => {
    const big = Math.max(1, Math.round(grid.length / 10));
    const moves = { ArrowRight: at + 1, ArrowLeft: at - 1, PageUp: at + big, PageDown: at - big, Home: 0, End: grid.length - 1 };
    if (!(e.key in moves)) return;
    e.preventDefault();
    show(moves[e.key]);
  });

  // ---- table view: the accessible twin, one row per sample time, paged ----
  const tableBox = el("div", { id: tableId, className: "chart-table", hidden: !openTables.has(o.id) });
  let page = 0;
  const pages = Math.max(1, Math.ceil(grid.length / TABLE_PAGE));
  function renderTable() {
    const rows = grid.slice(page * TABLE_PAGE, (page + 1) * TABLE_PAGE).map((t) => el("tr", null,
      el("th", { scope: "row" }, fmtDuration(t)),
      o.series.map((s) => { const v = valueAt(s.points, t); return el("td", { className: "num" }, v === null ? "–" : o.fmtY(v)); })));
    const prev = el("button", { type: "button", className: "small secondary", disabled: page === 0, onclick: () => { page--; renderTable(); } }, "Previous");
    const next = el("button", { type: "button", className: "small secondary", disabled: page >= pages - 1, onclick: () => { page++; renderTable(); } }, "Next");
    tableBox.replaceChildren(
      el("div", { className: "scroll short" }, el("table", null,
        el("caption", { className: "sr" }, o.title),
        el("thead", null, el("tr", null, el("th", { scope: "col" }, "Simulated time"),
          o.series.map((s) => el("th", { scope: "col", className: "num" }, s.name)))),
        el("tbody", null, rows))),
      pages > 1 ? el("div", { className: "row pager" }, prev, next,
        el("span", { className: "note" }, `Rows ${page * TABLE_PAGE + 1}–${Math.min(grid.length, (page + 1) * TABLE_PAGE)} of ${grid.length}`)) : null);
  }
  renderTable();
  const toggle = el("button", { type: "button", className: "small secondary", "aria-controls": tableId,
    "aria-expanded": openTables.has(o.id) ? "true" : "false" }, openTables.has(o.id) ? "Hide table" : "Show as table");
  toggle.addEventListener("click", () => {
    const open = tableBox.hidden;
    tableBox.hidden = !open;
    if (open) openTables.add(o.id); else openTables.delete(o.id);
    toggle.setAttribute("aria-expanded", open ? "true" : "false");
    toggle.textContent = open ? "Hide table" : "Show as table";
  });

  return el("figure", { className: "panel chart-fig" },
    el("figcaption", { id: titleId }, o.title),
    el("ul", { className: "legend", "aria-label": "Legend" },
      o.series.map((s) => el("li", null, el("span", { className: "key", style: "background:" + s.color }), s.name))),
    box,
    el("p", { id: descId, className: "sr" }, "Line chart, one line per strategy. Focus it and use the arrow keys to read each strategy's value at a time, or open the table view."),
    el("div", { className: "row" }, toggle),
    tableBox);
}
