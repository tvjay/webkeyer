// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
// output.html?mode=render: draws the channel's graphics in this browser, from the commands WebKeyer got.
export async function start(channel) {
  await import('./render/render.js');
  const stage = document.getElementById('stage');
  // Fit the 1920x1080 stage to whatever size the browser source has.
  const fit = () => { stage.style.transform = `scale(${innerWidth / 1920}, ${innerHeight / 1080})`; };
  addEventListener('resize', fit); fit();

  // Up to three open pages let the server hold the answer until something happens. A browser allows only a few
  // connections per server and OBS shares them between its sources, so with more pages open they ask 10 times a second.
  const others = new Map(), me = Math.random();
  const bc = new BroadcastChannel('webkeyer-output');
  bc.onmessage = (e) => others.set(e.data, Date.now());
  setInterval(() => bc.postMessage(me), 1000);
  bc.postMessage(me);
  const crowded = () => {
    for (const [id, t] of others) if (Date.now() - t > 5000) others.delete(id);
    return others.size >= 3;
  };
  window.wkHost.recycle = () => location.reload();

  let since = 0, epoch = '', first = true, nextId = 0;
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  let failures = 0;
  while (true) {
    let pause = 100;
    try {
      const wait = first || crowded() ? 0 : 5000, asked = performance.now();
      const r = await fetch(`api/channels/${channel}/mirror?since=${since}&epoch=${encodeURIComponent(epoch)}&wait=${wait}`, { cache: 'no-store', signal: AbortSignal.timeout(20000) });
      if (!r.ok) throw new Error(r.status);
      const j = await r.json();
      if (j.reset && !first) { location.reload(); await sleep(60000); }
      const replay = first;   // late join: show the current picture without playing the animations
      epoch = j.epoch;
      for (const c of j.cmds) {
        const cmd = { ...c, id: 'm' + (++nextId) };
        if (cmd.url) { const u = new URL(cmd.url, location.href); cmd.url = u.pathname + u.search; }
        if (replay && cmd.op !== 'load') cmd.skipAnimation = true;
        window.wkHost.cmd(cmd);
        since = Math.max(since, c.seq);
      }
      since = Math.max(since, j.seq);
      first = false;
      failures = 0;
      if (wait && (j.cmds.length || performance.now() - asked > 1000)) pause = 0;
    } catch (e) { failures++; /* server not reachable: keep what is on screen and retry */ }
    await sleep(failures ? Math.min(5000, 250 * failures) : pause);
  }
}
