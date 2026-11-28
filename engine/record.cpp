#include "record.hpp"
#include "platform.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace record {

struct Preset { const char* id; const char* label; int w, h, vk, ak; };
static const Preset kPresets[] = {
    {"1080p30-high", "1080p · 30 fps · High quality (12 Mbps)", 1920, 1080, 12000, 192},
    {"1080p30", "1080p · 30 fps · Standard (6 Mbps)", 1920, 1080, 6000, 160},
    {"720p30", "720p · 30 fps · Small files (3 Mbps)", 1280, 720, 3000, 128},
};
static const Preset& preset(const std::string& id) { for (auto& p : kPresets) if (id == p.id) return p; return kPresets[1]; }

static std::mutex g_m;
static std::string g_dir, g_quality = "1080p30";
static int g_fps = 30;
static fs::path home() { const char* h = std::getenv("HOME"); return h ? fs::path(h) : fs::path("."); }
static fs::path cfgPath() { return home() / ".vectis-studio" / "record.json"; }
static void save() { std::error_code ec; fs::create_directories(cfgPath().parent_path(), ec); std::ofstream(cfgPath()) << json{{"dir", g_dir}, {"quality", g_quality}}.dump(2); }

void init() {
    std::lock_guard<std::mutex> l(g_m);
    g_dir = (home() / "Movies" / "Vectis Studio").string();
    std::ifstream f(cfgPath()); if (!f) return;
    json j = json::parse(f, nullptr, false); if (j.is_discarded()) return;
    if (j.value("dir", "").size()) g_dir = j["dir"].get<std::string>();
    g_quality = j.value("quality", g_quality);
}
void setSourceFps(int fps) { g_fps = fps; }

// ---------- runtime ----------
struct VItem { FramePtr f; int64_t ms; };
static std::atomic<bool> g_active{false};
static std::unique_ptr<plat::Recorder> g_rec;
static std::thread g_th;
static std::mutex g_qm; static std::condition_variable g_qcv;
static std::deque<VItem> g_v; static std::deque<std::vector<float>> g_a;
static Clock::time_point g_t0; static Preset g_cur = kPresets[1];
static std::string g_file; static int64_t g_audioBase = -1, g_audioSamples = 0;
static uint64_t g_frames = 0; static std::string g_stopReason;
static json g_last = json::object();
static std::atomic<float> g_peak{0.f};   // loudest program sample since recording started (0 = never any sound)
static int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_t0).count(); }
static double freeGB(const std::string& dir) { struct statvfs s; return statvfs(dir.c_str(), &s) == 0 ? double(s.f_bavail) * s.f_frsize / 1e9 : -1; }

static void worker() {
    Frame scaled(g_cur.w, g_cur.h); auto lastCheck = Clock::now();
    while (g_active) {
        std::deque<VItem> vs; std::deque<std::vector<float>> as;
        { std::unique_lock<std::mutex> l(g_qm); g_qcv.wait_for(l, std::chrono::milliseconds(100), [] { return !g_v.empty() || !g_a.empty() || !g_active; });
          vs.swap(g_v); as.swap(g_a); }
        for (auto& a : as) {
            int n = int(a.size() / 2); g_rec->appendAudio(a.data(), a.data() + n, n, g_audioBase * (kRate / 1000) + g_audioSamples); g_audioSamples += n;
        }
        for (auto& it : vs) {
            const Frame* src = it.f.get();
            if (it.f->w != g_cur.w || it.f->h != g_cur.h) { scaleBilinear(*it.f, scaled); src = &scaled; }
            if (g_rec->appendVideo(*src, it.ms)) g_frames++;
        }
        if (Clock::now() - lastCheck > std::chrono::seconds(2)) {
            lastCheck = Clock::now();
            if (freeGB(g_dir) >= 0 && freeGB(g_dir) < 0.5) { g_stopReason = "Stopped: the disk is almost full"; std::thread([] { stop(); }).detach(); return; }
            if (!g_rec->error().empty()) { g_stopReason = "Stopped: " + g_rec->error(); std::thread([] { stop(); }).detach(); return; }
        }
    }
}

bool active() { return g_active; }

bool start(std::string& err) {
    std::lock_guard<std::mutex> l(g_m);
    if (g_active) { err = "Already recording"; return false; }
    std::error_code ec; fs::create_directories(g_dir, ec);
    if (ec || !fs::is_directory(g_dir)) { err = "Can't use the recording folder: " + g_dir; return false; }
    double fg = freeGB(g_dir); if (fg >= 0 && fg < 1.0) { err = "Not enough free disk space to record (under 1 GB)"; return false; }
    g_cur = preset(g_quality);
    char ts[40]; std::time_t t = std::time(nullptr); std::tm tm; localtime_r(&t, &tm); std::strftime(ts, sizeof ts, "%Y-%m-%d %H-%M-%S", &tm);
    g_file = (fs::path(g_dir) / (std::string("Vectis Studio ") + ts + ".mp4")).string();
    g_rec = std::make_unique<plat::Recorder>();
    if (!g_rec->start(g_file, g_cur.w, g_cur.h, g_fps, g_cur.vk, g_cur.ak)) { err = "Couldn't start recording: " + g_rec->error(); g_rec.reset(); return false; }
    g_peak = 0.f;
    g_t0 = Clock::now(); g_v.clear(); g_a.clear(); g_audioBase = -1; g_audioSamples = 0; g_frames = 0; g_stopReason.clear();
    g_active = true; g_th = std::thread(worker);
    return true;
}

void stop() {
    std::unique_ptr<plat::Recorder> rec; std::thread th; double secs = 0; uint64_t frames = 0, drops = 0; std::string file, why;
    {
        std::lock_guard<std::mutex> l(g_m);
        if (!g_active.exchange(false)) return;
        secs = std::chrono::duration<double>(Clock::now() - g_t0).count(); file = g_file; frames = g_frames; why = g_stopReason;
        th = std::move(g_th);
    }
    g_qcv.notify_all();
    if (th.joinable() && std::this_thread::get_id() != th.get_id()) th.join(); else if (th.joinable()) th.detach();
    { std::lock_guard<std::mutex> l(g_m); rec = std::move(g_rec); }
    std::string rerr; if (rec) { rec->stop(); drops = rec->dropped(); rerr = rec->error(); }
    struct stat st{}; uint64_t bytes = ::stat(file.c_str(), &st) == 0 ? uint64_t(st.st_size) : 0;
    std::lock_guard<std::mutex> l(g_m);
    g_last = {{"file", fs::path(file).filename().string()}, {"seconds", secs}, {"bytes", bytes}, {"frames", frames}, {"dropped", drops}, {"error", rerr.empty() ? why : rerr}, {"silent", g_peak.load() < 0.0005f}, {"peak", g_peak.load()}};
}

void feedVideo(const FramePtr& f) {
    if (!g_active) return;
    std::lock_guard<std::mutex> l(g_qm); g_v.push_back({f, nowMs()}); if (g_v.size() > 8) g_v.pop_front(); g_qcv.notify_one();
}
void feedAudio(const float* L, const float* R, int n) {
    if (!g_active) return;
    std::vector<float> v(size_t(n) * 2); std::copy(L, L + n, v.begin()); std::copy(R, R + n, v.begin() + n);
    float pk = 0.f; for (int i = 0; i < n; i++) pk = std::max(pk, std::max(std::fabs(L[i]), std::fabs(R[i])));
    if (pk > g_peak) g_peak = pk;
    std::lock_guard<std::mutex> l(g_qm); if (g_audioBase < 0) g_audioBase = nowMs(); g_a.push_back(std::move(v)); g_qcv.notify_one();
}

// ---------- API ----------
json settings() {
    std::lock_guard<std::mutex> l(g_m);
    json j = {{"dir", g_dir}, {"quality", g_quality}, {"presets", json::array()}};
    for (auto& p : kPresets) j["presets"].push_back({{"id", p.id}, {"label", p.label}});
    return j;
}
bool configure(const json& c, std::string& err) {
    std::lock_guard<std::mutex> l(g_m);
    if (g_active) { err = "Stop recording before changing settings"; return false; }
    if (c.contains("quality")) { std::string q = c["quality"].get<std::string>(); for (auto& p : kPresets) if (q == p.id) g_quality = q; }
    if (c.contains("dir") && !c["dir"].get<std::string>().empty()) g_dir = c["dir"].get<std::string>();
    save(); return true;
}
std::string chooseFolder() {
    std::string cur; { std::lock_guard<std::mutex> l(g_m); cur = g_dir; }
    std::error_code ec; fs::create_directories(cur, ec);
    std::string p = plat::pickFolder(cur);
    if (!p.empty()) { std::string e; configure({{"dir", p}}, e); }
    return p;
}
json status() {
    std::lock_guard<std::mutex> l(g_m);
    json j = {{"recording", g_active.load()}, {"dir", g_dir}, {"freeGB", freeGB(g_dir)}, {"last", g_last}};
    if (g_active) {
        struct stat st{}; uint64_t bytes = ::stat(g_file.c_str(), &st) == 0 ? uint64_t(st.st_size) : 0;
        j["seconds"] = std::chrono::duration<double>(Clock::now() - g_t0).count(); j["bytes"] = bytes; j["file"] = fs::path(g_file).filename().string();
        j["frames"] = g_frames; j["dropped"] = g_rec ? g_rec->dropped() : 0;
    }
    return j;
}

json clips() {
    std::string dir, cur; { std::lock_guard<std::mutex> l(g_m); dir = g_dir; cur = g_active ? g_file : ""; }
    static std::map<std::string, double> durCache;
    struct C { std::string name, path; uint64_t bytes; long mtime; };
    std::vector<C> v; std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::string ext = e.path().extension().string(); for (auto& ch : ext) ch = char(std::tolower(ch));
        if (ext != ".mp4" && ext != ".mov" && ext != ".m4v") continue;
        if (e.path().filename().string()[0] == '.') continue;
        struct stat st{}; if (::stat(e.path().c_str(), &st) != 0) continue;
        v.push_back({e.path().filename().string(), e.path().string(), uint64_t(st.st_size), long(st.st_mtime)});
    }
    std::sort(v.begin(), v.end(), [](const C& a, const C& b) { return a.mtime > b.mtime; });
    json out = json::array(); int n = 0;
    for (auto& c : v) {
        if (n++ >= 40) break;
        bool rec = c.path == cur; double d = 0;
        if (!rec) { std::string key = c.path + "|" + std::to_string(c.mtime) + "|" + std::to_string(c.bytes); auto it = durCache.find(key); if (it == durCache.end()) it = durCache.emplace(key, plat::mediaDuration(c.path)).first; d = it->second; }
        out.push_back({{"name", c.name}, {"path", c.path}, {"bytes", c.bytes}, {"modified", c.mtime}, {"duration", d}, {"recording", rec}});
    }
    return out;
}

bool clipAction(const std::string& op, const std::string& path, std::string& err) {
    std::string dir; { std::lock_guard<std::mutex> l(g_m); dir = g_dir; }
    std::error_code ec; fs::path p = fs::weakly_canonical(path, ec), d = fs::weakly_canonical(dir, ec);
    if (p.parent_path() != d || !fs::is_regular_file(p, ec)) { err = "That file isn't in the recordings folder"; return false; }
    if (op == "reveal") { plat::revealInFinder(p.string()); return true; }
    if (op == "open") { plat::openFile(p.string()); return true; }
    if (op == "trash") { if (active() && p.string() == g_file) { err = "That clip is still recording"; return false; } if (!plat::trashFile(p.string())) { err = "Couldn't move it to the Trash"; return false; } return true; }
    err = "unknown action"; return false;
}

}  // namespace record
