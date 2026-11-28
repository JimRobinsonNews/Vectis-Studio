#pragma once
// macOS-specific services: main run loop, file dialogs, image decode, offscreen web pages, media player.
#include "common.hpp"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace plat {

void runMainLoop();
void openURL(const std::string& url);
void showMainWindow(const std::string& url);                       // native window hosting the control surface (Dock icon + menus)
void setQuitWarningProvider(std::function<std::string()> f);       // non-empty text => Quit asks first (live stream / NDI viewers)                              // default browser
void installStatusItem(int port, const std::string& projectsDir);   // menu-bar item: Open / Projects / Quit
  // blocks; must be called on the main thread

// Native open dialog. kind: "video" | "audio" | "image" | "html" | "project". Safe to call from any non-main thread.
std::vector<std::string> pickFiles(const std::string& kind, bool multiple);

// Blocking HTTP GET (system TLS). user/pass => HTTP Basic auth.
struct HttpResult { int status = 0; std::string body, err; };
HttpResult httpGet(const std::string& url, const std::string& user, const std::string& pass, int timeoutSec);

// Native save dialog; returns the chosen path or "" if cancelled. Safe from any non-main thread.
std::string saveFile(const std::string& suggestedName, const std::string& ext, const std::string& dir);

// Decode an image to premultiplied BGRA, scaled to targetW (0 = native size).
FramePtr loadImage(const std::string& path, int targetW);

// Render a web page (http(s) URL or local file path) offscreen at w x h, ~30 fps, delivered to cb
// as premultiplied BGRA (on the main thread). Re-using an id replaces the previous page.
void webStart(int id, const std::string& target, int w, int h, bool transparent, std::function<void(FramePtr)> cb);
void webStop(int id);
void webSetRate(int id, int fps);  // capture rate for a web page (1..30); lets idle pages cost almost nothing

// Local capture devices (USB webcams, built-in camera, USB audio interfaces / mics).
struct Device { std::string id, name; };
std::vector<Device> listCameras();
std::vector<Device> listMics();
// 0 = not asked yet, 1 = restricted, 2 = denied, 3 = authorized
int accessStatus(bool video);
void camStart(int id, const std::string& deviceId, std::function<void(FramePtr)> cb);  // BGRA frames
void camStop(int id);
void micStart(int id, const std::string& deviceId, AudioRing& ring);                   // 48 kHz stereo float
void micStop(int id);

// Program monitor: plays `ring` (48 kHz stereo float) on an output device ("" = system default).
std::vector<Device> listOutputs();
int monitorStart(const std::string& deviceId, AudioRing& ring, std::atomic<float>& volume);  // 0 = ok, else OSStatus
void monitorStop();
// Conference send (mix-minus): a second output that plays `ring` on another device (e.g. a virtual cable used as the Zoom/Meet microphone).
int confStart(const std::string& deviceId, AudioRing& ring, std::atomic<float>& volume);
void confStop();

// Window capture (ScreenCaptureKit): video of one window plus the audio of the app that owns it.
struct WindowInfo { uint32_t id = 0; std::string app, title, bundle; int w = 0, h = 0; };
bool screenCaptureAllowed();                 // Screen Recording permission already granted?
void requestScreenCapture();                 // shows the system prompt (first time) / opens nothing if denied
std::vector<WindowInfo> listWindows();       // on-screen app windows (blocks up to ~3 s); empty if not permitted
// Starts capturing `windowId` at 1920x1080 max (letterboxed); frames go to cb, app audio to `ring` (48 kHz stereo).
// Returns 0 on success (capture is started asynchronously) or an error code; err gets a readable reason.
int winStart(int id, uint32_t windowId, std::function<void(FramePtr)> cb, AudioRing& ring, std::string& err);
void winStop(int id);
bool winRunning(int id);                     // false once the stream ended (window closed / permission revoked)

// Hardware H.264 (VideoToolbox) and AAC-LC (AudioToolbox) encoders for live streaming.
class H264Encoder {
public:
    using ConfigCb = std::function<void(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps)>;
    using PacketCb = std::function<void(const uint8_t* avcc, size_t n, int64_t ptsMs, bool key)>;
    H264Encoder(int w, int h, int fps, int kbps, ConfigCb onConfig, PacketCb onPacket);
    ~H264Encoder();
    bool ok() const;
    bool encode(const Frame& f, int64_t ptsMs);   // f must already be w x h
    void flush();
private:
    struct Impl; std::unique_ptr<Impl> d;
};
class AacEncoder {
public:
    using PacketCb = std::function<void(const uint8_t* data, size_t n, int64_t ptsMs)>;
    AacEncoder(int kbps, PacketCb cb);
    ~AacEncoder();
    bool ok() const;
    void feed(const float* l, const float* r, int n, int64_t startMs);   // 48 kHz stereo; encodes whole 1024-sample packets
private:
    struct Impl; std::unique_ptr<Impl> d;
};

// Records the program to an MP4 file (AVAssetWriter: hardware H.264 + AAC, fragmented so a crash still leaves a playable file).
class Recorder {
public:
    Recorder();
    ~Recorder();
    bool start(const std::string& path, int w, int h, int fps, int videoKbps, int audioKbps);   // false => see error()
    bool appendVideo(const Frame& f, int64_t ptsMs);                                              // BGRA, already w x h
    void appendAudio(const float* l, const float* r, int n, int64_t startSample);                 // 48 kHz stereo; startSample = position on the 48 kHz timeline
    void stop();                                                                                  // finishes the file (blocks briefly)
    std::string error() const;
    uint64_t dropped() const;
private:
    struct Impl; std::unique_ptr<Impl> d;
};

// Folder / file helpers for the Clips list (all act on paths the engine has validated).
std::string pickFolder(const std::string& startDir);   // native folder chooser, "" if cancelled
void revealInFinder(const std::string& path);
void openFile(const std::string& path);                // default app (QuickTime Player etc.)
bool trashFile(const std::string& path);               // moves to the Trash (recoverable)
double mediaDuration(const std::string& path);         // seconds, 0 if unknown

// File player (AVFoundation). Video frames go to onFrame, audio into `audio`.
class Player {
public:
    struct Info { bool loaded, playing, ended; double pos, dur; };
    Player(AudioRing& audio, std::function<void(FramePtr)> onFrame);
    ~Player();
    void load(const std::string& path);  // cue paused on the first frame
    void play();
    void pause();
    void seek(double sec);
    Info info() const;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

}  // namespace plat
