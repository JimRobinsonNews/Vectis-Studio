# Vectis Studio

**The control-room power of a TriCaster. The approachability of OBS. One native Mac app.**

Vectis Studio is a live-production switcher for macOS built on NDI. It has the feel of a hardware switcher: Preview/Program buses, cut, auto transition, T-bar, DSKs, DDR players, a real mixer. It is also as easy to start with as OBS: install it, open it, and go live to YouTube or Facebook. There is no rack, no licence dongle and no scene-collection wizard.

## Why a hybrid?

| | OBS | TriCaster | **Vectis Studio** |
|---|---|---|---|
| Free / light on a Mac | ✅ | ❌ (dedicated hardware) | ✅ |
| Preview / Program with cut, auto, T-bar | ⚠️ studio mode | ✅ | ✅ |
| NDI in and out | plugin | ✅ | ✅ built in |
| DDR players, DSKs, audio mixer | partial | ✅ | ✅ |
| Live weather graphics | ❌ | ❌ | ✅ Meteomatics 5-day |
| Control from an iPad | third-party | extra | ✅ built in |
| Stream + record | ✅ | ✅ | ✅ |

## What's in the box

- **6 sources**: NDI, USB and built-in cameras, web pages as sources. Live previews with VU meters.
- **Preview / Program** with cut, auto transition and T-bar.
- **2 DSKs** for watermarks and HTML graphics, plus **2 DDR** video players with autoplay when they go live.
- **Audio mixer**: faders, mutes, USB mics, a music player, and a monitor for the program feed.
- **NDI program out** for OBS, vMix, Studio Monitor or any other NDI receiver.
- **Live weather** powered by Meteomatics: a 5-day forecast, a live bug in the DSK and a fullscreen source, set by ZIP code.
- **Lower thirds**: 1-line, 2-line, headline banner and 4 memory slots.
- **Go live** to YouTube, Facebook or any RTMP/RTMPS destination.
- **Record** the program to MP4 and drop clips straight into a DDR.
- **Vectis Remote**: an iPad or phone control surface over Wi-Fi, PIN-paired, with no video.
- **Projects**: save and reopen your whole show.
- A native window and a menu-bar item, with warnings before you quit while live, recording or being watched.

## Build and run

Requirements: macOS, Xcode command-line tools, CMake, and the [NDI SDK v6](https://ndi.video/for-developers/ndi-sdk/) (not included, licence terms apply).

```bash
# put the NDI SDK in vendor/ndi-sdk, then:
./run.sh          # development launch
./package.sh      # builds dist/Vectis Studio.app and a .dmg
```

See [SHARING.md](SHARING.md) for signing and notarization, [REMOTE.md](REMOTE.md) for the Wi-Fi remote, and [RECORDING.md](RECORDING.md) for recording.

## Notes

NDI® is a registered trademark of Vizrt NDI AB. Third-party licences are listed in [engine/THIRD-PARTY-NOTICES.txt](engine/THIRD-PARTY-NOTICES.txt). 

Weather is optional. If you have a Meteomatics API account, click **Connect Meteomatics…** in the Weather panel and enter your credentials. They are stored only on your Mac (`~/.vectis-studio/`), never in projects or this repo.
