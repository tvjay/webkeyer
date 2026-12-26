WebKeyer 0.1.11 for Macs with Apple silicon (M1 or later, macOS 13 or later).

**New since 0.1.4:** everything in [WebKeyer 0.1.11](https://github.com/tvjay/webkeyer/releases/tag/v0.1.11), including PNG and JPG graphics, a browser source that starts with the take, and settings changes that no longer interrupt the other outputs.

**Install:** open the DMG and drag WebKeyer to Applications. The control page is at http://127.0.0.1:8400.

**Read this first**
- The app isn't notarized by Apple, so macOS blocks it the first time. Try to open it once, then go to **System Settings > Privacy & Security** and click **Open Anyway**.
- NDI and OMT are not in the Mac version yet. It has the DeckLink SDI output, the full-screen Display output and the browser source.
- DeckLink SDI output is verified on Mac version 0.1.4. It has not been retested with a card on 0.1.11 yet.
- The control page is open to your network with no password. Set an API key in Settings on a shared network.
