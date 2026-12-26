// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
//
// WebKeyer renderer: runs inside the off-screen Chromium of one channel. Hosts OGraf v1 graphics
// (ES modules whose default export is a class extending HTMLElement) on numbered layers.
// The server sends commands with window.wkHost.cmd({...}); answers go back as console messages
// "@@wk {json}", which the server reads.

const stage = document.getElementById('stage');
const layers = new Map();   // layer number -> { wrap, el, queue }
let tagSeq = 0;
const tags = new Map();     // module namespace -> custom element name

function report(o) {
  let s;
  try { s = JSON.stringify(o); } catch { s = JSON.stringify({ ...o, result: null }); }
  console.log('@@wk ' + s);
}
function log(text) { report({ event: 'log', text }); }

window.addEventListener('error', (e) => {
  const where = e.filename ? ` (${e.filename.split('/').pop().split('?')[0]}:${e.lineno})` : '';
  log(`error: ${e.message}${where}`);
});
window.addEventListener('unhandledrejection', (e) => {
  log(`error: ${(e.reason && (e.reason.message || e.reason)) || 'unhandled promise rejection'}`);
});

function withTimeout(p, ms, what) {
  return new Promise((resolve, reject) => {
    const t = setTimeout(() => reject(Object.assign(new Error(`${what} did not finish within ${ms / 1000} s`), { timedOut: true })), ms);
    Promise.resolve(p).then((v) => { clearTimeout(t); resolve(v); }, (e) => { clearTimeout(t); reject(e); });
  });
}

// OGraf methods resolve with an optional ReturnPayload { statusCode, statusMessage, ... }.
function checkPayload(r, what) {
  if (r && typeof r === 'object' && typeof r.statusCode === 'number' && r.statusCode >= 400) {
    throw new Error(`${what}: ${r.statusMessage || 'error ' + r.statusCode}`);
  }
  return r === undefined ? null : r;
}

function need(n) {
  const l = layers.get(n);
  if (!l) throw new Error(`nothing loaded on layer ${n}`);
  return l;
}

// Sounds attached to a layer: audio = { in, out, volume, loop } (file names in the sound library).
// "in" starts with the first play, "out" with stop; a looping "in" sound ends when the layer stops or is
// cleared. The server captures what this page plays and sends it out with the picture.
function playSound(l, name, loop) {
  const a = new Audio(new URL('/audio/' + encodeURIComponent(name), location.origin).href);
  a.volume = Math.max(0, Math.min(1, l.audio.volume ?? 1));
  a.loop = !!loop;
  l.sounds.add(a);
  a.addEventListener('ended', () => l.sounds.delete(a));
  a.play().catch((e) => { l.sounds.delete(a); log(`warning: sound ${name}: ${e.message || e}`); });
}
function stopSounds(l, loopingOnly) {
  for (const a of [...l.sounds]) if (!loopingOnly || a.loop) { a.pause(); l.sounds.delete(a); }
}

async function clearLayer(n) {
  const l = layers.get(n);
  if (!l) return;
  layers.delete(n);
  stopSounds(l, true);   // a looping bed ends with the layer; an "out" sting still finishes
  try {
    if (typeof l.el.dispose === 'function') await withTimeout(l.el.dispose({}), 3000, 'dispose');
  } catch (e) {
    log(`warning: layer ${n}: ${e.message}`);
  }
  l.wrap.remove();
}

function placeLayer(wrap, n) {
  // Keep DOM order = layer order (z-index alone is not enough for some stacking contexts).
  const after = [...stage.children].find((c) => Number(c.dataset.layer) > n);
  stage.insertBefore(wrap, after || null);
}

const ops = {
  async load(c) {
    await clearLayer(c.layer);
    const mod = await import(c.url);
    const Graphic = mod.default;
    if (typeof Graphic !== 'function') {
      throw new Error('the graphic module has no default export (an HTMLElement class)');
    }
    // One element name per module: definitions can never be removed, so reloading must not add new ones.
    let tag = tags.get(mod);
    if (!tag) {
      tag = `wk-graphic-${++tagSeq}`;
      customElements.define(tag, class extends Graphic {});
      tags.set(mod, tag);
    }
    const wrap = document.createElement('div');
    wrap.className = 'layer';
    wrap.dataset.layer = String(c.layer);
    wrap.style.zIndex = String(c.layer);
    const el = document.createElement(tag);
    wrap.appendChild(el);
    placeLayer(wrap, c.layer);
    const entry = { wrap, el, audio: c.audio || {}, sounds: new Set(), inPlayed: false };
    layers.set(c.layer, entry);
    let settled = false;
    const loading = (async () => el.load({
      data: c.data,
      renderType: 'realtime',
      renderCharacteristics: { resolution: { width: 1920, height: 1080 }, frameRate: c.fps },
    }))().finally(() => { settled = true; });
    try {
      const r = await withTimeout(loading, 15000, 'load');
      return checkPayload(r, 'load');
    } catch (e) {
      if (layers.get(c.layer) === entry) layers.delete(c.layer);
      wrap.remove();
      // Let the graphic stop its timers; one that is still loading may start some later, so again after that.
      const dispose = async () => { try { if (typeof el.dispose === 'function') await el.dispose({}); } catch { /* it failed to load anyway */ } };
      dispose();
      if (!settled) loading.then(dispose, dispose);
      throw e;
    }
  },
  async play(c) {
    const l = need(c.layer);
    const { el } = l;
    if (!l.inPlayed) {
      l.inPlayed = true;
      if (l.audio.in && !c.skipAnimation) playSound(l, l.audio.in, l.audio.loop);
    }
    const p = { skipAnimation: !!c.skipAnimation };
    if (c.goto !== undefined && c.goto !== null) p.goto = c.goto;
    else p.delta = c.delta ?? 1;
    return checkPayload(await withTimeout(el.playAction(p), 30000, 'play'), 'play');
  },
  async update(c) {
    const { el } = need(c.layer);
    return checkPayload(await withTimeout(el.updateAction({ data: c.data, skipAnimation: !!c.skipAnimation }), 30000, 'update'), 'update');
  },
  async stop(c) {
    const l = need(c.layer);
    const { el } = l;
    if (l.inPlayed) {
      l.inPlayed = false;
      stopSounds(l);
      if (l.audio.out && !c.skipAnimation) playSound(l, l.audio.out, false);
    }
    return checkPayload(await withTimeout(el.stopAction({ skipAnimation: !!c.skipAnimation }), 30000, 'stop'), 'stop');
  },
  async custom(c) {
    const { el } = need(c.layer);
    if (typeof el.customAction !== 'function') throw new Error('this graphic has no custom actions');
    return checkPayload(await withTimeout(el.customAction({ id: c.actionId, payload: c.payload }), 30000, 'custom action'), 'custom action');
  },
  async clear(c) {
    await clearLayer(c.layer);
    return null;
  },
  async swap(c) {
    // Exchange the layer numbers (stacking order) of two loaded layers without touching the graphics.
    const a = need(c.layer), b = need(c.other);
    layers.set(c.layer, b);
    layers.set(c.other, a);
    for (const [n, e] of [[c.layer, b], [c.other, a]]) {
      e.wrap.dataset.layer = String(n);
      e.wrap.style.zIndex = String(n);
    }
    // z-index decides the stacking (layers are absolutely positioned siblings); the DOM nodes stay put so
    // running graphics are not disconnected and restarted.
    return null;
  },
};

// One queue per layer: a play right after a load waits for the load; other layers aren't held up.
const queues = new Map();

// A module stays in memory until the page is reloaded, and every upload of a graphic is a new one. After many of
// them the page is started afresh, once nothing has been loaded and nothing asked for a while.
const MAX_MODULES = 40;
let idleTimer;
function watchIdle() {
  clearTimeout(idleTimer);
  if (tags.size >= MAX_MODULES) idleTimer = setTimeout(() => { if (!layers.size) window.wkHost.recycle(); }, 30000);
}

window.wkHost = {
  recycle() { report({ event: 'recycle' }); },   // output.html, which has no server side, reloads itself instead
  cmd(c) {
    clearTimeout(idleTimer);
    const key = c.layer ?? -1;
    const prev = queues.get(key) || Promise.resolve();
    const run = prev.then(async () => {
      try {
        const op = ops[c.op];
        if (!op) throw new Error(`unknown command ${c.op}`);
        const result = await op(c);
        report({ event: 'reply', id: c.id, ok: true, result: result ?? null });
      } catch (e) {
        report({ event: 'reply', id: c.id, ok: false, error: String((e && e.message) || e), timedOut: !!(e && e.timedOut) });
      }
    });
    queues.set(key, run);
    run.then(watchIdle);
  },
};

report({ event: 'ready' });
