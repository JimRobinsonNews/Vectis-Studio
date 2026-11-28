// Vectis Studio: a small NDI video switcher / live-production studio with a web control surface.
// Inputs 1-6 (NDI or web page) + DDR 1-2 (file players) -> preview/program buses -> 2 DSKs -> NDI program out.
// One multiplexed /events stream carries state, audio levels and JPEG previews to the browser
// (browsers cap parallel connections per host, so one stream beats ten).
#include <cstddef>
#include <cstdint>
#include <Processing.NDI.Lib.h>
#include <turbojpeg.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>
#include <mach-o/dyld.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "common.hpp"
#include "dynamics.hpp"
#include "platform.hpp"
#include "weather.hpp"
#include "stream.hpp"
#include "remote.hpp"
#include "record.hpp"

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

static constexpr int kInputs = 6, kDdrs = 2;
static constexpr int kSlots = kInputs + kDdrs;  // bus sources: 0-5 inputs, 6-7 DDR
static constexpr int kAux = 4;                  // audio-only inputs (USB mics / interfaces), always in the program mix
static constexpr int kMusic = kSlots + kAux;    // music player channel
static constexpr int kAudio = kMusic + 1;       // mixer channels; index kAudio = master
static constexpr int kW = 1920, kH = 1080;
static std::atomic<bool> g_run{true};

static FramePtr blackFrame() {
    static FramePtr f = [] {
        auto p = std::make_shared<Frame>(kW, kH);
        for (size_t i = 3; i < p->px.size(); i += 4) p->px[i] = 255;
        return p;
    }();
    return f;
}

// Nearest-neighbour scale src -> dst (dst dimensions already set); letterboxes when aspect differs.
static void scaleInto(const Frame& s, Frame& d) {
    if (s.w == d.w && s.h == d.h) { d.px = s.px; return; }
    const long lhs = long(s.w) * d.h, rhs = long(d.w) * s.h;
    int rw = d.w, rh = d.h, ox = 0, oy = 0;
    if (std::labs(lhs - rhs) > rhs / 100) {
        if (lhs > rhs) rh = d.w * s.h / s.w; else rw = d.h * s.w / s.h;
        ox = (d.w - rw) / 2; oy = (d.h - rh) / 2;
        uint32_t* p = reinterpret_cast<uint32_t*>(d.px.data());
        std::fill(p, p + size_t(d.w) * d.h, 0xFF000000u);
    }
    for (int y = 0; y < rh; y++) {
        const uint32_t* sr = reinterpret_cast<const uint32_t*>(s.px.data()) + size_t(y * s.h / rh) * s.w;
        uint32_t* dr = reinterpret_cast<uint32_t*>(d.px.data()) + size_t(y + oy) * d.w + ox;
        for (int x = 0; x < rw; x++) dr[x] = sr[x * s.w / rw];
    }
}

// ---------- bus sources ----------
struct Slot {
    std::mutex m;
    std::string source;       // inputs only: NDI source name, or "web:<url|path>"; empty = none
    uint64_t gen = 0;         // bumped when source changes
    FramePtr latest;          // newest decoded frame
    AudioRing audio;
    std::atomic<bool> live{false};
    std::atomic<bool> isWeb{false};  // inputs: source is a web page
    std::thread th;
};
static Slot g_slots[kSlots];

struct Aux { std::string device; AudioRing audio; };  // device guarded by g_auxMutex
static Aux g_aux[kAux];
static std::mutex g_auxMutex;
static AudioRing g_musicRing;
static AudioRing& ringOf(int i) { return i < kSlots ? g_slots[i].audio : i < kMusic ? g_aux[i - kSlots].audio : g_musicRing; }

static std::mutex g_devMutex;
static std::vector<plat::Device> g_cameras, g_mics, g_outputs;

// Program monitor (headphones / speakers)
static AudioRing g_monRing;
static std::atomic<bool> g_monOn{false};
static std::atomic<float> g_monVol{0.8f};
static std::atomic<int> g_monErr{0};
static std::string g_monDevice;  // guarded by g_devMutex
static void applyMonitor() {
    if (!g_monOn) { plat::monitorStop(); g_monRing.clear(); g_monErr = 0; return; }
    std::string dev; { std::lock_guard<std::mutex> l(g_devMutex); dev = g_monDevice; }
    g_monRing.clear();
    g_monErr = plat::monitorStart(dev, g_monRing, g_monVol);
}

// Master dynamics (compressor + limiter) and the conference send (mix-minus).
static std::mutex g_dynMutex;
static DynParams g_dyn;
static std::atomic<float> g_grComp{0.f}, g_grLim{0.f};
static AudioRing g_confRing;
static std::atomic<bool> g_confOn{false};
static std::atomic<float> g_confVol{1.f};
static std::atomic<int> g_confErr{0};
static std::atomic<int> g_confRet{-1};      // mixer channel carrying the conference's audio: kept out of the send, always heard in program
static std::atomic<float> g_confLevel{0.f};
static std::string g_confDevice;            // guarded by g_devMutex
static void applyConference() {
    if (!g_confOn) { plat::confStop(); g_confRing.clear(); g_confErr = 0; return; }
    std::string dev; { std::lock_guard<std::mutex> l(g_devMutex); dev = g_confDevice; }
    g_confRing.clear();
    g_confErr = plat::confStart(dev, g_confRing, g_confVol);
}
static std::mutex g_winErrMutex;
static std::string g_winErr[8];             // last window-capture error per input slot

static FramePtr slotFrame(int i) {
    std::lock_guard<std::mutex> l(g_slots[i].m);
    return g_slots[i].latest ? g_slots[i].latest : blackFrame();
}
static void setFrame(int i, FramePtr f) {
    std::lock_guard<std::mutex> l(g_slots[i].m);
    g_slots[i].latest = std::move(f);
    g_slots[i].live = true;
}

static void pushAudio(Slot& s, const NDIlib_audio_frame_v3_t& a) {
    if (a.FourCC != NDIlib_FourCC_audio_type_FLTP || a.no_channels < 1 || a.sample_rate <= 0) return;
    const float* c0 = reinterpret_cast<const float*>(a.p_data);
    const float* c1 = a.no_channels > 1 ? reinterpret_cast<const float*>(a.p_data + a.channel_stride_in_bytes) : c0;
    int out = int(int64_t(a.no_samples) * kRate / a.sample_rate);  // naive resample if not 48k
    std::lock_guard<std::mutex> g(s.audio.m);
    for (int i = 0; i < out; i++) {
        int j = std::min(a.no_samples - 1, int(int64_t(i) * a.sample_rate / kRate));
        s.audio.push(c0[j], c1[j]);
    }
}

static void recvLoop(int idx) {
    Slot& s = g_slots[idx];
    NDIlib_recv_instance_t rx = nullptr;
    uint64_t myGen = ~0ull;
    while (g_run) {
        std::string want; uint64_t gen;
        { std::lock_guard<std::mutex> l(s.m); want = s.source; gen = s.gen; }
        if (gen != myGen) {
            if (rx) { NDIlib_recv_destroy(rx); rx = nullptr; }
            plat::webStop(idx);
            plat::camStop(idx);
            plat::winStop(idx);
            { std::lock_guard<std::mutex> l(g_winErrMutex); g_winErr[idx].clear(); }
            s.live = false;
            { std::lock_guard<std::mutex> l(s.m); s.latest.reset(); }
            s.audio.clear();
            myGen = gen;
            s.isWeb = want.rfind("web:", 0) == 0;
            if (want.rfind("web:", 0) == 0) {
                plat::webStart(idx, want.substr(4), kW, kH, true, [idx](FramePtr f) { setFrame(idx, std::move(f)); });
            } else if (want.rfind("cam:", 0) == 0) {
                plat::camStart(idx, want.substr(4), [idx](FramePtr f) { setFrame(idx, std::move(f)); });
            } else if (want.rfind("win:", 0) == 0) {  // "win:<windowID>|<App — Title>": window video + the owning app's audio
                const std::string spec = want.substr(4);
                const size_t bar = spec.find('|');
                uint32_t wid = 0; try { wid = uint32_t(std::stoul(spec.substr(0, bar))); } catch (...) {}
                const std::string label = bar == std::string::npos ? "" : spec.substr(bar + 1);
                std::string err;
                auto cb = [idx](FramePtr f) { setFrame(idx, std::move(f)); };
                int rc = plat::winStart(idx, wid, cb, s.audio, err);
                if (rc == 3 && !label.empty()) {  // window ids change between runs: find the same window by name
                    for (auto& w : plat::listWindows())
                        if (w.app + " — " + w.title == label) { rc = plat::winStart(idx, w.id, cb, s.audio, err); break; }
                }
                std::lock_guard<std::mutex> l(g_winErrMutex); g_winErr[idx] = rc ? err : "";
            } else if (!want.empty()) {
                NDIlib_source_t src{}; src.p_ndi_name = want.c_str();
                NDIlib_recv_create_v3_t rc{};
                rc.source_to_connect_to = src;
                rc.color_format = NDIlib_recv_color_format_BGRX_BGRA;
                rc.bandwidth = NDIlib_recv_bandwidth_highest;
                rc.allow_video_fields = false;
                rc.p_ndi_recv_name = "Vectis Studio";
                rx = NDIlib_recv_create_v3(&rc);
            }
        }
        if (!rx) {
            if (want.rfind("win:", 0) == 0 && s.live && !plat::winRunning(idx)) s.live = false;   // window closed / permission revoked
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); continue;
        }

        NDIlib_video_frame_v2_t v{};
        NDIlib_audio_frame_v3_t a{};
        switch (NDIlib_recv_capture_v3(rx, &v, &a, nullptr, 100)) {
            case NDIlib_frame_type_video: {
                auto f = std::make_shared<Frame>(v.xres, v.yres);
                for (int y = 0; y < v.yres; y++)
                    std::memcpy(&f->px[size_t(y) * v.xres * 4], v.p_data + size_t(y) * v.line_stride_in_bytes, size_t(v.xres) * 4);
                NDIlib_recv_free_video_v2(rx, &v);
                setFrame(idx, std::move(f));
                break;
            }
            case NDIlib_frame_type_audio:
                pushAudio(s, a);
                NDIlib_recv_free_audio_v3(rx, &a);
                break;
            case NDIlib_frame_type_none:
                if (NDIlib_recv_get_no_connections(rx) == 0) s.live = false;
                break;
            default: break;
        }
    }
    if (rx) NDIlib_recv_destroy(rx);
}

// ---------- discovery ----------
static std::mutex g_srcMutex;
static std::vector<std::string> g_sources;
static const char* kProgramName = "Vectis Studio Program";

static void findLoop() {
    NDIlib_find_create_t fc{}; fc.show_local_sources = true;
    auto f = NDIlib_find_create_v2(&fc);
    while (g_run) {
        NDIlib_find_wait_for_sources(f, 1000);
        uint32_t n = 0;
        auto* s = NDIlib_find_get_current_sources(f, &n);
        std::vector<std::string> names;
        for (uint32_t i = 0; i < n; i++) {
            std::string nm = s[i].p_ndi_name;
            if (nm.find(kProgramName) != std::string::npos) continue;
            names.push_back(nm);
        }
        std::sort(names.begin(), names.end());
        std::lock_guard<std::mutex> l(g_srcMutex);
        g_sources = std::move(names);
    }
    NDIlib_find_destroy(f);
}

// ---------- DDR file players ----------
struct Ddr {
    std::mutex m;
    std::vector<std::string> clips;
    int cur = -1;
    bool autoplay = false, loop = false, wasLive = false, endHandled = true;
    int slot = -1;           // bus slot whose 'live' flag follows this player (DDRs)
    bool musicMode = false;  // audio-only: going live resumes, leaving pauses (no rewind)
    std::unique_ptr<plat::Player> player;
};
static Ddr g_ddr[kDdrs];
static Ddr g_music;

static void ddrLoadLocked(Ddr& d, int idx, bool play) {  // d.m held
    if (idx < 0 || idx >= int(d.clips.size())) return;
    d.cur = idx; d.endHandled = true;
    if (d.slot >= 0) g_slots[d.slot].live = true;
    d.player->load(d.clips[idx]);
    if (play) d.player->play();
}

// Called once per output frame from the mixer: autoplay-on-live and playlist advance.
static void ddrService(Ddr& d, bool live) {
    auto info = d.player->info();
    std::lock_guard<std::mutex> l(d.m);
    if (d.autoplay && d.cur >= 0 && live != d.wasLive) {
        if (d.musicMode) { if (live) d.player->play(); else d.player->pause(); }
        else ddrLoadLocked(d, d.cur, live);  // going live: rewind+play; leaving: cue
    }
    d.wasLive = live;
    if (!info.ended) d.endHandled = false;
    else if (!d.endHandled) {
        d.endHandled = true;
        if (d.cur + 1 < int(d.clips.size())) ddrLoadLocked(d, d.cur + 1, true);
        else if (d.loop && !d.clips.empty()) ddrLoadLocked(d, 0, true);
    }
}

// ---------- downstream keyers ----------
struct Dsk {
    std::mutex m;
    std::string type = "none", src, anchor = "br";  // type: none | image | web
    float scale = 0.15f, margin = 0.03f, opacity = 1.f;
    bool on = false;
    float fade = 0.f;                               // runtime 0..1
    FramePtr img; int x = 0, y = 0;                 // rendered layer + placement
};
static constexpr int kDsk = 2;       // user keyers
static Dsk g_dsk[kDsk + 1];          // [kDsk] = internal graphics layer (lower thirds), always on top

// Lower thirds / banner graphics. The look is a web page (web/graphics/lowerthird.html) driven by this state.
struct Lt {
    std::mutex m;
    json fields = {{"type", "lt2"}, {"line1", ""}, {"line2", ""}, {"label", ""}, {"accent", "#2b6fd6"}};  // what is (or will be) on air
    bool on = false;
    Clock::time_point offAt{};       // keep the layer alive while the page plays its exit animation
    json mem = json::array({json(), json(), json(), json()});  // 4 memory slots (null = empty)
    bool active() { return on || Clock::now() < offAt; }
};
static Lt g_lt;

static void dskRebuild(int n) {
    Dsk& d = g_dsk[n];
    std::string type, src, anchor; float scale, margin;
    { std::lock_guard<std::mutex> l(d.m); type = d.type; src = d.src; anchor = d.anchor; scale = d.scale; margin = d.margin; }
    if (type == "web") {
        { std::lock_guard<std::mutex> l(d.m); d.img = nullptr; d.x = d.y = 0; }
        plat::webStart(10 + n, src, kW, kH, true, [n](FramePtr f) { std::lock_guard<std::mutex> l(g_dsk[n].m); g_dsk[n].img = std::move(f); });
        return;
    }
    plat::webStop(10 + n);
    FramePtr f;
    int x = 0, y = 0;
    if (type == "image" && (f = plat::loadImage(src, std::max(8, int(scale * kW))))) {
        int m = int(margin * kW);
        x = anchor[1] == 'l' ? m : anchor[1] == 'r' ? kW - f->w - m : (kW - f->w) / 2;
        y = anchor[0] == 't' ? m : anchor[0] == 'b' ? kH - f->h - m : (kH - f->h) / 2;
        if (anchor == "c") { x = (kW - f->w) / 2; y = (kH - f->h) / 2; }
    }
    std::lock_guard<std::mutex> l(d.m);
    d.img = f; d.x = x; d.y = y;
}

static inline int div255(int v) { v += 128; return (v + (v >> 8)) >> 8; }

// Source-over of a premultiplied layer onto dst, f256 = global opacity 0..256.
static void blendLayer(Frame& dst, const Frame& src, int ox, int oy, int f256) {
    for (int y = 0; y < src.h; y++) {
        int dy = oy + y; if (dy < 0 || dy >= dst.h) continue;
        int x0 = std::max(0, -ox), x1 = std::min(src.w, dst.w - ox);
        const uint8_t* s = &src.px[(size_t(y) * src.w + x0) * 4];
        uint8_t* d = &dst.px[(size_t(dy) * dst.w + ox + x0) * 4];
        for (int x = x0; x < x1; x++, s += 4, d += 4) {
            int sa = (s[3] * f256) >> 8;
            if (!sa && !s[0] && !s[1] && !s[2]) continue;
            int ia = 255 - sa;
            for (int c = 0; c < 3; c++) d[c] = uint8_t(std::min(255, ((s[c] * f256) >> 8) + div255(d[c] * ia)));
            d[3] = 255;
        }
    }
}

// ---------- switcher state ----------
struct Switcher {
    std::mutex m;
    int program = 0, preview = 1;
    bool autoActive = false;
    float manual = -1.f;  // T-bar position; <0 = not in use
    Clock::time_point tStart;
    int durationMs = 1000;

    bool busy() const { return autoActive || manual > 0.f; }
    float progress() const {  // lock held
        if (manual >= 0.f) return manual;
        if (!autoActive) return 0.f;
        float t = std::chrono::duration<float, std::milli>(Clock::now() - tStart).count() / std::max(1, durationMs);
        return std::min(1.f, t);
    }
    void swapBuses() { std::swap(program, preview); autoActive = false; manual = -1.f; }
};
static Switcher g_sw;

// ---------- levels / preview output ----------
static std::atomic<float> g_level[kAudio + 1][2];  // 0..1 (dBFS mapped), index kAudio = program master
static std::atomic<float> g_gain[kAudio + 1];      // linear gain per mixer channel; index kAudio = master
static std::atomic<bool> g_mute[kAudio + 1];
static FramePtr g_pgmOut;
static std::mutex g_pgmMutex;
static std::mutex g_outMutex;
static std::string g_outName = "Vectis Studio Program";   // full NDI source name once the sender is up
static std::atomic<int> g_outConns{0};

// Streams: 0..7 sources, 8 = PVW, 9 = PGM
static constexpr int kStreams = kSlots + 2;
struct Stream {
    std::mutex m;
    std::vector<uint8_t> jpeg;
    uint64_t seq = 0;
};
static Stream g_streams[kStreams];
static std::atomic<int> g_viewers{0};

static float toLevel(float peak) {
    if (peak < 1e-5f) return 0.f;
    return std::clamp((20.f * std::log10(peak) + 60.f) / 60.f, 0.f, 1.f);
}

static void previewLoop() {
    tjhandle tj = tj3Init(TJINIT_COMPRESS);
    tj3Set(tj, TJPARAM_QUALITY, 70);
    tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_420);
    while (g_run) {
        auto next = Clock::now() + std::chrono::milliseconds(66);  // ~15 fps
        if (g_viewers.load() > 0) {
            for (int i = 0; i < kStreams; i++) {
                FramePtr src;
                int pw = 480, ph = 270;
                if (i < kSlots) src = slotFrame(i);
                else if (i == kSlots) {
                    int p; { std::lock_guard<std::mutex> l(g_sw.m); p = g_sw.preview; }
                    src = slotFrame(p); pw = 960; ph = 540;
                } else {
                    std::lock_guard<std::mutex> l(g_pgmMutex);
                    src = g_pgmOut ? g_pgmOut : blackFrame(); pw = 960; ph = 540;
                }
                Frame small(pw, ph);
                scaleInto(*src, small);
                unsigned char* out = nullptr; size_t sz = 0;
                if (tj3Compress8(tj, small.px.data(), pw, pw * 4, ph, TJPF_BGRX, &out, &sz) == 0) {
                    std::lock_guard<std::mutex> l(g_streams[i].m);
                    g_streams[i].jpeg.assign(out, out + sz); g_streams[i].seq++;
                }
                tj3Free(out);
            }
        }
        std::this_thread::sleep_until(next);
    }
    tj3Destroy(tj);
}

// ---------- mixer / NDI output ----------
static void mixLoop(int fps) {
    NDIlib_send_create_t sc{}; sc.p_ndi_name = kProgramName; sc.clock_video = true; sc.clock_audio = false;
    auto tx = NDIlib_send_create(&sc);
    if (const NDIlib_source_t* me = NDIlib_send_get_source_name(tx)) { std::lock_guard<std::mutex> l(g_outMutex); g_outName = me->p_ndi_name; }
    long frameNo = 0;
    bool wasWatched = false;
    auto nextTick = Clock::now();
    Frame out(kW, kH), a(kW, kH), b(kW, kH);
    const int n = kRate / fps;  // audio samples per video frame
    std::vector<float> in[kAudio][2], mix(size_t(n) * 2), send(size_t(n) * 2);
    Dynamics g_dynProc, g_confProc;
    for (auto& ch : in) { ch[0].resize(n); ch[1].resize(n); }
    const float fadeStep = 1.f / (0.25f * fps);

    while (g_run) {
        int pgm, pvw; float t;
        { std::lock_guard<std::mutex> l(g_sw.m);
          t = g_sw.progress();
          if (g_sw.manual < 0.f && g_sw.autoActive && t >= 1.f) { g_sw.swapBuses(); t = 0.f; }
          pgm = g_sw.program; pvw = g_sw.preview; }

        const bool watched = NDIlib_send_get_no_connections(tx, 0) > 0;
        for (int d = 0; d < kDdrs; d++) ddrService(g_ddr[d], pgm == kInputs + d || (t > 0.f && pvw == kInputs + d));
        ddrService(g_music, watched);

        // --- downstream keyers ---
        struct Layer { FramePtr img; int x, y, f256; } layers[kDsk + 1]; int nl = 0;
        const bool gfxOn = [] { std::lock_guard<std::mutex> l(g_lt.m); return g_lt.active(); }();
        for (int di = 0; di <= kDsk; di++) {
            Dsk& k = g_dsk[di];
            std::lock_guard<std::mutex> l(k.m);
            if (di == kDsk) k.fade = gfxOn ? 1.f : 0.f;  // the graphics page animates itself; no extra fade
            else k.fade = std::clamp(k.fade + (k.on ? fadeStep : -fadeStep), 0.f, 1.f);
            if (k.img && k.fade > 0.f) layers[nl++] = {k.img, k.x, k.y, int(k.fade * k.opacity * 256)};
        }

        // --- web page capture rates: full speed only while a page can be seen on air ---
        for (int i = 0; i < kInputs; i++) {
            if (!g_slots[i].isWeb) continue;
            int want = (i == pgm || (t > 0.f && i == pvw)) ? 30 : (i == pvw ? 15 : 2);
            plat::webSetRate(i, want);  // cheap atomic store; re-asserted each frame so a freshly started page is throttled too
        }
        for (int d = 0; d <= kDsk; d++) {
            int want = ((d == kDsk ? gfxOn : g_dsk[d].on) || g_dsk[d].fade > 0.f) ? 30 : 1;
            plat::webSetRate(10 + d, want);
        }

        // --- video ---
        FramePtr fa = slotFrame(pgm), shown;
        if (t <= 0.f && !nl && fa->w == kW && fa->h == kH) {
            shown = fa;  // zero-copy cut path
        } else {
            if (t <= 0.f) scaleInto(*fa, out);
            else {
                FramePtr fb = slotFrame(pvw);
                scaleInto(*fa, a); scaleInto(*fb, b);
                const int w = int(t * 256), iw = 256 - w;
                const uint8_t* pa = a.px.data(); const uint8_t* pb = b.px.data(); uint8_t* po = out.px.data();
                const size_t px = out.px.size();
                for (size_t i = 0; i < px; i++) po[i] = uint8_t((pa[i] * iw + pb[i] * w) >> 8);
            }
            for (int i = 0; i < nl; i++) blendLayer(out, *layers[i].img, layers[i].x, layers[i].y, layers[i].f256);
            shown = std::make_shared<Frame>(out);
        }
        { std::lock_guard<std::mutex> l(g_pgmMutex); g_pgmOut = shown; }

        // --- audio: drain every source each frame (keeps them aligned), meter pre-fader, mix program ---
        float* L = mix.data(); float* R = mix.data() + n;
        float gs[kAudio];
        for (int i = 0; i < kAudio; i++) {
            ringOf(i).pop(n, in[i][0].data(), in[i][1].data());
            float pl = 0, pr = 0;
            for (int k = 0; k < n; k++) { pl = std::max(pl, std::fabs(in[i][0][k])); pr = std::max(pr, std::fabs(in[i][1][k])); }
            g_level[i][0] = toLevel(pl); g_level[i][1] = toLevel(pr);
            gs[i] = g_mute[i] ? 0.f : g_gain[i].load();
        }
        const int ret = g_confRet.load();                     // conference return channel (-1 = none)
        const bool retSlot = ret >= 0 && ret < kInputs;       // an input slot: always heard, so skip its follow-the-bus mixing
        const float ga = (retSlot && pgm == ret) ? 0.f : (1.f - t) * gs[pgm];
        const float gb = (retSlot && pvw == ret) ? 0.f : t * gs[pvw];
        const float gret = ret >= 0 ? gs[ret] : 0.f;
        const float gm = g_mute[kAudio] ? 0.f : g_gain[kAudio].load();
        const bool confOn = g_confOn.load();
        float* SL = send.data(); float* SR = send.data() + n;
        for (int k = 0; k < n; k++) {
            float l = in[pgm][0][k] * ga + (t > 0 ? in[pvw][0][k] * gb : 0.f);
            float r = in[pgm][1][k] * ga + (t > 0 ? in[pvw][1][k] * gb : 0.f);
            for (int i = kSlots; i < kAudio; i++) { l += in[i][0][k] * gs[i]; r += in[i][1][k] * gs[i]; }  // aux mics: always live
            if (retSlot) { l += in[ret][0][k] * gret; r += in[ret][1][k] * gret; }
            if (confOn) {  // mix-minus: the program mix without the conference's own audio (so they never hear themselves)
                SL[k] = l - (ret >= 0 ? in[ret][0][k] * gret : 0.f); SR[k] = r - (ret >= 0 ? in[ret][1][k] * gret : 0.f);
            }
            L[k] = l * gm; R[k] = r * gm;
        }
        DynParams dp; { std::lock_guard<std::mutex> l(g_dynMutex); dp = g_dyn; }
        float grc = 0, grl = 0;
        g_dynProc.process(L, R, n, dp, kRate, grc, grl);
        g_grComp = grc; g_grLim = grl;
        float ml = 0, mr = 0;
        for (int k = 0; k < n; k++) { ml = std::max(ml, std::fabs(L[k])); mr = std::max(mr, std::fabs(R[k])); }
        g_level[kAudio][0] = toLevel(ml); g_level[kAudio][1] = toLevel(mr);
        if (g_monOn) { std::lock_guard<std::mutex> g(g_monRing.m); for (int k = 0; k < n; k++) g_monRing.push(L[k], R[k]); }
        if (confOn) {
            float gc2, gl2; DynParams sp; sp.limOn = true; sp.ceilingDb = -1.f;
            g_confProc.process(SL, SR, n, sp, kRate, gc2, gl2);          // safety limiter so the call never clips
            float cp = 0; for (int k = 0; k < n; k++) cp = std::max(cp, std::max(std::fabs(SL[k]), std::fabs(SR[k])));
            g_confLevel = toLevel(cp);
            std::lock_guard<std::mutex> g(g_confRing.m); for (int k = 0; k < n; k++) g_confRing.push(SL[k], SR[k]);
        } else g_confLevel = 0.f;

        // live stream: hand the finished program frame + audio to the encoder (no-op unless streaming)
        stream::feedVideo(shown); stream::feedAudio(L, R, n);
        record::feedVideo(shown); record::feedAudio(L, R, n);   // (no-ops unless recording)

        // Nobody receiving program? Skip the (costly) 1080p BGRA send and pace the loop ourselves.
        if (watched != wasWatched) { nextTick = Clock::now(); wasWatched = watched; }
        if (++frameNo % 15 == 0) g_outConns = watched ? NDIlib_send_get_no_connections(tx, 0) : 0;
        if (!watched) {
            nextTick += std::chrono::microseconds(1000000 / fps);
            std::this_thread::sleep_until(nextTick);
            continue;
        }

        NDIlib_audio_frame_v3_t af{};
        af.sample_rate = kRate; af.no_channels = 2; af.no_samples = n;
        af.FourCC = NDIlib_FourCC_audio_type_FLTP; af.p_data = reinterpret_cast<uint8_t*>(mix.data());
        af.channel_stride_in_bytes = n * int(sizeof(float));
        NDIlib_send_send_audio_v3(tx, &af);

        NDIlib_video_frame_v2_t vf{};
        vf.xres = kW; vf.yres = kH; vf.FourCC = NDIlib_FourCC_video_type_BGRA;
        vf.frame_rate_N = fps * 1000; vf.frame_rate_D = 1000;
        vf.picture_aspect_ratio = 16.f / 9.f; vf.frame_format_type = NDIlib_frame_format_type_progressive;
        vf.p_data = shown->px.data(); vf.line_stride_in_bytes = kW * 4;
        NDIlib_send_send_video_v2(tx, &vf);  // clocked: paces this loop
    }
    NDIlib_send_destroy(tx);
}

// ---------- config persistence ----------
static fs::path configPath() {
    const char* h = std::getenv("HOME");
    return fs::path(h ? h : ".") / ".vectis-studio" / "config.json";
}
static fs::path projectsDir() {
    const char* h = std::getenv("HOME");
    return fs::path(h ? h : ".") / "Documents" / "Vectis Studio Projects";
}

// Settings, projects and logs moved with the rename from NDI-VS to Vectis Studio: carry the old ones over (a rename, nothing is deleted).
static void migrateLegacyData() {
    const char* h = std::getenv("HOME"); if (!h) return;
    fs::path home = h; std::error_code ec;
    auto mv = [&](const fs::path& from, const fs::path& to) { if (fs::exists(from, ec) && !fs::exists(to, ec)) { fs::create_directories(to.parent_path(), ec); fs::rename(from, to, ec); } };
    mv(home / ".ndi-vs", home / ".vectis-studio");
    mv(home / "Documents" / "NDI-VS Projects", home / "Documents" / "Vectis Studio Projects");
    mv(home / "Library" / "Logs" / "NDI-VS.log", home / "Library" / "Logs" / "Vectis Studio.log");
}

static json stateJson();

// Current project file ("" = untitled). The session file (config.json) always autosaves the working
// state so a restart picks up where you left off; projects are explicit snapshots the user saves/opens.
static std::mutex g_projMutex;
static std::string g_projPath;
static std::atomic<bool> g_dirty{false}, g_cfgPending{false};

// Everything that makes up a project. The monitor output is a machine setting, so it only goes in the session.
static json buildConfig(bool forProject) {
    json j;
    { std::lock_guard<std::mutex> l(g_sw.m); j["duration"] = g_sw.durationMs; }
    j["inputs"] = json::array();
    for (int i = 0; i < kInputs; i++) { std::lock_guard<std::mutex> l(g_slots[i].m); j["inputs"].push_back(g_slots[i].source); }
    j["gain"] = json::array(); j["mute"] = json::array();
    for (int i = 0; i <= kAudio; i++) { j["gain"].push_back(g_gain[i].load()); j["mute"].push_back(g_mute[i].load()); }
    j["aux"] = json::array();
    { std::lock_guard<std::mutex> l(g_auxMutex); for (auto& a : g_aux) j["aux"].push_back(a.device); }
    if (!forProject) { std::lock_guard<std::mutex> l(g_devMutex); j["monitor"] = {{"on", g_monOn.load()}, {"device", g_monDevice}, {"vol", g_monVol.load()}}; }
    { std::lock_guard<std::mutex> l(g_dynMutex);
      j["dyn"] = {{"comp", g_dyn.compOn}, {"thresh", g_dyn.threshDb}, {"ratio", g_dyn.ratio}, {"attack", g_dyn.attackMs}, {"release", g_dyn.releaseMs}, {"makeup", g_dyn.makeupDb}, {"lim", g_dyn.limOn}, {"ceiling", g_dyn.ceilingDb}}; }
    j["conf"] = {{"ret", g_confRet.load()}};
    if (!forProject) { std::lock_guard<std::mutex> l(g_devMutex); j["conf"]["on"] = g_confOn.load(); j["conf"]["device"] = g_confDevice; j["conf"]["vol"] = g_confVol.load(); }
    j["ddr"] = json::array();
    for (auto& d : g_ddr) { std::lock_guard<std::mutex> l(d.m); j["ddr"].push_back({{"clips", d.clips}, {"cur", d.cur}, {"autoplay", d.autoplay}, {"loop", d.loop}}); }
    { std::lock_guard<std::mutex> l(g_music.m); j["music"] = {{"clips", g_music.clips}, {"cur", g_music.cur}, {"autoplay", g_music.autoplay}, {"loop", g_music.loop}}; }
    { std::lock_guard<std::mutex> l(g_lt.m); j["lt"] = {{"fields", g_lt.fields}, {"mem", g_lt.mem}}; }
    j["dsk"] = json::array();
    for (int di = 0; di < kDsk; di++) { auto& k = g_dsk[di]; std::lock_guard<std::mutex> l(k.m);
        j["dsk"].push_back({{"type", k.type}, {"src", k.src}, {"anchor", k.anchor}, {"scale", k.scale}, {"margin", k.margin}, {"opacity", k.opacity}, {"on", k.on}}); }
    { auto w = weather::settings(); j["weather"] = {{"zip", w.zip}, {"country", w.country}, {"unit", w.unit}}; }
    return j;
}

static json defaultConfig() {
    json j;
    j["duration"] = 1000;
    j["inputs"] = json::array(); for (int i = 0; i < kInputs; i++) j["inputs"].push_back("");
    j["gain"] = json::array(); j["mute"] = json::array();
    for (int i = 0; i <= kAudio; i++) { j["gain"].push_back(1.0); j["mute"].push_back(false); }
    j["aux"] = json::array(); for (int i = 0; i < kAux; i++) j["aux"].push_back("");
    j["ddr"] = json::array(); for (int i = 0; i < kDdrs; i++) j["ddr"].push_back({{"clips", json::array()}, {"cur", -1}, {"autoplay", false}, {"loop", false}});
    j["music"] = {{"clips", json::array()}, {"cur", -1}, {"autoplay", false}, {"loop", false}};
    j["dsk"] = json::array(); for (int i = 0; i < 2; i++) j["dsk"].push_back({{"type", "none"}, {"src", ""}, {"anchor", "br"}, {"scale", 0.15}, {"margin", 0.03}, {"opacity", 1.0}, {"on", false}});
    return j;
}

// live = apply to the running switcher (restart devices, reload clips); otherwise just set fields at startup.
static void applyConfig(const json& j, bool live) {
    { std::lock_guard<std::mutex> l(g_sw.m); g_sw.durationMs = j.value("duration", 1000); }
    // Mixer layout grows over time: channels map by index, the last entry is always the master.
    if (j.contains("gain") && !j["gain"].empty()) { int n = int(j["gain"].size()); for (int i = 0; i < n - 1 && i < kAudio; i++) g_gain[i] = j["gain"][i].get<float>(); g_gain[kAudio] = j["gain"][n - 1].get<float>(); }
    if (j.contains("mute") && !j["mute"].empty()) { int n = int(j["mute"].size()); for (int i = 0; i < n - 1 && i < kAudio; i++) g_mute[i] = j["mute"][i].get<bool>(); g_mute[kAudio] = j["mute"][n - 1].get<bool>(); }
    if (j.contains("dyn")) { auto& o = j["dyn"]; std::lock_guard<std::mutex> l(g_dynMutex);
        g_dyn.compOn = o.value("comp", false); g_dyn.threshDb = o.value("thresh", -18.f); g_dyn.ratio = o.value("ratio", 3.f); g_dyn.attackMs = o.value("attack", 10.f);
        g_dyn.releaseMs = o.value("release", 150.f); g_dyn.makeupDb = o.value("makeup", 0.f); g_dyn.limOn = o.value("lim", false); g_dyn.ceilingDb = o.value("ceiling", -1.f); }
    if (j.contains("conf")) { auto& o = j["conf"]; g_confRet = o.value("ret", -1);
        if (o.contains("device")) { std::lock_guard<std::mutex> l(g_devMutex); g_confOn = o.value("on", false); g_confDevice = o.value("device", ""); g_confVol = o.value("vol", 1.f); } }
    if (j.contains("monitor")) { auto& o = j["monitor"]; std::lock_guard<std::mutex> l(g_devMutex); g_monOn = o.value("on", false); g_monDevice = o.value("device", ""); g_monVol = o.value("vol", 0.8f); }
    if (j.contains("inputs"))
        for (int i = 0; i < kInputs && i < int(j["inputs"].size()); i++) { std::lock_guard<std::mutex> l(g_slots[i].m); g_slots[i].source = j["inputs"][i].get<std::string>(); g_slots[i].gen++; }
    if (j.contains("aux"))
        for (int i = 0; i < kAux && i < int(j["aux"].size()); i++) {
            std::string dev = j["aux"][i].get<std::string>();
            { std::lock_guard<std::mutex> l(g_auxMutex); g_aux[i].device = dev; }
            if (live) { if (dev.empty()) { plat::micStop(i); g_aux[i].audio.clear(); } else plat::micStart(i, dev, g_aux[i].audio); }
        }
    auto applyList = [&](Ddr& d, const json& o, int slot) {
        std::lock_guard<std::mutex> l(d.m);
        d.clips = o.value("clips", std::vector<std::string>{}); d.cur = o.value("cur", -1);
        d.autoplay = o.value("autoplay", false); d.loop = o.value("loop", false);
        if (d.cur >= int(d.clips.size())) d.cur = d.clips.empty() ? -1 : 0;
        if (live) {
            if (d.cur >= 0) ddrLoadLocked(d, d.cur, false);
            else if (d.player) {
                d.player->pause();
                if (slot >= 0) { std::lock_guard<std::mutex> sl(g_slots[slot].m); g_slots[slot].latest.reset(); g_slots[slot].live = false; }
            }
        }
    };
    if (j.contains("ddr")) for (int i = 0; i < kDdrs && i < int(j["ddr"].size()); i++) applyList(g_ddr[i], j["ddr"][i], kInputs + i);
    if (j.contains("music")) applyList(g_music, j["music"], -1);
    if (j.contains("dsk"))
        for (int i = 0; i < 2 && i < int(j["dsk"].size()); i++) {
            auto& o = j["dsk"][i]; auto& k = g_dsk[i];
            { std::lock_guard<std::mutex> l(k.m);
              k.type = o.value("type", "none"); k.src = o.value("src", ""); k.anchor = o.value("anchor", "br");
              k.scale = o.value("scale", 0.15f); k.margin = o.value("margin", 0.03f); k.opacity = o.value("opacity", 1.f); k.on = o.value("on", false);
              k.fade = k.on ? 1.f : 0.f; }
            if (live) std::thread([i] { dskRebuild(i); }).detach();
        }
    if (j.contains("lt")) { std::lock_guard<std::mutex> l(g_lt.m);
        if (j["lt"].contains("fields") && j["lt"]["fields"].is_object()) for (auto& [k, v] : j["lt"]["fields"].items()) g_lt.fields[k] = v;
        if (j["lt"].contains("mem") && j["lt"]["mem"].is_array()) for (int i = 0; i < 4 && i < int(j["lt"]["mem"].size()); i++) g_lt.mem[i] = j["lt"]["mem"][i]; }
    if (j.contains("weather")) { weather::Settings w; w.zip = j["weather"].value("zip", ""); w.country = j["weather"].value("country", "us"); w.unit = j["weather"].value("unit", "F"); weather::setSettings(w); }
    if (live && j.contains("monitor")) applyMonitor();
}

static void saveSession() {
    json j = buildConfig(false);
    { std::lock_guard<std::mutex> l(g_projMutex); j["project"] = {{"path", g_projPath}, {"dirty", g_dirty.load()}}; }
    auto p = configPath();
    std::error_code ec; fs::create_directories(p.parent_path(), ec);
    std::ofstream(p) << j.dump(2);
}

static void loadConfig() {
    std::ifstream f(configPath());
    if (!f) return;
    json j = json::parse(f, nullptr, false);
    if (j.is_discarded()) return;
    applyConfig(j, false);
    if (j.contains("project")) { std::lock_guard<std::mutex> l(g_projMutex); g_projPath = j["project"].value("path", "");
        { size_t k = g_projPath.find("NDI-VS Projects"); if (k != std::string::npos) g_projPath.replace(k, 15, "Vectis Studio Projects"); }
        g_dirty = j["project"].value("dirty", false); }   // (the project folder was renamed with the app)
}

static bool writeProject(const std::string& path) {
    std::error_code ec; fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream f(path);
    if (!f) return false;
    f << buildConfig(true).dump(2);
    return bool(f);
}

// op: new | open | save | saveas.  Dialogs block, so call from an HTTP worker thread.
static json projectOp(const std::string& op, const std::string& given = "") {
    std::error_code ec; fs::create_directories(projectsDir(), ec);
    auto cancelled = [] { return json{{"ok", true}, {"cancelled", true}}; };
    std::string path;
    { std::lock_guard<std::mutex> l(g_projMutex); path = g_projPath; }
    if (op == "new") {
        applyConfig(defaultConfig(), true);
        { std::lock_guard<std::mutex> l(g_projMutex); g_projPath.clear(); }
        g_dirty = false;
    } else if (op == "open") {
        auto picked = given.empty() ? plat::pickFiles("project", false) : std::vector<std::string>{given};
        if (picked.empty()) return cancelled();
        std::ifstream f(picked[0]);
        json j = f ? json::parse(f, nullptr, false) : json();
        if (j.is_discarded() || !j.is_object()) return {{"ok", false}, {"error", "That file isn't a valid Vectis Studio project."}};
        applyConfig(j, true);
        { std::lock_guard<std::mutex> l(g_projMutex); g_projPath = picked[0]; }
        g_dirty = false;
    } else if (op == "save" || op == "saveas") {
        if (!given.empty()) path = given;
        else if (op == "saveas" || path.empty()) {
            std::string suggested = path.empty() ? "Untitled.vectis" : fs::path(path).stem().string() + ".vectis";
            path = plat::saveFile(suggested, "vectis", projectsDir().string());
            if (path.empty()) return cancelled();
        }
        if (!writeProject(path)) return {{"ok", false}, {"error", "Couldn't write " + path}};
        { std::lock_guard<std::mutex> l(g_projMutex); g_projPath = path; }
        g_dirty = false;
    } else return {{"ok", false}, {"error", "unknown op"}};
    saveSession();
    return {{"ok", true}};
}

static void markChanged(bool dirty) { g_cfgPending = true; if (dirty) g_dirty = true; }

// ---------- HTTP ----------
static json stateJson() {
    json j;
    { std::lock_guard<std::mutex> l(g_sw.m);
      j["program"] = g_sw.program; j["preview"] = g_sw.preview;
      j["transitioning"] = g_sw.busy(); j["progress"] = g_sw.progress(); j["duration"] = g_sw.durationMs; }
    { std::lock_guard<std::mutex> l(g_srcMutex); j["available"] = g_sources; }
    j["slots"] = json::array();
    for (int i = 0; i < kSlots; i++) {
        std::lock_guard<std::mutex> l(g_slots[i].m);
        json sj = {{"source", g_slots[i].source}, {"live", g_slots[i].live.load()}};
        if (i < kInputs && g_slots[i].source.rfind("win:", 0) == 0) { std::lock_guard<std::mutex> le(g_winErrMutex); if (!g_winErr[i].empty()) sj["error"] = g_winErr[i]; }
        j["slots"].push_back(sj);
    }
    j["levels"] = json::array();
    for (int i = 0; i <= kAudio; i++) j["levels"].push_back({g_level[i][0].load(), g_level[i][1].load()});
    j["gain"] = json::array(); j["mute"] = json::array();
    for (int i = 0; i <= kAudio; i++) { j["gain"].push_back(g_gain[i].load()); j["mute"].push_back(g_mute[i].load()); }
    j["aux"] = json::array();
    { std::lock_guard<std::mutex> l(g_auxMutex); for (auto& a : g_aux) j["aux"].push_back(a.device); }
    { std::lock_guard<std::mutex> l(g_devMutex);
      j["cameras"] = json::array(); j["mics"] = json::array();
      for (auto& d : g_cameras) j["cameras"].push_back({{"id", d.id}, {"name", d.name}});
      for (auto& d : g_mics) j["mics"].push_back({{"id", d.id}, {"name", d.name}}); }
    { std::lock_guard<std::mutex> l(g_devMutex);
      j["outputs"] = json::array();
      for (auto& d : g_outputs) j["outputs"].push_back({{"id", d.id}, {"name", d.name}});
      j["monitor"] = {{"on", g_monOn.load()}, {"device", g_monDevice}, {"vol", g_monVol.load()}, {"error", g_monErr.load()}, {"buffered_ms", int(g_monRing.count * 1000 / kRate)}}; }
    { std::lock_guard<std::mutex> l(g_dynMutex);
      j["dyn"] = {{"comp", g_dyn.compOn}, {"thresh", g_dyn.threshDb}, {"ratio", g_dyn.ratio}, {"attack", g_dyn.attackMs}, {"release", g_dyn.releaseMs},
                  {"makeup", g_dyn.makeupDb}, {"lim", g_dyn.limOn}, {"ceiling", g_dyn.ceilingDb}, {"grComp", g_grComp.load()}, {"grLim", g_grLim.load()}}; }
    { std::lock_guard<std::mutex> l(g_devMutex);
      j["conf"] = {{"on", g_confOn.load()}, {"device", g_confDevice}, {"vol", g_confVol.load()}, {"ret", g_confRet.load()}, {"error", g_confErr.load()}, {"level", g_confLevel.load()}}; }
    { std::lock_guard<std::mutex> l(g_projMutex);
      j["project"] = {{"name", g_projPath.empty() ? std::string("Untitled") : fs::path(g_projPath).stem().string()}, {"path", g_projPath}, {"dirty", g_dirty.load()}}; }
    j["access"] = {{"camera", plat::accessStatus(true)}, {"mic", plat::accessStatus(false)}};
    { std::lock_guard<std::mutex> l(g_outMutex); j["out"] = {{"name", g_outName}, {"connections", g_outConns.load()}}; }
    auto playlistJson = [](Ddr& d) {
        auto info = d.player->info();
        std::lock_guard<std::mutex> l(d.m);
        json names = json::array();
        for (auto& c : d.clips) names.push_back(fs::path(c).filename().string());
        return json{{"clips", names}, {"cur", d.cur}, {"playing", info.playing}, {"ended", info.ended}, {"pos", info.pos},
                    {"dur", info.dur}, {"autoplay", d.autoplay}, {"loop", d.loop}};
    };
    j["ddr"] = json::array();
    for (auto& d : g_ddr) j["ddr"].push_back(playlistJson(d));
    j["music"] = playlistJson(g_music);
    { std::lock_guard<std::mutex> l(g_lt.m); j["lt"] = g_lt.fields; j["lt"]["on"] = g_lt.on; j["lt"]["mem"] = g_lt.mem; }
    j["dsk"] = json::array();
    for (int di = 0; di < kDsk; di++) {
        auto& k = g_dsk[di];
        std::lock_guard<std::mutex> l(k.m);
        j["dsk"].push_back({{"type", k.type}, {"name", fs::path(k.src).filename().string()}, {"src", k.src}, {"anchor", k.anchor},
                            {"scale", k.scale}, {"margin", k.margin}, {"opacity", k.opacity}, {"on", k.on}});
    }
    return j;
}

// Compact state for the phone/tablet remote: labels and controls only (no video, no settings, no secrets).
static json remoteState() {
    json full = stateJson(), j;
    j["program"] = full["program"]; j["preview"] = full["preview"]; j["transitioning"] = full["transitioning"];
    j["progress"] = full["progress"]; j["duration"] = full["duration"]; j["project"] = full["project"]["name"];
    j["labels"] = json::array(); j["live"] = json::array();
    auto camName = [&](const std::string& id) { for (auto& c : full["cameras"]) if (c["id"] == id) return c["name"].get<std::string>(); return std::string("Camera"); };
    for (int i = 0; i < kSlots; i++) {
        std::string src = full["slots"][i]["source"].get<std::string>(), lab;
        if (i >= kInputs) lab = "DDR " + std::to_string(i - kInputs + 1);
        else if (src.empty()) lab = "—";
        else if (src.rfind("cam:", 0) == 0) lab = camName(src.substr(4));
        else if (src.rfind("web:", 0) == 0) { std::string u = src.substr(4); size_t a = u.find("://"); if (a != std::string::npos) u = u.substr(a + 3); lab = "Web " + u.substr(0, u.find('/')); }
        else { size_t a = src.find('('), b = src.rfind(')'); lab = (a != std::string::npos && b > a) ? src.substr(a + 1, b - a - 1) : src; }
        j["labels"].push_back(lab); j["live"].push_back(full["slots"][i]["live"]);
    }
    j["gain"] = full["gain"]; j["mute"] = full["mute"];
    j["lt"] = full["lt"];
    j["dsk"] = json::array(); for (auto& k : full["dsk"]) j["dsk"].push_back({{"on", k["on"]}, {"type", k["type"]}, {"name", k["name"]}});
    auto pl = [](const json& d) { return json{{"name", d["cur"].get<int>() >= 0 && !d["clips"].empty() ? d["clips"][d["cur"].get<int>()] : json("—")}, {"playing", d["playing"]}, {"clips", d["clips"].size()}}; };
    j["media"] = {{"ddr1", pl(full["ddr"][0])}, {"ddr2", pl(full["ddr"][1])}, {"music", pl(full["music"])}};
    j["streamLive"] = stream::active();
    { auto rs = record::status(); j["rec"] = {{"on", rs["recording"]}, {"seconds", rs.value("seconds", 0.0)}}; }
    j["viewers"] = full["out"]["connections"];
    return j;
}

// message: [type u8][id u8][len u32 LE][payload]; type 0 = state JSON, 1 = JPEG preview for stream id
static void appendMsg(std::string& buf, uint8_t type, uint8_t id, const void* p, size_t n) {
    uint32_t len = uint32_t(n);
    buf.push_back(char(type)); buf.push_back(char(id));
    buf.append(reinterpret_cast<const char*>(&len), 4);
    buf.append(static_cast<const char*>(p), n);
}

static bool handleCmd(const json& c) {
    std::string cmd = c.value("cmd", "");
    int s = c.value("slot", -1);
    bool okSlot = s >= 0 && s < kSlots;
    if (cmd == "cut") { std::lock_guard<std::mutex> l(g_sw.m); g_sw.swapBuses(); }
    else if (cmd == "auto") {
        std::lock_guard<std::mutex> l(g_sw.m);
        if (!g_sw.busy()) { g_sw.autoActive = true; g_sw.tStart = Clock::now(); }
    } else if (cmd == "tbar") {
        float v = std::clamp(c.value("v", 0.f), 0.f, 1.f);
        std::lock_guard<std::mutex> l(g_sw.m);
        if (!g_sw.autoActive) { if (v >= 1.f) g_sw.swapBuses(); else g_sw.manual = v > 0.f ? v : -1.f; }
    } else if (cmd == "preview" && okSlot) {
        std::lock_guard<std::mutex> l(g_sw.m); if (!g_sw.busy()) g_sw.preview = s;
    } else if (cmd == "program" && okSlot) {  // hot-cut straight to program
        std::lock_guard<std::mutex> l(g_sw.m); if (!g_sw.busy()) g_sw.program = s;
    } else if (cmd == "duration") {
        std::lock_guard<std::mutex> l(g_sw.m); g_sw.durationMs = std::clamp(c.value("ms", 1000), 100, 5000);
    } else if (cmd == "assign" && s >= 0 && s < kInputs) {
        std::lock_guard<std::mutex> l(g_slots[s].m);
        g_slots[s].source = c.value("source", ""); g_slots[s].gen++;
    } else if (cmd == "gain" && s >= 0 && s <= kAudio) {
        g_gain[s] = std::clamp(c.value("v", 1.f), 0.f, 2.f);
    } else if (cmd == "mute" && s >= 0 && s <= kAudio) {
        g_mute[s] = c.value("v", false);
    } else if (cmd == "monitor") {
        if (c.contains("vol")) g_monVol = std::clamp(c["vol"].get<float>(), 0.f, 1.5f);
        bool restart = false;
        if (c.contains("device")) { std::lock_guard<std::mutex> l(g_devMutex); g_monDevice = c["device"].get<std::string>(); restart = g_monOn; }
        if (c.contains("on")) { g_monOn = c["on"].get<bool>(); restart = true; }
        if (restart) applyMonitor();
    } else if (cmd == "dyn") {
        std::lock_guard<std::mutex> l(g_dynMutex);
        if (c.contains("comp")) g_dyn.compOn = c["comp"].get<bool>();
        if (c.contains("thresh")) g_dyn.threshDb = std::clamp(c["thresh"].get<float>(), -60.f, 0.f);
        if (c.contains("ratio")) g_dyn.ratio = std::clamp(c["ratio"].get<float>(), 1.f, 20.f);
        if (c.contains("attack")) g_dyn.attackMs = std::clamp(c["attack"].get<float>(), 1.f, 200.f);
        if (c.contains("release")) g_dyn.releaseMs = std::clamp(c["release"].get<float>(), 20.f, 2000.f);
        if (c.contains("makeup")) g_dyn.makeupDb = std::clamp(c["makeup"].get<float>(), 0.f, 24.f);
        if (c.contains("lim")) g_dyn.limOn = c["lim"].get<bool>();
        if (c.contains("ceiling")) g_dyn.ceilingDb = std::clamp(c["ceiling"].get<float>(), -12.f, 0.f);
    } else if (cmd == "conf") {
        if (c.contains("vol")) g_confVol = std::clamp(c["vol"].get<float>(), 0.f, 1.5f);
        if (c.contains("ret")) { int r = c["ret"].get<int>(); g_confRet = (r >= 0 && r < kInputs) || (r >= kSlots && r < kMusic) ? r : -1; }  // an input or an aux mic (not a DDR)
        bool restart = false;
        if (c.contains("device")) { std::lock_guard<std::mutex> l(g_devMutex); g_confDevice = c["device"].get<std::string>(); restart = g_confOn; }
        if (c.contains("on")) { g_confOn = c["on"].get<bool>(); restart = true; }
        if (restart) applyConference();
    } else if (cmd == "aux") {
        int k = c.value("k", -1); if (k < 0 || k >= kAux) return false;
        std::string dev = c.value("device", "");
        { std::lock_guard<std::mutex> l(g_auxMutex); g_aux[k].device = dev; }
        if (dev.empty()) { plat::micStop(k); g_aux[k].audio.clear(); } else plat::micStart(k, dev, g_aux[k].audio);
    } else if (cmd == "ddr" || cmd == "music") {
        int n = c.value("n", -1);
        if (cmd == "ddr" && (n < 0 || n >= kDdrs)) return false;
        Ddr& d = cmd == "ddr" ? g_ddr[n] : g_music;
        std::string op = c.value("op", "");
        std::lock_guard<std::mutex> l(d.m);
        int count = int(d.clips.size());
        if (op == "add") {
            for (auto& p : c.value("paths", std::vector<std::string>{})) d.clips.push_back(p);
            if (d.cur < 0 && !d.clips.empty()) ddrLoadLocked(d, 0, false);
        } else if (op == "remove") {
            int i = c.value("idx", -1);
            if (i >= 0 && i < count) {
                d.clips.erase(d.clips.begin() + i);
                if (d.clips.empty()) { d.cur = -1; d.player->pause(); }
                else if (i < d.cur) d.cur--;
                else if (i == d.cur) ddrLoadLocked(d, std::min(i, int(d.clips.size()) - 1), false);
            }
        } else if (op == "clear") { d.clips.clear(); d.cur = -1; d.player->pause(); }
        else if (op == "play") { if (d.cur >= 0) d.player->play(); }
        else if (op == "pause") d.player->pause();
        else if (op == "stop") { d.player->pause(); d.player->seek(0); }
        else if (op == "cue") ddrLoadLocked(d, c.value("idx", -1), false);
        else if (op == "playidx") ddrLoadLocked(d, c.value("idx", -1), true);
        else if (op == "next") ddrLoadLocked(d, d.cur + 1, d.player->info().playing);
        else if (op == "prev") ddrLoadLocked(d, d.cur - 1, d.player->info().playing);
        else if (op == "seek") d.player->seek(c.value("frac", 0.0) * d.player->info().dur);
        else if (op == "autoplay") d.autoplay = c.value("v", false);
        else if (op == "loop") d.loop = c.value("v", false);
        else return false;
    } else if (cmd == "record") {
        std::string op = c.value("op", ""), err;
        if (op == "start") return record::start(err);
        if (op == "stop") { record::stop(); return true; }
        return false;
    } else if (cmd == "lt") {
        std::string op = c.value("op", "");
        std::lock_guard<std::mutex> l(g_lt.m);
        auto copyFields = [&](json& dst, const json& src) {
            for (const char* f : {"type", "line1", "line2", "label", "accent"}) if (src.contains(f) && src[f].is_string()) dst[f] = src[f];
        };
        if (op == "set") copyFields(g_lt.fields, c);
        else if (op == "take") { copyFields(g_lt.fields, c); g_lt.on = true; }
        else if (op == "clear") { if (g_lt.on) g_lt.offAt = Clock::now() + std::chrono::milliseconds(1800); g_lt.on = false; }
        else if (op == "store" || op == "forget") {
            int i = c.value("idx", -1); if (i < 0 || i > 3) return false;
            if (op == "forget") g_lt.mem[i] = json();
            else { json m = {{"type", "lt2"}, {"line1", ""}, {"line2", ""}, {"label", ""}, {"accent", "#2b6fd6"}}; copyFields(m, c); g_lt.mem[i] = m; }
        } else return false;
        if (op == "store" || op == "forget") markChanged(true); else g_cfgPending = true;
        return true;
    } else if (cmd == "dsk") {
        int n = c.value("n", -1); if (n < 0 || n > 1) return false;
        Dsk& k = g_dsk[n];
        bool rebuild = false;
        {
            std::lock_guard<std::mutex> l(k.m);
            if (c.contains("on")) k.on = c["on"].get<bool>();
            if (c.contains("opacity")) k.opacity = std::clamp(c["opacity"].get<float>(), 0.f, 1.f);
            if (c.contains("anchor")) { k.anchor = c["anchor"].get<std::string>(); rebuild = true; }
            if (c.contains("scale")) { k.scale = std::clamp(c["scale"].get<float>(), 0.02f, 1.f); rebuild = true; }
            if (c.contains("margin")) { k.margin = std::clamp(c["margin"].get<float>(), 0.f, 0.3f); rebuild = true; }
            if (c.contains("type")) { k.type = c["type"].get<std::string>(); k.src = c.value("src", ""); rebuild = true; }
        }
        if (rebuild) dskRebuild(n);
    } else return false;
    bool persist = cmd == "assign" || cmd == "duration" || cmd == "gain" || cmd == "mute" || cmd == "aux" || cmd == "dsk" || cmd == "monitor" || cmd == "ddr" || cmd == "music" || cmd == "dyn" || cmd == "conf";
    if (persist) {
        std::string op = c.value("op", "");
        bool listEdit = (cmd != "ddr" && cmd != "music") || op == "add" || op == "remove" || op == "clear" || op == "autoplay" || op == "loop";
        markChanged(cmd != "monitor" && cmd != "conf" && listEdit);
    }
    return true;
}

static void serve(int port, const std::string& webDir) {
    httplib::Server svr;
    svr.Get("/", [webDir](const httplib::Request&, httplib::Response& res) {
        std::ifstream f(webDir + "/index.html", std::ios::binary);
        std::stringstream ss; ss << f.rdbuf();
        res.set_header("Cache-Control", "no-store");
        res.set_content(ss.str(), "text/html; charset=utf-8");
    });
    svr.Get("/api/state", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(stateJson().dump(), "application/json");
    });
    svr.Post("/api/cmd", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false);
        if (c.is_discarded() || !handleCmd(c)) { res.status = 400; return; }
        res.set_content(stateJson().dump(), "application/json");
    });
    svr.Get("/api/stream", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_content(json{{"settings", stream::settings()}, {"status", stream::status()}}.dump(), "application/json");
    });
    svr.Post("/api/stream/config", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false); std::string err;
        if (c.is_discarded() || !stream::configure(c, err)) { res.status = 400; res.set_content(json{{"error", err.empty() ? "bad request" : err}}.dump(), "application/json"); return; }
        res.set_content(json{{"settings", stream::settings()}, {"status", stream::status()}}.dump(), "application/json");
    });
    svr.Post("/api/stream/start", [](const httplib::Request&, httplib::Response& res) {
        std::string err; bool ok = stream::start(err);
        res.set_content(json{{"ok", ok}, {"error", err}}.dump(), "application/json");
    });
    svr.Post("/api/stream/stop", [](const httplib::Request&, httplib::Response& res) { stream::stop(); res.set_content(json{{"ok", true}}.dump(), "application/json"); });
    auto recJson = [] { return json{{"settings", record::settings()}, {"status", record::status()}, {"clips", record::clips()}}; };
    svr.Get("/api/record", [recJson](const httplib::Request&, httplib::Response& res) { res.set_header("Cache-Control", "no-store"); res.set_content(recJson().dump(), "application/json"); });
    svr.Post("/api/record/config", [recJson](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false); std::string err;
        if (c.is_discarded() || !record::configure(c, err)) { res.status = 400; res.set_content(json{{"error", err}}.dump(), "application/json"); return; }
        res.set_content(recJson().dump(), "application/json");
    });
    svr.Post("/api/record/folder", [recJson](const httplib::Request&, httplib::Response& res) { record::chooseFolder(); res.set_content(recJson().dump(), "application/json"); });
    svr.Post("/api/record/start", [](const httplib::Request&, httplib::Response& res) { std::string err; bool ok = record::start(err); res.set_content(json{{"ok", ok}, {"error", err}}.dump(), "application/json"); });
    svr.Post("/api/record/stop", [](const httplib::Request&, httplib::Response& res) { record::stop(); res.set_content(json{{"ok", true}}.dump(), "application/json"); });
    svr.Post("/api/record/clip", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false); std::string err;
        bool ok = !c.is_discarded() && record::clipAction(c.value("op", ""), c.value("path", ""), err);
        res.set_content(json{{"ok", ok}, {"error", err}}.dump(), "application/json");
    });
    svr.Get("/api/remotectl", [](const httplib::Request&, httplib::Response& res) { res.set_content(remote::status().dump(), "application/json"); });
    svr.Post("/api/remotectl", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false);
        if (!c.is_discarded()) {
            if (c.value("revokeAll", false)) remote::revokeAll();
            if (c.value("resetPin", false)) remote::resetPin();
            if (c.contains("enabled")) remote::setEnabled(c["enabled"].get<bool>());
        }
        res.set_content(remote::status().dump(), "application/json");
    });
    svr.Get("/api/windows", [](const httplib::Request&, httplib::Response& res) {   // capturable app windows (needs Screen Recording permission)
        json j; j["allowed"] = plat::screenCaptureAllowed(); j["windows"] = json::array();
        if (j["allowed"].get<bool>())
            for (auto& w : plat::listWindows()) j["windows"].push_back({{"id", w.id}, {"app", w.app}, {"title", w.title}, {"bundle", w.bundle}});
        res.set_header("Cache-Control", "no-store"); res.set_content(j.dump(), "application/json");
    });
    svr.Post("/api/windows/permission", [](const httplib::Request&, httplib::Response& res) {
        plat::requestScreenCapture(); res.set_content("{\"ok\":true}", "application/json");
    });
    svr.Get("/api/weather", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_content(weather::data().dump(), "application/json");
    });
    svr.Post("/api/weather/config", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false);
        if (c.is_discarded()) { res.status = 400; return; }
        weather::Settings w = weather::settings();
        if (c.contains("zip")) w.zip = c["zip"].get<std::string>();
        if (c.contains("country")) w.country = c["country"].get<std::string>();
        if (c.contains("unit")) w.unit = c["unit"].get<std::string>() == "C" ? "C" : "F";
        if (c.contains("user") && c.contains("password") && !c["user"].get<std::string>().empty() && !c["password"].get<std::string>().empty())
            weather::saveCredentials(c["user"].get<std::string>(), c["password"].get<std::string>());
        weather::setSettings(w);
        markChanged(true);
        res.set_content(weather::data().dump(), "application/json");
    });
    svr.set_mount_point("/weather", webDir + "/weather");
    svr.set_mount_point("/graphics", webDir + "/graphics");
    svr.set_mount_point("/assets", webDir + "/assets");
    svr.Post("/api/project", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false);
        res.set_content(projectOp(c.is_discarded() ? "" : c.value("op", ""), c.is_discarded() ? "" : c.value("path", "")).dump(), "application/json");
    });
    svr.Post("/api/browse", [](const httplib::Request& req, httplib::Response& res) {  // opens a native file dialog
        json c = json::parse(req.body, nullptr, false);
        std::string kind = c.is_discarded() ? "video" : c.value("kind", "video");
        bool multi = c.is_discarded() ? false : c.value("multiple", false);
        res.set_content(json{{"paths", plat::pickFiles(kind, multi)}}.dump(), "application/json");
    });
    svr.Get("/events", [](const httplib::Request&, httplib::Response& res) {
        g_viewers++;
        auto last = std::make_shared<std::vector<uint64_t>>(kStreams, 0);
        res.set_header("Cache-Control", "no-store");
        res.set_chunked_content_provider(
            "application/octet-stream",
            [last](size_t, httplib::DataSink& sink) {
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
                if (!g_run) return false;
                std::string buf;
                std::string st = stateJson().dump();
                appendMsg(buf, 0, 0, st.data(), st.size());
                for (int i = 0; i < kStreams; i++) {
                    std::lock_guard<std::mutex> l(g_streams[i].m);
                    if (g_streams[i].seq != (*last)[i] && !g_streams[i].jpeg.empty()) {
                        appendMsg(buf, 1, uint8_t(i), g_streams[i].jpeg.data(), g_streams[i].jpeg.size());
                        (*last)[i] = g_streams[i].seq;
                    }
                }
                return sink.write(buf.data(), buf.size());
            },
            [](bool) { g_viewers--; });
    });
    std::printf("Web UI: http://localhost:%d\n", port);
    std::fflush(stdout);
    svr.listen("127.0.0.1", port);
}

// Is something already serving on this port? (A second launch just reopens the UI instead of starting a second engine.)
static bool portInUse(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(uint16_t(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool busy = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    ::close(fd);
    return busy;
}

// Inside Vectis Studio.app the web UI lives in Contents/Resources/web; during development it is ./web.
static std::string defaultWebDir() {
    char buf[4096]; uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) == 0) {
        fs::path r = fs::weakly_canonical(fs::path(buf)).parent_path().parent_path() / "Resources" / "web";
        if (fs::exists(r / "index.html")) return r.string();
    }
    return "web";
}

int main(int argc, char** argv) {
    int port = 8420, fps = 30, remotePort = 8421;
    std::string web = defaultWebDir();
    const bool launchedFromGui = !isatty(STDOUT_FILENO);
    bool windowFlag = false;
    if (launchedFromGui) {  // Finder / open: keep a log instead of losing stdout
        const char* h = std::getenv("HOME");
        fs::path lg = fs::path(h ? h : ".") / "Library" / "Logs" / "Vectis Studio.log";
        std::freopen(lg.c_str(), "a", stdout); std::freopen(lg.c_str(), "a", stderr);
    }
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (a == "--fps" && i + 1 < argc) fps = std::atoi(argv[++i]);
        else if (a == "--web" && i + 1 < argc) web = argv[++i];
        else if (a == "--window") windowFlag = true;
        else if (a == "--remote-port" && i + 1 < argc) remotePort = std::atoi(argv[++i]);
    }
    if (portInUse(port)) { std::printf("Vectis Studio already running on port %d; opening the UI\n", port); std::fflush(stdout); plat::openURL("http://localhost:" + std::to_string(port)); std::this_thread::sleep_for(std::chrono::milliseconds(800)); return 0; }  // LaunchServices normally just activates the running app
    migrateLegacyData();
    if (!NDIlib_initialize()) { std::fprintf(stderr, "NDI failed to initialize\n"); return 1; }
    std::signal(SIGINT, [](int) { std::_Exit(0); });
    std::signal(SIGTERM, [](int) { std::_Exit(0); });

    for (auto& g : g_gain) g = 1.f;
    g_music.musicMode = true;
    g_music.player = std::make_unique<plat::Player>(g_musicRing, [](FramePtr) {});
    for (int i = 0; i < kDdrs; i++) {
        int slot = kInputs + i;
        g_ddr[i].slot = slot;
        g_ddr[i].player = std::make_unique<plat::Player>(g_slots[slot].audio, [slot](FramePtr f) { setFrame(slot, std::move(f)); });
    }
    loadConfig();
    for (int i = 0; i < kDdrs; i++) { std::lock_guard<std::mutex> l(g_ddr[i].m); if (g_ddr[i].cur >= 0) ddrLoadLocked(g_ddr[i], g_ddr[i].cur, false); }
    { std::lock_guard<std::mutex> l(g_music.m); if (g_music.cur >= 0) ddrLoadLocked(g_music, g_music.cur, false); }
    for (int i = 0; i < kDsk; i++) if (g_dsk[i].type != "none") std::thread([i] { dskRebuild(i); }).detach();
    g_dsk[kDsk].type = "web"; g_dsk[kDsk].src = "http://127.0.0.1:" + std::to_string(port) + "/graphics/lowerthird.html";
    std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(2)); dskRebuild(kDsk); }).detach();  // after the HTTP server is up

    for (int k = 0; k < kAux; k++) if (!g_aux[k].device.empty()) plat::micStart(k, g_aux[k].device, g_aux[k].audio);
    std::thread([] { while (true) {
        auto cams = plat::listCameras(); auto mics = plat::listMics(); auto outs = plat::listOutputs();
        { std::lock_guard<std::mutex> l(g_devMutex); g_cameras = std::move(cams); g_mics = std::move(mics); g_outputs = std::move(outs); }
        std::this_thread::sleep_for(std::chrono::seconds(2)); } }).detach();
    if (g_monOn) applyMonitor();
    if (g_confOn) applyConference();
    weather::start();
    stream::init(); stream::setSourceFps(fps);
    record::init(); record::setSourceFps(fps);
    remote::init({[] { return remoteState(); }, [](const json& c) { return handleCmd(c); }}, web, remotePort);
    std::thread([] { while (true) { std::this_thread::sleep_for(std::chrono::milliseconds(400)); if (g_cfgPending.exchange(false)) saveSession(); } }).detach();
    for (int i = 0; i < kInputs; i++) g_slots[i].th = std::thread(recvLoop, i);
    std::thread(findLoop).detach();
    std::thread(previewLoop).detach();
    std::thread(mixLoop, fps).detach();
    std::thread(serve, port, web).detach();
    plat::installStatusItem(port, projectsDir().string());
    plat::setQuitWarningProvider([]() -> std::string {
        std::string w; int n = g_outConns.load();
        if (stream::active()) w += "You are LIVE: quitting will end your broadcast. ";
        if (record::active()) w += "A recording is in progress: it will be finalized, but quitting ends it. ";
        if (n > 0) w += "Your program feed is being received by " + std::to_string(n) + " NDI viewer" + (n == 1 ? "" : "s") + ". ";
        return w;
    });
    if (launchedFromGui || windowFlag) plat::showMainWindow("http://127.0.0.1:" + std::to_string(port) + "/");
    plat::runMainLoop();  // main thread: AppKit / WebKit
}
