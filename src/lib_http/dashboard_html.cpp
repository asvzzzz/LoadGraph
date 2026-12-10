#include <cstring>
#include <cctype>
#include <string>
#include "dashboard_html.h"

// HTML dashboard strings - copied from http_server.cpp so both GUI and console
// can use them without depending on metrics_api (which pulls in wxWidgets).
static const char* kHtmlPageHead = R"(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>LoadGraph</title>
<style>
  * { margin: 0; padding: 0; box-sizing: border-box; }
  html, body { height: 100%; background: #1a1a2e; color: #e0e0e0;
               font-family: Consolas, monospace; overflow: hidden; }
  body { display: flex; flex-direction: column; padding: 12px; gap: 8px; }

  /* Same font size/weight as .gpu-title - CPU name and GPU titles must look
     identical; only the color differs. */
  h1 { color: var(--c-cpu-title, #76B900); font-size: 13px; flex: 0 0 auto; }
  .cpu-name { color: var(--c-cpu-name, #00bcd4); }
  /* Header right side: "Uptime: ..." mirrors the GUI header on every tick. */
  h1 { display: flex; align-items: baseline; }
  .uptime { margin-left: auto; color: #9aa0b4; font-size: 11px; white-space: nowrap; }

  /* View menu: the web twin of the GUI's View menu.  A button in the header
     opens a dropdown of checkboxes; the state lives in localStorage so every
     browser keeps its own arrangement, and the GUI keeps its own in
     loadgraph.cfg - the two never share state. */
  .viewmenu { position: relative; margin-left: 10px; flex: 0 0 auto; }
  .viewmenu button { background: #16213e; color: #e0e0e0; border: 1px solid #2a3a5e;
                     border-radius: 6px; padding: 1px 10px; font: inherit;
                     font-size: 11px; cursor: pointer; }
  .viewmenu button:hover { border-color: #3d5488; }
  .view-panel { position: absolute; right: 0; top: 130%; z-index: 50;
                background: #16213e; border: 1px solid #2a3a5e; border-radius: 8px;
                padding: 6px 10px; min-width: 180px;
                box-shadow: 0 6px 18px rgba(0, 0, 0, .5); }
  .view-panel label { display: flex; gap: 6px; align-items: center;
                      padding: 1px 0; font-size: 12px; cursor: pointer;
                      white-space: nowrap; }
  .view-panel .vg { margin: 5px 0 1px; color: #8a93b0; font-size: 10px;
                    text-transform: uppercase; letter-spacing: .06em; }
  .gpu-title { color: var(--c-cpu-title, #76B900); font-size: 13px; font-weight: bold;
               flex: 0 0 auto; white-space: nowrap; overflow: hidden;
               text-overflow: ellipsis; }

  /* Content fills all free space without pushing anything outside the window. */
  .content { flex: 1 1 0; min-height: 0; display: flex;
             flex-direction: column; gap: 8px; overflow: hidden; }

  /* Sections share content height equally. min-height:0 allows them to shrink. */
  .section, .gpu-section {
    background: #16213e; border-radius: 8px; padding: 8px 10px;
    flex: 1 1 0; min-height: 0;
    display: flex; flex-direction: column; gap: 4px;
  }

  /* GPU cards container - also a content flex item. */
  #gpuSections { flex: 1 1 0; min-height: 0;
                 display: flex; flex-direction: column; gap: 8px;
                 overflow: hidden; }
  #gpuSections:empty { display: none; }

  /* LLM section: fixed-height text card (no stretching charts), so it does
     not participate in the equal-chart-height solve in updateFlex(). Hidden
     when it has no children (no local server found). */
  #llmSection { flex: 0 0 auto; min-height: 0; display: none; }
  #llmSection:empty { display: none; }
  .llm-row { display: flex; flex-wrap: wrap; gap: 4px 14px; align-items: baseline;
             font-size: 12px; color: #aaa; }
  .llm-name { color: var(--c-llm, #03a9f4); font-weight: bold; font-size: 13px; }
  .llm-metric { color: #e0e0e0; white-space: nowrap; }
  .llm-metric b { color: var(--c-llm, #03a9f4); }
  /* " | " between the metric cells, like the statistics line in the GUI
     window. Part of the style, not of the cached card markup, and it does not
     reach innerText, so the numbers stay copyable. */
  .llm-metric + .llm-metric::before { content: '| '; color: #55617e; }
  .llm-model { color: #9aa0b4; white-space: nowrap; overflow: hidden;
               text-overflow: ellipsis; max-width: 100%; }
  .llm-sep { flex-basis: 100%; height: 0; }
  /* LLM chart strips: tokens/s and GPU % share ONE row, whose height updateFlex()
     solves together with every other chart row - the 44 px here is only the
     default before the first solve, so the strips never stand out as taller or
     shorter than the CPU and GPU charts. The two curves are told apart by
     color, matching the label row above them; those colors arrive as custom
     properties set on #llmSection itself, which keeps inline style attributes
     out of the generated markup - that markup string is also the
     change-detection signature updateLlm() compares between ticks. */
  #llmSection .llm-pair { flex: 0 1 44px; min-height: 0; display: flex; gap: 4px; }
  /* One label cell per canvas, laid out exactly like the strip row below it
     (same flex split, same gap), so a label starts where its own chart starts
     instead of drifting to the left edge of the pair. */
  #llmSection .llm-pair-lb { flex: 0 0 18px; display: flex; gap: 4px; }
  #llmSection .llm-pair-lb .val-row { flex: 1 1 0; min-width: 0; }
  /* min-width:0 lets the two strips shrink below a canvas' intrinsic 300 px on
     a narrow window, exactly like .chart-cell does in the stretched rows. */
  #llmSection .llm-pair canvas { min-width: 0; }
  #llmSection .lb-tok { color: var(--c-llm-strip, #03a9f4); }
  #llmSection .lb-gpu { color: var(--c-gpu-strip, #e91e63); }

  /* Rows inside section also stretch by height. */
  .chart-row { display: flex; gap: 8px; flex: 1 1 0; min-height: 0; }
  .full-row  { flex: 1 1 0; min-height: 0;
               display: flex; flex-direction: column; }
  .chart-cell { flex: 1 1 0; min-width: 0; min-height: 0;
                display: flex; flex-direction: column; }

  /* Label - fixed height, chart takes the rest. */
  .val-row { flex: 0 0 auto; height: 18px; line-height: 18px;
             font-size: 12px; color: #aaa; white-space: nowrap;
             overflow: hidden; text-overflow: ellipsis; }
  .val-val { color: #fff; font-weight: bold; font-size: 13px; }

  /* Key: instead of height:60px / flex-shrink:0 - stretchable chart. */
  canvas.chart { background: #0f3460; border-radius: 4px; display: block;
                 width: 100%; flex: 1 1 0; min-height: 0; }

   /* Blinking connection lost warning. */
   #connWarn { display:none; text-align:center; padding:6px 0;
               font-size:13px; color:#ff5722; font-weight:bold;
               animation: blinkWarn 1s step-start infinite; }
   @keyframes blinkWarn { 0%,100% { opacity:1; } 50% { opacity:0; } }

</style>
<script>window.__CFG={color:{cpuLoad:'%CPU_LOAD%',cpuTemp:'%CPU_TEMP%',cpuPower:'%CPU_POWER%',cpuFreq:'%CPU_FREQ%',ram:'%RAM%',gpuLoad:'%GPU_LOAD%',gpuTemp:'%GPU_TEMP%',gpuVram:'%GPU_VRAM%',gpuFan:'%GPU_FAN%',gpuFreq:'%GPU_FREQ%',gpuMemFreq:'%GPU_MEMFREQ%',gpuPower:'%GPU_POWER%',totalPower:'%TOTAL_POWER%',llm:'%LLM%'}};</script>
</head>)";
// Split into several literals to avoid MSVC C2026 on large raw strings.
static const char* kHtmlPageBody1 = R"(<body>
<h1><span id="cpuName" class="cpu-name"></span><span id="uptimeVal" class="uptime"></span>
<div class="viewmenu">
  <button id="viewBtn" type="button">View</button>
  <div id="viewPanel" class="view-panel" hidden></div>
</div></h1>
<div id="connWarn">Warning -- retrying...</div>
<div class="content">

<!-- CPU section - rows mirror GUI layout and the GPU section row by row -->
<div class="section" id="cpuSection">
  <!-- Row 1: Load | Temp (same slots as a GPU Load | Temp row) -->
  <div class="chart-row">
    <div class="chart-cell" id="loadCell" data-vk="cpu_load">
      <div class="val-row">Load <span class="val-val" id="cpuLoadVal">--%</span></div>
      <canvas id="cpuChart" class="chart"></canvas>
    </div>
    <div class="chart-cell" id="tempCell" data-vk="cpu_temp">
      <div class="val-row">Temp <span class="val-val" id="cpuTempVal">N/A</span></div>
      <canvas id="tempChart" class="chart"></canvas>
    </div>
  </div>
  <!-- Row 2: RAM | Fan (RAM takes the slot a GPU VRAM cell occupies) -->
  <div class="chart-row">
    <div class="chart-cell" id="ramCell" data-vk="ram">
      <div class="val-row">RAM <span class="val-val" id="ramUsedVal">-- GB</span></div>
      <canvas id="ramChart" class="chart"></canvas>
    </div>
    <div class="chart-cell" id="fanCell" data-vk="fan" data-data-ok="0" style="display:none">
      <div class="val-row">Fan <span class="val-val" id="fanVal">N/A</span></div>
      <canvas id="fanChart" class="chart"></canvas>
    </div>
  </div>
  <!-- Row 2b: Freq (full width, shown once a frequency reading exists) -->
  <div class="full-row" id="cpuFreqRow" data-vk="cpu_freq" data-data-ok="0" style="display:none">
    <div class="val-row">Freq <span class="val-val" id="cpuFreqVal">N/A</span></div>
    <canvas id="freqChart" class="chart"></canvas>
  </div>
  <!-- Row 3: Power (full width, shown only when TDP > 0) -->
  <div class="full-row" id="cpuPowerRow" data-vk="cpu_power" data-data-ok="0" style="display:none">
    <div class="val-row">Power <span class="val-val" id="cpuPowerVal">N/A</span></div>
      <canvas id="powerChart" class="chart"></canvas>
  </div>
</div>

<div id="gpuSections"></div>

<!-- Total Power - section hides as a whole when no reading is available.
     It sits above the LLM section: the two views mirror each other, and the
     LLM statistics are the last block of the page. -->
<div class="section" id="totalPowerSection" data-vk="total_power" data-data-ok="0" style="display:none">
  <div class="full-row" id="totalPowerRow">
    <div class="val-row">Total Power <span class="val-val" id="totalPowerVal">N/A</span></div>
      <canvas id="totalPowerChart" class="chart"></canvas>
  </div>
</div>

<!-- Local LLM servers (tokens/s) - text card plus two chart strips, hidden
     when empty -->
<div class="section" id="llmSection"></div>

</div>)";
static const char* kHtmlPageBody2 = R"(
<script>
const C = window.__CFG.color;
const MAX_P = 60;

// -- View menu -------------------------------------------------------------
// The web twin of the GUI's View menu: one checkbox per chart, grouped like
// the menu.  State lives in localStorage so each browser keeps its own
// arrangement; the GUI keeps its own in loadgraph.cfg and the two never
// share state.  applyView() is the single place where a chart's real display
// is decided: the data gate (dataset.dataOk, written by the update functions)
// AND the view gate (this menu).  Elements carry data-vk="<key>"; the update
// functions must never write style.display for those keys, or the two gates
// would fight every tick.
var VIEW_KEYS = [
  ['CPU', 'cpu_load',   'CPU Load'],
  ['CPU', 'cpu_temp',   'CPU Temp'],
  ['CPU', 'ram',        'System RAM'],
  ['CPU', 'fan',        'CPU Fan'],
  ['CPU', 'cpu_freq',   'CPU Freq'],
  ['CPU', 'cpu_power',  'CPU Power'],
  ['GPU', 'gpu_load',   'GPU Load'],
  ['GPU', 'gpu_temp',   'GPU Temp'],
  ['GPU', 'gpu_vram',   'GPU VRAM'],
  ['GPU', 'gpu_fan',    'GPU Fan'],
  ['GPU', 'gpu_freq',   'GPU Freq'],
  ['GPU', 'gpu_memfreq','GPU Mem Freq'],
  ['GPU', 'gpu_power',  'GPU Power'],
  ['LLM', 'llm_text',   'LLM Statistics'],
  ['LLM', 'llm',        'LLM Tokens/s'],
  ['LLM', 'llm_gpu',    'LLM GPU %'],
  ['Other', 'total_power', 'Total Power'],
];
var viewState = {};
try {
  viewState = JSON.parse(localStorage.getItem('loadgraph-view') || '{}') || {};
} catch (e) { viewState = {}; }

function viewOn(k) { return viewState[k] !== false; }

function applyView() {
  // The view gate (this menu) AND the data gate (dataset.dataOk) decide the
  // display of every tagged element.  Cells, full rows and whole sections carry
  // data-vk; a side-by-side .chart-row and the .llm-pair do NOT - only their
  // children do - so they are handled in the second pass below.
  document.querySelectorAll('[data-vk]').forEach(function (el) {
    var on = viewOn(el.getAttribute('data-vk'));
    var dataOk = el.dataset.dataOk !== '0';
    el.style.display = (on && dataOk) ? '' : 'none';
  });
  // A row container whose every tagged child is hidden would stay display:flex
  // and keep the height the equal-height solver gave it: an empty band that
  // blockInfo / updateFlex still count, because the container itself is visible
  // (offsetParent is not null).  Collapse it, so blockInfo skips it and the
  // freed height is handed to the remaining rows.  Visibility is read for every
  // row before any row display is written, so one reflow decides all of them.
  // .llm-pair-lb is the label strip above the LLM charts; it collapses too so
  // hiding both strips leaves no empty 18 px band under the statistics text.
  var rows = document.querySelectorAll('.chart-row, .llm-pair, .llm-pair-lb');
  var states = [];
  rows.forEach(function (row) {
    var tagged = row.querySelectorAll('[data-vk]');
    var anyVisible = false;
    tagged.forEach(function (c) { if (c.offsetParent !== null) anyVisible = true; });
    states.push({ row: row, collapse: tagged.length > 0 && !anyVisible });
  });
  states.forEach(function (s) { s.row.style.display = s.collapse ? 'none' : ''; });
}

function saveView() {
  try { localStorage.setItem('loadgraph-view', JSON.stringify(viewState)); }
  catch (e) { /* private mode: the menu still works until the reload */ }
}

function buildViewMenu() {
  var panel = document.getElementById('viewPanel');
  var html = '', group = '';
  VIEW_KEYS.forEach(function (e) {
    if (e[0] !== group) { group = e[0]; html += '<div class="vg">' + e[0] + '</div>'; }
    html += '<label><input type="checkbox" data-vk="' + e[1] + '"' +
            (viewOn(e[1]) ? ' checked' : '') + '> ' + e[2] + '</label>';
  });
  panel.innerHTML = html;
  panel.querySelectorAll('input').forEach(function (cb) {
    cb.addEventListener('change', function () {
      viewState[cb.getAttribute('data-vk')] = cb.checked;
      saveView();
      applyView();
      // Hiding a row changes what the equal-height solve has to share, so the
      // layout is recomputed and the curves redrawn right away.
      updateFlex();
      redrawAll();
    });
  });
}
)";
// Split again at a line boundary: MSVC rejects a single raw string over ~16 KB
// (C2026), and the view menu pushed this chunk past the limit.  The join in
// GetHtmlBody() makes the chunks one script again.
static const char* kHtmlPageBody2b = R"(

// Rolling chart. draw() is now exposed AND a ResizeObserver is attached per
// canvas, so the drawing buffer tracks the CSS box on any layout change
// (window resize, CPU-Power row appearing, GPU count changing, etc).
// autoScale: with true the top of the Y axis follows the buffer instead of a
// fixed bound, exactly like GraphPanel's Auto mode on the GUI (buffer maximum
// plus 10% head, floored at 1). The tokens/s scale is unknown ahead of time -
// a 0.2 t/s CPU model and a 300 t/s small model must both fill the strip.
function makeChart(id, color, yMax, autoScale) {
    const defYmax = yMax || 100;
    const data = [];
    var curYmax = defYmax;
    var observer = null;
    var observedEl = null;

    function draw() {
        const c = document.getElementById(id);
        if (!c || !c.parentElement) return;
        // clientWidth/clientHeight reflect the flex-allocated CSS size.
        // Guard against zero-size during the first tick before layout.
        const cw = c.clientWidth  * 2 || 400;
        const ch = c.clientHeight * 2 || 80;
        if (c.width  !== cw) c.width  = cw;
        if (c.height !== ch) c.height = ch;
        const ctx = c.getContext('2d');
        const W = c.width, H = c.height;
        // A zero or non-finite scale would turn every coordinate into NaN or
        // Infinity, and one non-finite point invalidates the whole path, so
        // the chart would render as empty instead of scaled.
        var top = curYmax;
        if (autoScale) {
            var mx = 0;
            for (let i = 0; i < data.length; i++) if (data[i] > mx) mx = data[i];
            top = (mx > 1.0) ? mx * 1.1 : 1.0;
            // Write the computed scale back: the getter then reports what the
            // canvas really shows instead of the constructor's placeholder.
            curYmax = top;
        }
        const ymax = (top > 0 && isFinite(top)) ? top : 100;
        ctx.clearRect(0, 0, W, H);
        // Grid lines.
        ctx.strokeStyle = 'rgba(255,255,255,0.07)'; ctx.lineWidth = 1;
        for (let y = 0; y <= 4; y++) {
            const yy = H - (y / 4) * H;
            ctx.beginPath(); ctx.moveTo(0, yy); ctx.lineTo(W, yy); ctx.stroke();
        }
        if (data.length < 2) return;
        const step = W / (MAX_P - 1);
        // Filled area.
        ctx.beginPath(); ctx.moveTo(0, H);
        for (let i = 0; i < data.length; i++)
            ctx.lineTo(i * step, H - (data[i] / ymax) * H);
        ctx.lineTo((data.length - 1) * step, H); ctx.closePath();
        const grad = ctx.createLinearGradient(0, 0, 0, H);
        grad.addColorStop(0, color + 'cc'); grad.addColorStop(1, color + '22');
        ctx.fillStyle = grad; ctx.fill();
        // Line.
        ctx.beginPath();
        for (let i = 0; i < data.length; i++) {
            const x = i * step, y = H - (data[i] / ymax) * H;
            i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
        }
        ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.stroke();
    }

    // The GPU-section DOM is rebuilt every second; re-observe only when
    // the underlying <canvas> element is actually replaced.
    function attach() {
        const c = document.getElementById(id);
        if (!c || c === observedEl) return;
        if (observer) observer.disconnect();
        observer = new ResizeObserver(function() { draw(); });
        observer.observe(c);
        observedEl = c;
    }

    return {
        get ymax() { return curYmax; },
        set ymax(v) { if (autoScale) return; var x = Number(v); if (isFinite(x)) curYmax = Math.max(curYmax, x); },
        get color() { return color; },
        set color(v) { color = v; draw(); },
        push(v) {
            // Metrics are sanitized server-side, but a missing field would
            // arrive as undefined/NaN and poison the curve with NaN points.
            var x = Number(v);
            if (!isFinite(x)) x = 0;
            data.push(Math.max(0, x));
            if (data.length > MAX_P) data.shift();
            attach();
            draw();
        },
        draw: draw
    };
}

// -- Charts ----------------------------------------------------------------
let cpuChart      = makeChart('cpuChart',       C.cpuLoad,   100);
let ramChart      = makeChart('ramChart',       C.ram,       128);
let tempChart     = makeChart('tempChart',      C.cpuTemp,   100);
let powerChart    = null;
let freqChart     = null;
let fanChart      = null;
let totalPowerChart = null;
let llmGpuChart   = null;   // summed LLM-process GPU % (fixed-height strip)
let llmTokChart   = null;   // summed generated tokens/s (fixed-height strip)
// Window of the samples in which at least one server generated, one entry per
// updateLlm call, oldest first. Its mean is what the strip label shows
// ("Tokens/s <current> avg <mean>"). The window is counted in generating
// samples, so LLM_TOK_WINDOW_SAMPLES entries are five minutes of generation: it
// slides one sample at a time, and an idle period neither adds nor drops
// anything - the label keeps the last working average across a pause. Same rule
// as the per-server "avg" of the rows, which the monitor itself computes (and
// sends as avg_tok_s).
let llmTokWin = [];
const LLM_TOK_WINDOW_SAMPLES = 300;
let llmCardHtml   = null;   // last HTML updateLlm() wrote into the card
let llmStripColors = false; // label palette custom properties applied once

const gpuCharts  = {};
// Unit of each GPU fan chart ('rpm' or 'pct'), remembered between ticks so a
// chart never mixes RPM and percentage points when a driver starts reporting
// both later; a unit change recreates the chart instead.
const gpuFanUnit = {};

// -- Helpers ---------------------------------------------------------------
// HTML text escaping. Quotes are escaped too: esc() output also lands inside
// unquoted-adjacent attribute-building strings (id="..."), so a name with a
// quote would break out of it.
function esc(s)  { return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;')
                                   .replace(/"/g,'&quot;').replace(/'/g,'&#39;'); }
// Only a literal #rrggbb may become a CSS color. Colors come from loadgraph.cfg
// through server-side substitution; anything else (a hand-crafted /api reply or
// a corrupted config) would otherwise be injected into style attributes.
function safeColor(c) { return (/^#[0-9a-fA-F]{6}$/.test(c)) ? c : '#76b900'; }
function tempColor(t) { return safeColor(t > 80 ? '#ff0000' : C.cpuTemp); }

// Uptime text, mirroring MainFrame::FormatUptime on the GUI side: sub-minute
// uptimes render as "N s"; longer ones as zero-padded groups with leading
// zero groups dropped, ":" inside the date/time groups and a space between
// them (a grabbed day reads "1 02:03:04").
function pad2(n) { return (n < 10 ? '0' : '') + n; }
function fmtUptime(ms) {
  if (!(ms >= 0) || !isFinite(ms)) return '';
  var s = Math.floor(ms / 1000);
  var yy = Math.floor(s / 31536000); s %= 31536000;
  var mo = Math.floor(s / 2592000);  s %= 2592000;
  var dd = Math.floor(s / 86400);    s %= 86400;
  var hh = Math.floor(s / 3600);     s %= 3600;
  var mi = Math.floor(s / 60);
  var ss = s % 60;
  if (yy === 0 && mo === 0 && dd === 0 && hh === 0 && mi === 0) return ss + ' s';
  var groups = [[yy, mo, dd], [hh, mi, ss]];
  var out = '', started = false;
  for (var g = 0; g < 2; g++) {
    for (var i = 0; i < 3; i++) {
      var v = groups[g][i];
      if (!started && v === 0) continue;
      started = true;
      if (out !== '') out += (i === 0 && g === 1) ? ' ' : ':';
      out += pad2(v);
    }
  }
  return out === '' ? '00:00:00 00:00:00' : out;
}
// Upper bound of a fan chart in RPM: the maximum reported by the card rounded
// up to 500 RPM, otherwise the shared 0..3000 scale used by the CPU fan chart
// (NVIDIA NVML and NVAPI report no RPM maximum at all).
function fanYMax(maxRpm) { return (maxRpm > 0) ? Math.ceil(maxRpm / 500) * 500 : 3000; }

// -- CPU section update ----------------------------------------------------
function updateCpu(d) {
  document.getElementById('cpuName').textContent = d.cpu_name || '';
  document.getElementById('uptimeVal').textContent =
      d.uptime_ms ? 'Uptime: ' + fmtUptime(d.uptime_ms) : '';
  document.getElementById('cpuLoadVal').textContent = d.cpu_load.toFixed(1) + '%';
  cpuChart.push(d.cpu_load);

  // RAM - yMax grows with total RAM so the chart is always proportional.
  var ramGb = d.ram_used_bytes / (1024*1024*1024);
  var totGb = d.ram_total_bytes   / (1024*1024*1024);
  document.getElementById('ramUsedVal').textContent = ramGb.toFixed(1) + ' GB';
  ramChart.push(ramGb);
  ramChart.ymax = Math.max(totGb, ramChart.ymax || totGb);

  // CPU Freq - row shown once a reading exists; auto-scaled, because the clock
  // moves over the whole range of the silicon and a fixed scale would clip it.
  // Data visibility and view visibility are separate gates: the update
  // functions record what the data allows in dataset.dataOk, and applyView()
  // combines it with the View menu state into the real display.  Writing
  // style.display here as well would let the two gates fight every tick.
  var fqRow = document.getElementById('cpuFreqRow');
  if (d.cpu_freq_mhz >= 0) {
    fqRow.dataset.dataOk = '1';
    if (!freqChart) freqChart = makeChart('freqChart', C.cpuFreq, 0, true);
    document.getElementById('cpuFreqVal').textContent =
        d.cpu_freq_mhz.toFixed(0) + ' MHz';
    freqChart.push(d.cpu_freq_mhz);
  } else {
    fqRow.dataset.dataOk = '0';
  }

  // CPU Power - row shown whenever TDP is known OR a real power reading exists.
  var ppRow = document.getElementById('cpuPowerRow');
  if (d.tdp_watts > 0 || d.cpu_power > 0) {
    ppRow.dataset.dataOk = '1';
    var pYmax = Math.max(250, (d.tdp_watts > 0 ? d.tdp_watts : 300) * 1.1);
    if (!powerChart) {
      powerChart = makeChart('powerChart', C.cpuPower, pYmax);
    } else {
      powerChart.ymax = pYmax;
    }
    if (d.cpu_power > 0) {
      document.getElementById('cpuPowerVal').textContent = d.cpu_power.toFixed(1) + ' W';
      powerChart.push(d.cpu_power);
    } else {
      document.getElementById('cpuPowerVal').textContent = 'N/A';
    }
  } else {
    ppRow.dataset.dataOk = '0';
  }

  // Total Power - CPU + RAM + all GPUs with valid power readings.
  var totalW = 0;
  if (d.cpu_power > 0) totalW += d.cpu_power;
  if (d.gpus && d.gpus.length > 0) {
    for (var gi = 0; gi < d.gpus.length; gi++) {
      if (d.gpus[gi].power_watts > 0) totalW += d.gpus[gi].power_watts;
    }
  }
  var tpSec = document.getElementById('totalPowerSection');
  if (totalW > 0) {
    tpSec.dataset.dataOk = '1';
    if (!totalPowerChart) totalPowerChart = makeChart('totalPowerChart', C.totalPower, 1000);
    document.getElementById('totalPowerVal').textContent = totalW.toFixed(1) + ' W';
    totalPowerChart.push(totalW);
  } else {
    tpSec.dataset.dataOk = '0';
  }

  // CPU Temp.
  var tcEl = document.getElementById('cpuTempVal');
  if (d.cpu_temp >= 0) {
    var tc = tempColor(d.cpu_temp);
    tcEl.innerHTML = '<span style="color:'+tc+'">'+d.cpu_temp.toFixed(0)+' C</span>';
    tempChart.push(d.cpu_temp);
    tempChart.color = tc;
  } else { tcEl.textContent = 'N/A'; }

  // CPU Fan.
  if (d.fan_rpm > 0) {
    document.getElementById('fanCell').dataset.dataOk = '1';
    if (!fanChart) fanChart = makeChart('fanChart', C.gpuFan, 3000);
    document.getElementById('fanVal').textContent = d.fan_rpm + ' RPM';
    fanChart.push(d.fan_rpm);
  } else {
    document.getElementById('fanCell').dataset.dataOk = '0';
  }
}

// -- GPU sections - preserve DOM, update in place --------------------------
// Title text for one GPU row: GPU N plus the model name, and for NVIDIA
// cards also the CUDA device index suffix CUDA<k> (the numbering LM Studio /
// llama.cpp uses); absent when the card has no CUDA index.
function gpuLabel(i, g) {
  var s = 'GPU ' + i + ': ' + esc(g.name || '');
  if (g.cuda_index !== undefined && g.cuda_index >= 0) s += ' (CUDA' + g.cuda_index + ')';
  return s;
}

function getOrCreateGpuSec(i, labelHtml) {
  var div = document.getElementById('gpusec'+i);
  if (div) return div;
  div = document.createElement('div');
  div.className = 'gpu-section';
  div.id = 'gpusec'+i;
  div.innerHTML = '<div class="gpu-title">' + labelHtml + '</div>';
  document.getElementById('gpuSections').appendChild(div);
  return div;
}

function clearChartsFrom(sec) {
  var rows = sec.querySelectorAll('.chart-row, .full-row');
  rows.forEach(function(r) { r.remove(); });
}

// Forget the cached chart objects of one GPU card: they hold the curve of a
// card that is gone, and a card index reused by a different adapter must not
// inherit it. The key names match the ids built by addSideBySide/addFullRow.
function dropGpuCharts(i) {
  ['Load','Temp','Vram','Fan','Freq','MemFreq','Pow'].forEach(function(s) { delete gpuCharts['gpu'+i+s+'Chart']; });
  delete gpuFanUnit[i];
}

function updateGpu(d) {
  var gpuDiv = document.getElementById('gpuSections');
  var existing = {};
  gpuDiv.querySelectorAll('.gpu-section').forEach(function(el) {
    var m = el.id.match(/^gpusec(\d+)$/);
    if (m) existing[parseInt(m[1])] = el;
  });

  if (!d.gpus || d.gpus.length === 0) {
    Object.keys(existing).forEach(function(idx) { dropGpuCharts(parseInt(idx, 10)); });
    gpuDiv.innerHTML = '';
    return;
  }

  for (var i = 0; i < d.gpus.length; i++) {
    var g   = d.gpus[i];
    var sec  = existing[i] || getOrCreateGpuSec(i, gpuLabel(i, g));

    // Keep title, rebuild chart rows.
    var title = sec.querySelector('.gpu-title');
    clearChartsFrom(sec);
    sec.appendChild(title);

    // The optional vk keys tag the cell/row with the View menu entry that can
    // hide it; applyView() reads data-vk off every element.
    function addSideBySide(lLabel, lValId, lCanvas, rLabel, rValId, rCanvas,
                           lVk, rVk) {
      var row = document.createElement('div');
      row.className = 'chart-row';
      row.innerHTML =
        '<div class="chart-cell"'+(lVk?' data-vk="'+lVk+'"':'')+'><div class="val-row">'+esc(lLabel)+' <span class="val-val" id="'+lValId+'">--</span></div>' +
       '<canvas id="'+lCanvas+'" class="chart"></canvas></div>' +
      '<div class="chart-cell"'+(rVk?' data-vk="'+rVk+'"':'')+'><div class="val-row">'+esc(rLabel)+' <span class="val-val" id="'+rValId+'">--</span></div>' +
       '<canvas id="'+rCanvas+'" class="chart"></canvas></div>';
      sec.appendChild(row);
    }
    function addFullRow(fLabel, fValId, fCanvas, fVk) {
      var row = document.createElement('div');
      row.className = 'full-row';
      if (fVk) row.setAttribute('data-vk', fVk);
      row.innerHTML = '<div class="val-row">'+esc(fLabel)+' <span class="val-val" id="'+fValId+'">--</span></div>' +
                      '<canvas id="'+fCanvas+'" class="chart"></canvas>';
      sec.appendChild(row);
    }
)";
// Third chunk: MSVC rejects a single raw string over ~16 KB (C2026), so the
// page script is kept in several literals and joined once in GetHtmlBody().
// The split is only at a line boundary, the resulting text is byte-identical.
static const char* kHtmlPageBody3 = R"(

    // Row 1: Load | Temp.
    addSideBySide('Load','gpu'+i+'LoadVal','gpu'+i+'LoadChart',
                  'Temp', 'gpu'+i+'TempVal','gpu'+i+'TempChart',
                  'gpu_load', 'gpu_temp');
    // load_percent < 0 means the driver does not report the utilization of this
    // card: no chart, and the value reads N/A instead of "-1.0%".
    var lvEl = document.getElementById('gpu'+i+'LoadVal');
    if (g.load_percent >= 0) {
      var lcKey = 'gpu'+i+'LoadChart';
      if (!gpuCharts[lcKey]) gpuCharts[lcKey] = makeChart(lcKey, C.gpuLoad, 100);
      lvEl.textContent = g.load_percent.toFixed(1)+'%';
      gpuCharts[lcKey].push(g.load_percent);
    } else { lvEl.textContent = 'N/A'; }

    var tvEl = document.getElementById('gpu'+i+'TempVal');
    if (g.temperature >= 0) {
      var gtc = tempColor(g.temperature);
      tvEl.innerHTML = '<span style="color:'+gtc+'">'+g.temperature.toFixed(0)+' C</span>';
      var tcKey = 'gpu'+i+'TempChart';
      if (!gpuCharts[tcKey]) gpuCharts[tcKey] = makeChart(tcKey, C.gpuTemp, 100);
      gpuCharts[tcKey].push(g.temperature);
      gpuCharts[tcKey].color = gtc;
    } else { tvEl.textContent = 'N/A'; }

    // Row 2: VRAM | Fan.
    addSideBySide('VRAM','gpu'+i+'VramVal','gpu'+i+'VramChart',
                  'Fan',  'gpu'+i+'FanVal', 'gpu'+i+'FanChart',
                  'gpu_vram', 'gpu_fan');
    var vKey = 'gpu'+i+'VramChart';
    if (g.vram_total_bytes > 0) {
      var vGb = g.vram_used_bytes / (1024*1024*1024);
      var vtGb = g.vram_total_bytes / (1024*1024*1024);
      document.getElementById('gpu'+i+'VramVal').textContent = vGb.toFixed(1)+' GB';
      if (!gpuCharts[vKey]) gpuCharts[vKey] = makeChart(vKey, C.gpuVram, vtGb);
      gpuCharts[vKey].push(vGb);
      gpuCharts[vKey].ymax = Math.max(vtGb, gpuCharts[vKey].ymax || vtGb);
    } else { document.getElementById('gpu'+i+'VramVal').textContent = 'N/A'; }

    var fvEl = document.getElementById('gpu'+i+'FanVal');
    var fKey = 'gpu'+i+'FanChart';
    // RPM first, like in the GUI; the percentage is used only when the driver
    // never reports RPM. Stopping a fan (RPM 0) keeps the chart, it does not
    // turn the cell into N/A.
    var fUnit = (g.fan_rpm >= 0) ? 'rpm' : ((g.fan_percent >= 0) ? 'pct' : '');
    if (gpuFanUnit[i] && gpuFanUnit[i] !== fUnit) delete gpuCharts[fKey];
    gpuFanUnit[i] = fUnit;
    if (fUnit === 'rpm') {
      fvEl.textContent = g.fan_rpm + ' RPM';
      if (!gpuCharts[fKey]) gpuCharts[fKey] = makeChart(fKey, C.gpuFan, fanYMax(g.fan_max_rpm));
      gpuCharts[fKey].push(g.fan_rpm);
    } else if (fUnit === 'pct') {
      fvEl.textContent = g.fan_percent.toFixed(0) + '%';
      if (!gpuCharts[fKey]) gpuCharts[fKey] = makeChart(fKey, C.gpuFan, 100);
      gpuCharts[fKey].push(g.fan_percent);
    } else { fvEl.textContent = 'N/A'; }

    // Row 2b: Freq | Mem Freq - core and VRAM clock in MHz, the row between
    // VRAM|Fan and Power, mirroring the GUI. Fixed scale from the card's
    // maximum clock when the driver reports one (gpu_freq_max_mhz /
    // vram_freq_max_mhz), so an idle flatline sits near the bottom instead of
    // defining the whole axis; without a maximum the chart auto-scales (the
    // fourth argument) rather than inventing a range.
    if (g.gpu_freq_mhz >= 0 || g.vram_freq_mhz >= 0) {
      addSideBySide('Freq','gpu'+i+'FreqVal','gpu'+i+'FreqChart',
                    'Mem Freq','gpu'+i+'MemFreqVal','gpu'+i+'MemFreqChart',
                    'gpu_freq', 'gpu_memfreq');
      if (g.gpu_freq_mhz >= 0) {
        var frKey = 'gpu'+i+'FreqChart';
        if (!gpuCharts[frKey]) gpuCharts[frKey] = g.gpu_freq_max_mhz > 0
          ? makeChart(frKey, C.gpuFreq, Math.ceil(g.gpu_freq_max_mhz * 1.1))
          : makeChart(frKey, C.gpuFreq, 0, true);
        document.getElementById('gpu'+i+'FreqVal').textContent = g.gpu_freq_mhz.toFixed(0)+' MHz';
        gpuCharts[frKey].push(g.gpu_freq_mhz);
      } else { document.getElementById('gpu'+i+'FreqVal').textContent = 'N/A'; }
      if (g.vram_freq_mhz >= 0) {
        var mrKey = 'gpu'+i+'MemFreqChart';
        if (!gpuCharts[mrKey]) gpuCharts[mrKey] = g.vram_freq_max_mhz > 0
          ? makeChart(mrKey, C.gpuMemFreq, Math.ceil(g.vram_freq_max_mhz * 1.1))
          : makeChart(mrKey, C.gpuMemFreq, 0, true);
        document.getElementById('gpu'+i+'MemFreqVal').textContent = g.vram_freq_mhz.toFixed(0)+' MHz';
        gpuCharts[mrKey].push(g.vram_freq_mhz);
      } else { document.getElementById('gpu'+i+'MemFreqVal').textContent = 'N/A'; }
    }

    // Row 3: Power (full width). Show row when power reading or limit exists.
    if (g.power_watts > 0) {
      addFullRow('Power','gpu'+i+'PowVal','gpu'+i+'PowChart', 'gpu_power');
      var pKey = 'gpu'+i+'PowChart';
      if (!gpuCharts[pKey]) gpuCharts[pKey] = makeChart(pKey, C.gpuPower, Math.max(250, 400*1.1));
      document.getElementById('gpu'+i+'PowVal').textContent = g.power_watts.toFixed(1)+' W';
      gpuCharts[pKey].push(g.power_watts);
    }
  }

  // Fewer GPUs than the previous frame (adapter disabled or unplugged): the
  // cards left in the DOM would keep their last frame forever.
  Object.keys(existing).forEach(function(idx) {
    var n = parseInt(idx, 10);
    if (n < d.gpus.length) return;
    dropGpuCharts(n);
    existing[n].remove();
  });
}

// -- LLM section - local inference servers (tokens/s) ---------------------
// Text card plus two fixed-height strips: generated tokens/s summed over the
// servers that expose a rate, and their merged GPU load. llama.cpp with
// --metrics gives real tok/s gauges; Ollama and LM Studio report the loaded
// model but no rate, which shows as N/A rather than an invented number.
// Token counts in the vendor's notation: "524k" for 524288, "512" for a small
// window. 1k = 1024 tokens, which is how Strata's own monitor prints it.
function fmtTok(n) {
  if (n < 0) return '?';
  if (n < 1024) return String(n);
  return Math.round(n / 1024) + 'k';
}

// One metric cell of the LLM card: label, optional emphasized value, separated
// from the neighbour by " | " - the same shape (and the same order) as the
// statistics line in the GUI window.
function cell(label, val, unit) {
  var s = '<span class="llm-metric">' + label;
  if (val !== null) s += ' <b>' + val + '</b>';
  if (unit) s += ' ' + unit;
  return s + '</span>';
}

function llmRow(s) {
  var parts = [];
  parts.push('<span class="llm-name">' + esc(s.kind) + ' @' + s.port + '</span>');
  if (s.model) {
      var mo = esc(s.model);
      // "+N more" stays inside the model cell: it says how many models the
      // server has loaded, not which model it is.
      if (s.model_count > 1) mo += ' +' + (s.model_count - 1) + ' more';
      parts.push('<span class="llm-model">' + mo + '</span>');
  } else if ((s.kind === 'unsloth' || s.kind === 'lmstudio') && s.model_count === 0) {
      // The vendor answers on its UI port after it stops the engine, and its
      // model list says nothing is loaded. Naming that is the honest row: the
      // "gen N/A" cell next to it has no rate because there is no model.
      parts.push('<span class="llm-model">model unloaded</span>');
  }
  if (s.ctx >= 0) {
      // Compact "used/total", no percent: it is the quotient of the two printed
      // numbers. 1k = 1024 tokens, the notation the vendors' screens use.
      parts.push(cell('ctx', (s.ctx_used >= 0)
                            ? fmtTok(s.ctx_used) + '/' + fmtTok(s.ctx)
                            : fmtTok(s.ctx), null));
  }
  if (s.slots_total >= 0)
      // Some servers name the slot count without saying how many are busy
      // (LM Studio): the busy side shows "?" instead of a made-up 0.
      parts.push(cell('slots', (s.slots_busy >= 0 ? s.slots_busy : '?') +
                                '/' + s.slots_total, null));
  if (s.gen_tok_s >= 0) {
      // "gen <current>, avg <mean> t/s" - the average is computed by the monitor
      // for this server alone, over its generating samples inside a sliding
      // window (the same rule the Tokens/s label uses), and appears from the
      // second sample of that window on, so a single sample is not shown as a
      // trend. Same shape and same number as the GUI line and the TTY line.
      var hasAvg = (s.avg_samples >= 2 && s.avg_tok_s >= 0);
      var avgNum = hasAvg ? s.avg_tok_s.toFixed(1) : '';
      // A busy server that has not measured a completion yet legitimately
      // reports 0 throughput - say what is happening instead of "0.0 t/s".
      if (s.gen_tok_s === 0 && s.generating)
          parts.push(hasAvg ? cell('gen measuring, avg', avgNum, 't/s')
                            : cell('gen measuring', null, null));
      else
          parts.push(cell('gen', s.gen_tok_s.toFixed(1) +
                          (hasAvg ? ', avg ' + avgNum : ''), 't/s'));
  } else {
      parts.push(cell('gen N/A' +
                      (s.kind === 'llama-server' ? ' (needs --metrics)' : ''),
                      null, null));
  }
  if (s.prompt_tok_s > 0)
      parts.push(cell('prompt', s.prompt_tok_s.toFixed(0), 't/s'));
  else if (s.prompt_tok_s === 0)
      parts.push(cell('prompt idle', null, null));
  if (s.gpu_percent >= 0)
      parts.push(cell('GPU', s.gpu_percent.toFixed(0), '%'));
  if (s.vram_bytes >= 0)
      parts.push(cell('VRAM', (s.vram_bytes / (1024*1024*1024)).toFixed(1), 'GB'));
  // The separator lives in CSS (.llm-row .llm-metric + .llm-metric), so the
  // cached card markup comparison in updateLlm() never has to care about it.
  return '<div class="llm-row" data-vk="llm_text">' + parts.join('') + '</div>';
}

function updateLlm(d) {
  var sec = document.getElementById('llmSection');
  if (!sec) return;
  var arr = d.llm || [];
  if (arr.length === 0) {
      sec.style.display = 'none';
      if (llmCardHtml !== '') { llmCardHtml = ''; sec.innerHTML = ''; }
      return;
  }
  // Explicit 'flex': the stylesheet hides #llmSection via display:none, so
  // clearing the inline value ('') would keep the CSS rule in effect.
  sec.style.display = 'flex';

  // LLM GPU strip: merge the servers' per-adapter maps and read the busiest
  // adapter, so the value stays on the 0..100 scale (a flat per-row sum of
  // gpu_percent would show 280% when two servers work on different GPUs).
  // The same loop also sums generated tokens/s for the tokens strip: a server
  // that exposes no rate (gen_tok_s < 0) contributes nothing rather than a
  // false zero, mirroring MainFrame::OnTimer on the GUI side.
  var gpuAd = {}, gpuFlat = -1, hasAd = false;
  var tokSum = 0, anyRate = false;
  for (var i = 0; i < arr.length; i++) {
      var ad = arr[i].gpu_ad;
      if (ad) {
          hasAd = true;
          for (var k in ad) if (Object.prototype.hasOwnProperty.call(ad, k))
              gpuAd[k] = (gpuAd[k] || 0) + ad[k];
      }
      // The row label prints gpu_percent, so the strip must never sit below it:
      // a server can carry a per-adapter map that is empty or not resolved yet.
      // The fallback keeps the maximum of the rows rather than their sum, which
      // is what holds the strip inside its 0..100 scale (the same rule the GUI
      // chart follows).
      if (arr[i].gpu_percent >= 0) {
          if (gpuFlat < 0) gpuFlat = 0;
          if (arr[i].gpu_percent > gpuFlat) gpuFlat = arr[i].gpu_percent;
      }
      if (arr[i].gen_tok_s >= 0) {
          tokSum += arr[i].gen_tok_s; anyRate = true;
      }
  }
  // One sample of the strip's average per updateLlm call, and only when some
  // server actually generated: a mean over idle samples is a duty cycle, not a
  // speed. The window keeps the most recent LLM_TOK_WINDOW_SAMPLES such samples
  // (five minutes of generation) and slides one sample at a time, so the label
  // describes the model generating now; a pause leaves it untouched. The curve
  // keeps the idle samples so idle stays visible.
  if (anyRate && tokSum > 0) llmTokWin.push(tokSum);
  while (llmTokWin.length > LLM_TOK_WINDOW_SAMPLES) llmTokWin.shift();
  var llmTokWinAvg = 0;
  if (llmTokWin.length >= 2) {
      var wsum = 0;
      for (var w = 0; w < llmTokWin.length; w++) wsum += llmTokWin[w];
      llmTokWinAvg = wsum / llmTokWin.length;
  }
  var gpuSum = gpuFlat;
  if (hasAd)
      for (var k in gpuAd) if (Object.prototype.hasOwnProperty.call(gpuAd, k))
          if (gpuAd[k] > gpuSum) gpuSum = gpuAd[k];

  var html = '';
  for (var i = 0; i < arr.length; i++) html += llmRow(arr[i]);
  // Two strips in one row, ordered like the GUI stacks them: Tokens/s, then
  // LLM GPU. Each strip gets its own label cell above it (same split, same
  // gap) and the label text is painted in the color of its curve.
  // Parity with the GUI chart: once some server has reported a rate, the strip
  // stays and tracks idle (0 t/s) afterwards instead of blinking out between
  // two generations. Before that first rate there is nothing honest to plot.
  var showTok = anyRate || llmTokChart !== null;
  var readouts = [];
  if (showTok)
      readouts.push('<div class="val-row" data-vk="llm"><span class="lb-tok">Tokens/s</span>' +
                    ' <span class="val-val">' + tokSum.toFixed(1) +
                    (llmTokWin.length >= 2 ? ' avg ' + llmTokWinAvg.toFixed(1) : '') +
                    '</span></div>');
  if (gpuSum >= 0)
      readouts.push('<div class="val-row" data-vk="llm_gpu"><span class="lb-gpu">LLM GPU</span>' +
                    ' <span class="val-val">' + gpuSum.toFixed(0) + '%</span></div>');
  if (readouts.length > 0)
      html += '<div class="llm-pair-lb">' + readouts.join('') + '</div>';
  if (showTok || gpuSum >= 0) {
      html += '<div class="llm-pair">';
      if (showTok)     html += '<canvas id="llmTokChart" class="chart" data-vk="llm"></canvas>';
      if (gpuSum >= 0) html += '<canvas id="llmGpuChart" class="chart" data-vk="llm_gpu"></canvas>';
      html += '</div>';
  }
  // Palette of the two labels, once: written as custom properties on the
  // section element, invisible to its innerHTML, so the rebuild check below
  // stays exact.
  if (!llmStripColors) {
      llmStripColors = true;
      sec.style.setProperty('--c-llm-strip', safeColor(C.llm));
      sec.style.setProperty('--c-gpu-strip', safeColor(C.gpuLoad));
  }

  // Only touch the DOM when the rendered content actually changed - rewriting
  // every second would make selected text impossible to copy. The test runs
  // against the string written last time, NOT against sec.innerHTML: draw()
  // gives every canvas width/height attributes, so the serialized DOM never
  // equals the generated markup and an innerHTML comparison rebuilt the card
  // on every single tick. A rewrite also replaces the canvas; makeChart
  // re-attaches to the new element on the next push and redraws the full
  // history, so nothing is lost.
  if (llmCardHtml !== html) { llmCardHtml = html; sec.innerHTML = html; }

  if (anyRate) {
      if (!llmTokChart) llmTokChart = makeChart('llmTokChart', C.llm, 100, true);
      llmTokChart.push(tokSum);
  } else if (llmTokChart) {
      // Servers are listed but none reports a rate (no --metrics, or the
      // vendor exposes none): the strip keeps tracking idle, as the GUI chart
      // does, so the curve ends instead of freezing at its last value.
      llmTokChart.push(0);
  }
  if (gpuSum >= 0) {
      if (!llmGpuChart) llmGpuChart = makeChart('llmGpuChart', C.gpuLoad, 100);
      llmGpuChart.push(gpuSum);
  }
}

)";
// Fourth chunk: the layout solver and the refresh loop. Split off for the same
// reason as the others - MSVC rejects a single raw string over ~16 KB (C2026).
// The break is at a line boundary, so the concatenated page is byte-identical.
static const char* kHtmlPageBody4 = R"(
// -- Exact layout: every chart gets the SAME pixel height. The free height of
// .content is described by  F = sum(rows_i*(label+H) + overhead_i) + gaps,
// where overhead_i is what a section spends on everything that is not a chart
// (padding, GPU title strip, inner row gaps) and the LLM section's fixed part
// (its text card and the pair label row) counts as one more overhead; its pair
// row then claims H alone, without a label of its own. Solving this for H and
// writing the result as an explicit flex-basis makes all charts identical.
// Plain proportional flex-grow cannot do it: it scales the fixed overheads
// too, so sections with fewer rows (CPU, Total Power) got taller charts than
// GPUs.
function cssNum(v) {                 // "8px" -> 8, anything else -> 0
    var n = parseFloat(v);
    return isFinite(n) ? n : 0;
}

// Geometry of one section: number of visible chart rows and the height it
// spends on non-chart content. offsetParent is null for hidden rows/sections.
function blockInfo(sec) {
    void sec.offsetHeight;                        // force layout
    var cs = getComputedStyle(sec);
    var pad = cssNum(cs.paddingTop) + cssNum(cs.paddingBottom);
    var gap = cssNum(cs.rowGap);
    var rows = 0, items = 0;
    sec.querySelectorAll(':scope > .chart-row, :scope > .full-row').forEach(function(r) {
        if (r.offsetParent === null) return;
        rows++; items++;
    });
    var t = sec.querySelector(':scope > .gpu-title');
    var titleH = (t && t.offsetHeight > 0) ? t.offsetHeight : 0;
    if (titleH > 0) items++;
    var oh = pad + titleH + (items > 1 ? (items - 1) * gap : 0);
    return { rows: rows, oh: oh };
}

// A group is one direct child of .content (CPU section, GPU container, Total
// Power section). GPU container holds several cards, so it is a group of parts
// whose heights must add up to the group height plus the gaps between them.
function groupOf(el) {
    var info = blockInfo(el);
    return el && info.rows > 0 ? { el: el, rows: info.rows, oh: info.oh, parts: [] } : null;
}

function updateFlex() {
    var content = document.querySelector('.content');
    if (!content) return;
    void content.offsetHeight;
    var F = content.clientHeight;         // free space, independent of children
    if (F <= 0) return;                   // layout not ready (page just loaded)

    var valH = 18;                        // .val-row fixed height
    var v = document.querySelector('#cpuSection .val-row');
    if (v && v.offsetHeight > 0) valH = v.offsetHeight;

    var groups = [];

    var g = groupOf(document.getElementById('cpuSection'));
    if (g) groups.push(g);

    var gpuDiv = document.getElementById('gpuSections');
    if (gpuDiv && gpuDiv.offsetParent !== null) {
        var parts = [];
        gpuDiv.querySelectorAll(':scope > .gpu-section').forEach(function(gs) {
            var gi = blockInfo(gs);
            if (gi.rows > 0) parts.push({ el: gs, rows: gi.rows, oh: gi.oh });
        });
        if (parts.length > 0) {
            var ggap = cssNum(getComputedStyle(gpuDiv).rowGap) * (parts.length - 1);
            var rows = 0, oh = ggap;
            parts.forEach(function(p) { rows += p.rows; oh += p.oh; });
            groups.push({ el: gpuDiv, rows: rows, oh: oh, parts: parts });
        }
    }

    g = groupOf(document.getElementById('totalPowerSection'));
    if (g) groups.push(g);

    var totalRows = 0, fixed = 0;
    groups.forEach(function(gr) { totalRows += gr.rows; fixed += gr.oh; });
    fixed += cssNum(getComputedStyle(content).rowGap) * Math.max(0, groups.length - 1);

    // The LLM card: its text rows and the label line are fixed overhead, but
    // its strip row is a chart row like any other. Counting it here is what
    // makes the tokens/s and GPU strips end up the same pixel height as the
    // CPU and GPU charts instead of the fixed 44 px the CSS only uses before
    // the first solve.
    var llmSec = document.getElementById('llmSection');
    var llmPair = null;
    if (llmSec && llmSec.offsetParent !== null) {
        llmPair = llmSec.querySelector('.llm-pair');
        // applyView() collapses the pair when both of its strips are hidden; a
        // collapsed pair claims no chart row, so it must drop out of the solve
        // instead of reserving an empty strip of height H.
        if (llmPair && llmPair.offsetParent === null) llmPair = null;
        // fixedPart is offsetHeight minus the pair, so it already contains the
        // pair's label row; the pair row below therefore claims only its chart
        // height and never the label height again.  Counting the label twice is
        // what left a dead band of one label height under the last section.
        fixed += llmSec.offsetHeight - (llmPair ? llmPair.offsetHeight : 0) +
                 cssNum(getComputedStyle(content).rowGap);
    }

    if (totalRows <= 0) return;

    // One common chart height: what is left after every label row, every
    // section overhead and every container gap is shared by all chart rows.
    // The LLM pair row claims only its chart (its label sits in fixedPart), so
    // with the pair visible the label heights of the group rows are taken out
    // of the numerator and the pair joins the denominator without its label.
    // Clamped so a tiny window cannot produce a negative basis (sections then
    // shrink together, still without scrollbars).
    var rowsAll = totalRows + (llmPair ? 1 : 0);
    var H = (F - fixed - (llmPair ? valH * totalRows : 0)) / rowsAll -
            (llmPair ? 0 : valH);
    if (H < 4) H = 4;

    groups.forEach(function(gr) {
        gr.el.style.flex = '0 1 ' + (gr.rows * (valH + H) + gr.oh) + 'px';
        gr.parts.forEach(function(p) {
            p.el.style.flex = '0 1 ' + (p.rows * (valH + H) + p.oh) + 'px';
        });
    });

    // The LLM strip row gets exactly the same pixel height as every solved
    // chart row, and the two canvases inside stretch to it. Written only when
    // the value changes, so an idle dashboard performs no extra restyle.
    if (llmPair) {
        var basis = H + 'px';
        if (llmPair.style.flexBasis !== basis) llmPair.style.flex = '0 1 ' + basis;
    }

    // Correction pass: the solved basis can miss the free space by a few px
    // (font metrics landing after the first solve, a solve that ran while the
    // tab was hidden, a label row measured before its text existed).  Measure
    // what the layout actually took and hand the remainder back to the chart
    // rows, so no state of the world can leave an empty band inside or under
    // the sections.  Reading offsetHeight after the style writes forces one
    // reflow per tick - the same cost the blockInfo probes already pay.
    var blocks = groups.length + (llmSec && llmSec.offsetParent !== null ? 1 : 0);
    var taken = 0;
    groups.forEach(function(gr) { taken += gr.el.offsetHeight; });
    if (llmSec && llmSec.offsetParent !== null) taken += llmSec.offsetHeight;
    taken += cssNum(getComputedStyle(content).rowGap) * Math.max(0, blocks - 1);
    var resid = F - taken;
    if (resid > 1 || resid < -1) {
        H = Math.max(4, H + resid / Math.max(1, rowsAll));
        groups.forEach(function(gr) {
            gr.el.style.flex = '0 1 ' + (gr.rows * (valH + H) + gr.oh) + 'px';
            gr.parts.forEach(function(p) {
                p.el.style.flex = '0 1 ' + (p.rows * (valH + H) + p.oh) + 'px';
            });
        });
        if (llmPair) llmPair.style.flex = '0 1 ' + H + 'px';
    }
}

function redrawAll() {
    Object.keys(gpuCharts).forEach(function(k) {
        if (gpuCharts[k] && typeof gpuCharts[k].draw === 'function') gpuCharts[k].draw();
    });
    [cpuChart, ramChart, tempChart, powerChart, fanChart, totalPowerChart,
     llmGpuChart, llmTokChart]
        .filter(function(c) { return c && typeof c.draw === 'function'; })
        .forEach(function(c) { c.draw(); });
}
// The layout uses explicit pixel flex-basis, so it must be recomputed when the
// available height changes (window resize, GPU card appearing). Watching
// .content is enough: its own size is set by the body, not by its children, so
// updateFlex() inside the observer cannot feed itself back.
if (typeof ResizeObserver !== 'undefined') {
    var layoutRO = new ResizeObserver(function () { updateFlex(); redrawAll(); });
    var contentEl = document.querySelector('.content');
    if (contentEl) layoutRO.observe(contentEl);
} else {
    window.addEventListener('resize', function () { updateFlex(); redrawAll(); });
}
// A solve that ran while the tab was hidden measured a zero or stale free
// height and its basis can linger in the DOM; redo it the moment the tab
// becomes visible again so the layout never keeps a hidden-tab artifact.
document.addEventListener('visibilitychange', function () {
    if (!document.hidden) { updateFlex(); redrawAll(); }
});

// View menu wiring: the button opens the dropdown, a click outside closes it
// again.  Built once; the checkboxes re-apply the whole view on every change.
(function () {
    buildViewMenu();
    var btn = document.getElementById('viewBtn');
    var panel = document.getElementById('viewPanel');
    if (!btn || !panel) return;
    btn.addEventListener('click', function (ev) {
        ev.stopPropagation();
        panel.hidden = !panel.hidden;
    });
    document.addEventListener('click', function (ev) {
        if (!panel.hidden && !panel.contains(ev.target)) panel.hidden = true;
    });
    applyView();
})();

// -- Fetch & refresh -------------------------------------------------------
var connLost = false;
function setConnLost(v) {
  var el = document.getElementById('connWarn');
  if (!el) return;
  // Explicit 'block'/'none': empty string '' does not override the CSS rule
  // display:none from the stylesheet, so the warning stayed hidden.
  el.style.display = v ? 'block' : 'none';
  connLost = v;
}
async function fetchMetrics() {
  try {
    var r = await fetch('/api/metrics');
    if (!r.ok) {
      console.error('fetchMetrics: HTTP status ' + r.status);
      setConnLost(true);
      return;
    }
    var text = await r.text();
    var d;
    try {
      d = JSON.parse(text);
    } catch (pe) {
      // Diagnostic: print body head so invalid JSON is immediately visible.
      console.error('fetchMetrics: JSON parse failed:', pe,
                    'body head:', text.substring(0, 200));
      setConnLost(true);
      return;
    }
    setConnLost(false);
    // One failing section must not starve the others and must not be
    // mislabelled as a network problem: each updater runs on its own, and a
    // failure is reported on the page once (and in the console) instead of
    // freezing that section's canvas and rows in silence.
    var tickErr = null;
    [function () { updateCpu(d); },
     function () { updateGpu(d); },
     function () { updateLlm(d); }].forEach(function (fn) {
      try { fn(); } catch (e) { if (!tickErr) tickErr = e; }
    });
    // The view gate runs after the data gates have written dataset.dataOk and
    // before the equal-height solve counts the visible rows.
    applyView();
    updateFlex();
    if (tickErr) reportTickError(tickErr);
  } catch (e) {
    console.error('fetchMetrics: network error:', e);
    setConnLost(true);
  }
}

// Show an update failure once per distinct message, under the connection
// warning: a frozen chart with a visible reason beats a frozen chart in
// silence, and the message is what a bug report needs.
var tickErrShown = '';
function reportTickError(e) {
  var msg = String(e && e.message ? e.message : e);
  console.error('dashboard update failed:', e);
  if (msg === tickErrShown) return;
  tickErrShown = msg;
  var el = document.getElementById('tickWarn');
  if (!el) {
    el = document.createElement('div');
    el.id = 'tickWarn';
    el.style.cssText = 'color:#ff8a80;font-size:11px;white-space:nowrap;' +
                       'overflow:hidden;text-overflow:ellipsis';
    var cw = document.getElementById('connWarn');
    (cw && cw.parentNode ? cw.parentNode : document.body)
        .insertBefore(el, cw ? cw.nextSibling : null);
  }
  el.textContent = 'Update error: ' + msg.slice(0, 160);
}
updateFlex();
setInterval(fetchMetrics, 1000);
fetchMetrics();
</script>
</body>
</html>)";

std::string GetHtmlBody()
{
    static const std::string s =
        std::string(kHtmlPageBody1) + kHtmlPageBody2 + kHtmlPageBody2b +
        kHtmlPageBody3 + kHtmlPageBody4;
    return s;
}

std::string RenderDashboard(int port, const AppConfig& cfg)
{
    return RenderHtml(kHtmlPageHead, GetHtmlBody().c_str(), port, cfg);
}

// Only a literal 6-hex-digit color may reach the page: the values are embedded
// into a JS string literal inside <script>, so an unvalidated config value
// ("a'); alert(1); //") would execute in the dashboard. The parser validates
// colors already, but RenderHtml is also reachable with a hand-built AppConfig.
static std::string SafeHtmlColor(const std::string& v, const std::string& fallback)
{
    if (v.size() != 6)
        return "#" + fallback;
    for (char c : v)
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return "#" + fallback;
    return "#" + v;
}

std::string RenderHtml(const char* head, const char* body, int port, const AppConfig& cfg)
{
    // Defaults for invalid values: the compiled-in AppConfig defaults, so the
    // dashboard keeps its intended palette instead of turning black or green.
    const AppConfig def;
    struct Rep { const char* from; std::string to; };
    Rep reps[] = {
        { "%CPU_LOAD%",    SafeHtmlColor(cfg.cpu_load_color,    def.cpu_load_color)    },
        { "%CPU_TEMP%",    SafeHtmlColor(cfg.cpu_temp_color,    def.cpu_temp_color)    },
        { "%CPU_POWER%",   SafeHtmlColor(cfg.cpu_power_color,   def.cpu_power_color)   },
        { "%CPU_FREQ%",    SafeHtmlColor(cfg.cpu_freq_color,    def.cpu_freq_color)    },
        { "%RAM%",         SafeHtmlColor(cfg.ram_color,         def.ram_color)         },
        { "%GPU_LOAD%",    SafeHtmlColor(cfg.gpu_load_color,    def.gpu_load_color)    },
        { "%GPU_TEMP%",    SafeHtmlColor(cfg.gpu_temp_color,    def.gpu_temp_color)    },
        { "%GPU_VRAM%",    SafeHtmlColor(cfg.gpu_vram_color,    def.gpu_vram_color)    },
        { "%GPU_FAN%",     SafeHtmlColor(cfg.gpu_fan_color,     def.gpu_fan_color)     },
        { "%GPU_FREQ%",    SafeHtmlColor(cfg.gpu_freq_color,    def.gpu_freq_color)    },
        { "%GPU_MEMFREQ%", SafeHtmlColor(cfg.gpu_memfreq_color, def.gpu_memfreq_color) },
        { "%GPU_POWER%",   SafeHtmlColor(cfg.gpu_power_color,   def.gpu_power_color)   },
        { "%TOTAL_POWER%", SafeHtmlColor(cfg.total_power_color, def.total_power_color) },
        { "%LLM%",         SafeHtmlColor(cfg.llm_color,         def.llm_color)         },
    };

    std::string result;
    result.reserve(strlen(head) + strlen(body));
    // The replacement count is derived from the table, not typed: a new colour
    // key that forgets to bump a hand-written bound silently stays a %PLACEHOLDER%
    // in the served page.
    const int nReps = (int)(sizeof(reps) / sizeof(reps[0]));
    const char* p = head;
    while (*p)
    {
        bool matched = false;
        for (int i = 0; i < nReps; i++)
        {
            size_t len = strlen(reps[i].from);
            if (strncmp(p, reps[i].from, len) == 0)
            { result += reps[i].to; p += (int)len; matched = true; break; }
        }
        if (!matched) { result += *p; ++p; }
    }
    std::string portScript = "<script>window.__CFG.port=" + std::to_string(port) + ";</script>";
    const char* headEnd = strstr(result.c_str(), "</head>");
    if (headEnd)
        result.insert(static_cast<size_t>(headEnd - result.c_str()), portScript);
    else
        result += portScript;
    result += body;
    return result;
}
