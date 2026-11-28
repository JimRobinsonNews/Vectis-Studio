#include "stream.hpp"
#include "platform.hpp"
#include "rtmp.hpp"

#include <sys/stat.h>
#include <cstdio>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace stream {

struct Preset { const char* id; const char* label; int w, h, vk, ak; };
static const Preset kPresets[] = {
    {"1080p30", "1080p · 30 fps · 4 Mbps", 1920, 1080, 4000, 160},
    {"720p30", "720p · 30 fps · 3 Mbps", 1280, 720, 3000, 128},
    {"720p30-lite", "720p · 30 fps · 1.8 Mbps (low bandwidth)", 1280, 720, 1800, 96},
};
static const Preset& preset(const std::string& id) { for (auto& p : kPresets) if (id == p.id) return p; return kPresets[0]; }

struct Dest { std::string id, name, url, key; bool enabled = false; };
static std::mutex g_m;                      // settings + runtime
static std::vector<Dest> g_dests = {
    {"youtube", "YouTube", "rtmps://a.rtmps.youtube.com:443/live2", "", false},
    {"facebook", "Facebook", "rtmps://live-api-s.facebook.com:443/rtmp/", "", false},
    {"custom", "Custom RTMP", "", "", false},
};
static std::string g_quality = "1080p30";
static int g_srcFps = 30;

static fs::path path() { const char* h = std::getenv("HOME"); return fs::path(h ? h : ".") / ".vectis-studio" / "streams.json"; }
static void save() {   // caller holds g_m
    json j = {{"quality", g_quality}, {"dests", json::array()}};
    for (auto& d : g_dests) j["dests"].push_back({{"id", d.id}, {"name", d.name}, {"url", d.url}, {"key", d.key}, {"enabled", d.enabled}});
    std::error_code ec; fs::create_directories(path().parent_path(), ec);
    { std::ofstream f(path()); f << j.dump(2); }
    chmod(path().c_str(), 0600);   // stream keys are secrets
}
void init() {
    std::ifstream f(path()); if (!f) return;
    json j = json::parse(f, nullptr, false); if (j.is_discarded()) return;
    std::lock_guard<std::mutex> l(g_m);
    g_quality = j.value("quality", g_quality);
    for (auto& o : j.value("dests", json::array()))
        for (auto& d : g_dests) if (d.id == o.value("id", "")) { d.name = o.value("name", d.name); d.url = o.value("url", d.url); d.key = o.value("key", ""); d.enabled = o.value("enabled", false); }
}
void setSourceFps(int fps) { g_srcFps = fps; }

// ---------- runtime ----------
struct Rt {
    Dest cfg; std::unique_ptr<rtmp::Publisher> pub; std::thread th;
    std::string state = "connecting", error; bool videoStarted = false;
    Clock::time_point liveSince{}; uint64_t lastBytes = 0; Clock::time_point lastT{}; double kbps = 0;
};
static std::vector<std::unique_ptr<Rt>> g_rt;
static std::atomic<bool> g_active{false};
static Clock::time_point g_t0;
static Preset g_cur = kPresets[0];
static std::vector<uint8_t> g_sps, g_pps;
static std::unique_ptr<plat::H264Encoder> g_venc;
static std::unique_ptr<plat::AacEncoder> g_aenc;
static std::thread g_encThread, g_watch;
static std::mutex g_qm; static std::condition_variable g_qcv;
static std::deque<FramePtr> g_frames; static std::deque<std::vector<float>> g_audio;
static json g_last = json::array();   // how the previous stream ended, per destination
static int64_t g_audioStartMs = -1; static uint64_t g_framesIn = 0, g_framesOut = 0;

static int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_t0).count(); }

static void encodeLoop() {
    Frame scaled(g_cur.w, g_cur.h);
    while (g_active) {
        FramePtr f; std::vector<std::vector<float>> au;
        { std::unique_lock<std::mutex> l(g_qm); g_qcv.wait_for(l, std::chrono::milliseconds(100), [] { return !g_frames.empty() || !g_audio.empty() || !g_active; });
          if (!g_active) break;
          if (!g_frames.empty()) { f = g_frames.back(); g_framesIn += g_frames.size() - 1; g_frames.clear(); }   // newest wins
          while (!g_audio.empty()) { au.push_back(std::move(g_audio.front())); g_audio.pop_front(); } }
        for (auto& a : au) { size_t n = a.size() / 2; g_aenc->feed(a.data(), a.data() + n, int(n), g_audioStartMs); }
        if (f && g_venc) {
            const Frame* src = f.get();
            if (f->w != g_cur.w || f->h != g_cur.h) { scaleBilinear(*f, scaled); src = &scaled; }
            if (g_venc->encode(*src, nowMs())) g_framesOut++;
        }
    }
}

static void watchLoop() {
    while (g_active) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        std::lock_guard<std::mutex> l(g_m);
        int alive = 0;
        for (auto& r : g_rt) {
            if (r->state == "live") {
                if (!r->pub->open()) { r->state = "error"; r->error = r->pub->lastError().empty() ? "Disconnected" : r->pub->lastError(); }
                else {
                    auto now = Clock::now(); uint64_t b = r->pub->bytesSent();
                    double dt = std::chrono::duration<double>(now - r->lastT).count();
                    if (dt > 0.5) { r->kbps = (b - r->lastBytes) * 8.0 / 1000.0 / dt; r->lastBytes = b; r->lastT = now; }
                }
            }
            if (r->state == "live" || r->state == "connecting") alive++;
        }
        if (!alive) { std::thread([] { stop(); }).detach(); return; }   // every destination failed
    }
}

bool active() { return g_active; }

bool start(std::string& err) {
    std::lock_guard<std::mutex> l(g_m);
    if (g_active) { err = "Already streaming"; return false; }
    std::vector<Dest> use; for (auto& d : g_dests) if (d.enabled && !d.url.empty() && !d.key.empty()) use.push_back(d);
    if (use.empty()) { err = "Turn on a destination and enter its stream key first"; return false; }
    g_cur = preset(g_quality); g_t0 = Clock::now(); g_sps.clear(); g_pps.clear(); g_audioStartMs = -1; g_framesIn = g_framesOut = 0;
    g_rt.clear(); g_frames.clear(); g_audio.clear();
    g_venc = std::make_unique<plat::H264Encoder>(g_cur.w, g_cur.h, g_srcFps, g_cur.vk,
        [](const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps) {
            std::lock_guard<std::mutex> l(g_m); g_sps = sps; g_pps = pps;
            for (auto& r : g_rt) if (r->state == "live" && !r->videoStarted) r->pub->sendVideoConfig(sps, pps);
        },
        [](const uint8_t* d, size_t n, int64_t pts, bool key) {
            std::lock_guard<std::mutex> l(g_m);
            for (auto& r : g_rt) { if (r->state != "live") continue; if (!r->videoStarted) { if (!key) continue; r->videoStarted = true; } r->pub->sendVideo(d, n, uint32_t(pts), key); }
        });
    g_aenc = std::make_unique<plat::AacEncoder>(g_cur.ak, [](const uint8_t* d, size_t n, int64_t pts) {
        std::lock_guard<std::mutex> l(g_m);
        for (auto& r : g_rt) if (r->state == "live" && r->videoStarted) r->pub->sendAudio(d, n, uint32_t(pts));
    });
    if (!g_venc->ok() || !g_aenc->ok()) { err = "This Mac couldn't start the hardware video encoder"; g_venc.reset(); g_aenc.reset(); return false; }
    g_active = true;
    for (auto& d : use) {
        auto r = std::make_unique<Rt>(); r->cfg = d; r->pub = std::make_unique<rtmp::Publisher>(); Rt* rp = r.get(); g_rt.push_back(std::move(r));
        rp->th = std::thread([rp] {
            std::string e = rp->pub->connect(rp->cfg.url, rp->cfg.key);
            std::lock_guard<std::mutex> l(g_m);
            if (!e.empty()) { rp->state = "error"; rp->error = e; return; }
            rp->pub->setMetadata(g_cur.w, g_cur.h, g_srcFps, g_cur.vk, g_cur.ak); rp->pub->sendMetadata(); rp->pub->sendAudioConfig();
            if (!g_sps.empty()) rp->pub->sendVideoConfig(g_sps, g_pps);
            rp->state = "live"; rp->liveSince = Clock::now(); rp->lastT = rp->liveSince;
        });
    }
    g_encThread = std::thread(encodeLoop); g_watch = std::thread(watchLoop);
    return true;
}

void stop() {
    std::vector<std::unique_ptr<Rt>> rts;
    {
        std::lock_guard<std::mutex> l(g_m);
        if (!g_active.exchange(false)) return;
    }
    g_qcv.notify_all();
    if (g_encThread.joinable()) g_encThread.join();
    if (g_venc) g_venc->flush();
    if (g_watch.joinable() && std::this_thread::get_id() != g_watch.get_id()) g_watch.join(); else if (g_watch.joinable()) g_watch.detach();
    { std::lock_guard<std::mutex> l(g_m);
      g_last = json::array();
      for (auto& r : g_rt) { g_last.push_back({{"id", r->cfg.id}, {"name", r->cfg.name}, {"state", r->state}, {"error", r->error}});
          if (!r->error.empty()) std::fprintf(stderr, "[stream] %s: %s\n", r->cfg.name.c_str(), r->error.c_str()); }
      rts.swap(g_rt); }
    for (auto& r : rts) { if (r->th.joinable()) r->th.join(); r->pub->close(); }
    g_venc.reset(); g_aenc.reset();
}

void feedVideo(const FramePtr& f) {
    if (!g_active) return;
    std::lock_guard<std::mutex> l(g_qm); g_frames.push_back(f); if (g_frames.size() > 3) g_frames.pop_front(); g_qcv.notify_one();
}
void feedAudio(const float* L, const float* R, int n) {
    if (!g_active) return;
    std::vector<float> v(size_t(n) * 2); std::copy(L, L + n, v.begin()); std::copy(R, R + n, v.begin() + n);
    std::lock_guard<std::mutex> l(g_qm); if (g_audioStartMs < 0) g_audioStartMs = nowMs(); g_audio.push_back(std::move(v)); g_qcv.notify_one();
}

// ---------- API ----------
static std::string mask(const std::string& k) { return k.empty() ? "" : std::string(k.size() > 4 ? k.size() - 4 : 0, '*').substr(0, 8) + (k.size() > 4 ? k.substr(k.size() - 4) : "••••"); }

json settings() {
    std::lock_guard<std::mutex> l(g_m);
    json j = {{"quality", g_quality}, {"presets", json::array()}, {"dests", json::array()}};
    for (auto& p : kPresets) j["presets"].push_back({{"id", p.id}, {"label", p.label}});
    for (auto& d : g_dests) j["dests"].push_back({{"id", d.id}, {"name", d.name}, {"url", d.url}, {"hasKey", !d.key.empty()}, {"keyHint", mask(d.key)}, {"enabled", d.enabled}});
    return j;
}
bool configure(const json& c, std::string& err) {
    std::lock_guard<std::mutex> l(g_m);
    if (g_active) { err = "Stop the stream before changing its settings"; return false; }
    if (c.contains("quality")) { std::string q = c["quality"].get<std::string>(); bool ok = false; for (auto& p : kPresets) ok |= q == p.id; if (ok) g_quality = q; }
    for (auto& o : c.value("dests", json::array()))
        for (auto& d : g_dests) if (d.id == o.value("id", "")) {
            if (o.contains("url")) d.url = o["url"].get<std::string>();
            if (o.contains("key")) { std::string k = o["key"].get<std::string>(); k.erase(std::remove_if(k.begin(), k.end(), ::isspace), k.end()); d.key = k; }
            if (o.contains("enabled")) d.enabled = o["enabled"].get<bool>();
        }
    save(); return true;
}
json status() {
    std::lock_guard<std::mutex> l(g_m);
    json j = {{"live", g_active.load()}, {"dests", json::array()}};
    if (!g_active) j["last"] = g_last;
    if (g_active) {
        j["uptime"] = std::chrono::duration<double>(Clock::now() - g_t0).count();
        j["video"] = {{"w", g_cur.w}, {"h", g_cur.h}, {"kbps", g_cur.vk}, {"fps", g_srcFps}};
        j["frames"] = {{"in", g_framesIn}, {"encoded", g_framesOut}};
    }
    for (auto& r : g_rt)
        j["dests"].push_back({{"id", r->cfg.id}, {"name", r->cfg.name}, {"state", r->state}, {"error", r->error}, {"kbps", int(r->kbps)},
                              {"dropped", r->pub->dropped()}, {"uptime", r->state == "live" ? std::chrono::duration<double>(Clock::now() - r->liveSince).count() : 0.0}});
    return j;
}

}  // namespace stream
