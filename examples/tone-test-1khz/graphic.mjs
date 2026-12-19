// 1 kHz test tone — OGraf graphic (v1). Tone plays between play and stop.

const CSS = `
:host { all: initial; position: absolute; inset: 0; display: block; overflow: hidden; pointer-events: none;
  font-family: "Segoe UI", Arial, Helvetica, sans-serif; }
.stage { position: absolute; left: 0; top: 0; width: 1920px; height: 1080px; transform-origin: 0 0; }
.badge { position: absolute; left: 80px; top: 80px; padding: 18px 34px; border-radius: 8px;
  background: #0a52b3; color: #fff; font-weight: 700; font-size: 56px; letter-spacing: 1px;
  box-shadow: 0 3px 10px rgba(0,0,0,.4); opacity: 0; transition: opacity .25s ease; }
.badge.on { opacity: 1; }
.badge small { display: block; font-size: 26px; font-weight: 500; opacity: .85; letter-spacing: .5px; margin-top: 4px; }
`;

class ToneTest extends HTMLElement {
  constructor() {
    super();
    this._root = this.attachShadow({ mode: "open" });
    this._data = {};
    this._root.innerHTML = `<style>${CSS}</style>
      <div class="stage"><div class="badge"><span class="t"></span><small class="s"></small></div></div>`;
    this._stage = this._root.querySelector(".stage");
    this._badge = this._root.querySelector(".badge");
  }

  async load(params) {
    this._data = (params && params.data) || {};
    this._fit();
    this._ro = new ResizeObserver(() => this._fit());
    this._ro.observe(this);
    this._text();
    return { statusCode: 200 };
  }

  async dispose() {
    this._stopTone();
    const ctx = this._ctx;
    this._ctx = null;
    if (ctx) setTimeout(() => ctx.close().catch(() => {}), 200); // after the fade-out
    if (this._ro) this._ro.disconnect();
    this._root.innerHTML = "";
    return { statusCode: 200 };
  }

  async playAction() {
    this._badge.classList.add("on");
    this._startTone();
    return { statusCode: 200 };
  }

  async stopAction() {
    this._badge.classList.remove("on");
    this._stopTone();
    return { statusCode: 200 };
  }

  async updateAction(params) {
    this._data = Object.assign({}, this._data, (params && params.data) || {});
    this._text();
    if (this._osc) {
      this._osc.frequency.value = this._freq();
      this._gain.gain.value = this._amp();
    }
    return { statusCode: 200 };
  }

  async customAction() { return { statusCode: 200 }; }

  _freq() { return Math.min(20000, Math.max(20, Number(this._data.frequency) || 1000)); }
  _level() { const l = Number(this._data.level); return isNaN(l) ? -20 : Math.min(0, Math.max(-60, l)); }
  _amp() { return Math.pow(10, this._level() / 20); }

  _text() {
    this._root.querySelector(".t").textContent = this._data.label || "1 kHz TONE";
    this._root.querySelector(".s").textContent = `${this._freq()} Hz  ·  ${this._level()} dBFS`;
  }

  _startTone() {
    if (this._osc) return;
    const ctx = this._ctx || (this._ctx = new (window.AudioContext || window.webkitAudioContext)());
    if (ctx.state !== "running") ctx.resume().catch(() => {});
    this._osc = ctx.createOscillator();
    this._osc.type = "sine";
    this._osc.frequency.value = this._freq();
    this._gain = ctx.createGain();
    this._gain.gain.value = 0;
    this._osc.connect(this._gain).connect(ctx.destination);
    this._osc.start();
    this._gain.gain.setTargetAtTime(this._amp(), ctx.currentTime, 0.01); // short fade-in, no click
  }

  _stopTone() {
    if (!this._osc) return;
    const osc = this._osc, gain = this._gain, ctx = this._ctx;
    this._osc = this._gain = null;
    gain.gain.setTargetAtTime(0, ctx.currentTime, 0.01);
    setTimeout(() => { try { osc.stop(); osc.disconnect(); gain.disconnect(); } catch (e) {} }, 150);
  }

  _fit() {
    const w = this.clientWidth || this.getBoundingClientRect().width || 1920;
    this._stage.style.transform = `scale(${w / 1920})`;
  }
}

export default ToneTest;
if (!customElements.get("tone-test-1khz")) customElements.define("tone-test-1khz", ToneTest);
