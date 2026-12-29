// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
// output.html: shows WebKeyer's finished picture. It arrives as H.264 in fragmented MP4 over a WebSocket, twice
// as high as the picture: premultiplied color on top, alpha as grey below. WebGL puts the two together.
// Seconds of video to keep in hand: more rides out a shaky network, less is closer to live. &delay=<ms> changes it.
const TARGET = Math.min(5000, Math.max(20, Number(new URLSearchParams(location.search).get('delay')) || 200)) / 1000;

const VERT = 'attribute vec2 p; varying vec2 v; void main() { v = vec2(p.x, 1.0 - p.y) ; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }';
const FRAG = `precision highp float; varying vec2 v; uniform sampler2D t;
void main() {
  float a = clamp((texture2D(t, vec2(v.x, 0.5 + v.y * 0.5)).g - 0.008) / 0.984, 0.0, 1.0);
  gl_FragColor = vec4(min(texture2D(t, vec2(v.x, v.y * 0.5)).rgb, vec3(a)), a);
}`;

function painter(canvas) {
  const gl = canvas.getContext('webgl', { alpha: true, premultipliedAlpha: true, antialias: false, depth: false });
  if (!gl) return null;
  const prog = gl.createProgram();
  for (const [type, src] of [[gl.VERTEX_SHADER, VERT], [gl.FRAGMENT_SHADER, FRAG]]) {
    const s = gl.createShader(type);
    gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(prog, s);
  }
  gl.linkProgram(prog);
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) return null;
  gl.useProgram(prog);
  gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer());
  gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([0, 0, 1, 0, 0, 1, 1, 1]), gl.STATIC_DRAW);
  const p = gl.getAttribLocation(prog, 'p');
  gl.enableVertexAttribArray(p); gl.vertexAttribPointer(p, 2, gl.FLOAT, false, 0, 0);
  gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());
  for (const [k, val] of [[gl.TEXTURE_MIN_FILTER, gl.NEAREST], [gl.TEXTURE_MAG_FILTER, gl.NEAREST], [gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE], [gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE]]) gl.texParameteri(gl.TEXTURE_2D, k, val);
  return (video) => {
    const w = video.videoWidth, h = video.videoHeight / 2;
    if (!w) return;
    if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; gl.viewport(0, 0, w, h); }
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, video);
    gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
  };
}

export function start(channel, fallback) {
  const canvas = document.createElement('canvas');
  canvas.id = 'picture';
  document.body.append(canvas);
  const paint = painter(canvas);
  let ws, video, done = false, failures = 0, shown = 0;
  const giveUp = (why) => {
    if (done) return;
    done = true;
    try { ws?.close(); } catch { /* closed already */ }
    video?.remove(); canvas.remove();
    fallback(why);
  };
  if (!paint || !window.MediaSource) return giveUp('this browser cannot show it');
  canvas.addEventListener('webglcontextlost', () => location.reload());

  // Sound: allowed at once in OBS and vMix; an ordinary browser wants a click on the page first.
  const play = async (v) => {
    try { await v.play(); } catch (e) {
      if (e.name !== 'NotAllowedError') return;
      v.muted = true;
      v.play().catch(() => {});
      addEventListener('pointerdown', () => { if (video) video.muted = false; }, { once: true });
    }
  };

  function connect() {
    if (done) return;
    const url = new URL(`api/channels/${channel}/stream`, location.href);
    url.protocol = url.protocol === 'https:' ? 'wss:' : 'ws:';
    const sock = ws = new WebSocket(url);
    sock.binaryType = 'arraybuffer';
    let ms, sb, timer, v, heard = performance.now();
    const tracks = {};   // 'v' and 'a': { sb, queue }
    const pump = (t) => {
      if (!t.sb || t.sb.updating || ms.readyState !== 'open' || !t.queue.length) return;
      const all = new Uint8Array(t.queue.reduce((s, b) => s + b.length, 0));
      let at = 0;
      for (const b of t.queue.splice(0)) { all.set(b, at); at += b.length; }
      try { t.sb.appendBuffer(all); } catch (e) { console.warn('WebKeyer:', e.message); sock.close(); }
    };
    const keepUp = () => {   // stay close to live, without visible jumps when possible
      if (!sb || !v.buffered.length) return;
      const i = v.buffered.length - 1, end = v.buffered.end(i), behind = end - v.currentTime;
      if (behind > 0.6 || behind < 0 || v.currentTime < v.buffered.start(i)) v.currentTime = Math.max(v.buffered.start(i), end - TARGET);
      else v.playbackRate = behind > TARGET * 2.5 ? 1.08 : behind > TARGET * 1.6 ? 1.03 : behind < TARGET * 0.4 ? 0.97 : 1;
      if (v.paused) play(v);
      for (const { sb: b, queue } of Object.values(tracks)) {   // forget what has been shown
        if (b && !b.updating && !queue.length && b.buffered.length && v.currentTime - b.buffered.start(0) > 12) b.remove(0, v.currentTime - 4);
      }
    };
    sock.onmessage = (e) => {
      heard = performance.now();
      if (typeof e.data !== 'string') {
        const d = new Uint8Array(e.data), t = tracks[String.fromCharCode(d[0])];
        if (t) { t.queue.push(d.subarray(1)); pump(t); }
        return;
      }
      const m = JSON.parse(e.data);
      if (m.error) { giveUp(m.error); return; }
      if (!MediaSource.isTypeSupported(m.video) || !MediaSource.isTypeSupported(m.audio)) { giveUp('this browser cannot play H.264 video'); return; }
      v = document.createElement('video');
      v.playsInline = true; v.disableRemotePlayback = true;
      tracks.v = { queue: [] }; tracks.a = { queue: [] };
      ms = new MediaSource();
      ms.addEventListener('sourceopen', () => {
        ms.duration = Infinity;
        for (const [t, mime] of [[tracks.v, m.video], [tracks.a, m.audio]]) {
          t.sb = ms.addSourceBuffer(mime);
          t.sb.addEventListener('updateend', () => { keepUp(); pump(t); });
        }
        sb = tracks.v.sb;
        pump(tracks.v); pump(tracks.a);
      }, { once: true });
      const old = video;
      video = v;
      v.src = URL.createObjectURL(ms);
      document.body.append(v);
      v.onerror = () => { console.warn('WebKeyer: video:', v.error?.message); if (!shown && ++failures > 3) giveUp('the video cannot be decoded'); else sock.close(); };
      // On the page's own refresh: a video element nobody sees gets its "new frame" event only once a second.
      let at = -1;
      const frame = () => {
        if (video !== v || done) return;
        if (v.readyState >= 2 && v.currentTime !== at) {
          if (at < 0 && old) { URL.revokeObjectURL(old.src); old.remove(); }
          at = v.currentTime;
          paint(v); shown++; failures = 0;
        }
        requestAnimationFrame(frame);
      };
      requestAnimationFrame(frame);
      play(v);
    };
    timer = setInterval(() => { keepUp(); if (performance.now() - heard > 8000) sock.close(); }, 100);
    sock.onclose = () => {   // the last picture stays up while it connects again
      clearInterval(timer);
      if (!done) setTimeout(connect, Math.min(3000, 250 * 2 ** Math.min(4, failures++)));
    };
  }
  window.wkOutput = { get video() { return video; }, get shown() { return shown; } };   // for checking from the console
  connect();
}
