'use strict';

// SDR_scan - scanner page.
//
// Fetches /api/state about 10 times a second (this also keeps the .exe alive,
// see the heartbeat in main.c). The .exe does the scanning; this page shows it
// and edits the settings. Connection and threshold go to /api/config, what to
// scan and the timing go to /api/scan/config. The .exe saves both to
// sdr_scan_settings.csv.

const POLL_MS = 100;
const METER_MIN_DB = -80;
const TUNE_OVERHEAD_MS = 60;    // roughly what one tune command and check take

const el = (id) => document.getElementById(id);

let loaded = false;    // saved settings shown on the page
let stopped = false;   // Quit clicked
let scanning = false;
let saved = { port: '', audio_input: '' };
let cfg = null;        // last valid scan settings on the page (see readScan)
let lastHits = '';     // what the signals table shows now
let measureId = -1;    // last measurement result shown
let marks = new Map(); // frequencies with a signal in this session, for the strip

// Reads a JSON reply from the .exe. A 404 usually means an older build.
async function readJson(r) {
  const text = await r.text();
  try {
    return JSON.parse(text);
  } catch (err) {
    if (r.status === 404) {
      throw new Error('SDR_scan.exe does not know this command. Run build.bat, then restart SDR_scan.');
    }
    throw new Error('unexpected reply from SDR_scan.exe (HTTP ' + r.status + ')');
  }
}

async function post(path, fields) {
  const r = await fetch(path, { method: 'POST', body: new URLSearchParams(fields || {}) });
  const j = await readJson(r);
  if (!j.ok) throw new Error(j.error);
  return j;
}

function setText(id, cls, text) {
  el(id).className = cls;
  el(id).textContent = text;
}

// 7200000 -> "7.200000"
function formatMHz(hz) {
  return (hz / 1e6).toFixed(6);
}

// Shortest useful form for input boxes: 88100000 -> "88.1"
function shortNum(v) {
  return String(Number(v.toFixed(6)));
}

// Reads a positive number; a comma works as decimal point. NaN if invalid.
function parseNum(text) {
  const t = text.trim().replace(',', '.');
  return /^(\d+\.?\d*|\.\d+)$/.test(t) ? Number(t) : NaN;
}

// MHz text -> whole Hz, NaN if invalid.
function parseMHz(text) {
  return Math.round(parseNum(text) * 1e6);
}

// ---------- connection settings ----------

// Fills a dropdown; a saved choice that is not present now stays selectable.
function fillSelect(sel, names, current, noneText) {
  sel.textContent = '';
  sel.add(new Option(noneText, ''));
  for (const n of names) sel.add(new Option(n, n));
  if (current && !names.includes(current)) sel.add(new Option(current + ' (not present)', current));
  sel.value = current;
}

async function loadDevices() {
  el('refresh').disabled = true;
  try {
    const j = await readJson(await fetch('/api/devices', { cache: 'no-store' }));
    fillSelect(el('port'), j.ports, saved.port, j.ports.length ? 'choose...' : 'no COM ports found');
    fillSelect(el('audio'), j.audio, saved.audio_input, j.audio.length ? 'choose...' : 'no audio inputs found');
    el('message').textContent = '';
  } catch (err) {
    el('message').textContent = 'Could not list devices: ' + err.message;
  } finally {
    el('refresh').disabled = stopped;
  }
}

async function sendConfig() {
  if (!loaded || stopped) return;
  saved = { port: el('port').value, audio_input: el('audio').value };
  try {
    await post('/api/config', { port: saved.port, baud: el('baud').value, audio: saved.audio_input,
      threshold: el('threshold').value });
    el('message').textContent = '';
  } catch (err) {
    el('message').textContent = 'Could not save settings: ' + err.message;
  }
}

// ---------- what to scan ----------

function useList() {
  return document.querySelector('input[name="source"]:checked').value === 'list';
}

function listRows() {
  return Array.from(el('list-rows').children);
}

function addListRow(e, focus) {
  const tr = el('row-tpl').content.firstElementChild.cloneNode(true);
  tr.querySelector('.l-on').checked = e.on;
  tr.querySelector('.l-mhz').value = e.hz > 0 ? shortNum(e.hz / 1e6) : '';
  tr.querySelector('.l-mode').value = String(e.mode);
  tr.querySelector('.l-name').value = e.name;
  el('list-rows').appendChild(tr);
  if (focus) tr.querySelector('.l-mhz').focus();
}

function mark(input, ok) {
  input.classList.toggle('bad', !ok);
  return ok;
}

// Reads the scan settings from the page and marks invalid boxes red.
// Returns null if something is invalid.
function readScan() {
  let ok = true;
  const num = (id, parse, good) => {
    const v = parse(el(id).value);
    ok = mark(el(id), !Number.isNaN(v) && good(v)) && ok;
    return v;
  };
  const c = { useList: useList() };
  c.start = num('r-start', parseMHz, (v) => v > 0);
  c.stop = num('r-stop', parseMHz, (v) => v >= c.start);
  c.step = num('r-step', (t) => Math.round(parseNum(t) * 1000), (v) => v > 0);
  c.settle = num('t-settle', (t) => Math.round(parseNum(t)), (v) => v <= 10000);
  c.listen = num('t-listen', (t) => Math.round(parseNum(t)), (v) => v >= 100 && v <= 60000);
  c.hang = num('t-hang', (t) => Math.round(parseNum(t) * 1000), (v) => v <= 600000);
  c.maxStay = num('t-max', (t) => Math.round(parseNum(t)), (v) => v <= 86400);
  c.minRec = num('t-minrec', (t) => Math.round(parseNum(t) * 1000), (v) => v <= 10000);
  c.record = el('record').checked;
  c.mode = el('r-mode').value;
  c.list = listRows().map((tr) => {
    const box = tr.querySelector('.l-mhz');
    const empty = box.value.trim() === '';
    const hz = empty ? 0 : parseMHz(box.value);
    ok = mark(box, empty || hz > 0) && ok;
    return {
      hz, on: tr.querySelector('.l-on').checked,
      mode: tr.querySelector('.l-mode').value,
      name: tr.querySelector('.l-name').value.replace(/[\r\n]/g, ' ').trim(),
    };
  });
  return ok ? c : null;
}

function formatTime(ms) {
  const s = ms / 1000;
  if (s < 10) return s.toFixed(1) + ' s';
  if (s < 60) return Math.round(s) + ' s';
  const m = Math.floor(s / 60);
  return m < 60 ? m + ' min ' + Math.round(s % 60) + ' s' : Math.floor(m / 60) + ' h ' + (m % 60) + ' min';
}

function showScanInfo() {
  el('range-box').hidden = useList();
  el('list-box').hidden = !useList();
  if (!cfg) return;
  const n = cfg.useList ? cfg.list.filter((e) => e.on && e.hz > 0).length
    : Math.floor((cfg.stop - cfg.start) / cfg.step) + 1;
  el('pass-info').textContent = n === 0 ? 'No frequencies to scan yet.'
    : n + (n === 1 ? ' frequency' : ' frequencies') + ', about ' +
      formatTime(n * (cfg.settle + cfg.listen + TUNE_OVERHEAD_MS)) + ' per pass when nothing is heard.';
  el('strip-lo').textContent = cfg.useList ? (n ? 'first in list' : '') : shortNum(cfg.start / 1e6) + ' MHz';
  el('strip-hi').textContent = cfg.useList ? (n ? 'last in list' : '') : shortNum(cfg.stop / 1e6) + ' MHz';
  drawMarks();
}

// Sends the scan settings. Returns true if the .exe accepted them.
async function sendScan() {
  if (!loaded || stopped) return false;
  const c = readScan();
  if (!c) {
    el('message').textContent = 'Correct the boxes marked red. Until then the previous settings stay in use.';
    showScanInfo();
    return false;
  }
  cfg = c;
  showScanInfo();
  try {
    await post('/api/scan/config', {
      source: c.useList ? 'list' : 'range', start: c.start, stop: c.stop, step: c.step, range_mode: c.mode,
      settle: c.settle, listen: c.listen, hang: c.hang, max_stay: c.maxStay,
      record: c.record ? 1 : 0, min_record: c.minRec,
      list: c.list.map((e) => [e.hz, e.mode, e.on ? 1 : 0, e.name].join(',')).join('\n'),
    });
    el('message').textContent = '';
    return true;
  } catch (err) {
    el('message').textContent = err.message;
    return false;
  }
}

async function loadScan() {
  const j = await readJson(await fetch('/api/scan', { cache: 'no-store' }));
  document.querySelector('input[name="source"][value="' + j.source + '"]').checked = true;
  el('r-start').value = shortNum(j.start_hz / 1e6);
  el('r-stop').value = shortNum(j.stop_hz / 1e6);
  el('r-step').value = shortNum(j.step_hz / 1e3);
  el('r-mode').value = String(j.range_mode);
  el('t-settle').value = j.settle_ms;
  el('t-listen').value = j.listen_ms;
  el('t-hang').value = shortNum(j.hang_ms / 1e3);
  el('t-max').value = j.max_stay_s;
  el('record').checked = j.record;
  el('t-minrec').value = shortNum(j.min_record_ms / 1e3);
  el('list-rows').textContent = '';
  j.list.forEach((e) => addListRow(e, false));
  if (j.list.length === 0) addListRow({ hz: 0, mode: 0, on: true, name: '' }, false);
  cfg = readScan();
  showScanInfo();
}

// ---------- strip: position and signals found ----------

// Position of a frequency on the strip in %, or -1 if it isn't in this scan.
function stripPos(hz) {
  if (!cfg) return -1;
  if (!cfg.useList) {
    if (hz < cfg.start || hz > cfg.stop) return -1;
    return cfg.stop === cfg.start ? 50 : (hz - cfg.start) / (cfg.stop - cfg.start) * 100;
  }
  const on = cfg.list.filter((e) => e.on && e.hz > 0);
  const i = on.findIndex((e) => e.hz === hz);
  return i < 0 ? -1 : (i + 0.5) / on.length * 100;
}

function drawMarks() {
  el('strip').querySelectorAll('.strip-hit').forEach((m) => m.remove());
  for (const [hz, name] of marks) {
    const p = stripPos(hz);
    if (p < 0) continue;
    const m = document.createElement('div');
    m.className = 'strip-hit';
    m.style.left = p + '%';
    m.title = formatMHz(hz) + ' MHz ' + name;
    el('strip').appendChild(m);
  }
}

// ---------- live status ----------

function renderCat(s) {
  const c = s.cat;
  let cls = 'bad', text = 'not connected', detail = c.error;
  if (!s.port) {
    cls = 'wait'; text = 'no port'; detail = 'Choose a CAT port.';
  } else if (c.error) {
    text = c.open ? 'problem' : 'port not open';
  } else if (c.answering) {
    cls = 'ok'; text = 'connected'; detail = 'HDSDR is answering on ' + s.port + ' and is tuned to ' + formatMHz(c.freq) + ' MHz.';
  } else if (c.open) {
    text = 'no answer';
    detail = s.port + ' is open but HDSDR is not answering. Is CAT to HDSDR activated on the other port of the pair?';
  } else {
    cls = 'wait'; text = 'connecting...'; detail = '';
  }
  setText('cat-badge', 'badge ' + cls, 'HDSDR: ' + text);
  el('cat-detail').textContent = detail;
}

function meterPos(db) {
  return Math.max(0, Math.min(100, (db - METER_MIN_DB) / -METER_MIN_DB * 100));
}

function renderAudio(s) {
  const a = s.audio;
  let cls = 'ok', text = 'receiving', detail = 'Sound is arriving from ' + s.audio_input + '.';
  if (!s.audio_input) {
    cls = 'wait'; text = 'no input'; detail = 'Choose an audio input under Connection.';
  } else if (a.error) {
    cls = 'bad'; text = 'problem'; detail = a.error;
  } else if (!a.open) {
    cls = 'wait'; text = 'opening...'; detail = '';
  } else if (a.silent) {
    cls = 'ok'; text = 'silent'; detail = 'Silent: HDSDR is squelched (no signal), or stopped or muted.';
  }
  setText('audio-badge', 'badge ' + cls, 'Audio: ' + text);
  el('audio-detail').textContent = detail;
  el('meter-fill').style.width = (a.open ? meterPos(a.rms_db) : 0) + '%';
  el('meter-peak').style.left = (a.open ? meterPos(a.peak_db) : 0) + '%';
  setText('signal', 'signal' + (!a.open ? '' : a.signal ? ' on' : ' off'),
          !a.open ? '-' : a.signal ? 'SIGNAL' : 'NO SIGNAL');
  el('rms').textContent = a.open ? a.rms_db.toFixed(1) + ' dB' : '-';
}

function showThreshold() {
  const db = Number(el('threshold').value);
  el('threshold-label').textContent = db + ' dB';
  el('meter-thr').style.left = meterPos(db) + '%';
}

const STATES = {
  stopped: ['', 'STOPPED'], tuning: ['scanning', 'SCANNING'], listening: ['scanning', 'SCANNING'],
  measuring: ['hang', 'MEASURING'],
  signal: ['signal-on', 'SIGNAL'], hang: ['hang', 'HOLDING'], waiting: ['problem', 'WAITING'],
};

function renderScan(s) {
  const sc = s.scan;
  scanning = sc.running;
  el('run-btn').textContent = !scanning ? 'Start scan' : sc.phase === 'measuring' ? 'Stop' : 'Stop scan';
  el('run-btn').className = scanning ? 'run' : 'run start';
  el('skip-btn').disabled = !scanning || sc.phase === 'measuring';
  const measuring = sc.phase === 'measuring';
  document.querySelectorAll('.manual').forEach((b) => {
    b.disabled = scanning || b.dataset.busy === '1';
    b.title = scanning ? 'Stop the scan first' : '';
  });

  const [cls, text] = STATES[sc.phase];
  setText('state', 'state ' + cls, text);
  const hz = scanning && !measuring && sc.hz > 0 ? sc.hz : s.cat.freq;
  el('now-freq').textContent = hz >= 0 ? formatMHz(hz) + ' MHz' : '-';
  el('now-name').textContent = scanning && !measuring ? sc.name : '';
  el('progress').textContent = scanning && !measuring && sc.count ? (sc.pos + 1) + ' of ' + sc.count + ', pass ' + (sc.passes + 1) : '';
  if (sc.error) el('progress').textContent = sc.error;

  const p = scanning && !measuring ? stripPos(sc.hz) : -1;
  el('strip-pos').hidden = p < 0;
  if (p >= 0) el('strip-pos').style.left = p + '%';
  listRows().forEach((tr, i) => tr.classList.toggle('current', scanning && !measuring && sc.row === i));
  if (measureId >= 0 && sc.measure_id !== measureId) {
    el('measure-text').textContent = sc.measure_text + '.';
    el('t-settle').value = sc.settle_ms;
    cfg = readScan() || cfg;
    showScanInfo();
  }
  measureId = sc.measure_id;
  el('rec-error').textContent = sc.rec_error;
  renderHits(sc.hits);
}

const REC_TEXT = { off: 'off', pending: '...', recording: 'REC  ', saved: '', short: 'too short, not saved', failed: 'failed' };

function renderHits(hits) {
  const key = JSON.stringify(hits);
  if (key === lastHits) return;
  lastHits = key;

  const before = marks.size;
  for (const h of hits) marks.set(h.hz, h.name);
  if (marks.size !== before) drawMarks();

  el('hits-table').hidden = hits.length === 0;
  el('hits-empty').hidden = hits.length > 0;
  const body = el('hits');
  // Same signals as shown: only update the lengths, so buttons stay clickable.
  const ids = hits.map((h) => h.id).join();
  if (body.dataset.ids !== ids) {
    body.dataset.ids = ids;
    body.textContent = '';
    for (const h of hits) {
      const tr = body.insertRow();
      [h.time, formatMHz(h.hz), h.name, '', ''].forEach((t, i) => {
        const td = tr.insertCell();
        td.textContent = t;
        if (i < 2) td.className = 'mono';
      });
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.textContent = 'Add to list';
      btn.addEventListener('click', () => { btn.textContent = addHitToList(h); btn.disabled = true; });
      tr.insertCell().appendChild(btn);
    }
  }
  hits.forEach((h, i) => {
    body.rows[i].cells[3].textContent = formatTime(h.ms) + (h.active ? ' (now)' : '');
    const rec = body.rows[i].cells[4];
    rec.className = 'rec-' + h.rec;
    rec.textContent = REC_TEXT[h.rec] + (h.rec === 'saved' || h.rec === 'recording' ? h.file : '');
    body.rows[i].classList.toggle('active', h.active);
  });
}

function addHitToList(h) {
  const rows = listRows();
  if (rows.some((tr) => parseMHz(tr.querySelector('.l-mhz').value) === h.hz)) return 'already listed';
  const last = rows[rows.length - 1];
  if (last && last.querySelector('.l-mhz').value.trim() === '' && last.querySelector('.l-name').value === '') last.remove();
  addListRow({ hz: h.hz, mode: h.mode, on: true, name: h.name }, false);
  sendScan();
  return 'added';
}

async function poll() {
  if (stopped) return;
  try {
    const r = await fetch('/api/state', { cache: 'no-store' });
    if (!r.ok) throw new Error('HTTP ' + r.status);
    const s = await r.json();
    el('exe-link').hidden = true;
    if (!loaded) {
      saved = { port: s.port, audio_input: s.audio_input };
      const baud = String(s.baud);
      if (!Array.from(el('baud').options).some((o) => o.value === baud)) el('baud').add(new Option(baud, baud));
      el('baud').value = baud;
      el('threshold').value = s.threshold_db;
      showThreshold();
      el('mhz').value = shortNum(s.tune_hz / 1e6);
      el('mode').value = String(s.mode);
      el('version').textContent = s.version;
      el('link-panel').open = !s.port || !s.audio_input;   // first run: show what to set up
      await loadDevices();
      await loadScan();
      loaded = true;
    }
    renderCat(s);
    renderAudio(s);
    renderScan(s);
  } catch (err) {
    el('exe-link').hidden = false;
    el('exe-link').textContent = err instanceof TypeError ? 'SDR_scan.exe not responding' : err.message;
  } finally {
    if (!stopped) setTimeout(poll, POLL_MS);
  }
}

// ---------- scan commands ----------

el('run-btn').addEventListener('click', async () => {
  el('run-btn').disabled = true;
  try {
    if (scanning) {
      await post('/api/scan/run', { cmd: 'stop' });
    } else if (await sendScan()) {
      marks = new Map();
      lastHits = '';
      await post('/api/scan/run', { cmd: 'start' });
      drawMarks();
    }
  } catch (err) {
    el('message').textContent = err.message;
  } finally {
    el('run-btn').disabled = stopped;
  }
});

async function scanCommand(cmd) {
  try {
    await post('/api/scan/run', { cmd });
  } catch (err) {
    el('message').textContent = err.message;
  }
}

el('skip-btn').addEventListener('click', () => scanCommand('skip'));
el('folder-btn').addEventListener('click', () => scanCommand('folder'));
el('measure-btn').addEventListener('click', () => scanCommand('measure'));
el('clear-hits').addEventListener('click', async () => {
  await scanCommand('clear');
  marks = new Map();
  lastHits = '';
  drawMarks();
});

for (const id of ['r-start', 'r-stop', 'r-step', 'r-mode', 't-settle', 't-listen', 't-hang', 't-max', 't-minrec', 'record']) {
  el(id).addEventListener('change', sendScan);
  el(id).addEventListener('keydown', (ev) => { if (ev.key === 'Enter') ev.target.blur(); });
}
document.querySelectorAll('input[name="source"]').forEach((r) => r.addEventListener('change', () => {
  showScanInfo();
  sendScan();
}));
el('add-row').addEventListener('click', () => {
  const last = listRows().pop();
  addListRow({ hz: 0, mode: last ? Number(last.querySelector('.l-mode').value) : 0, on: true, name: '' }, true);
});
el('list-rows').addEventListener('change', sendScan);
el('list-rows').addEventListener('keydown', (ev) => {
  if (ev.key === 'Enter' && ev.target.type === 'text') ev.target.blur();
});
el('list-rows').addEventListener('click', (ev) => {
  if (!ev.target.classList.contains('del')) return;
  ev.target.closest('tr').remove();
  if (listRows().length === 0) addListRow({ hz: 0, mode: 0, on: true, name: '' }, false);
  sendScan();
});

// ---------- manual tuning and link test ----------

function busy(id, on) {
  el(id).dataset.busy = on ? '1' : '';
  el(id).disabled = on || stopped;
}

el('tune-form').addEventListener('submit', async (ev) => {
  ev.preventDefault();
  const hz = parseMHz(el('mhz').value);
  if (!(hz > 0)) {
    setText('tune-msg', 'msg bad', 'Enter a frequency in MHz, for example 7.200');
    return;
  }
  busy('tune-btn', true);
  setText('tune-msg', 'msg', 'tuning...');
  try {
    const j = await post('/api/tune', { hz, mode: el('mode').value });
    if (j.after < 0) setText('tune-msg', 'msg', 'sent, but HDSDR did not report back - check its display');
    else if (j.after === hz) setText('tune-msg', 'msg ok', 'HDSDR confirmed ' + formatMHz(hz) + ' MHz');
    else setText('tune-msg', 'msg bad', 'HDSDR reports ' + formatMHz(j.after) + ' MHz instead');
  } catch (err) {
    setText('tune-msg', 'msg bad', err.message);
  } finally {
    busy('tune-btn', false);
  }
});

el('test-btn').addEventListener('click', async () => {
  busy('test-btn', true);
  el('test-detail').textContent = 'Testing (up to 3 seconds)...';
  try {
    const j = await post('/api/test');
    const rows = el('test-rows');
    rows.textContent = '';
    for (const st of j.steps) {
      const tr = rows.insertRow();
      const none = !st.reply;
      const refused = st.reply.startsWith('?');
      [[st.cmd, 'mono'], [st.what, ''],
       [none ? 'no answer' : st.reply + (refused ? ' (not understood)' : ''), 'mono answer' + (none || refused ? ' none' : '')],
       [st.ms + ' ms', 'nowrap']].forEach(([t, c]) => {
        const td = tr.insertCell();
        td.textContent = t;
        td.className = c;
      });
    }
    el('test-table').hidden = false;
    el('test-detail').textContent = '';
  } catch (err) {
    el('test-detail').textContent = 'Test failed: ' + err.message;
  } finally {
    busy('test-btn', false);
  }
});

el('raw-form').addEventListener('submit', async (ev) => {
  ev.preventDefault();
  busy('raw-btn', true);
  try {
    const j = await post('/api/cat', { cmd: el('raw').value.trim() });
    setText('raw-msg', 'msg mono', j.reply || 'no answer');
  } catch (err) {
    setText('raw-msg', 'msg bad', err.message);
  } finally {
    busy('raw-btn', false);
  }
});

let thresholdTimer = null;
el('threshold').addEventListener('input', () => {
  showThreshold();
  clearTimeout(thresholdTimer);
  thresholdTimer = setTimeout(sendConfig, 250);
});

for (const id of ['port', 'baud', 'audio']) el(id).addEventListener('change', sendConfig);
el('refresh').addEventListener('click', loadDevices);

el('quit').addEventListener('click', async () => {
  stopped = true;
  document.querySelectorAll('button, input, select').forEach((e) => { e.disabled = true; });
  try {
    await fetch('/api/quit', { method: 'POST' });
  } catch (err) {
    // The .exe may close before replying; that is fine.
  }
  el('stopped-overlay').hidden = false;
});

poll();
