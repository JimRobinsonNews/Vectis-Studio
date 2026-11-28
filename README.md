# Vectis Studio

**A hybrid between OBS and a TriCaster: control-room switching, simple as a Mac app.**

Vectis Studio is a live-production switcher for macOS built on NDI. It has the feel of a hardware switcher: Preview/Program buses, cut, auto transition, T-bar, DSKs, DDR players, a real mixer. It is also as easy to start with as OBS: install it, open it, and go live to YouTube or Facebook. There is no rack, no licence dongle and no scene-collection wizard.

![Vectis Studio running a demo show: six inputs, preview and program, keyers, players, music, mixer, lower thirds, streaming and recording](docs/screenshot.jpg)

## Why a hybrid?

Vectis Studio borrows the workflow of a hardware production switcher (Preview and Program buses, cut, auto, T-bar, keyers, players, a mixer) and wraps it in a light, free-to-start Mac app that anyone can learn in an afternoon. It sends and receives NDI, so it works alongside the tools you already use.

## What's in the box

- **6 sources**: NDI, USB and built-in cameras, web pages as sources. Live previews with VU meters.
- **Preview / Program** with cut, auto transition and T-bar.
- **2 DSKs** for watermarks and HTML graphics, plus **2 DDR** video players with autoplay when they go live.
- **Audio mixer**: faders, mutes, USB mics, a music player, and a monitor for the program feed, with a master **compressor and limiter**.
- **Capture a browser (or any app) window** with its sound as an input, using macOS ScreenCaptureKit.
- **Conference mix-minus** to send the show to a Zoom or Google Meet call without echoing the callers back. See [CONFERENCE.md](CONFERENCE.md).
- **NDI program out** for OBS, vMix, Studio Monitor or any other NDI receiver.
- **Live weather** powered by Meteomatics: a 5-day forecast, a live bug in the DSK and a fullscreen source, set by ZIP code.
- **Lower thirds**: 1-line, 2-line, headline banner and 4 memory slots.
- **Go live** to YouTube, Facebook or any RTMP/RTMPS destination.
- **Record** the program to MP4 and drop clips straight into a DDR.
- **Vectis Remote**: an iPad or phone control surface over Wi-Fi, PIN-paired, with no video.
- **Projects**: save and reopen your whole show.
- A native window and a menu-bar item, with warnings before you quit while live, recording or being watched.

## Installing the download (and why macOS complains)

Full disclosure: I'm too cheap to pay Apple $99 a year for a Developer ID certificate. So the DMG isn't notarized, and macOS will warn you the first time you open it. The app is the same either way. Nothing is disabled, and you only do this once:

1. Download `Vectis-Studio-0.2.dmg` from the [Releases page](https://github.com/JimRobinsonNews/Vectis-Studio/releases), open it, and drag **Vectis Studio** into Applications.
2. Double-click it. macOS says it can't verify the app. Click **Done**.
3. Right-click the app → **Open** → **Open**.
   - On macOS 15 or later, if there's no Open button, go to **System Settings → Privacy & Security**, scroll down, and click **Open Anyway** next to the Vectis Studio message.
   - Or skip all that with one command in Terminal:
     `xattr -dr com.apple.quarantine "/Applications/Vectis Studio.app"`
4. After that it opens normally every time. Each new version needs the same step once.

If you'd rather not trust a stranger's binary, build it yourself (below). It's all here.

## Build and run

Requirements: macOS, Xcode command-line tools, CMake, and the [NDI SDK v6](https://ndi.video/for-developers/ndi-sdk/) (not included, licence terms apply).

```bash
# put the NDI SDK in vendor/ndi-sdk, then:
./run.sh          # development launch
./package.sh      # builds dist/Vectis Studio.app and a .dmg
```

See [CONFERENCE.md](CONFERENCE.md) for window capture, mix-minus and dynamics, [SHARING.md](SHARING.md) for signing and notarization, [REMOTE.md](REMOTE.md) for the Wi-Fi remote, and [RECORDING.md](RECORDING.md) for recording.

## Contact Jim for upgraded weather

The live weather in Vectis Studio runs on Meteomatics weather data. If you want upgraded, commercial-grade weather for your own broadcasts, products or operations, reach out to Jim directly: [Jim Robinson on the Meteomatics experts page](https://www.meteomatics.com/en/experts/jim-robinson/?utm_source=github&utm_medium=readme&utm_campaign=vectis-studio&utm_content=contact-jim). On that page, click **Expert Call** to get in touch.

## Legal

- **Source code**: MIT License, see [LICENSE](LICENSE).
- **The downloadable app / DMG** includes the NDI library and is distributed under the [End User License Agreement](EULA.md), which includes terms required by NDI. By installing it you accept the EULA.
- **Third-party software**: full notices and licence texts in [engine/THIRD-PARTY-NOTICES.txt](engine/THIRD-PARTY-NOTICES.txt).
- **No warranty.** Live production depends on your hardware and network. Test before you go live. Weather data is informational only; don't use it for safety-critical decisions.
- **Trademarks.** NDI® is a registered trademark of Vizrt NDI AB, and Vectis Studio is not a product of, or endorsed by, NDI. Vectis Studio is independent software. It is not affiliated with, endorsed by or sponsored by Vizrt, NewTek, TriCaster, the OBS Project, vMix, Apple, YouTube, Google, Meta or Facebook. Those names are trademarks of their owners and appear here only to describe compatibility or to give context. "Vectis Studio" and the Vectis logo are not licensed under the MIT License.
- **Meteomatics.** Weather features need your own Meteomatics API account. The Meteomatics name and logo are trademarks of their owner and are shown with attribution ("Weather powered by Meteomatics"); they are not licensed under the MIT License.
- **Your content.** You are responsible for having the rights and consents for anything you stream or record, and for following each platform's terms.
