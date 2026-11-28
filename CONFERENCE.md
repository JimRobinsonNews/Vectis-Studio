# Zoom / Google Meet with Vectis Studio (mix-minus), window capture, and dynamics

## 1. Capture a browser window (or any app window) with its sound

On any input, open the source menu and choose **Window → Capture a window + its audio…**, then pick the window. Browser windows are listed first. The picture comes in letterboxed to 1920×1080, and the sound of the app that owns the window comes with it (a Google Meet tab brings Chrome's audio, a Zoom window brings Zoom's audio).

- macOS asks for **Screen Recording** permission the first time (System Settings → Privacy & Security → Screen & System Audio Recording). Switch Vectis Studio on, then reopen the app.
- Vectis Studio never offers its own windows, and never captures its own sound, so there is no feedback loop.
- The window must stay open and not minimized. Windows can be on another desktop or partly covered.
- Because window ids change, a saved project reconnects by the window's name ("Google Chrome — My Page"). If the window is not open, the input shows an error and stays dark.
- **Updating the app:** the free, ad-hoc-signed build changes its signature on every update, so macOS asks for Screen Recording permission again after each new version. A Developer ID-signed build keeps it.

## 2. Mix-minus for a conference call

A mix-minus is the show's audio **minus the callers**, so they hear everything except their own voices. Without it they hear an echo.

**One-time setup**

1. Install a virtual audio cable such as [BlackHole 2ch](https://existential.audio/blackhole/) (free). It shows up as both a microphone and a speaker.
2. In Zoom or Meet, choose the cable as the **microphone**. (Zoom: Settings → Audio. Meet: ⚙ Settings → Audio.) Choose your **headphones** as the speaker, so you can hear the callers.
3. In Vectis Studio, capture the call window as an input (section 1). This brings in the callers' video and sound.
4. In the **Conference** panel:
   - **Send to** = the cable.
   - **Callers are on** = that input.
   - Press **SEND**.

**What happens**

- The send is your program mix (cameras' sound, mics, music, players) **without** the input the callers are on. A limiter at −1 dBFS stops it clipping.
- The callers' sound is always heard in the program mix, so your stream or recording hears them, even when their window is not the picture on air. Use the input's MUTE to silence them.
- Use the **Level** slider to set how loud you are in the call. The bar shows what the call hears.
- If **SEND** is on and no input is chosen, the panel warns that the callers will hear themselves.

**Tips**

- Use headphones. If you also turn on *Monitor program* with speakers, a live mic will feed back.
- Do not choose the same cable as your *Monitor program* output.
- Test with a friend before going live.

## 3. Compressor and limiter

The **Dynamics** panel sits on the master bus, after the master fader, so it shapes what the NDI output, stream and recording get.

- **Compressor**: threshold, ratio, attack, release, makeup gain, with a soft knee. The bar shows how many dB it is turning down.
- **Limiter**: a fast peak limiter with an adjustable ceiling (−1 dB is a good default). Peaks never go above it.
- **Speech preset** is a good starting point for voices: threshold −20 dB, 3:1, 8 ms attack, 140 ms release, +3 dB makeup, limiter at −1 dB.
- Both are off until you turn them on. Settings are saved with the project.
