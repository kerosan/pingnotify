#pragma once

#include <Arduino.h>

// Stored in flash (PROGMEM) to save RAM on ESP32-C3.
static const char WEB_UI_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PingNotify</title>
<style>
  :root {
    --bg: #0f1419;
    --card: #182028;
    --border: #26313d;
    --text: #e6edf3;
    --muted: #8b98a5;
    --ok: #22c55e;
    --ok-bg: rgba(34,197,94,.14);
    --down: #ef4444;
    --down-bg: rgba(239,68,68,.16);
    --warn: #f59e0b;
    --warn-bg: rgba(245,158,11,.14);
    --accent: #38bdf8;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 16px;
    font: 14px/1.45 system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    background: var(--bg);
    color: var(--text);
  }
  .wrap { max-width: 980px; margin: 0 auto; }
  header {
    display: flex; flex-wrap: wrap; gap: 12px;
    align-items: center; justify-content: space-between;
    margin-bottom: 16px;
  }
  .title { display: flex; align-items: center; gap: 10px; }
  .dot {
    width: 11px; height: 11px; border-radius: 50%;
    background: var(--muted); flex: 0 0 auto;
  }
  .dot.ok { background: var(--ok); box-shadow: 0 0 8px var(--ok); }
  .dot.down { background: var(--down); box-shadow: 0 0 8px var(--down); }
  h1 { margin: 0; font-size: 20px; font-weight: 650; }
  .sub { color: var(--muted); font-size: 12px; }
  .actions { display: flex; gap: 8px; flex-wrap: wrap; }
  button {
    background: var(--card); color: var(--text);
    border: 1px solid var(--border); border-radius: 8px;
    padding: 7px 12px; font-size: 13px; cursor: pointer;
  }
  button:hover { border-color: var(--accent); }
  button:disabled { opacity: .5; cursor: default; }
  button.danger:hover { border-color: var(--down); color: #fca5a5; }
  .grid3 {
    display: grid; gap: 12px;
    grid-template-columns: repeat(auto-fit, minmax(220px, 1fr));
    margin-bottom: 12px;
  }
  .grid2 {
    display: grid; gap: 12px;
    grid-template-columns: repeat(auto-fit, minmax(300px, 1fr));
    margin-bottom: 12px;
  }
  .card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 12px;
    padding: 14px;
  }
  .card.down { border-color: rgba(239,68,68,.55); }
  .card h2 {
    margin: 0 0 10px;
    font-size: 13px; text-transform: uppercase; letter-spacing: .05em;
    color: var(--muted);
  }
  .phase-head {
    display: flex; justify-content: space-between; align-items: center;
    margin-bottom: 8px;
  }
  .phase-name { font-size: 16px; font-weight: 600; }
  .pill {
    padding: 2px 9px; border-radius: 999px;
    font-size: 11px; font-weight: 700; letter-spacing: .04em;
  }
  .pill.UP { background: var(--ok-bg); color: var(--ok); }
  .pill.DOWN { background: var(--down-bg); color: var(--down); }
  .pill.UNKNOWN { background: var(--warn-bg); color: var(--warn); }
  .mono { font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; }
  .kv {
    display: grid; grid-template-columns: 1fr auto;
    gap: 5px 12px; font-size: 13px;
  }
  .kv .k { color: var(--muted); }
  .kv .v { text-align: right; font-variant-numeric: tabular-nums; }
  .bar {
    height: 6px; border-radius: 999px; background: #0b0f14;
    overflow: hidden; margin-top: 8px;
  }
  .bar > div { height: 100%; background: var(--accent); transition: width .3s; }
  .events {
    list-style: none; margin: 0; padding: 0;
    max-height: 240px; overflow-y: auto;
    font-size: 12.5px;
  }
  .events li {
    display: grid; grid-template-columns: 74px 1fr; gap: 8px;
    padding: 5px 0; border-bottom: 1px solid rgba(255,255,255,.05);
  }
  .events li:last-child { border-bottom: 0; }
  .events .t { color: var(--muted); font-family: ui-monospace, monospace; }
  .toast {
    margin-bottom: 12px; padding: 8px 12px; border-radius: 8px;
    font-size: 13px; display: none;
    background: var(--card); border: 1px solid var(--border);
  }
  .toast.show { display: block; }
  .toast.ok { border-color: rgba(34,197,94,.5); color: #86efac; }
  .toast.err { border-color: rgba(239,68,68,.5); color: #fca5a5; }
  .warn-text { color: var(--warn); }
  .ok-text { color: var(--ok); }
  .down-text { color: var(--down); }
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="title">
      <span id="hdrDot" class="dot"></span>
      <div>
        <h1>PingNotify</h1>
        <div class="sub" id="hdrSub">Loading status…</div>
      </div>
    </div>
    <div class="actions">
      <button id="btnRefresh" onclick="refresh()">Refresh</button>
      <button id="btnTest" onclick="testTg()">Test Telegram</button>
      <button class="danger" onclick="rebootDev()">Reboot</button>
    </div>
  </header>

  <div id="toast" class="toast"></div>

  <div id="phases" class="grid3"></div>

  <div class="grid2">
    <div class="card">
      <h2>Chip</h2>
      <div class="kv" id="chipKv"></div>
      <div class="bar"><div id="heapBar" style="width:0%"></div></div>
    </div>
    <div class="card">
      <h2>Wi-Fi &amp; Gateway</h2>
      <div class="kv" id="wifiKv"></div>
    </div>
  </div>

  <div class="grid2">
    <div class="card">
      <h2>Telegram &amp; Config</h2>
      <div class="kv" id="cfgKv"></div>
    </div>
    <div class="card">
      <h2>Recent Events</h2>
      <ul class="events" id="events"></ul>
    </div>
  </div>
</div>

<script>
const el = id => document.getElementById(id);
function esc(s) {
  return String(s).replace(/[&<>"']/g, c => ({
    '&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'
  }[c]));
}
function fmtSec(s) {
  s = Math.max(0, Math.floor(s));
  const h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), sec = s % 60;
  const p = n => String(n).padStart(2, '0');
  return h > 0 ? `${h}:${p(m)}:${p(sec)}` : `${m}:${p(sec)}`;
}
function kvHtml(rows) {
  return rows.map(([k, v, cls]) =>
    `<div class="k">${esc(k)}</div><div class="v mono ${cls || ''}">${esc(v)}</div>`
  ).join('');
}
function showToast(msg, ok) {
  const t = el('toast');
  t.textContent = msg;
  t.className = 'toast show ' + (ok ? 'ok' : 'err');
  clearTimeout(window._tt);
  window._tt = setTimeout(() => { t.className = 'toast'; }, 4000);
}

async function refresh() {
  try {
    const r = await fetch('/api/status', { cache: 'no-store' });
    if (!r.ok) throw new Error('HTTP ' + r.status);
    const d = await r.json();

    const anyDown = d.phases.some(p => p.state === 'DOWN');
    el('hdrDot').className = 'dot ' + (d.wifi.connected && !anyDown ? 'ok' : 'down');
    el('hdrSub').textContent =
      `${d.chip.model} · ${d.wifi.ip} · up ${d.chip.uptime} · updated ${new Date().toLocaleTimeString()}`;

    el('phases').innerHTML = d.phases.map(p => {
      const extra = p.state === 'DOWN'
        ? [['Down for', fmtSec(p.downSinceSec), 'down-text']]
        : [['Last RTT', p.rttMs + ' ms']];
      if (p.alertSuppressed) extra.push(['Alert', 'cooldown', 'warn-text']);
      if (p.notifyPending) extra.push(['Telegram', 'queued', 'warn-text']);
      return `<div class="card ${p.state === 'DOWN' ? 'down' : ''}">
        <div class="phase-head">
          <div>
            <div class="phase-name">${esc(p.name)}</div>
            <div class="sub mono">${esc(p.ip)}</div>
          </div>
          <span class="pill ${p.state}">${p.state}</span>
        </div>
        <div class="kv">${kvHtml([
          ...extra,
          ['Fail / OK', `${p.failCount}/${d.config.failThreshold} · ${p.okCount}/${d.config.recoverThreshold}`],
          ['Drops total', p.downEventsTotal]
        ])}</div>
      </div>`;
    }).join('');

    const tc = d.chip.tempC;
    const tCls = tc >= 70 ? 'down-text' : (tc >= 55 ? 'warn-text' : 'ok-text');
    el('chipKv').innerHTML = kvHtml([
      ['Temperature', `${tc.toFixed(1)} °C`, tCls],
      ['Model', `${d.chip.model} rev${d.chip.revision}`],
      ['CPU clock', `${d.chip.cpuMhz} MHz`],
      ['Flash', `${d.chip.flashMb} MB`],
      ['Heap free', `${d.chip.freeHeapKb} KB (min ${d.chip.minFreeHeapKb})`],
      ['Heap max block', `${d.chip.maxAllocHeapKb} KB`],
      ['Reset reason', d.chip.resetReason],
      ['Uptime', d.chip.uptime]
    ]);
    const heapPct = Math.min(100, Math.round((d.chip.freeHeapKb / 320) * 100));
    el('heapBar').style.width = heapPct + '%';

    const rssiStr = d.wifi.hasRssiSample
      ? `${d.wifi.rssi} dBm (min ${d.wifi.rssiMin} / max ${d.wifi.rssiMax})`
      : `${d.wifi.rssi} dBm`;
    const discStr = d.wifi.hasDisconnect
      ? `${d.wifi.disconnectCount} (last ${d.wifi.lastDisconnectReason} ${d.wifi.lastDisconnectLabel})`
      : '0';
    el('wifiKv').innerHTML = kvHtml([
      ['SSID', d.wifi.ssid || '—'],
      ['IP', d.wifi.ip],
      ['BSSID', d.wifi.bssid || '—'],
      ['RSSI', rssiStr],
      ['Channel / TX', `ch ${d.wifi.channel} · ${d.wifi.txPowerDbm.toFixed(1)} dBm`],
      ['Power save', d.wifi.sleepMode],
      ['Gateway', `${d.gateway.ip} (${d.gateway.rttMs} ms)`],
      ['GW skips', d.gateway.skipCount],
      ['Wi-Fi disconnects', discStr]
    ]);

    el('cfgKv').innerHTML = kvHtml([
      ['TG send errors', d.telegram.errors],
      ['Last TG OK', d.telegram.hasLastOk ? fmtSec(d.telegram.lastOkAgoSec) + ' ago' : 'never'],
      ['Ping interval', (d.config.pingIntervalMs / 1000) + ' s'],
      ['Ping timeout', (d.config.pingTimeoutMs / 1000).toFixed(1) + ' s'],
      ['Fail / recover', `${d.config.failThreshold} / ${d.config.recoverThreshold} cycles`],
      ['Alert cooldown', (d.config.alertCooldownMs / 1000) + ' s']
    ]);

    el('events').innerHTML = d.events.length
      ? d.events.map(e => `<li><span class="t">${esc(e.time)}</span><span>${esc(e.msg)}</span></li>`).join('')
      : '<li><span class="t">—</span><span class="sub">No events yet</span></li>';
  } catch (err) {
    el('hdrDot').className = 'dot down';
    el('hdrSub').textContent = 'Connection error: ' + err.message;
  }
}

async function testTg() {
  const btn = el('btnTest');
  btn.disabled = true;
  try {
    const r = await fetch('/api/test-telegram', { method: 'POST' });
    const d = await r.json();
    showToast(d.message || (d.ok ? 'Telegram test sent' : 'Telegram test failed'), !!d.ok);
    refresh();
  } catch (err) {
    showToast('Request failed: ' + err.message, false);
  } finally {
    btn.disabled = false;
  }
}

async function rebootDev() {
  if (!confirm('Reboot the ESP32-C3 now?')) return;
  try {
    await fetch('/api/reboot', { method: 'POST' });
    showToast('Rebooting ESP32-C3…', true);
    setTimeout(refresh, 6000);
  } catch (err) {
    showToast('Reboot request failed: ' + err.message, false);
  }
}

refresh();
setInterval(refresh, 3000);
</script>
</body>
</html>)HTML";
