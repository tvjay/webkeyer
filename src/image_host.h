// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#pragma once
// A PNG dropped on the library becomes an OGraf package built from these two parts: the module below (one image
// shown full frame with a fade) and the manifest, whose id, name and description are filled in per upload.
static const char kImageModule[] = R"WKMJS(// Image graphic made by WebKeyer from an uploaded PNG: shows it full frame (1920x1080) with a fade in/out.
const DEFAULTS = { image: "image.png", fit: "contain", fadeMs: 500, opacity: 100 };
const FITS = ["contain", "cover", "fill"];
const STEPS = 1;

// Relative names (like the default image.png) load from inside this package; URLs, data: and /paths are used as given.
function resolveSrc(u) { return /^([a-z][a-z0-9+.-]*:|\/)/i.test(u) ? u : new URL("./" + u, import.meta.url).href; }
function merge(base, d) { const o = { ...base }; if (d) for (const k of Object.keys(d)) if (d[k] !== undefined && d[k] !== null) o[k] = d[k]; return o; }
const ok = (extra) => Object.assign({ statusCode: 200 }, extra);

class Gfx extends HTMLElement {
  constructor() {
    super();
    this._root = this.attachShadow({ mode: "open" });
    this._data = { ...DEFAULTS };
    this._on = false;
    this._root.innerHTML = `<style>
:host { all: initial; position: absolute; inset: 0; display: block; overflow: hidden; pointer-events: none; }
.stage { position: absolute; left: 0; top: 0; width: 1920px; height: 1080px; transform-origin: 0 0; }
img { position: absolute; inset: 0; width: 100%; height: 100%; object-fit: contain; opacity: 0; transition: opacity .5s ease; }
img[hidden] { display: none; }
</style><div class="stage"><img alt="" hidden></div>`;
    this._stage = this._root.querySelector(".stage");
    this._img = this._root.querySelector("img");
  }
  async load(params) {
    if (params && params.renderType && params.renderType !== "realtime") return { statusCode: 400, statusMessage: "Only realtime is supported" };
    this._data = merge(DEFAULTS, params && params.data);
    this._fit();
    this._ro = new ResizeObserver(() => this._fit());
    this._ro.observe(this);
    await this._render(true);
    return ok();
  }
  async dispose() { if (this._ro) this._ro.disconnect(); this._root.innerHTML = ""; return ok(); }
  _fit() {
    const w = this.clientWidth || this.getBoundingClientRect().width || 1920;
    this._stage.style.transform = `scale(${w / 1920})`;
  }
  _ms() { const n = Number(this._data.fadeMs); return Number.isFinite(n) ? Math.max(0, Math.min(5000, n)) : 500; }
  _apply(skip) {
    const img = this._img, op = Math.max(0, Math.min(100, Number(this._data.opacity) || 0)) / 100;
    img.style.transition = skip ? "none" : `opacity ${this._ms()}ms ease`;
    img.style.opacity = this._on ? String(op) : "0";
    if (skip) void img.offsetWidth;
    return skip ? Promise.resolve() : new Promise(r => setTimeout(r, this._ms()));
  }
  async _render(first) {
    const d = this._data, img = this._img, raw = String(d.image || "").trim(), u = raw ? resolveSrc(raw) : "";
    img.style.objectFit = FITS.includes(d.fit) ? d.fit : "contain";
    if (!u) { img.removeAttribute("src"); img.hidden = true; return; }
    img.hidden = false;
    if (img.getAttribute("src") !== u) {
      img.src = u;
      try { await img.decode(); } catch (e) { /* missing or bad image: stay transparent */ }
    }
    if (!first) this._apply(true);
  }
  async playAction(params) {
    const p = params || {};
    const skip = !!p.skipAnimation;
    const target = typeof p.goto === "number" && p.goto >= 0 ? p.goto : (this._on ? 0 : -1) + (typeof p.delta === "number" ? p.delta : 1);
    if (target >= STEPS) return this.stopAction({ skipAnimation: skip });
    if (!this._on) { this._on = true; await this._apply(skip); }
    return ok({ currentStep: 0 });
  }
  async stopAction(params) {
    this._on = false;
    await this._apply(!!(params && params.skipAnimation));
    return ok();
  }
  async updateAction(params) {
    this._data = merge(this._data, params && params.data);
    await this._render(false);
    return ok();
  }
  async customAction(params) { return { statusCode: 404, statusMessage: "Unknown action " + (params && params.id) }; }
}
export default Gfx;
if (!customElements.get("wk-image")) customElements.define("wk-image", Gfx);
)WKMJS";

static const char kImageManifest[] = R"WKJSON({
  "$schema": "https://ograf.ebu.io/v1/specification/json-schemas/graphics/schema.json",
  "id": "image",
  "name": "Fullscreen PNG",
  "description": "Shows one PNG/image full screen (1920x1080) with a fade in/out. Reusable template for any fullscreen graphic: by default it shows the bundled image.png.",
  "version": "1.0.0",
  "v_layer": 0,
  "main": "graphic.mjs",
  "supportsRealTime": true,
  "supportsNonRealTime": false,
  "stepCount": 1,
  "actionDurations": [
    {
      "type": "playAction",
      "duration": 0,
      "steps": [
        {
          "step": 0,
          "duration": 500
        }
      ]
    },
    {
      "type": "updateAction",
      "duration": 0
    },
    {
      "type": "stopAction",
      "duration": 500
    }
  ],
  "renderRequirements": [
    {
      "resolution": {
        "width": {
          "exact": 1920
        },
        "height": {
          "exact": 1080
        }
      },
      "accessToPublicInternet": {
        "exact": false
      }
    }
  ],
  "schema": {
    "type": "object",
    "properties": {
      "image": {
        "type": "string",
        "title": "Image (file in package, URL or path)",
        "default": "image.png",
        "gddType": "file-path/image-path",
        "gddOptions": {}
      },
      "fit": {
        "type": "string",
        "title": "Fit",
        "default": "contain",
        "enum": [
          "contain",
          "cover",
          "fill"
        ]
      },
      "fadeMs": {
        "type": "number",
        "title": "Fade in/out (ms)",
        "default": 500,
        "gddType": "number",
        "minimum": 0,
        "maximum": 5000
      },
      "opacity": {
        "type": "number",
        "title": "Opacity (%)",
        "default": 100,
        "gddType": "number",
        "minimum": 0,
        "maximum": 100
      }
    },
    "required": []
  }
})WKJSON";
