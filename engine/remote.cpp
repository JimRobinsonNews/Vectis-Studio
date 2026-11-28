#include "remote.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace remote {

struct Token { std::string t, name; long created = 0; };
static std::mutex g_m;
static Hooks g_h; static std::string g_web; static int g_port = 8421;
static bool g_enabled = false; static std::string g_pin, g_error;
static std::vector<Token> g_tokens;
static std::unique_ptr<httplib::Server> g_srv; static std::thread g_th;
struct Lock { int fails = 0; long until = 0; };
static std::map<std::string, Lock> g_locks;

static fs::path path() { const char* h = std::getenv("HOME"); return fs::path(h ? h : ".") / ".vectis-studio" / "remote.json"; }
static void save() {   // g_m held
    json j = {{"enabled", g_enabled}, {"pin", g_pin}, {"tokens", json::array()}};
    for (auto& t : g_tokens) j["tokens"].push_back({{"t", t.t}, {"name", t.name}, {"created", t.created}});
    std::error_code ec; fs::create_directories(path().parent_path(), ec);
    { std::ofstream f(path()); f << j.dump(2); }
    chmod(path().c_str(), 0600);   // the PIN and device tokens are credentials
}
static std::string rnd(const char* alphabet, int n) {
    std::random_device rd; std::string s; size_t a = std::string(alphabet).size();
    for (int i = 0; i < n; i++) s += alphabet[rd() % a];
    return s;
}
static std::string newPin() { return rnd("0123456789", 6); }
static long nowS() { return long(std::time(nullptr)); }

static bool allowed(const json& c) {
    std::string cmd = c.value("cmd", ""), op = c.value("op", "");
    static const std::set<std::string> simple = {"cut", "auto", "tbar", "preview", "program", "duration", "gain", "mute"};
    if (simple.count(cmd)) return true;
    if (cmd == "lt") return op == "take" || op == "clear" || op == "set" || op == "store" || op == "forget";
    if (cmd == "dsk") { for (auto& [k, v] : c.items()) if (k != "cmd" && k != "n" && k != "on") return false; return c.contains("on"); }   // on/off only
    if (cmd == "record") return op == "start" || op == "stop";
    if (cmd == "ddr" || cmd == "music") return op == "play" || op == "pause" || op == "stop" || op == "next" || op == "prev";
    return false;   // assign, aux, monitor, stream, project, weather, … stay desktop-only
}

static bool authed(const httplib::Request& req) {
    std::string t = req.get_header_value("X-Token"); if (t.empty()) return false;
    std::lock_guard<std::mutex> l(g_m);
    for (auto& k : g_tokens) if (k.t == t) return true;
    return false;
}

static void stopListener() {   // g_m NOT held
    std::unique_ptr<httplib::Server> s; std::thread t;
    { std::lock_guard<std::mutex> l(g_m); s = std::move(g_srv); t = std::move(g_th); }
    if (s) s->stop();
    if (t.joinable()) t.join();
}

static void startListener() {  // g_m NOT held
    stopListener();
    auto svr = std::make_unique<httplib::Server>();
    httplib::Server* sp = svr.get();
    std::string web = g_web;
    sp->Get("/", [web](const httplib::Request&, httplib::Response& res) {
        std::ifstream f(web + "/remote/index.html", std::ios::binary); std::stringstream ss; ss << f.rdbuf();
        res.set_header("Cache-Control", "no-store"); res.set_content(ss.str(), "text/html; charset=utf-8");
    });
    sp->Get("/manifest.webmanifest", [web](const httplib::Request&, httplib::Response& res) {
        std::ifstream f(web + "/remote/manifest.webmanifest", std::ios::binary); std::stringstream ss; ss << f.rdbuf(); res.set_content(ss.str(), "application/manifest+json");
    });
    sp->set_mount_point("/assets", web + "/assets");
    sp->Post("/api/remote/pair", [](const httplib::Request& req, httplib::Response& res) {
        json c = json::parse(req.body, nullptr, false);
        std::lock_guard<std::mutex> l(g_m);
        Lock& lk = g_locks[req.remote_addr];
        if (lk.until > nowS()) { res.status = 429; res.set_content(json{{"error", "Too many attempts — wait a minute"}}.dump(), "application/json"); return; }
        if (c.is_discarded() || c.value("pin", "") != g_pin) {
            if (++lk.fails >= 5) { lk.until = nowS() + 60; lk.fails = 0; }
            res.status = 403; res.set_content(json{{"error", "Wrong PIN"}}.dump(), "application/json"); return;
        }
        lk = Lock{};
        Token t; t.t = rnd("0123456789abcdef", 32); t.name = c.value("name", "Remote"); t.created = nowS();
        g_tokens.push_back(t); save();
        res.set_content(json{{"token", t.t}}.dump(), "application/json");
    });
    sp->Get("/api/remote/state", [](const httplib::Request& req, httplib::Response& res) {
        if (!authed(req)) { res.status = 401; return; }
        res.set_header("Cache-Control", "no-store"); res.set_content(g_h.state().dump(), "application/json");
    });
    sp->Post("/api/remote/cmd", [](const httplib::Request& req, httplib::Response& res) {
        if (!authed(req)) { res.status = 401; return; }
        json c = json::parse(req.body, nullptr, false);
        if (c.is_discarded() || !allowed(c)) { res.status = 403; res.set_content(json{{"error", "not allowed from the remote"}}.dump(), "application/json"); return; }
        res.set_content(json{{"ok", g_h.command(c)}}.dump(), "application/json");
    });
    if (!sp->bind_to_port("0.0.0.0", g_port)) { std::lock_guard<std::mutex> l(g_m); g_error = "Port " + std::to_string(g_port) + " is already in use"; g_enabled = false; save(); return; }
    std::lock_guard<std::mutex> l(g_m);
    g_error.clear(); g_srv = std::move(svr);
    g_th = std::thread([sp] { sp->listen_after_bind(); });
}

void init(Hooks h, const std::string& webDir, int port) {
    g_h = std::move(h); g_web = webDir; g_port = port;
    bool en = false;
    {
        std::lock_guard<std::mutex> l(g_m);
        std::ifstream f(path());
        if (f) { json j = json::parse(f, nullptr, false);
            if (!j.is_discarded()) { en = j.value("enabled", false); g_pin = j.value("pin", "");
                for (auto& o : j.value("tokens", json::array())) g_tokens.push_back({o.value("t", ""), o.value("name", ""), o.value("created", 0L)}); } }
        if (g_pin.size() != 6) { g_pin = newPin(); save(); }
        g_enabled = en;
    }
    if (en) startListener();
}

bool setEnabled(bool on) {
    { std::lock_guard<std::mutex> l(g_m); g_enabled = on; save(); }
    if (on) startListener(); else stopListener();
    std::lock_guard<std::mutex> l(g_m); return g_enabled;
}
void resetPin() { std::lock_guard<std::mutex> l(g_m); g_pin = newPin(); save(); }
void revokeAll() { std::lock_guard<std::mutex> l(g_m); g_tokens.clear(); g_pin = newPin(); save(); }

json status() {
    json urls = json::array();
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == 0) {
        for (auto* p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
            char buf[INET_ADDRSTRLEN]; inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(p->ifa_addr)->sin_addr, buf, sizeof buf);
            std::string ip = buf; if (ip.rfind("169.254.", 0) == 0) continue;   // link-local
            urls.push_back("http://" + ip + ":" + std::to_string(g_port) + "/");
        }
        freeifaddrs(ifa);
    }
    char host[256] = {0}; gethostname(host, sizeof host - 1);
    std::string hn = host; if (!hn.empty() && hn.find(".local") == std::string::npos) hn += ".local";
    if (!hn.empty()) urls.push_back("http://" + hn + ":" + std::to_string(g_port) + "/");
    std::lock_guard<std::mutex> l(g_m);
    return {{"enabled", g_enabled && g_srv != nullptr}, {"port", g_port}, {"pin", g_pin}, {"urls", urls}, {"devices", g_tokens.size()}, {"error", g_error}};
}

}  // namespace remote
