HTML graphics for live TV: SDI key and fill, NDI and OMT.

![Control page](https://raw.githubusercontent.com/tvjay/webkeyer/v0.1.17/screenshots/webkeyer-control.png)

| Download | For |
| --- | --- |
| `webkeyer_0.1.17_amd64.deb` | Debian 13, x86-64 |
| `WebKeyer-0.1.17-mac.dmg` | Mac with Apple silicon, macOS 13 or later (in testing) |

**New since 0.1.11**
- **The browser source shows the real picture:** `output.html` now plays WebKeyer's finished picture and sound as video, so it matches the other outputs and makes no data calls of its own. It runs a few tenths of a second behind.
- **GPU and CPU load in the toolbar:** GPU and video encoder load, or CPU load on a Mac and when WebKeyer draws on the CPU.

**Fixed**
- A graphic that is deleted and uploaded again now runs its new code. Before, the old version could come back.

**Good to know**
- Add `&mode=render` to the browser source address for the old behavior, or `&delay=400` (milliseconds) for a shaky network.
- The new browser source has been tested in Chrome, not yet in OBS or vMix.
- The control page is open to your network with no password. Set an API key in Settings on a shared network.

## Install on Debian 13

`sudo apt install ./webkeyer_0.1.17_amd64.deb`

The browser source's video needs `ffmpeg`, which `apt` installs along with WebKeyer by default. It uses an NVIDIA GPU's encoder when there is one, else the CPU. Without ffmpeg, the page draws the graphics itself, as before.

## Install on a Mac

Open the DMG and drag WebKeyer to Applications. The control page is at http://127.0.0.1:8400.

- The app isn't notarized by Apple, so macOS blocks it the first time. Try to open it once, then go to **System Settings > Privacy & Security** and click **Open Anyway**.
- It has the DeckLink SDI output (verified with a card, needs Blackmagic Desktop Video), a full-screen Display output and the browser source. NDI and OMT are not in the Mac version yet.
- The app includes a small build of [FFmpeg](https://ffmpeg.org) 7.1.6 (LGPL 2.1), made from unmodified source by `tools/ci/build_ffmpeg_mac.sh`.
