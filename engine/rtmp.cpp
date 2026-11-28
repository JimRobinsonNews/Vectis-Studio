#include "rtmp.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <random>

namespace rtmp {

using Bytes = std::vector<uint8_t>;
static const uint32_t kCsSys = 3, kCsAudio = 4, kCsSource = 5, kCsVideo = 6;

// ---------- AMF0 ----------
static void amfNum(Bytes& b, double d) { b.push_back(0x00); uint64_t u; std::memcpy(&u, &d, 8); for (int i = 7; i >= 0; i--) b.push_back(uint8_t(u >> (i * 8))); }
static void amfBool(Bytes& b, bool v) { b.push_back(0x01); b.push_back(v ? 1 : 0); }
static void amfStrRaw(Bytes& b, const std::string& s) { b.push_back(uint8_t(s.size() >> 8)); b.push_back(uint8_t(s.size())); b.insert(b.end(), s.begin(), s.end()); }
static void amfStr(Bytes& b, const std::string& s) { b.push_back(0x02); amfStrRaw(b, s); }
static void amfNull(Bytes& b) { b.push_back(0x05); }
static void amfKey(Bytes& b, const char* k) { amfStrRaw(b, k); }
static void amfObjEnd(Bytes& b) { b.push_back(0); b.push_back(0); b.push_back(9); }

struct Amf { std::vector<std::string> strs; std::vector<double> nums; std::string code, desc; };
// Walks an AMF0 payload collecting strings/numbers (enough to read _result / onStatus / _error).
static bool amfSkip(const Bytes& b, size_t& i, Amf& out, int depth, const std::string& key);
static bool amfObject(const Bytes& b, size_t& i, Amf& out, int depth) {
    for (;;) {
        if (i + 3 > b.size()) return false;
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 9) { i += 3; return true; }
        size_t kl = (b[i] << 8) | b[i + 1]; i += 2;
        if (i + kl > b.size()) return false;
        std::string k(reinterpret_cast<const char*>(&b[i]), kl); i += kl;
        if (!amfSkip(b, i, out, depth + 1, k)) return false;
    }
}
static bool amfSkip(const Bytes& b, size_t& i, Amf& out, int depth, const std::string& key) {
    if (depth > 8 || i >= b.size()) return false;
    uint8_t t = b[i++];
    switch (t) {
        case 0x00: { if (i + 8 > b.size()) return false; uint64_t u = 0; for (int k = 0; k < 8; k++) u = (u << 8) | b[i + k]; i += 8; double d; std::memcpy(&d, &u, 8); out.nums.push_back(d); return true; }
        case 0x01: i += 1; return i <= b.size();
        case 0x02: { if (i + 2 > b.size()) return false; size_t l = (b[i] << 8) | b[i + 1]; i += 2; if (i + l > b.size()) return false;
            std::string s(reinterpret_cast<const char*>(&b[i]), l); i += l; if (key == "code") out.code = s; else if (key == "description") out.desc = s; else out.strs.push_back(s); return true; }
        case 0x03: return amfObject(b, i, out, depth);
        case 0x05: case 0x06: return true;
        case 0x08: { if (i + 4 > b.size()) return false; i += 4; return amfObject(b, i, out, depth); }
        case 0x0A: { if (i + 4 > b.size()) return false; uint32_t n = (b[i] << 24) | (b[i + 1] << 16) | (b[i + 2] << 8) | b[i + 3]; i += 4; for (uint32_t k = 0; k < n; k++) if (!amfSkip(b, i, out, depth + 1, "")) return false; return true; }
        default: return false;
    }
}

// ---------- transport ----------
Publisher::Publisher() {}
Publisher::~Publisher() { close(); }
std::string Publisher::lastError() const { std::lock_guard<std::mutex> l(errMu_); return err_; }
void Publisher::fail(const std::string& e) { { std::lock_guard<std::mutex> l(errMu_); if (err_.empty()) err_ = e; } open_ = false; qCv_.notify_all(); }

long Publisher::rawRead(void* b, size_t n) {  // >0 bytes, 0 would block, -1 closed/error
    if (!tls_) { long r = ::read(fd_, b, n); if (r > 0) return r; if (r == 0) { ioWhy_ = "peer closed (EOF)"; return -1; } if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0; ioWhy_ = std::string("read error: ") + strerror(errno); return -1; }
    std::lock_guard<std::mutex> l(tlsMu_);
    int r = SSL_read(ssl_, b, int(n));
    if (r > 0) return r;
    int e = SSL_get_error(ssl_, r);
    return (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) ? 0 : -1;
}
long Publisher::rawWrite(const void* b, size_t n) {
    if (!tls_) { long r = ::write(fd_, b, n); if (r >= 0) return r; if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0; ioWhy_ = std::string("write error: ") + strerror(errno); return -1; }
    std::lock_guard<std::mutex> l(tlsMu_);
    int r = SSL_write(ssl_, b, int(n));
    if (r > 0) return r;
    int e = SSL_get_error(ssl_, r);
    return (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) ? 0 : -1;
}
bool Publisher::waitFd(bool forRead, int ms) {
    if (forRead && tls_) { std::lock_guard<std::mutex> l(tlsMu_); if (SSL_pending(ssl_) > 0) return true; }
    pollfd p{fd_, short(forRead ? POLLIN : POLLOUT), 0};
    int r = ::poll(&p, 1, ms);
    return r > 0;
}
bool Publisher::readFull(void* b, size_t n, int timeoutMs) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    uint8_t* p = static_cast<uint8_t*>(b);
    while (n) {
        long r = rawRead(p, n);
        if (r < 0) return false;
        if (r > 0) { p += r; n -= size_t(r); bytesIn_ += uint64_t(r); continue; }
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        waitFd(true, int(std::min<long>(left, 200)));
        if (stop_) return false;
    }
    return true;
}
bool Publisher::writeFull(const void* b, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(b);
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (n) {
        long r = rawWrite(p, n);
        if (r < 0) return false;
        if (r > 0) { p += r; n -= size_t(r); bytes_ += uint64_t(r); continue; }
        if (std::chrono::steady_clock::now() > end) return false;
        waitFd(false, 200);
        if (stop_) return false;
    }
    return true;
}

// ---------- chunk stream ----------
Publisher::CS& Publisher::chunkState(uint32_t id) {
    for (auto& p : cs_) if (p.first == id) return p.second;
    cs_.push_back({id, CS{}}); return cs_.back().second;
}
bool Publisher::readMessage(Msg& m, int timeoutMs) {
    for (;;) {
        ioWhy_.clear(); idle_ = false;
        uint8_t b0; if (!readFull(&b0, 1, timeoutMs)) { idle_ = ioWhy_.empty() && !stop_; return false; }   // idle at a message boundary is not an error
        uint32_t fmt = b0 >> 6, csid = b0 & 63;
        if (csid == 0) { uint8_t x; if (!readFull(&x, 1, 2000)) return false; csid = 64 + x; }
        else if (csid == 1) { uint8_t x[2]; if (!readFull(x, 2, 2000)) return false; csid = 64 + x[0] + x[1] * 256; }
        CS& c = chunkState(csid);
        uint8_t h[11]; size_t hl = fmt == 0 ? 11 : fmt == 1 ? 7 : fmt == 2 ? 3 : 0;
        if (hl && !readFull(h, hl, 2000)) return false;
        uint32_t tsf = 0;
        if (fmt <= 2) tsf = (h[0] << 16) | (h[1] << 8) | h[2];
        if (fmt <= 1) { c.len = (h[3] << 16) | (h[4] << 8) | h[5]; c.type = h[6]; }
        if (fmt == 0) c.sid = h[7] | (h[8] << 8) | (h[9] << 16) | (uint32_t(h[10]) << 24);
        if (fmt <= 2) { c.ext = tsf == 0xFFFFFF; }
        if (c.ext) { uint8_t e[4]; if (!readFull(e, 4, 2000)) return false; tsf = (uint32_t(e[0]) << 24) | (e[1] << 16) | (e[2] << 8) | e[3]; }
        if (fmt == 0) c.ts = tsf; else if (fmt <= 2) { c.delta = tsf; c.ts += tsf; }
        size_t want = std::min<size_t>(inChunk_, c.len - c.buf.size());
        size_t at = c.buf.size(); c.buf.resize(at + want);
        if (want && !readFull(&c.buf[at], want, 5000)) return false;
        if (c.buf.size() < c.len) continue;
        m.type = c.type; m.sid = c.sid; m.ts = c.ts; m.data = std::move(c.buf); c.buf.clear();
        // protocol control + acknowledgements
        if (m.type == 1 && m.data.size() >= 4) { inChunk_ = ((m.data[0] << 24) | (m.data[1] << 16) | (m.data[2] << 8) | m.data[3]) & 0x7FFFFFFF; if (!inChunk_) inChunk_ = 128; continue; }
        if (m.type == 5 && m.data.size() >= 4) { ackWindow_ = (m.data[0] << 24) | (m.data[1] << 16) | (m.data[2] << 8) | m.data[3]; continue; }
        if (m.type == 6 || m.type == 3) continue;
        if (m.type == 4 && m.data.size() >= 6 && m.data[0] == 0 && m.data[1] == 6) {  // ping request -> pong
            Bytes pong = {0, 7, m.data[2], m.data[3], m.data[4], m.data[5]}; sendMessage(2, 0, 4, 0, pong); continue; }
        if (bytesIn_ - lastAck_ >= ackWindow_ / 2) { lastAck_ = bytesIn_; sendAck(uint32_t(bytesIn_)); }
        return true;
    }
}
void Publisher::sendAck(uint32_t seq) { Bytes p = {uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)}; sendMessage(2, 0, 3, 0, p); }

bool Publisher::sendMessage(uint32_t csid, uint32_t ts, uint8_t type, uint32_t sid, const Bytes& payload) {
    Bytes out; out.reserve(payload.size() + payload.size() / outChunk_ * 5 + 24);
    const bool ext = ts >= 0xFFFFFF; const uint32_t tsf = ext ? 0xFFFFFF : ts;
    out.push_back(uint8_t(csid));  // fmt 0, csid < 64
    out.push_back(uint8_t(tsf >> 16)); out.push_back(uint8_t(tsf >> 8)); out.push_back(uint8_t(tsf));
    uint32_t len = uint32_t(payload.size());
    out.push_back(uint8_t(len >> 16)); out.push_back(uint8_t(len >> 8)); out.push_back(uint8_t(len)); out.push_back(type);
    out.push_back(uint8_t(sid)); out.push_back(uint8_t(sid >> 8)); out.push_back(uint8_t(sid >> 16)); out.push_back(uint8_t(sid >> 24));
    auto putExt = [&] { if (ext) { out.push_back(uint8_t(ts >> 24)); out.push_back(uint8_t(ts >> 16)); out.push_back(uint8_t(ts >> 8)); out.push_back(uint8_t(ts)); } };
    putExt();
    size_t off = 0;
    while (off < payload.size()) {
        size_t n = std::min<size_t>(outChunk_, payload.size() - off);
        out.insert(out.end(), payload.begin() + off, payload.begin() + off + n); off += n;
        if (off < payload.size()) { out.push_back(uint8_t(0xC0 | csid)); putExt(); }
    }
    std::lock_guard<std::mutex> wl(wMu_);   // sender thread, acks and pongs must not interleave on the wire
    return writeFull(out.data(), out.size());
}

// Reads messages until the _result/_error/onStatus for `txn` arrives.
bool Publisher::waitCommand(double txn, std::string& code, std::string& desc, double* num, int timeoutMs) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
        if (left <= 0) { desc = "timed out waiting for the server"; return false; }
        Msg m; if (!readMessage(m, int(left))) { desc = "connection closed by the server"; return false; }
        if (m.type != 20) continue;
        Amf a; size_t i = 0;
        if (!amfSkip(m.data, i, a, 0, "name")) continue;
        std::string name = a.strs.empty() ? "" : a.strs[0];
        while (i < m.data.size() && amfSkip(m.data, i, a, 0, "")) {}
        if (name == "_error") { code = a.code; desc = a.desc.empty() ? "server rejected the request" : a.desc; return false; }
        if (name == "onStatus") {
            code = a.code; desc = a.desc;
            if (code == "NetStream.Publish.Start") return true;
            if (code.rfind("NetStream.Publish.", 0) == 0 || code.find("Failed") != std::string::npos || code.find("Rejected") != std::string::npos) return false;
            continue;
        }
        if (name == "_result" && a.nums.size() >= 1 && a.nums[0] == txn) { if (num && a.nums.size() >= 2) *num = a.nums[1]; return true; }
    }
}

// ---------- connect ----------
static bool parseUrl(const std::string& url, bool& tls, std::string& host, int& port, std::string& app) {
    size_t p = url.find("://"); if (p == std::string::npos) return false;
    std::string scheme = url.substr(0, p); tls = scheme == "rtmps"; if (scheme != "rtmp" && scheme != "rtmps") return false;
    std::string rest = url.substr(p + 3); size_t sl = rest.find('/');
    std::string hp = sl == std::string::npos ? rest : rest.substr(0, sl);
    app = sl == std::string::npos ? "" : rest.substr(sl + 1);
    while (!app.empty() && app.back() == '/') app.pop_back();
    size_t c = hp.rfind(':'); port = tls ? 443 : 1935;
    if (c != std::string::npos) { port = std::atoi(hp.c_str() + c + 1); hp = hp.substr(0, c); }
    host = hp; return !host.empty() && !app.empty();
}

std::string Publisher::connect(const std::string& url, const std::string& key) {
    close(); stop_ = false; { std::lock_guard<std::mutex> l(errMu_); err_.clear(); }
    bool tls; std::string host, app; int port;
    if (!parseUrl(url, tls, host, port, app)) return "Server URL must look like rtmps://host/app";
    if (key.empty()) return "Stream key is empty";
    tls_ = tls;
    addrinfo hints{}, *res = nullptr; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) return "Couldn't find " + host;
    for (addrinfo* a = res; a; a = a->ai_next) {
        int s = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol); if (s < 0) continue;
        fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
        int r = ::connect(s, a->ai_addr, a->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) { pollfd p{s, POLLOUT, 0}; if (::poll(&p, 1, 8000) > 0) { int e = 0; socklen_t l = sizeof e; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l); r = e ? -1 : 0; } else r = -1; }
        if (r == 0) { fd_ = s; break; }
        ::close(s);
    }
    freeaddrinfo(res);
    if (fd_ < 0) return "Couldn't connect to " + host + ":" + std::to_string(port);
    int one = 1; setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    if (tls) {
        ctx_ = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_load_verify_locations(ctx_, "/etc/ssl/cert.pem", nullptr);            // macOS system roots
        if (const char* ca = std::getenv("VECTIS_TLS_CA")) SSL_CTX_load_verify_locations(ctx_, ca, nullptr);  // optional extra CA (private servers)
        ssl_ = SSL_new(ctx_); SSL_set_fd(ssl_, fd_);
        SSL_set_tlsext_host_name(ssl_, host.c_str()); SSL_set1_host(ssl_, host.c_str());
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            int r = SSL_connect(ssl_);
            if (r == 1) break;
            int e = SSL_get_error(ssl_, r);
            if ((e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) && std::chrono::steady_clock::now() < end) { pollfd p{fd_, short(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0}; ::poll(&p, 1, 200); continue; }
            long v = SSL_get_verify_result(ssl_); close();
            return v != X509_V_OK ? std::string("TLS certificate problem: ") + X509_verify_cert_error_string(v) : "TLS handshake failed";
        }
    }
    // handshake
    Bytes c01(1537); c01[0] = 3; std::mt19937 rng(std::random_device{}()); for (size_t i = 9; i < c01.size(); i++) c01[i] = uint8_t(rng());
    if (!writeFull(c01.data(), c01.size())) { close(); return "Handshake failed (write)"; }
    Bytes s0s1s2(1 + 1536 + 1536);
    if (!readFull(s0s1s2.data(), s0s1s2.size(), 8000) || s0s1s2[0] != 3) { close(); return "Handshake failed (server didn't answer like an RTMP server)"; }
    if (!writeFull(&s0s1s2[1], 1536)) { close(); return "Handshake failed"; }  // C2 = S1
    // chunk size
    { Bytes p = {0, 0, 0x10, 0}; sendMessage(2, 0, 1, 0, p); outChunk_ = 4096; }
    // connect
    std::string tcUrl = std::string(tls ? "rtmps://" : "rtmp://") + host + ":" + std::to_string(port) + "/" + app;
    { Bytes p; amfStr(p, "connect"); amfNum(p, 1); p.push_back(0x03);
      amfKey(p, "app"); amfStr(p, app); amfKey(p, "type"); amfStr(p, "nonprivate"); amfKey(p, "flashVer"); amfStr(p, "FMLE/3.0 (compatible; Vectis Studio)");
      amfKey(p, "tcUrl"); amfStr(p, tcUrl); amfKey(p, "fpad"); amfBool(p, false); amfKey(p, "capabilities"); amfNum(p, 15);
      amfKey(p, "audioCodecs"); amfNum(p, 4071); amfKey(p, "videoCodecs"); amfNum(p, 252); amfKey(p, "videoFunction"); amfNum(p, 1); amfObjEnd(p);
      if (!sendMessage(kCsSys, 0, 20, 0, p)) { close(); return "Lost the connection while connecting"; } }
    std::string code, desc;
    if (!waitCommand(1, code, desc, nullptr, 10000)) { close(); return "Server refused the connection: " + desc; }
    { Bytes p; amfStr(p, "releaseStream"); amfNum(p, 2); amfNull(p); amfStr(p, key); sendMessage(kCsSys, 0, 20, 0, p); }
    { Bytes p; amfStr(p, "FCPublish"); amfNum(p, 3); amfNull(p); amfStr(p, key); sendMessage(kCsSys, 0, 20, 0, p); }
    { Bytes p; amfStr(p, "createStream"); amfNum(p, 4); amfNull(p); sendMessage(kCsSys, 0, 20, 0, p); }
    double sid = 1;
    if (!waitCommand(4, code, desc, &sid, 10000)) { close(); return "Couldn't create a stream: " + desc; }
    streamId_ = uint32_t(sid);
    { Bytes p; amfStr(p, "publish"); amfNum(p, 5); amfNull(p); amfStr(p, key); amfStr(p, "live"); sendMessage(kCsSource, 0, 20, streamId_, p); }
    if (!waitCommand(5, code, desc, nullptr, 12000)) {
        std::string why = code == "NetStream.Publish.BadName" ? "the stream key was rejected (check it, and that the broadcast is scheduled/live-ready)" : desc.empty() ? code : desc;
        close(); return "Publish refused: " + why;
    }
    open_ = true;
    sender_ = std::thread([this] { senderLoop(); });
    reader_ = std::thread([this] { readerLoop(); });
    return "";
}

void Publisher::setMetadata(int w, int h, int fps, int vk, int ak) { w_ = w; h_ = h; fps_ = fps; vk_ = vk; ak_ = ak; }
void Publisher::sendMetadata() {
    Bytes p; amfStr(p, "@setDataFrame"); amfStr(p, "onMetaData"); p.push_back(0x08); p.insert(p.end(), {0, 0, 0, 11});
    auto num = [&](const char* k, double v) { amfKey(p, k); amfNum(p, v); };
    num("width", w_); num("height", h_); num("videodatarate", vk_); num("framerate", fps_); num("videocodecid", 7);
    num("audiodatarate", ak_); num("audiosamplerate", 48000); num("audiosamplesize", 16); amfKey(p, "stereo"); amfBool(p, true); num("audiocodecid", 10);
    amfKey(p, "encoder"); amfStr(p, "Vectis Studio"); amfObjEnd(p);
    std::lock_guard<std::mutex> l(qMu_);
    q_.push_back({18, 0, false, p}); qBytes_ += p.size(); qCv_.notify_one();
}
void Publisher::sendVideoConfig(const Bytes& sps, const Bytes& pps) {
    if (sps.size() < 4) return;
    Bytes d = {0x17, 0x00, 0, 0, 0, 1, sps[1], sps[2], sps[3], 0xFF, 0xE1, uint8_t(sps.size() >> 8), uint8_t(sps.size())};
    d.insert(d.end(), sps.begin(), sps.end());
    d.push_back(1); d.push_back(uint8_t(pps.size() >> 8)); d.push_back(uint8_t(pps.size())); d.insert(d.end(), pps.begin(), pps.end());
    std::lock_guard<std::mutex> l(qMu_); q_.push_back({9, 0, true, d}); qBytes_ += d.size(); qCv_.notify_one();
}
void Publisher::sendAudioConfig() {
    Bytes d = {0xAF, 0x00, 0x11, 0x90};  // AAC-LC, 48 kHz, stereo
    std::lock_guard<std::mutex> l(qMu_); q_.push_back({8, 0, false, d}); qBytes_ += d.size(); qCv_.notify_one();
}
void Publisher::sendVideo(const uint8_t* avcc, size_t n, uint32_t ts, bool key) {
    if (!open_) return;
    std::lock_guard<std::mutex> l(qMu_);
    const size_t cap = size_t(vk_) * 1000 / 8 * 3;   // ~3 seconds of video backlog, then drop until the next keyframe
    if (qBytes_ > cap) waitKey_ = true;
    if (waitKey_ && !key) { dropped_++; return; }
    if (key) waitKey_ = false;
    Bytes d; d.reserve(n + 5); d.push_back(key ? 0x17 : 0x27); d.push_back(1); d.push_back(0); d.push_back(0); d.push_back(0); d.insert(d.end(), avcc, avcc + n);
    q_.push_back({9, ts, key, std::move(d)}); qBytes_ += n; qCv_.notify_one();
}
void Publisher::sendAudio(const uint8_t* aac, size_t n, uint32_t ts) {
    if (!open_) return;
    Bytes d; d.reserve(n + 2); d.push_back(0xAF); d.push_back(1); d.insert(d.end(), aac, aac + n);
    std::lock_guard<std::mutex> l(qMu_); q_.push_back({8, ts, false, std::move(d)}); qBytes_ += n; qCv_.notify_one();
}
void Publisher::senderLoop() {
    while (!stop_) {
        Item it;
        { std::unique_lock<std::mutex> l(qMu_); qCv_.wait_for(l, std::chrono::milliseconds(300), [&] { return !q_.empty() || stop_; });
          if (stop_) break; if (q_.empty()) continue; it = std::move(q_.front()); q_.pop_front(); qBytes_ -= std::min(qBytes_, it.data.size()); }
        uint32_t csid = it.type == 9 ? kCsVideo : it.type == 8 ? kCsAudio : kCsSource;
        if (!sendMessage(csid, it.ts, it.type, streamId_, it.data)) { fail("The connection to the server was lost" + (ioWhy_.empty() ? std::string() : " (" + ioWhy_ + ")")); break; }
    }
}
void Publisher::readerLoop() {   // drains server messages (acks, pings) and notices the server hanging up
    while (!stop_) {
        Msg m;
        if (!waitFd(true, 300)) continue;
        if (!readMessage(m, 3000)) { if (idle_) continue; if (!stop_) fail("The server closed the connection" + (ioWhy_.empty() ? std::string() : " (" + ioWhy_ + ")")); break; }
        if (m.type == 20) { Amf a; size_t i = 0; amfSkip(m.data, i, a, 0, "name"); while (i < m.data.size() && amfSkip(m.data, i, a, 0, "")) {}
            if (a.code.rfind("NetStream.Publish.", 0) == 0 && a.code != "NetStream.Publish.Start") { fail(a.desc.empty() ? a.code : a.desc); break; }
            if (a.code == "NetConnection.Connect.Closed" || a.code == "NetStream.Unpublish.Success") { fail("The server ended the stream"); break; } }
    }
}
void Publisher::close() {
    stop_ = true; qCv_.notify_all();
    if (sender_.joinable()) sender_.join();
    if (reader_.joinable()) reader_.join();
    if (ssl_) { SSL_shutdown(ssl_); SSL_free(ssl_); ssl_ = nullptr; }
    if (ctx_) { SSL_CTX_free(ctx_); ctx_ = nullptr; }
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    open_ = false; q_.clear(); qBytes_ = 0; cs_.clear(); streamId_ = 0; bytesIn_ = lastAck_ = 0; inChunk_ = outChunk_ = 128;
}

}  // namespace rtmp
