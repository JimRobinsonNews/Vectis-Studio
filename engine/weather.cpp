#include "weather.hpp"
#include "platform.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <sys/stat.h>
#include <thread>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace weather {

static std::mutex g_m;
static std::condition_variable g_cv;
static Settings g_set;
static json g_data = {{"status", "idle"}};
static bool g_kick = false;

static fs::path credPath() {
    const char* h = std::getenv("HOME");
    return fs::path(h ? h : ".") / ".vectis-studio" / "meteomatics.json";
}

static bool loadCredentials(std::string& user, std::string& pass) {
    if (const char* u = std::getenv("METEOMATICS_USER")) if (const char* p = std::getenv("METEOMATICS_PASSWORD")) { user = u; pass = p; return true; }
    std::ifstream f(credPath());
    if (!f) return false;
    json j = json::parse(f, nullptr, false);
    if (j.is_discarded()) return false;
    user = j.value("user", ""); pass = j.value("password", "");
    return !user.empty() && !pass.empty();
}

bool saveCredentials(const std::string& user, const std::string& pass) {
    std::error_code ec; fs::create_directories(credPath().parent_path(), ec);
    { std::ofstream f(credPath()); if (!f) return false; f << json{{"user", user}, {"password", pass}}.dump(2); }
    chmod(credPath().c_str(), 0600);
    return true;
}

Settings settings() { std::lock_guard<std::mutex> l(g_m); return g_set; }

void setSettings(const Settings& s) {
    { std::lock_guard<std::mutex> l(g_m); g_set = s; g_kick = true; }
    g_cv.notify_all();
}
void refreshNow() { { std::lock_guard<std::mutex> l(g_m); g_kick = true; } g_cv.notify_all(); }

json data() {
    std::string u, p;
    bool creds = loadCredentials(u, p);
    std::lock_guard<std::mutex> l(g_m);
    json j = g_data;
    j["zip"] = g_set.zip; j["country"] = g_set.country; j["unit"] = g_set.unit; j["hasCredentials"] = creds;
    return j;
}

// ---------- helpers ----------
static std::string readFile(const fs::path& p) { std::ifstream f(p); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }

struct Resp { int status = 0; std::string body, err; };
static Resp fetch(const std::string& url, const std::string& user, const std::string& pass) {
    if (const char* dir = std::getenv("VECTIS_WEATHER_FIXTURE_DIR")) {  // offline test hook
        fs::path d = dir;
        fs::path f = url.find("zippopotam") != std::string::npos ? d / "geo.json" : url.find("/now/") != std::string::npos ? d / "now.json" : d / "hourly.json";
        if (!fs::exists(f)) return {404, "", "fixture missing"};
        return {200, readFile(f), ""};
    }
    auto r = plat::httpGet(url, user, pass, 20);
    return {r.status, r.body, r.err};
}

static time_t parseZ(const std::string& s) {  // 2026-10-10T04:00:00Z
    std::tm tm{};
    if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) return 0;
    tm.tm_year -= 1900; tm.tm_mon -= 1;
    return timegm(&tm);
}

static std::string isoZ(time_t t) { char b[32]; std::tm tm; gmtime_r(&t, &tm); std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm); return b; }

static const char* labelFor(int sym) {
    switch (sym % 100) {
        case 1: return sym >= 100 ? "Clear" : "Sunny";
        case 2: return "Mostly clear"; case 3: return "Partly cloudy"; case 4: return "Cloudy";
        case 5: return "Rain"; case 6: return "Rain & snow"; case 7: return "Snow";
        case 8: return "Showers"; case 9: return "Snow showers"; case 10: return "Sleet";
        case 11: return "Light fog"; case 12: return "Dense fog"; case 13: return "Freezing rain";
        case 14: return "Thunderstorms"; case 15: return "Drizzle"; case 16: return "Dust storm";
        default: return "—";
    }
}

struct Hour { time_t t = 0; double temp = NAN, wind = NAN, pop = NAN; int sym = 0; };

json buildForecast(const json& resp, const std::string& unit) {
    std::map<time_t, Hour> hours;
    for (auto& p : resp.value("data", json::array())) {
        std::string name = p.value("parameter", "");
        if (!p.contains("coordinates") || p["coordinates"].empty()) continue;
        for (auto& d : p["coordinates"][0].value("dates", json::array())) {
            time_t t = parseZ(d.value("date", ""));
            if (!t || !d.contains("value") || d["value"].is_null()) continue;
            Hour& h = hours[t]; h.t = t;
            double v = d["value"].get<double>();
            if (name.rfind("t_2m", 0) == 0) h.temp = v;
            else if (name.rfind("weather_symbol", 0) == 0) h.sym = int(v);
            else if (name.rfind("prob_precip", 0) == 0) h.pop = v;
            else if (name.rfind("wind_speed", 0) == 0) h.wind = v;
        }
    }
    json out = {{"days", json::array()}};
    if (hours.empty()) return out;

    // current = the latest hour that is not in the future (falls back to the first hour)
    time_t now = std::time(nullptr);
    Hour cur = hours.begin()->second;
    for (auto& [t, h] : hours) if (t <= now + 1800) cur = h;
    out["current"] = {{"temp", std::isnan(cur.temp) ? json() : json(int(std::lround(cur.temp)))}, {"symbol", cur.sym},
                      {"label", labelFor(cur.sym)}, {"wind", std::isnan(cur.wind) ? json() : json(int(std::lround(cur.wind)))}};

    // bucket by the machine's local calendar day
    struct Day { std::string date, dow; std::vector<Hour> hrs; };
    std::vector<Day> days;
    for (auto& [t, h] : hours) {
        std::tm tm; localtime_r(&t, &tm);
        char key[16], dow[8]; std::strftime(key, sizeof key, "%Y-%m-%d", &tm); std::strftime(dow, sizeof dow, "%a", &tm);
        if (days.empty() || days.back().date != key) days.push_back({key, dow, {}});
        days.back().hrs.push_back(h);
    }
    static const int priority[] = {14, 7, 9, 13, 6, 10, 5, 8, 15, 12, 11};  // most "newsworthy" first
    for (auto& d : days) {
        if (out["days"].size() >= 5) break;
        double hi = -1e9, lo = 1e9, pop = 0; int n = 0;
        std::map<int, int> daySyms; int dayCount = 0;
        for (auto& h : d.hrs) {
            if (!std::isnan(h.temp)) { hi = std::max(hi, h.temp); lo = std::min(lo, h.temp); n++; }
            if (!std::isnan(h.pop)) pop = std::max(pop, h.pop);
            std::tm tm; localtime_r(&h.t, &tm);
            if (tm.tm_hour >= 7 && tm.tm_hour <= 20 && h.sym) { daySyms[h.sym % 100]++; dayCount++; }
        }
        if (!n) continue;
        if (!dayCount) for (auto& h : d.hrs) if (h.sym) { daySyms[h.sym % 100]++; dayCount++; }
        int sym = 1;
        int wet = 0; for (int p : priority) if (p != 12 && p != 11) wet += daySyms.count(p) ? daySyms[p] : 0;
        if (dayCount && wet * 4 >= dayCount) { for (int p : priority) if (daySyms.count(p)) { sym = p; break; } }
        else { int best = -1; for (auto& [s, c] : daySyms) if (c > best) { best = c; sym = s; } }
        out["days"].push_back({{"date", d.date}, {"dow", d.dow}, {"hi", int(std::lround(hi))}, {"lo", int(std::lround(lo))},
                               {"symbol", sym}, {"label", labelFor(sym)}, {"pop", int(std::lround(pop))}});
    }
    (void)unit;
    return out;
}

// ---------- refresh ----------
static void setStatus(const json& patch) { std::lock_guard<std::mutex> l(g_m); for (auto& [k, v] : patch.items()) g_data[k] = v; }

static bool looksLikeCoords(const std::string& s, double& lat, double& lon) {
    static const std::regex re(R"(^\s*(-?\d+(\.\d+)?)\s*,\s*(-?\d+(\.\d+)?)\s*$)");
    std::smatch m; if (!std::regex_match(s, m, re)) return false;
    lat = std::stod(m[1]); lon = std::stod(m[3]); return true;
}

static void refresh() {
    Settings s = settings();
    if (s.zip.empty()) { setStatus({{"status", "nozip"}, {"error", "Enter a ZIP code"}}); return; }
    std::string user, pass;
    bool fixture = std::getenv("VECTIS_WEATHER_FIXTURE_DIR") != nullptr;
    if (!fixture && !loadCredentials(user, pass)) { setStatus({{"status", "nocreds"}, {"error", "Meteomatics login needed"}}); return; }
    setStatus({{"status", "loading"}, {"error", ""}});

    // 1) ZIP -> place + coordinates
    double lat = 0, lon = 0; std::string place;
    if (looksLikeCoords(s.zip, lat, lon)) place = s.zip;
    else {
        std::string zip = s.zip; zip.erase(std::remove_if(zip.begin(), zip.end(), ::isspace), zip.end());
        std::string cc = s.country; std::transform(cc.begin(), cc.end(), cc.begin(), ::tolower);
        auto g = fetch("https://api.zippopotam.us/" + cc + "/" + zip, "", "");
        json j = g.status == 200 ? json::parse(g.body, nullptr, false) : json();
        if (j.is_discarded() || !j.contains("places") || j["places"].empty()) {
            setStatus({{"status", "error"}, {"error", "Couldn't find ZIP “" + s.zip + "” (" + cc + ")"}}); return;
        }
        auto& pl = j["places"][0];
        lat = std::stod(pl.value("latitude", "0")); lon = std::stod(pl.value("longitude", "0"));
        place = pl.value("place name", "") + ", " + pl.value("state abbreviation", j.value("country abbreviation", ""));
    }

    // 2) hourly forecast from local midnight through five days
    std::time_t now = std::time(nullptr); std::tm lt; localtime_r(&now, &lt);
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0; lt.tm_isdst = -1;
    time_t start = std::mktime(&lt), end = start + 5 * 24 * 3600;
    const bool F = s.unit != "C";
    std::string params = std::string("t_2m:") + (F ? "F" : "C") + ",weather_symbol_1h:idx,prob_precip_1h:p,wind_speed_10m:" + (F ? "mph" : "kmh");
    char loc[64]; std::snprintf(loc, sizeof loc, "%.4f,%.4f", lat, lon);
    std::string url = "https://api.meteomatics.com/" + isoZ(start) + "--" + isoZ(end) + ":PT1H/" + params + "/" + loc + "/json";
    auto r = fetch(url, user, pass);
    if (r.status == 401) { setStatus({{"status", "error"}, {"error", "Meteomatics rejected the login (401)"}}); return; }
    if (r.status == 403) { setStatus({{"status", "error"}, {"error", "Meteomatics plan doesn't allow this request (403)"}}); return; }
    if (r.status != 200) { setStatus({{"status", "error"}, {"error", r.err.empty() ? "Meteomatics error " + std::to_string(r.status) : r.err}}); return; }
    json resp = json::parse(r.body, nullptr, false);
    if (resp.is_discarded() || resp.value("status", "") != "OK") { setStatus({{"status", "error"}, {"error", "Unexpected Meteomatics response"}}); return; }
    json fc = buildForecast(resp, s.unit);
    if (fc["days"].empty()) { setStatus({{"status", "error"}, {"error", "No forecast data returned"}}); return; }

    // 3) a fresher "now" reading when the plan allows it (otherwise the nearest hour is used)
    std::string nowParams = std::string("t_2m:") + (F ? "F" : "C") + ",weather_symbol_1h:idx,wind_speed_10m:" + (F ? "mph" : "kmh") + ",relative_humidity_2m:p";
    auto rn = fetch("https://api.meteomatics.com/now/" + nowParams + "/" + loc + "/json", user, pass);
    if (rn.status == 200) {
        json nj = json::parse(rn.body, nullptr, false);
        if (!nj.is_discarded()) {
            json c = buildForecast(nj, s.unit);
            if (c.contains("current")) {
                for (auto& p : nj.value("data", json::array()))
                    if (p.value("parameter", "").rfind("relative_humidity", 0) == 0 && !p["coordinates"].empty() && !p["coordinates"][0]["dates"].empty())
                        c["current"]["humidity"] = int(std::lround(p["coordinates"][0]["dates"][0]["value"].get<double>()));
                fc["current"] = c["current"];
            }
        }
    }
    setStatus({{"status", "ok"}, {"error", ""}, {"place", place}, {"lat", lat}, {"lon", lon}, {"updated", std::time(nullptr)},
               {"current", fc.value("current", json::object())}, {"days", fc["days"]}});
}

void start() {
    std::thread([] {
        for (;;) {
            refresh();
            std::unique_lock<std::mutex> l(g_m);
            g_cv.wait_for(l, std::chrono::minutes(10), [] { return g_kick; });
            g_kick = false;
        }
    }).detach();
}

}  // namespace weather
