WebKeyer 0.1.17 for Macs with Apple silicon (M1 or later, macOS 13 or later).

**New since 0.1.11**
- The browser source (`output.html`) shows WebKeyer's finished picture and sound as video, so it always matches the other outputs and makes no data calls of its own. Add `&mode=render` to the address for the old behavior.
- A graphic that is deleted and uploaded again runs its new code.
- The toolbar shows the Mac's CPU load.

**Install:** open the DMG and drag WebKeyer to Applications. The control page is at http://127.0.0.1:8400.

**Read this first**
- The app isn't notarized by Apple, so macOS blocks it the first time. Try to open it once, then go to **System Settings > Privacy & Security** and click **Open Anyway**.
- NDI and OMT are not in the Mac version yet. It has the DeckLink SDI output, the full-screen Display output and the browser source.
- DeckLink SDI output is verified on Mac version 0.1.4. It has not been retested with a card since.
- The control page is open to your network with no password. Set an API key in Settings on a shared network.

The app includes a small build of [FFmpeg](https://ffmpeg.org) 7.1.6 (LGPL 2.1), made from unmodified source by `tools/ci/build_ffmpeg_mac.sh`.
