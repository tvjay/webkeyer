# WebKeyer

**Broadcast graphics from the web, straight onto your SDI, NDI and OMT outputs.**

WebKeyer plays [EBU OGraf](https://ograf.ebu.io/) HTML5 graphics (lower thirds, tickers, scoreboards, clocks, bugs)
with full transparency. It renders them off-screen in Chromium and delivers the same picture three ways at once:

* **SDI fill + key** on Blackmagic DeckLink cards, for a vision mixer's keyer;
* **NDI** with alpha, one source per channel (OBS, vMix, Studio Monitor and any NDI receiver);
* **Open Media Transport (OMT)** with alpha, one source per channel (for example the OBS OMT plugin).

It runs as a service on Debian 13. You drop OGraf `.zip` packages onto its web page (port 8400), pick a graphic, fill
in its fields and press **Take**, or drive everything from the HTTP API. Several layers can be on air at once, a
keyer has a live preview (key + fill, key only or fill only), and a browser-source URL lets OBS or vMix mirror the
picture without any capture hardware.

![WebKeyer control page: graphics library, live program preview with the SDI, NDI and OMT output status, and the fields of the selected Lower third](screenshots/webkeyer-page.png)

*The control page: your graphics on the left, the live program preview and what is on air in the middle, and the
fields of the selected graphic with Take, Load, Update, Stop and Clear on the right. The pills along the top show the
running outputs.*

## Requirements

* Debian 13 (trixie), x86-64
* A Blackmagic DeckLink card with SDI outputs and Blackmagic Desktop Video (driver) installed
* For WebGL graphics: a GPU with a Vulkan driver (tested with NVIDIA, `nvidia-vulkan-icd`). Without one, set
  `"gpu": false` and WebKeyer renders on the CPU (fine for plain HTML/CSS graphics, heavy for shaders).

## How it works

```
OGraf .zip ──upload──► library (/var/lib/webkeyer/graphics)
                              │  ES module + manifest
                              ▼
  web page ──commands──► channel ──► off-screen Chromium page (1920×1080 CSS px, transparent)
                              │          OGraf load / playAction / updateAction / stopAction / customAction
                              │          one layer per graphic, stacked by layer number
                              ▼  premultiplied BGRA, paced by the SDI clock (external begin-frames)
                        SDI output (DeckLink scheduled playback)
                          two outputs:  fill on SDI a, key (alpha as luma) on SDI b
                          card keyer:   IDeckLinkKeyer, fill + key from one full-duplex sub-device
                          fill only
```

* **Two outputs** needs the card in half duplex (a Quad 2 in **8 × half duplex**). Both outputs run from the card's clock;
  WebKeyer checks twice a second that they show the same frame (scheduled stream time) and that their video timing is
  in phase (hardware clock), and restarts both outputs if the key ever comes up a frame off.
* **Card keyer** uses the DeckLink's own external keyer: fill on the sub-device's output connector, key on its partner.
  This needs the card in full duplex (a Quad 2 in **4 × full duplex**).
* An output does not start while the card is in the wrong profile for its mode. The settings page offers to switch the
  card and only does so after you accept: every connector on the card changes, other programs using the card are
  interrupted, and WebKeyer may restart (graphics on air are cleared). If the switch fails the old profile is put back.
  Cards without a choice of profiles are not affected.
* The fill is **premultiplied** by default (that is how Chromium renders); set the switcher's key to *pre-multiplied*.
* **Fill only** mode draws the graphics over a background color you choose (`output.background`, black by default).
  Untick "Premultiplied fill" to send straight fill instead.
* Where the card doesn't take RGB for a format (e.g. 1080p 59.94 on a Quad 2 half-duplex output), WebKeyer converts to
  8-bit 4:2:2 itself (BT.709, video levels).
* WebGL (used by OGraf Studio's shader backgrounds) runs on the GPU through Vulkan; `"gpu": false` in the config
  renders it on the CPU instead (SwiftShader, much heavier).
* Graphics are laid out at 1920×1080 CSS pixels whatever the output format; 720p outputs scale the page.
* Interlaced formats are rendered at the frame rate (one picture per frame, both fields from it).

## Operating

1. **Output settings** → video format, *Two outputs* (or *Card keyer*), fill and key connectors, **Output on**, Apply.
   Connectors another program is already using (as the DeckLink driver reports) are marked and can't be picked.
2. **Upload** (or drop) an OGraf `.zip` from OGraf Studio or any OGraf v1 graphic.
3. Pick the graphic, set the layer and the fields (built from the graphic's schema), then **Take** (load + play).
   *Take* on a graphic that is already on air updates it in place. **Load** cues it without playing.
   **Update**, **Stop** (animates out), **Clear** (removes it). Multi-step graphics: *Play* again = next step.
4. The preview shows the real rendered frames: fill over a checkerboard, fill, or key.

### NDI output (optional)

Each channel can also send its picture as an **NDI source with alpha** (key included, one stream), independent of the
SDI output: tick **NDI output on** in Output settings (source name defaults to `WebKeyer <channel>`). The channel's video
format sets the NDI resolution and frame rate (interlaced formats go out progressive at the frame rate).

* Build with the NDI SDK for Linux: `NDI_SDK_DIR=/path/to/"NDI SDK for Linux" ./build.sh`. Only its headers are used and
  none are shipped here; without `NDI_SDK_DIR` the app builds with NDI off.
* Run with the NDI runtime installed (`libndi.so.6`, from https://ndi.video/tools/). It is loaded when an NDI output starts,
  from `NDI_RUNTIME_DIR_V6`, the folder of the executable, or the system library path. Without it the NDI output reports an error
  and everything else works.
* The NDI SDK is under its own license (https://ndi.link/ndisdk_license), not GPL; don't redistribute `libndi` with a WebKeyer
  package unless that license allows it for you.

### Open Media Transport output (optional)

Each channel can also send an **OMT source with alpha** (https://openmediatransport.org): tick **OMT output on** in Output
settings. Like NDI it is one stream with the key included, independent of the SDI and NDI outputs. The renderer's
premultiplied BGRA goes out as is, flagged premultiplied; the library compresses it (VMX1) for receivers that want it.

* Uses [libomt](https://github.com/openmediatransport/libomt) (MIT). Its header is in `third_party/libomt/`; the library
  itself is loaded when an OMT output starts, from `OMT_RUNTIME_DIR`, the folder of the executable, or the system library
  path. It needs `libvmx.so` beside it. No prebuilt Linux binary is published: build libomt (and libvmx) from source with the
  .NET 10 SDK (`build/buildlinuxx64.sh` in the libomt repo, with libomtnet checked out next to it).
* On a system with IPv6 turned off (kernel `ipv6.disable=1`) stock libomtnet fails ("Address family not supported");
  apply `third_party/libomt/libomtnet-no-ipv6.patch` to libomtnet (`patch -p1` from its root) before building libomt.
  Also set `DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1` for processes that load libomt without ICU (WebKeyer does this itself).
* Without the library the OMT output reports an error and everything else works.

Nothing goes out on SDI until **Output on** is applied; the outputs come back on by themselves after a restart,
with nothing on air.

## Audio

Anything a channel's page plays is captured from Chromium (48 kHz stereo) and sent out with the picture on
every output that is on: embedded in the SDI **fill** output (16-bit, the key output carries none), and as
audio with the NDI and OMT sources. Each output takes the exact number of samples per video frame (800/801
at 59.94 fps), so sound stays in step with the picture. Silence is sent when nothing plays.

Sources of sound:
- **Layer sounds**: in the control panel, choose a sound for "when it comes in" and "when it goes out",
  a volume, and whether the "in" sound loops until the graphic stops. It applies when the graphic is loaded
  or taken. Upload files with *Add sound* (.wav .mp3 .ogg .opus .flac .m4a .aac); they live in
  `<state>/audio`. API: `GET/POST /api/audio?name=…`, `DELETE /api/audio/<name>`, and the `audio` field
  `{in, out, volume, loop}` of the layer `load` request.
- **The graphic's own sound**: an OGraf graphic that plays audio itself (an `<audio>` element or Web Audio)
  is captured the same way.

The browser-source page (`output.html`) plays the same layer sounds, so OBS and vMix hear them too.

## Install (Debian 13)

```
sudo apt install ./webkeyer_0.1.4_amd64.deb
```

Needs Blackmagic Desktop Video (`desktopvideo`) and, for GPU WebGL, the NVIDIA Vulkan driver (`nvidia-vulkan-icd`).
Config: `/etc/webkeyer/config.json` (port, API key and basic auth, channels, upload limit, `gpu`). State and graphics:
`/var/lib/webkeyer`. Log: `journalctl -u webkeyer`.

## Build

On Debian 13 with g++, cmake, zlib1g-dev, nlohmann-json3-dev, the DeckLink SDK and a CEF binary distribution
(linux64 *minimal*, from https://cef-builds.spotifycdn.com):

```
DECKLINK_SDK_DIR=~/LinuxSDK CEF_DIR=~/cef/cef_binary_..._linux64_minimal ./build.sh   # build/dist/
VERSION=0.1.4 ./packaging/build-deb.sh                                                 # build/webkeyer_0.1.4_amd64.deb
```

Run a test copy without installing: `build/dist/webkeyer --port 8401 --state /tmp/wk --www build/dist/www`.

The DeckLink SDK and CEF are not part of this repository; download them yourself under their own licences.

## macOS (Apple silicon)

WebKeyer also builds as a Mac app: the same control page and renderer, with SDI through a DeckLink card (Blackmagic
Desktop Video installed) and an extra **Display** output, a full-screen window on any display or adapter (fill on one
display, optionally the key as grey on a second). NDI and OMT are not built on macOS yet.

Needs the Xcode command line tools, `brew install cmake nlohmann-json`, the DeckLink SDK (macOS) and a CEF
"macosarm64 minimal" distribution:

```
DECKLINK_SDK_DIR="~/Downloads/Blackmagic DeckLink SDK 16.0" CEF_DIR=~/cef/current ./build-mac.sh   # build/mac/WebKeyer.app
```

The app has a Dock icon and a menu bar item (open the control page, output settings, quit). Settings and graphics
live in `~/Library/Application Support/WebKeyer`. The bundle is ad-hoc signed; sign it with a Developer ID and notarize
it before giving it to others. The web page listens on port 8400 on all interfaces: set an API key (Settings) on a shared network.

## HTTP API

| Method | Path | Body / notes |
|---|---|---|
| GET | `/api/status` | channels with settings, output status, layers |
| GET | `/api/devices` | DeckLink outputs, connectors, whether another program is using them; video formats |
| POST | `/api/devices/keyer-profile` | switch the card to full duplex for the card keyer: `{confirm: true, card}` (`card` = `cardId`, only needed with several cards). Answers `restarting: true` when WebKeyer restarts |
| POST | `/api/devices/dual-profile` | the same, to half duplex for two outputs |
| GET | `/api/graphics` | library |
| POST | `/api/graphics?name=file.zip` | the zip as the request body |
| POST | `/api/pages` | add a web page (URL) as a graphic: `{name, url, width, height, x, y, scale, transition: fade\|cut, reloadMinutes, fields}`. `{{field}}` in the url is filled from `fields` (name -> default). The same name replaces the earlier page. It then loads like any graphic (`graphicId` from `/api/graphics`, `kind: "page"`) |
| DELETE | `/api/graphics/<package>` | |
| POST | `/api/channels` | add a channel |
| PUT | `/api/channels/<n>/settings` | `{label, outputEnabled, ndi:{enabled, name}, omt:{enabled, name}, output:{mode, keyMode: dual\|keyer\|fill, fillDevice, keyDevice, premultiplied, keyerLevel}}` |
| DELETE | `/api/channels/<n>` | |
| POST | `/api/channels/<n>/layers/<layer>/load` | `{graphicId, data, play}` |
| POST | `/api/channels/<n>/layers/<layer>/name` | `{name}`: call this layer by name from now on (1-32 letters, digits, `-` `_`, not only digits). An empty name removes it. A name belongs to one layer; reusing it moves it. `load` also takes `layerName` |
| GET | `/api/channels/<n>/layers/names` | the names in use on this channel and the layer number each points to |
| GET | `/api/channels/<n>/layers` | every loaded layer: graphic, fields (`data`), `state` (loaded, playing, stopped), `layerName` when it has one |
| GET | `/api/channels/<n>/layers/<layer>` | one layer, plus the graphic's field `schema` and `customActions` |
| POST | `/api/channels/<n>/layers/<layer>/on` | `{data, skipAnimation}`: optional field changes, then bring it on air. Does nothing more if it is already on air |
| POST | `/api/channels/<n>/layers/<layer>/off` | `{skipAnimation}`: animate out; the graphic stays loaded, `on` brings it back. Does nothing if it is not on air |
| POST | `/api/channels/<n>/layers/<layer>/play` | `{delta, goto, skipAnimation}` (next step: play again) |
| POST | `/api/channels/<n>/layers/<layer>/update` | `{data, play, skipAnimation}`: only the fields you send change; `play: true` also brings it on air |
| POST | `/api/channels/<n>/layers/<layer>/stop` | `{skipAnimation}` |
| POST | `/api/channels/<n>/layers/<layer>/custom` | `{id, payload}` |
| POST | `/api/channels/<n>/layers/<layer>/clear` | |
| POST | `/api/channels/<n>/clear` | clears every layer |
| GET | `/api/channels/<n>/preview?w=640` | raw RGBA (straight alpha), size in `X-Width` / `X-Height`; add `&since=<X-Frame of the last answer>` to get an empty answer with `X-Unchanged: 1` while the picture is the same |
| GET | `/api/channels/<n>/mirror?since=0&epoch=` | the commands that rebuild the current picture; used by the browser-source page |
| GET | `/api/health` | short status for monitoring: ok, version, per channel output state and what is on air |

**Browser source (OBS, vMix, ...):** the **Copy URL** button on the control page copies `http://<server>:8400/output.html?channel=<n>`.
Use it as a 1920x1080 browser source; the page has a transparent background and mirrors what is on air. If basic auth is
on, the source needs the same sign-in.

The status JSON also carries diagnostics the page does not show: `output.frames`, `late`, `dropped`, `frameWorkUs`
(time to prepare an output frame), `resyncs`, `pixelFormat`, and `paints` (frames Chromium has drawn).

**Driving a layer from a button box (Companion, Stream Deck, a browser):** every layer action except `load` also answers
`GET`, with the fields in the query string. `play`, `skipAnimation`, `delta` and `goto` are options, every other
parameter is a field of the graphic (write `data.<field>` if a field has one of those names). Values are typed by the
graphic's schema.

```
GET /api/channels/1/layers/1/update?headline=Alex%20Morgan    change one field
GET /api/channels/1/layers/1/on?headline=Alex%20Morgan        set it and bring layer 1 on air
GET /api/channels/1/layers/1/off                              take layer 1 off air
```

**Layer names:** anywhere a layer number goes in a URL, a name works too (`/api/channels/1/layers/lowerthird/on`, case
does not matter). Names are kept across restarts (`layernames.json` in the state folder), so they can stay set while the
layer itself is empty; the layer's graphic is gone after a restart, as before.

Typical sequence for a lower third on layer 1: `load` once (cued, nothing on air), then `on` with the name, `update` for
the next name while it is on air, `off` when done. `GET /api/channels/<n>/layers/<layer>` lists the field names.

Example: `curl -X POST -d '{"graphicId":"<id>","data":{"headline":"Alex Morgan"},"play":true}' http://your-server:8400/api/channels/1/layers/10/load`

## Notes and limits

* Uploaded graphics run as JavaScript inside Chromium on the server (no Chromium sandbox: it runs as a hardened
  systemd service instead). Only let trusted people upload; turn on auth in the config for shared networks (`http.auth`, or the API key box on the settings page, which applies at once: an `apiKey` for scripts and tools, sent as `Authorization: Bearer <key>` or `X-API-Key: <key>`, and/or a `user` and `password` for browsers).
* Environment: `WEBKEYER_INTERNAL_FRAMES=1` lets Chromium pace its own frames instead of the output clock (debugging);
  `WEBKEYER_CEF_LOG=1` turns on Chromium warnings in the log.
* With the output off, the renderer only draws while a preview page is open or a command is being carried out (a browser-source page renders by itself).
* SDI embedded audio is on the fill output only; the key output carries none.
* OGraf non-real-time rendering (`goToTime`, `setActionsSchedule`) is not used: WebKeyer plays graphics live.

## Licence

WebKeyer is free software under the [GNU General Public License v3.0 or later](LICENSE).
The packages it builds bundle the Chromium Embedded Framework (BSD licence) and Chromium (see the CREDITS file shipped
with them), and the DeckLink API dispatch code from the Blackmagic DeckLink SDK under Blackmagic's SDK licence.
DeckLink and Desktop Video are trademarks of Blackmagic Design; WebKeyer is not affiliated with Blackmagic Design or the EBU.

## Web pages as graphics

`POST /api/pages` (or **Add page** on the control page) turns a web address into a library entry. It loads, takes,
updates and clears like any graphic, on any layer, and goes out on SDI, NDI and OMT with the rest.

- The page runs in an iframe on its layer, 1920x1080 unless you set width, height, x, y and scale (all editable per load).
- **Take** fades it in, **Clear/stop** fades it out (transition `cut` switches instantly).
- **Update** changes the fields: if the address changes (the `url` field, or a `{{field}}` in it) the page reloads; otherwise the page gets `postMessage({type:"wk-update", data})`. Custom action `reload` reloads; any other id arrives as `postMessage({type:"wk-action", id, payload})`.
- Pages that want a transparent key must have a transparent background (no background on `html`/`body`).
- Sites that forbid being shown in a frame (`X-Frame-Options` / CSP `frame-ancestors`, e.g. google.com) show a "blocked" icon instead of the page; this cannot be worked around from inside WebKeyer.
