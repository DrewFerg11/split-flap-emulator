"""The wall viewer: one self-contained page that replays a finished run or follows a live one.

The page carries its own styles and script and refers to nothing outside
itself, so a saved copy opens offline. A replay embeds the run's data in the
page. A live page starts empty and receives the same records over a
server-sent-event stream from the panel (panel.py).
"""

from __future__ import annotations

import json
from pathlib import Path

PLACEHOLDER = "__SFEMU_DATA__"


def _embed(value: object) -> str:
    """JSON that is safe inside a script element."""
    text = json.dumps(value, allow_nan=False, separators=(",", ":"))
    return text.replace("<", "\\u003c").replace(">", "\\u003e").replace("&", "\\u0026")


def page(data: dict) -> str:
    """The viewer with `data` embedded: {"live": bool, "report", "state", "events"}."""
    return TEMPLATE.replace(PLACEHOLDER, _embed(data))


def load_run(run: Path) -> dict:
    """Read a run directory's artifacts into the viewer's data."""

    def read(name: str) -> dict:
        try:
            value = json.loads((run / name).read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise ValueError(f"{run / name}: {exc}") from exc
        if not isinstance(value, dict) or value.get("schema") != 1:
            raise ValueError(f"{run / name}: expected a schema 1 object")
        return value

    events = read("timeline.json").get("events")
    if not isinstance(events, list):
        raise ValueError(f"{run / 'timeline.json'}: expected a list of events")
    return {
        "live": False,
        "report": read("report.json"),
        "state": read("state.json"),
        "events": events,
    }


def write_replay(run: Path, out: Path | None = None) -> Path:
    """Write the replay page for a finished run and return its path."""
    target = out or run / "replay.html"
    target.write_text(page(load_run(run)), encoding="utf-8")
    return target


TEMPLATE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Split-flap wall</title>
<style>
:root{--bg:#f6f6f4;--panel:#fff;--ink:#1c1c1a;--muted:#6a6a64;--line:#dcdcd6;--accent:#2a5bd7;
--ok:#1f7a3d;--bad:#b3261e;--warn:#9a6a00}
@media (prefers-color-scheme:dark){:root{--bg:#141413;--panel:#1d1d1b;--ink:#ecece8;--muted:#9a9a92;
--line:#33332f;--accent:#7aa2ff;--ok:#5fcf86;--bad:#ff8a80;--warn:#f0c05a}}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:14px/1.45 system-ui,sans-serif}
header,main{max-width:1200px;margin:0 auto;padding:0 16px}
header{padding-top:16px}
h1{font-size:18px;margin:0 0 4px}
.meta{color:var(--muted);display:flex;gap:12px;flex-wrap:wrap;align-items:center}
.badge{padding:1px 8px;border-radius:10px;border:1px solid currentColor;font-size:12px}
.passed{color:var(--ok)}.failed,.error{color:var(--bad)}.running,.unknown{color:var(--warn)}
main{display:grid;grid-template-columns:minmax(0,1.2fr) minmax(0,1fr);gap:16px;padding-bottom:24px;margin-top:12px}
@media (max-width:820px){main{grid-template-columns:1fr}}
section{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px;min-width:0}
h2{font-size:13px;margin:0 0 8px;color:var(--muted);text-transform:uppercase;letter-spacing:.04em}
#wall{display:grid;grid-template-columns:repeat(auto-fill,minmax(104px,1fr));gap:8px}
.module{border:1px solid var(--line);border-radius:6px;padding:6px;text-align:center}
.module svg{width:72px;height:72px}
.module .n{font-weight:600}.module .p{color:var(--muted);font-variant-numeric:tabular-nums;font-size:12px}
.tick{stroke:var(--line);stroke-width:1}.rim{fill:none;stroke:var(--line);stroke-width:2}
.hand{stroke:var(--accent);stroke-width:3;stroke-linecap:round}
#steps{list-style:none;margin:0;padding:0;max-height:260px;overflow:auto}
#steps li{display:flex;gap:8px;padding:3px 6px;border-radius:4px;cursor:pointer}
#steps li.cur{background:color-mix(in srgb,var(--accent) 16%,transparent)}
#steps .a{min-width:96px;color:var(--muted)}
#steps .d{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
#steps .t{color:var(--muted);font-variant-numeric:tabular-nums}
#console{font:12px/1.4 ui-monospace,Menlo,Consolas,monospace;white-space:pre-wrap;overflow:auto;
max-height:300px;margin:0;min-height:80px}
#error{color:var(--bad);white-space:pre-wrap;font:12px ui-monospace,Menlo,Consolas,monospace}
.controls{display:flex;gap:8px;align-items:center;margin-top:10px;flex-wrap:wrap}
.controls input[type=range]{flex:1;min-width:140px}
button{font:inherit;color:var(--ink);background:var(--panel);border:1px solid var(--line);border-radius:6px;
padding:3px 10px;cursor:pointer}
button:focus-visible,input:focus-visible,li:focus-visible{outline:2px solid var(--accent);outline-offset:1px}
.wide{grid-column:1/-1}
</style>
</head>
<body>
<header>
<h1 id="title">Split-flap wall</h1>
<div class="meta"><span id="status" class="badge running">waiting</span><span id="info"></span></div>
</header>
<main>
<section><h2>Drums</h2><div id="wall"></div><div id="nodrums" class="meta" hidden>No drum samples in this run.</div></section>
<section><h2>Steps</h2><ol id="steps"></ol>
<div class="controls">
<button id="play" type="button">Play</button>
<input id="scrub" type="range" min="0" max="0" value="0" aria-label="Step">
<span id="pos" class="meta"></span>
<button id="follow" type="button" hidden>Follow live</button>
</div></section>
<section class="wide"><h2>Console</h2><pre id="console"></pre><div id="error"></div></section>
</main>
<script id="data" type="application/json">__SFEMU_DATA__</script>
<script>
"use strict";
const data = JSON.parse(document.getElementById("data").textContent);
const events = data.events.slice();
let report = data.report || null, state = data.state || null;
let cursor = events.length, follow = true, timer = null;
const $ = id => document.getElementById(id);
const SVG = "http://www.w3.org/2000/svg";
const cards = new Map();

function svg(tag, attrs) {
  const el = document.createElementNS(SVG, tag);
  for (const [k, v] of Object.entries(attrs)) el.setAttribute(k, v);
  return el;
}

function card(module, flaps) {
  let c = cards.get(module);
  if (c && c.flaps === flaps) return c;
  const root = document.createElement("div");
  root.className = "module";
  const dial = svg("svg", {viewBox: "-40 -40 80 80", role: "img", "aria-label": "Module " + module});
  dial.appendChild(svg("circle", {r: 36, class: "rim"}));
  for (let i = 0; i < flaps; i++) {
    const a = 2 * Math.PI * i / flaps;
    dial.appendChild(svg("line", {class: "tick", x1: 30 * Math.sin(a), y1: -30 * Math.cos(a),
      x2: 35 * Math.sin(a), y2: -35 * Math.cos(a)}));
  }
  const hand = svg("line", {class: "hand", x1: 0, y1: 0, x2: 0, y2: -28});
  dial.appendChild(hand);
  const n = document.createElement("div"); n.className = "n"; n.textContent = "Module " + module;
  const p = document.createElement("div"); p.className = "p";
  root.append(dial, n, p);
  if (c) c.root.replaceWith(root); else $("wall").appendChild(root);
  c = {root, hand, p, flaps};
  cards.set(module, c);
  return c;
}

function drums(upto) {
  let sample = null;
  for (let i = Math.min(upto, events.length) - 1; i >= 0 && !sample; i--) sample = events[i].drums || null;
  if (!sample && state && state.modules.length && upto >= events.length)
    sample = state.modules.map(m => ({module: m.module, flaps: m.flaps, position_flaps: m.position_flaps}));
  if (!sample) { $("nodrums").hidden = cards.size > 0; return; }
  $("nodrums").hidden = true;
  for (const d of sample) {
    const c = card(d.module, d.flaps);
    c.hand.setAttribute("transform", "rotate(" + (360 * d.position_flaps / d.flaps) + ")");
    c.p.textContent = "flap " + d.position_flaps.toFixed(2) + " / " + d.flaps;
  }
}

function render() {
  const total = events.length;
  const scrub = $("scrub");
  scrub.max = total; scrub.value = cursor;
  $("pos").textContent = "step " + cursor + " of " + total;
  const list = $("steps");
  for (let i = list.children.length; i < total; i++) {
    const e = events[i], li = document.createElement("li");
    li.tabIndex = 0; li.dataset.step = i + 1;
    const cells = [["a", e.action], ["d", e.detail || ""],
      ["t", (e.ended_s - e.started_s).toFixed(2) + " s"]];
    for (const [cls, text] of cells) {
      const span = document.createElement("span"); span.className = cls; span.textContent = text;
      li.appendChild(span);
    }
    li.addEventListener("click", () => seek(i + 1));
    li.addEventListener("keydown", ev => {
      if (ev.key === "Enter" || ev.key === " ") { ev.preventDefault(); seek(i + 1); }
    });
    list.appendChild(li);
  }
  for (const li of list.children) {
    const n = Number(li.dataset.step), e = events[n - 1];
    li.classList.toggle("cur", n === cursor);
    li.style.opacity = n <= cursor ? 1 : .45;
    li.title = e.status || "";
  }
  const lines = [];
  for (let i = 0; i < cursor; i++) for (const l of events[i].console || []) lines.push(l);
  const con = $("console"), stick = con.scrollTop + con.clientHeight >= con.scrollHeight - 4;
  con.textContent = lines.join("\n");
  if (stick || follow) con.scrollTop = con.scrollHeight;
  drums(cursor);
  const atEnd = cursor >= total;
  $("error").textContent = atEnd && report && report.error ? report.error : "";
  const status = $("status");
  const label = report ? report.status : (data.live ? "running" : "unknown");
  status.textContent = label; status.className = "badge " + label;
  $("follow").hidden = !data.live || follow;
  $("play").textContent = timer ? "Pause" : "Play";
}

function seek(n) {
  cursor = Math.max(0, Math.min(events.length, n));
  follow = cursor >= events.length;
  render();
}

function toggle() {
  if (timer) { clearInterval(timer); timer = null; render(); return; }
  if (cursor >= events.length) cursor = 0;
  timer = setInterval(() => {
    if (cursor >= events.length) { clearInterval(timer); timer = null; render(); return; }
    cursor++; follow = cursor >= events.length; render();
  }, 400);
  render();
}

$("play").addEventListener("click", toggle);
$("scrub").addEventListener("input", ev => seek(Number(ev.target.value)));
$("follow").addEventListener("click", () => seek(events.length));

function header() {
  const r = report || {};
  $("title").textContent = r.scenario || data.scenario || "Split-flap wall";
  document.title = $("title").textContent + " - split-flap wall";
  const bits = [];
  if (r.mode) bits.push(r.mode + " mode");
  if (r.speed) bits.push(r.speed + " speed");
  if (r.seed !== undefined) bits.push("seed " + r.seed);
  $("info").textContent = bits.join(" · ");
}

header(); render();

if (data.live && typeof EventSource !== "undefined") {
  const source = new EventSource("events");
  source.onmessage = ev => {
    const m = JSON.parse(ev.data);
    if (m.type === "hello") { data.scenario = m.scenario; }
    else if (m.type === "event") { events.push(m.event); if (follow) cursor = events.length; }
    else if (m.type === "report") { report = m.report; state = m.state; source.close(); }
    header(); render();
  };
}
</script>
</body>
</html>
"""
