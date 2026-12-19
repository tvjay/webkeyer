// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
// WebKeyer control page.
'use strict';

const $ = (id) => document.getElementById(id);
const state = {
  status: null, graphics: [], devices: null, channel: 1, selected: null, view: 'comp', previewBusy: false,
};

// ---------- helpers ----------
function h(tag, attrs = {}, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (v === undefined || v === null || v === false) continue;
    if (k === 'class') el.className = v;
    else if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
    else if (k in el && k !== 'list') el[k] = v;
    else el.setAttribute(k, v === true ? '' : v);
  }
  for (const c of kids.flat()) if (c !== null && c !== undefined && c !== false) el.append(c instanceof Node ? c : String(c));
  return el;
}

// Replace an element's children only when what they would show has changed (a rebuild every second
// wastes work and can swallow a click that lands mid-rebuild).
function setChildren(el, sig, build) {
  if (el._sig === sig) return false;
  el._sig = sig;
  el.replaceChildren(...build());
  return true;
}

let toastTimer;
function toast(msg, bad = false) {
  const t = $('toast');
  t.textContent = msg;
  t.className = 'toast show' + (bad ? ' bad' : '');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.className = 'toast'; }, bad ? 6000 : 2500);
}

async function api(method, url, body, raw) {
  const opt = { method, headers: {} };
  if (method === 'GET') opt.signal = AbortSignal.timeout(15000);
  if (body !== undefined) {
    if (raw) opt.body = body;
    else { opt.body = JSON.stringify(body); opt.headers['Content-Type'] = 'application/json'; }
  }
  const r = await fetch(url, opt);
  const text = await r.text();
  let j = null;
  try { j = text ? JSON.parse(text) : null; } catch { /* not JSON */ }
  if (!r.ok || (j && j.ok === false)) throw new Error((j && j.error) || `${r.status} ${r.statusText}`);
  return j;
}

// Browser-source URL of the current keyer (OBS, vMix, ...): transparent page, 1920x1080.
async function copyOutputUrl() {
  const url = new URL(`output.html?channel=${state.channel}`, location.href).href;
  let ok = false;
  try { await navigator.clipboard.writeText(url); ok = true; } catch { /* plain http: no clipboard API */ }
  if (!ok) {
    const t = h('textarea', { style: 'position:fixed;opacity:0' });
    t.value = url;
    document.body.appendChild(t);
    t.select();
    try { ok = document.execCommand('copy'); } catch { /* ignore */ }
    t.remove();
  }
  if (ok) toast(`Copied: ${url}`);
  else window.prompt('Copy this URL (Ctrl+C):', url);
}

const chan = () => (state.status?.channels || []).find((c) => c.id === state.channel);

// ---------- status ----------
// One status request at a time; asking again while one is on its way gets another one right after it.
let refreshing = null, refreshAgain = false;
function refresh() {
  if (document.hidden) return Promise.resolve();   // catch up on visibilitychange
  if (refreshing) { refreshAgain = true; return refreshing; }
  refreshing = (async () => {
    do { refreshAgain = false; await refreshOnce(); } while (refreshAgain);
  })().finally(() => { refreshing = null; });
  return refreshing;
}

async function refreshOnce() {
  try {
    state.status = await api('GET', 'api/status');
  } catch (e) {
    showStatus([{ cls: 'bad', text: 'Server not answering' }]);
    return;
  }
  const s = state.status;
  $('server').textContent = s.version;
  if (!s.channels.find((c) => c.id === state.channel)) state.channel = s.channels[0]?.id ?? 1;
  renderTabs();
  renderOutStatus();
  renderLayers();
}

function renderTabs() {
  const info = state.status.channels.map((c) => {
    const onAir = c.layers.some((l) => l.state === 'playing');
    const dot = c.output.running ? (onAir ? 'air' : 'run') : (c.settings.outputEnabled ? 'err' : '');
    return { id: c.id, label: c.label, dot, on: c.id === state.channel };
  });
  setChildren($('tabs'), JSON.stringify(info), () => info.map((t) => h('button', { class: t.on ? 'on' : '', onclick: () => { state.channel = t.id; refresh(); } },
    h('span', { class: `dot ${t.dot}` }), t.label)));
}

// One summary pill (worst state + a short label) that drops down to the full list.
function showStatus(rows) {
  const hard = rows.filter((r) => !r.soft);
  const worst = hard.some((r) => r.cls === 'bad') ? 'bad' : hard.some((r) => r.cls === 'warn') ? 'warn' : hard.some((r) => r.cls === 'ok') ? 'ok' : '';
  const issue = hard.find((r) => r.cls === 'bad') || hard.find((r) => r.cls === 'warn');
  const sum = $('statusSum');
  sum.className = `pill ${worst}`;
  sum.firstChild.textContent = issue ? issue.text : 'Status';
  // Only the list is rebuilt, so an open menu stays open while the audio level changes.
  setChildren($('statusMenu'), JSON.stringify(rows), () => rows.map((r) => h('div', { class: `srow ${r.cls}` }, r.text)));
}

function renderOutStatus() {
  const c = chan();
  if (!c) return;
  const o = c.output, st = c.settings.output, rows = [];   // rows: {cls, text, soft}; soft = shown in the list but never colours the summary
  const modeLabel = (state.devices?.modes || []).find((m) => m.name === st.mode)?.label || st.mode;
  const add = (cls, text, soft) => rows.push({ cls, text, soft: !!soft });
  // Order: audio (goes out on every output, so no list of them), key, genlock, SDI, NDI, OMT.
  if (o.running || c.ndi?.running || c.omt?.running) {
    const pk = c.audio?.active ? c.audio.peak : 0;
    const db = pk > 0 ? Math.max(-60, Math.round(20 * Math.log10(pk))) : null;
    add(db === null ? '' : db > -1 ? 'warn' : 'ok', db === null ? 'Audio: silent' : `Audio ${db} dB`);
  }
  if (o.running) {
    if (st.keyMode === 'dual' && o.keyAligned !== undefined) {
      add(o.keyAligned ? 'ok' : 'bad', o.keyAligned ? 'Key aligned' : `Key ${o.keyFrameOffset} frame(s) off`);
    }
    if (o.referenceLocked !== undefined) add(o.referenceLocked ? 'ok' : 'warn', o.referenceLocked ? 'Genlock locked' : 'Genlock: free run', !o.referenceLocked);
    const n = (id) => outName(id).replace(/^SDI\s*/, '');
    const route = st.keyMode === 'dual' ? `${n(st.keyDevice)} (Key) and ${n(st.fillDevice)} (Fill)` : st.keyMode === 'keyer' ? `${n(st.fillDevice)} (Key + Fill, card keyer)` : `${n(st.fillDevice)} (Fill only)`;
    add('ok', `SDI output on ${route} @ ${modeLabel.replace(/ /g, '')}`);
    if (o.late || o.dropped) add('warn', `late ${o.late} · dropped ${o.dropped}`);
  } else if (c.settings.outputEnabled) {
    add('bad', `SDI output failed: ${o.error || 'not running'}`);
  } else if (!c.ndi?.running && !c.settings.ndi?.enabled && !c.omt?.running && !c.settings.omt?.enabled) {
    add('', 'Output off · preview only');
  }
  if (c.ndi?.running) {
    const k = c.ndi.connections || 0;
    add('ok', `NDI · ${k} receiver${k === 1 ? '' : 's'}`);
  } else if (c.settings.ndi?.enabled) {
    add('bad', `NDI failed: ${c.ndi?.error || 'not running'}`);
  }
  if (c.omt?.running) {
    const k = c.omt.connections || 0;
    add('ok', `OMT · ${k} receiver${k === 1 ? '' : 's'}`);
  } else if (c.settings.omt?.enabled) {
    add('bad', `OMT failed: ${c.omt?.error || 'not running'}`);
  }
  if (!c.rendererReady) add('warn', 'Renderer starting');
  showStatus(rows);
  $('chLabel').textContent = `· ${c.label}`;
  $('log').textContent = c.log.length ? c.log.join('\n') : 'No errors.';
}

function outName(id) {
  const d = (state.devices?.devices || []).find((x) => x.id === id);
  return d ? `SDI ${d.sdi}` : id || '?';
}

function renderLayers() {
  const c = chan();
  const body = $('layers');
  if (!c || !c.layers.length) {
    setChildren(body, 'empty', () => [h('tr', { class: 'empty' }, h('td', { colSpan: 5 }, 'Nothing loaded'))]);
    return;
  }
  const rows = [...c.layers].sort((a, b) => b.layer - a.layer);   // front-most layer first
  setChildren(body, JSON.stringify(rows) + '|' + (state.selected ? layerNo() : 0), () => rows.map((l, i) => h('tr', { class: state.selected && l.layer === layerNo() ? 'target' : '' },
    h('td', { class: 'order' },
      h('button', { class: 'btn small', title: 'Bring forward', disabled: i === 0, onclick: () => layerOp(l.layer, 'move', { delta: 1 }) }, '\u25b2'),
      h('button', { class: 'btn small', title: 'Send back', disabled: i === rows.length - 1, onclick: () => layerOp(l.layer, 'move', { delta: -1 }) }, '\u25bc')),
    h('td', {}, String(l.layer)),
    h('td', {}, l.name, l.stepCount > 1 ? h('span', { class: 'muted' }, ` · step ${l.step + 1}/${l.stepCount}`) : ''),
    h('td', {}, h('span', { class: `badge ${l.state}` }, l.state === 'playing' ? 'on air' : l.state)),
    h('td', {},
      h('button', { class: 'btn small', title: l.stepCount > 1 ? 'Next step' : 'Play', onclick: () => layerOp(l.layer, 'play') }, l.stepCount > 1 && l.state === 'playing' ? 'Next' : 'Play'),
      h('button', { class: 'btn small', onclick: () => layerOp(l.layer, 'stop') }, 'Stop'),
      h('button', { class: 'btn small danger', onclick: () => layerOp(l.layer, 'clear') }, 'Clear'),
      h('button', { class: 'btn small', title: 'Edit in the control panel', onclick: () => editLayer(l) }, 'Edit')),
  )));
}

async function layerOp(layer, op, body = {}) {
  try {
    body.skipAnimation = $('skipAnim').checked;
    await api('POST', `api/channels/${state.channel}/layers/${layer}/${op}`, body);
  } catch (e) {
    toast(`${op}: ${e.message}`, true);
  }
  refresh();
}

function editLayer(l) {
  const g = state.graphics.find((x) => x.id === l.graphicId);
  if (!g) return toast('That graphic is no longer in the library', true);
  select(g, l.data);
  state.editLayer = l.layer;
  renderLayers();
}

// ---------- graphics library ----------
async function loadGraphics() {
  try {
    state.graphics = await api('GET', 'api/graphics');
  } catch (e) {
    toast(`Graphics: ${e.message}`, true);
  }
  renderGraphics();
}

function renderGraphics() {
  const q = $('filter').value.trim().toLowerCase();
  const list = state.graphics.filter((g) => !q || `${g.name} ${g.description} ${g.package}`.toLowerCase().includes(q));
  if (!list.length) {
    setChildren($('glist'), `none:${state.graphics.length}`, () => [h('li', { class: 'muted', style: 'display:block;cursor:default' },
      state.graphics.length ? 'No match' : 'No graphics yet. Upload an OGraf package (.zip).')]);
    return;
  }
  setChildren($('glist'), JSON.stringify([state.selected?.id, list.map((g) => [g.id, g.name, g.version, g.thumbnail])]), () => list.map((g) => h('li', { class: state.selected?.id === g.id ? 'sel' : '', onclick: () => select(g) },
    g.thumbnail ? h('img', { src: g.thumbnail, alt: '', loading: 'lazy' }) : h('div', { class: 'noimg' }),
    h('div', { class: 't' }, g.name, h('small', {}, [g.version && `v${g.version}`, g.package].filter(Boolean).join(' · '))),
    h('button', { class: 'del', title: `Delete ${g.package}`, onclick: (e) => { e.stopPropagation(); delPackage(g); } }, '×'),
  )));
}

async function delPackage(g) {
  if (!confirm(`Delete "${g.name}" (package ${g.package}) from the library? Graphics already on air keep running.`)) return;
  try {
    await api('DELETE', `api/graphics/${encodeURIComponent(g.package)}`);
    for (const x of state.graphics) if (x.package === g.package) {
      localStorage.removeItem(`wk.data.${x.id}`);
      localStorage.removeItem(`wk.sound.${x.id}`);
    }
    if (state.selected?.package === g.package) select(null);
    toast(`Deleted ${g.name}`);
  } catch (e) {
    toast(e.message, true);
  }
  loadGraphics();
}

async function uploadFiles(files) {
  for (const f of files) {
    if (!/\.zip$/i.test(f.name)) { toast(`${f.name}: not a .zip`, true); continue; }
    toast(`Uploading ${f.name}…`);
    try {
      const r = await api('POST', `api/graphics?name=${encodeURIComponent(f.name)}`, f, true);
      toast(`Added ${r.added.map((g) => g.name).join(', ')}`);
      await loadGraphics();
      if (r.added[0]) select(state.graphics.find((g) => g.id === r.added[0].id));
    } catch (e) {
      toast(`${f.name}: ${e.message}`, true);
    }
  }
}

// ---------- sounds (played when a graphic comes in / goes out) ----------
// The choice is remembered per graphic in this browser, like its field values.
const savedSound = (id) => { try { return JSON.parse(localStorage.getItem(`wk.sound.${id}`)) || {}; } catch { return {}; } };

async function loadSounds() {
  try {
    state.sounds = await api('GET', 'api/audio');
  } catch (e) {
    toast(`Sounds: ${e.message}`, true);
    state.sounds = state.sounds || [];
  }
  fillSoundSelects();
}

function fillSoundSelects(want) {
  const sel = want || { in: $('aIn').value, out: $('aOut').value };
  for (const [id, key] of [['aIn', 'in'], ['aOut', 'out']]) {
    const s = $(id);
    s.replaceChildren(h('option', { value: '' }, 'No sound'),
      ...(state.sounds || []).map((a) => h('option', { value: a.name, selected: a.name === sel[key] }, a.name)));
    s.value = (state.sounds || []).some((a) => a.name === sel[key]) ? sel[key] : '';
  }
  updateSoundSummary();
}

function setSoundForm(g) {
  const s = g ? savedSound(g.id) : {};
  fillSoundSelects({ in: s.in || '', out: s.out || '' });
  $('aVol').value = Math.round((s.volume ?? 1) * 100);
  $('aVolOut').textContent = `${$('aVol').value}%`;
  $('aLoop').checked = !!s.loop;
  updateSoundSummary();
}

function updateSoundSummary() {
  const i = $('aIn').value, o = $('aOut').value;
  $('soundSum').textContent = i || o ? [i && `In: ${i}`, o && `Out: ${o}`].filter(Boolean).join(' · ') : 'None';
}

// {in, out, volume, loop}, or undefined when no sound is chosen.
function soundData() {
  const o = { in: $('aIn').value, out: $('aOut').value, volume: $('aVol').value / 100, loop: $('aLoop').checked };
  if (state.selected) localStorage.setItem(`wk.sound.${state.selected.id}`, JSON.stringify(o));
  return o.in || o.out ? o : undefined;
}

async function uploadSounds(files) {
  for (const f of files) {
    toast(`Uploading ${f.name}…`);
    try {
      await api('POST', `api/audio?name=${encodeURIComponent(f.name)}`, f, true);
      await loadSounds();
      if (!$('aIn').value) { $('aIn').value = f.name; updateSoundSummary(); }
      toast(`Added ${f.name}`);
    } catch (e) {
      toast(`${f.name}: ${e.message}`, true);
    }
  }
}

async function deleteSound() {
  const name = $('aIn').value || $('aOut').value;
  if (!name) return toast('Choose the sound to remove in one of the lists', true);
  if (!confirm(`Remove "${name}" from the sound library?`)) return;
  try {
    await api('DELETE', `api/audio/${encodeURIComponent(name)}`);
    toast(`Removed ${name}`);
  } catch (e) { toast(e.message, true); }
  loadSounds();
}

// ---------- control panel / schema form ----------
const saved = (id) => { try { return JSON.parse(localStorage.getItem(`wk.data.${id}`)) || null; } catch { return null; } };
const save = (id, data) => localStorage.setItem(`wk.data.${id}`, JSON.stringify(data));

function select(g, data) {
  state.selected = g;
  renderGraphics();
  $('ctlBody').hidden = !g;
  $('gName').textContent = g ? g.name : 'Select a graphic';
  $('gDesc').textContent = g ? g.description || '' : '';
  if (!g) return;
  if (!data) state.editLayer = null;
  buildForm(g.schema, data || saved(g.id) || {});
  setSoundForm(g);
  $('custom').replaceChildren(...(g.customActions || []).map((a) => h('button', {
    class: 'btn small', title: a.description || '', onclick: () => customAction(a),
  }, a.name || a.id)));
}

function buildForm(schema, values) {
  const form = $('form');
  form.replaceChildren();
  const props = schema?.properties || {};
  if (!Object.keys(props).length) form.append(h('p', { class: 'muted' }, 'This graphic has no fields.'));
  // Text, number and drop-down fields first, check boxes after them (stable sort keeps the schema order within each group).
  const entries = Object.entries(props).sort((a, b) => (a[1].type === 'boolean') - (b[1].type === 'boolean'));
  for (const [k, p] of entries) form.append(field(k, p, values[k]));
}

function defaultOf(p) {
  if (p.default !== undefined) return p.default;
  if (p.type === 'object') return Object.fromEntries(Object.entries(p.properties || {}).map(([k, q]) => [k, defaultOf(q)]));
  return undefined;
}

// Each field element carries .getValue() so the form can be read back without knowing its shape.
function field(key, p, value) {
  const title = p.title || key;
  const v = value !== undefined ? value : defaultOf(p);
  const hint = p.description ? h('div', { class: 'hint' }, p.description) : null;
  const gdd = p.gddType || '';
  let wrap;

  if (p.type === 'object' && p.properties) {
    const kids = Object.entries(p.properties).map(([k, q]) => field(k, q, v?.[k]));
    wrap = h('fieldset', {}, h('legend', {}, title), hint, ...kids);
    wrap.getValue = () => Object.fromEntries(kids.map((el) => [el.dataset.key, el.getValue()]).filter(([, x]) => x !== undefined));
  } else if (p.type === 'boolean') {
    const input = h('input', { type: 'checkbox', checked: !!v });
    wrap = h('label', { class: 'check' }, input, title);
    if (hint) wrap = h('div', {}, wrap, hint);
    wrap.getValue = () => input.checked;
  } else if (Array.isArray(p.enum)) {
    const labels = p.gddOptions?.labels || {};
    const sel = h('select', {}, ...p.enum.map((e) => h('option', { value: JSON.stringify(e), selected: e === v }, labels[e] ?? String(e))));
    wrap = h('label', {}, h('span', { class: 'lbl' }, title), sel, hint);
    wrap.getValue = () => JSON.parse(sel.value);
  } else if (p.type === 'number' || p.type === 'integer') {
    const input = h('input', { type: 'number', value: v ?? '', step: p.type === 'integer' ? 1 : 'any', min: p.minimum, max: p.maximum });
    wrap = h('label', {}, h('span', { class: 'lbl' }, title), input, hint);
    wrap.getValue = () => (input.value === '' ? undefined : Number(input.value));
  } else if (p.type === 'string' && /^color-rrggbb/.test(gdd)) {
    const text = h('input', { type: 'text', value: v ?? '' });
    const pick = h('input', { type: 'color', value: /^#[0-9a-f]{6}/i.test(v || '') ? v.slice(0, 7) : '#000000' });
    pick.addEventListener('input', () => { text.value = pick.value + (gdd === 'color-rrggbbaa' ? (text.value.slice(7, 9) || 'ff') : ''); });
    wrap = h('label', {}, h('span', { class: 'lbl' }, title), h('div', { class: 'color' }, pick, text), hint);
    wrap.getValue = () => text.value;
  } else if (p.type === 'string') {
    const multi = gdd === 'multi-line';
    const input = multi ? h('textarea', { value: v ?? '', maxLength: p.maxLength })
      : h('input', { type: 'text', value: v ?? '', maxLength: p.maxLength, placeholder: /file-path/.test(gdd) ? 'URL or path' : '' });
    wrap = h('label', {}, h('span', { class: 'lbl' }, title), input, hint);
    wrap.getValue = () => input.value;
  } else {
    // Arrays and anything else: edit as JSON.
    const ta = h('textarea', { value: JSON.stringify(v ?? (p.type === 'array' ? [] : null), null, 2) });
    wrap = h('label', {}, h('span', { class: 'lbl' }, `${title} (JSON)`), ta, hint);
    wrap.getValue = () => {
      try { ta.style.borderColor = ''; return JSON.parse(ta.value); } catch { ta.style.borderColor = 'var(--red)'; throw new Error(`${title}: not valid JSON`); }
    };
  }
  wrap.dataset.key = key;
  return wrap;
}

function formData() {
  const data = {};
  for (const el of $('form').children) if (el.getValue && el.dataset.key) {
    const v = el.getValue();
    if (v !== undefined) data[el.dataset.key] = v;
  }
  return data;
}

// The layer the control panel acts on: the one being edited, else the layer the selected graphic is on,
// else a new layer in front of everything.
function layerNo() {
  const c = chan(), g = state.selected;
  const ls = c ? c.layers : [];
  if (state.editLayer && ls.some((l) => l.layer === state.editLayer && (!g || l.graphicId === g.id))) return state.editLayer;
  const on = g && ls.find((l) => l.graphicId === g.id);
  if (on) return on.layer;
  return Math.min(99, ls.reduce((m, l) => Math.max(m, l.layer), 0) + 1);
}

async function control(op) {
  const g = state.selected;
  if (!g) return;
  let data;
  try { data = formData(); } catch (e) { return toast(e.message, true); }
  save(g.id, data);
  const layer = layerNo();
  const skip = $('skipAnim').checked;
  try {
    if (op === 'take' || op === 'cue') {
      const c = chan();
      const cur = c?.layers.find((l) => l.layer === layer);
      // Already this graphic on this layer and playing: a Take updates it instead of re-loading.
      if (op === 'take' && cur && cur.graphicId === g.id && cur.state === 'playing') {
        await api('POST', `api/channels/${state.channel}/layers/${layer}/update`, { data, skipAnimation: skip });
      } else {
        await api('POST', `api/channels/${state.channel}/layers/${layer}/load`, { graphicId: g.id, data, audio: soundData(), play: op === 'take' });
      }
    } else if (op === 'update') {
      await api('POST', `api/channels/${state.channel}/layers/${layer}/update`, { data, skipAnimation: skip });
    } else {
      await api('POST', `api/channels/${state.channel}/layers/${layer}/${op}`, { skipAnimation: skip });
    }
  } catch (e) {
    toast(`${op === 'cue' ? 'load' : op}: ${e.message}`, true);
  }
  refresh();
}

async function customAction(a) {
  let payload = {};
  if (a.schema && a.schema.properties && Object.keys(a.schema.properties).length) {
    const txt = prompt(`${a.name || a.id}: payload (JSON)`, JSON.stringify(defaultOf({ type: 'object', properties: a.schema.properties })));
    if (txt === null) return;
    try { payload = JSON.parse(txt); } catch { return toast('Payload is not valid JSON', true); }
  }
  layerOp(layerNo(), 'custom', { id: a.id, payload });
}

// ---------- preview ----------
const pv = $('preview'), pctx = pv.getContext('2d');
const off = document.createElement('canvas'), octx = off.getContext('2d');
let checker;

function checkerPattern() {
  const c = document.createElement('canvas');
  c.width = c.height = 16;
  const x = c.getContext('2d');
  x.fillStyle = '#8c8c8c'; x.fillRect(0, 0, 16, 16);
  x.fillStyle = '#c8c8c8'; x.fillRect(0, 0, 8, 8); x.fillRect(8, 8, 8, 8);
  return pctx.createPattern(c, 'repeat');
}

async function pollPreview() {
  if (document.hidden || state.previewBusy) return;
  state.previewBusy = true;
  // The server only sends the picture when it differs from the one shown (same keyer, same view).
  const shown = `${state.channel}/${state.view}`;
  const since = state.pvShown === shown ? state.pvFrame : 0;
  try {
    const r = await fetch(`api/channels/${state.channel}/preview?w=640&since=${since}`, { cache: 'no-store', signal: AbortSignal.timeout(15000) });
    if (!r.ok) throw new Error('no frame');
    if (r.headers.get('X-Unchanged')) { $('noFrame').hidden = true; return; }
    const w = +r.headers.get('X-Width'), hh = +r.headers.get('X-Height');
    const buf = new Uint8ClampedArray(await r.arrayBuffer());
    if (buf.length !== w * hh * 4) throw new Error('bad frame');
    const view = shown.split('/')[1];
    if (view === 'key') for (let i = 0; i < buf.length; i += 4) { buf[i] = buf[i + 1] = buf[i + 2] = buf[i + 3]; buf[i + 3] = 255; }
    if (view === 'fill') for (let i = 0; i < buf.length; i += 4) {
      const a = buf[i + 3]; buf[i] = buf[i] * a / 255; buf[i + 1] = buf[i + 1] * a / 255; buf[i + 2] = buf[i + 2] * a / 255; buf[i + 3] = 255;
    }
    if (off.width !== w || off.height !== hh) { off.width = w; off.height = hh; }   // resizing clears and reallocates
    octx.putImageData(new ImageData(buf, w, hh), 0, 0);
    if (pv.width !== w || pv.height !== hh) { pv.width = w; pv.height = hh; checker = null; }
    if (view === 'comp') {
      checker = checker || checkerPattern();
      pctx.fillStyle = checker;
      pctx.fillRect(0, 0, w, hh);
    } else {
      pctx.fillStyle = '#000'; pctx.fillRect(0, 0, w, hh);
    }
    pctx.drawImage(off, 0, 0);
    state.pvShown = shown;
    state.pvFrame = r.headers.get('X-Frame') || 0;
    $('noFrame').hidden = true;
  } catch {
    $('noFrame').hidden = false;
  } finally {
    state.previewBusy = false;
  }
}

// ---------- settings ----------
async function loadDevices() {
  try { state.devices = await api('GET', 'api/devices'); } catch (e) { toast(`Devices: ${e.message}`, true); }
}

function deviceOptions(sel, current, role) {
  const devs = (state.devices?.devices || []).filter((d) => d.canOutput);
  const keyer = role === 'keyer';
  const opts = [h('option', { value: '' }, '(choose)')];
  for (const d of devs) {
    // In use elsewhere: by another of our channels, or (as the DeckLink driver reports) another program.
    const mineElsewhere = d.mine && d.mine.channel !== state.channel;
    let note = '';
    let disabled = false;
    if (mineElsewhere) { note = ` (keyer ${d.mine.channel})`; disabled = true; }
    else if (d.busyPlayback && !d.mine) { note = ' (output busy: another program)'; disabled = true; }
    else if (d.busyCapture && d.duplex !== 'full') { note = ' (used as an input by another program)'; disabled = true; }
    else if (d.busyCapture) note = ' (its input is in use; the output side is free)';
    if (keyer && !d.externalKeying) { note = ' (no card keyer in this profile)'; disabled = true; }
    const where = keyer && d.keySdi ? `SDI ${d.sdi} fill + SDI ${d.keySdi} key` : `SDI ${d.sdi}`;
    opts.push(h('option', { value: d.id, selected: d.id === current, disabled: disabled && d.id !== current }, `${where} · ${d.name}${note}`));
  }
  sel.replaceChildren(...opts);
}

function keyModeNow() { return (document.querySelector('input[name=keyMode]:checked') || {}).value || 'dual'; }

function syncSettingsForm() {
  const km = keyModeNow(), c = chan();
  const st = c?.settings.output || {};
  deviceOptions($('sFill'), $('sFill').value || st.fillDevice, km === 'keyer' ? 'keyer' : 'fill');
  deviceOptions($('sKey'), $('sKey').value || st.keyDevice, 'key');
  $('fillLbl').textContent = km === 'keyer' ? 'Keyer output' : 'Fill output';
  $('keyRow').hidden = km !== 'dual';
  $('levelRow').hidden = km !== 'keyer';
  $('sLevelOut').textContent = $('sLevel').value;
  const devs = state.devices?.devices || [];
  let note = '';
  if (km === 'keyer' && !devs.some((d) => d.externalKeying))
    note = 'No output offers the card keyer in the current profile. On a DeckLink Quad 2 it needs the 4 × full-duplex profile (Blackmagic Desktop Video Setup), which changes every connector on the card. "Two outputs" works in any profile.';
  if (km === 'dual') {
    const f = devs.find((d) => d.id === $('sFill').value), k = devs.find((d) => d.id === $('sKey').value);
    if (f && k && f.cardId !== k.cardId) note = 'Key and fill are on different cards: they are only in step if both cards are locked to the same reference.';
  }
  $('sNote').textContent = note;
}

async function openSettings() {
  await loadDevices();
  const c = chan();
  if (!c) return;
  const s = c.settings;
  $('setCh').textContent = c.label;
  $('sLabel').value = s.label || '';
  $('sMode').replaceChildren(...(state.devices?.modes || []).map((m) => h('option', { value: m.name, selected: m.name === s.output.mode }, m.label)));
  for (const r of document.querySelectorAll('input[name=keyMode]')) r.checked = r.value === s.output.keyMode;
  $('sFill').value = ''; $('sKey').value = '';
  deviceOptions($('sFill'), s.output.fillDevice, s.output.keyMode === 'keyer' ? 'keyer' : 'fill');
  deviceOptions($('sKey'), s.output.keyDevice, 'key');
  $('sLevel').value = s.output.keyerLevel ?? 255;
  $('sPremul').checked = s.output.premultiplied !== false;
  $('sEnabled').checked = !!s.outputEnabled;
  $('sNdi').checked = !!s.ndi?.enabled;
  $('sNdiName').value = s.ndi?.name || '';
  $('sNdiName').placeholder = `WebKeyer ${s.label || c.id}`;
  $('sNdiNote').textContent = c.ndi && c.ndi.available === false ? 'This build has no NDI support (build with NDI_SDK_DIR).' : '';
  $('sOmt').checked = !!s.omt?.enabled;
  $('sOmtName').value = s.omt?.name || '';
  $('sOmtName').placeholder = `WebKeyer ${s.label || c.id}`;
  $('sErr').textContent = (c.settings.outputEnabled && !c.output.running ? c.output.error : '') ||
    (s.ndi?.enabled && !c.ndi?.running ? c.ndi?.error || '' : '') ||
    (s.omt?.enabled && !c.omt?.running ? c.omt?.error || '' : '');
  $('sDelCh').disabled = state.status.channels.length <= 1;
  $('sAddCh').disabled = state.status.channels.length >= state.status.maxChannels;
  syncSettingsForm();
  $('settings').showModal();
}

async function applySettings(e) {
  e.preventDefault();
  const body = {
    label: $('sLabel').value.trim(),
    outputEnabled: $('sEnabled').checked,
    ndi: { enabled: $('sNdi').checked, name: $('sNdiName').value.trim() },
    omt: { enabled: $('sOmt').checked, name: $('sOmtName').value.trim() },
    output: {
      mode: $('sMode').value, keyMode: keyModeNow(), fillDevice: $('sFill').value, keyDevice: keyModeNow() === 'dual' ? $('sKey').value : '',
      premultiplied: $('sPremul').checked, keyerLevel: +$('sLevel').value,
    },
  };
  $('sErr').textContent = '';
  $('sApply').disabled = true;
  try {
    await api('PUT', `api/channels/${state.channel}/settings`, body);
    $('settings').close();
    toast(body.outputEnabled || body.ndi.enabled || body.omt.enabled ? 'Output on' : 'Settings saved, output off');
  } catch (err) {
    $('sErr').textContent = err.message;
  } finally {
    $('sApply').disabled = false;
  }
  await loadDevices();
  refresh();
}

// ---------- wiring ----------
function init() {
  $('upload').addEventListener('change', (e) => { uploadFiles([...e.target.files]); e.target.value = ''; });
  const drop = $('drop');
  for (const ev of ['dragenter', 'dragover']) document.addEventListener(ev, (e) => { e.preventDefault(); drop.classList.add('over'); });
  for (const ev of ['dragleave', 'drop']) document.addEventListener(ev, (e) => { e.preventDefault(); if (ev === 'drop' || e.target === document.documentElement) drop.classList.remove('over'); });
  document.addEventListener('drop', (e) => uploadFiles([...(e.dataTransfer?.files || [])]));
  $('filter').addEventListener('input', renderGraphics);
  $('aUpload').addEventListener('change', (e) => { uploadSounds([...e.target.files]); e.target.value = ''; });
  $('aDelete').addEventListener('click', deleteSound);
  document.addEventListener('click', (e) => { if (!$('statusDD').contains(e.target)) $('statusDD').open = false; });
  $('aVol').addEventListener('input', () => { $('aVolOut').textContent = `${$('aVol').value}%`; });
  $('soundBox').addEventListener('change', () => { soundData(); updateSoundSummary(); });
  for (const b of document.querySelectorAll('.seg button')) b.addEventListener('click', () => {
    state.view = b.dataset.view;
    for (const x of document.querySelectorAll('.seg button')) x.classList.toggle('on', x === b);
  });
  $('take').addEventListener('click', () => control('take'));
  $('cue').addEventListener('click', () => control('cue'));
  $('update').addEventListener('click', () => control('update'));
  $('stop').addEventListener('click', () => control('stop'));
  $('clear').addEventListener('click', () => control('clear'));
  $('form').addEventListener('submit', (e) => { e.preventDefault(); control('take'); });
  $('resetForm').addEventListener('click', () => { if (state.selected) { localStorage.removeItem(`wk.data.${state.selected.id}`); buildForm(state.selected.schema, {}); } });
  $('clearAll').addEventListener('click', async () => {
    try { await api('POST', `api/channels/${state.channel}/clear`, {}); } catch (e) { toast(e.message, true); }
    refresh();
  });
  $('settingsBtn').addEventListener('click', openSettings);
  $('copyUrlBtn').addEventListener('click', copyOutputUrl);
  $('snapBtn').addEventListener('click', takeSnapshot);
  $('snapClear').addEventListener('click', async () => { if (confirm('Delete all saved snapshots?')) { await snapTx('readwrite', (s) => s.clear()); loadSnaps(); } });
  loadSnaps();
  $('setForm').addEventListener('change', syncSettingsForm);
  $('sLevel').addEventListener('input', () => { $('sLevelOut').textContent = $('sLevel').value; });
  $('sApply').addEventListener('click', applySettings);
  $('sAddCh').addEventListener('click', async () => {
    try {
      const c = await api('POST', 'api/channels', {});
      state.channel = c.id;
      $('settings').close();
      await refresh();
      openSettings();
    } catch (e) { $('sErr').textContent = e.message; }
  });
  $('sDelCh').addEventListener('click', async () => {
    const c = chan();
    if (!c || !confirm(`Remove ${c.label}? Its output stops and its graphics are cleared.`)) return;
    try {
      await api('DELETE', `api/channels/${c.id}`);
      $('settings').close();
      state.channel = 0;
      refresh();
    } catch (e) { $('sErr').textContent = e.message; }
  });

  document.addEventListener('visibilitychange', () => { if (!document.hidden) { refresh(); loadGraphics(); } });
  loadDevices().then(refresh);
  loadGraphics();
  loadSounds();
  setInterval(() => { if (!refreshing) refresh(); }, 1000);
  setInterval(pollPreview, 200);
  setInterval(() => { if (!document.hidden) loadGraphics(); }, 15000);
}


// ---------- snapshots ----------
// Full-resolution PNGs (with alpha) of the program output, kept in this browser (IndexedDB) until deleted.
const snapDb = new Promise((resolve, reject) => {
  const rq = indexedDB.open('webkeyer-snapshots', 1);
  rq.onupgradeneeded = () => rq.result.createObjectStore('snaps', { keyPath: 'id', autoIncrement: true });
  rq.onsuccess = () => resolve(rq.result);
  rq.onerror = () => reject(rq.error);
});
async function snapTx(mode, fn) {
  const db = await snapDb;
  return new Promise((resolve, reject) => {
    const tx = db.transaction('snaps', mode);
    const rq = fn(tx.objectStore('snaps'));
    tx.oncomplete = () => resolve(rq && rq.result);
    tx.onerror = () => reject(tx.error);
  });
}
const pad2 = (n) => String(n).padStart(2, '0');
function snapFileName(s) {
  const d = new Date(s.time);
  const stamp = `${d.getFullYear()}${pad2(d.getMonth() + 1)}${pad2(d.getDate())}-${pad2(d.getHours())}${pad2(d.getMinutes())}${pad2(d.getSeconds())}`;
  return `webkeyer-${s.label.replace(/[^\w-]+/g, '_')}-${stamp}.png`;
}
function canvasBlob(c) { return new Promise((res, rej) => c.toBlob((b) => (b ? res(b) : rej(new Error('PNG encode failed'))), 'image/png')); }

async function takeSnapshot() {
  try {
    const ch = chan();
    const r = await fetch(`api/channels/${state.channel}/preview?w=4096`, { cache: 'no-store' });
    if (!r.ok) throw new Error('No picture yet');
    const w = +r.headers.get('X-Width'), hh = +r.headers.get('X-Height');
    const buf = new Uint8ClampedArray(await r.arrayBuffer());
    if (buf.length !== w * hh * 4) throw new Error('Bad frame');
    const c = document.createElement('canvas');
    c.width = w; c.height = hh;
    c.getContext('2d').putImageData(new ImageData(buf, w, hh), 0, 0);
    const blob = await canvasBlob(c);
    const t = document.createElement('canvas');
    t.width = 192; t.height = Math.round(192 * hh / w);
    t.getContext('2d').drawImage(c, 0, 0, t.width, t.height);
    const thumb = await canvasBlob(t);
    await snapTx('readwrite', (s) => s.add({ channel: state.channel, label: ch ? ch.label : `Keyer ${state.channel}`, time: Date.now(), w, h: hh, blob, thumb }));
    toast(`Snapshot saved (${w}x${hh})`);
    loadSnaps();
  } catch (e) { toast(`Snapshot: ${e.message}`, true); }
}

function downloadSnap(s) {
  const url = URL.createObjectURL(s.blob);
  const a = h('a', { href: url, download: snapFileName(s) });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 10000);
}

const snapUrls = [];
async function loadSnaps() {
  let all = [];
  try { all = await snapTx('readonly', (s) => s.getAll()); } catch (e) { toast(`Snapshots unavailable: ${e.message}`, true); }
  all.sort((a, b) => b.time - a.time);
  snapUrls.splice(0).forEach((u) => URL.revokeObjectURL(u));
  $('snapEmpty').hidden = all.length > 0;
  $('snapClear').hidden = all.length === 0;
  $('snapList').replaceChildren(...all.map((s) => {
    const u = URL.createObjectURL(s.thumb); snapUrls.push(u);
    return h('li', {},
      h('img', { src: u, alt: '' }),
      h('div', { class: 't' }, s.label, h('small', {}, `${new Date(s.time).toLocaleString()} · ${s.w}x${s.h}`)),
      h('div', { class: 'acts' },
        h('button', { class: 'btn', onclick: () => downloadSnap(s) }, 'Download'),
        h('button', { class: 'del', title: 'Delete', onclick: async () => { await snapTx('readwrite', (st) => st.delete(s.id)); loadSnaps(); } }, '\u00d7')));
  }));
}

init();
