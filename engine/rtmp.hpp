#pragma once
// Minimal RTMP / RTMPS publisher (H.264 + AAC over FLV tags). Used for YouTube, Facebook Live and custom servers.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ssl_st; struct ssl_ctx_st;

namespace rtmp {

class Publisher {
public:
    Publisher();
    ~Publisher();
    // Blocking: TCP (+TLS for rtmps://), handshake, connect, createStream, publish. "" on success, otherwise an error message.
    // url like rtmps://host:443/app (the stream key is passed separately and never logged).
    std::string connect(const std::string& url, const std::string& key);
    void setMetadata(int w, int h, int fps, int videoKbps, int audioKbps);
    void sendMetadata();
    void sendVideoConfig(const std::vector<uint8_t>& sps, const std::vector<uint8_t>& pps);
    void sendAudioConfig();                                  // AAC-LC, 48 kHz, stereo
    void sendVideo(const uint8_t* avcc, size_t n, uint32_t tsMs, bool key);   // queued; may drop frames when the network lags
    void sendAudio(const uint8_t* aac, size_t n, uint32_t tsMs);
    void close();
    bool open() const { return open_.load(); }
    uint64_t bytesSent() const { return bytes_.load(); }
    uint64_t dropped() const { return dropped_.load(); }
    std::string lastError() const;

private:
    struct Item { uint8_t type; uint32_t ts; bool key; std::vector<uint8_t> data; };
    // transport
    int fd_ = -1; ssl_st* ssl_ = nullptr; ssl_ctx_st* ctx_ = nullptr; bool tls_ = false;
    std::mutex tlsMu_, wMu_;
    long rawRead(void* b, size_t n); long rawWrite(const void* b, size_t n);
    bool waitFd(bool forRead, int ms);
    bool readFull(void* b, size_t n, int timeoutMs);
    bool writeFull(const void* b, size_t n);
    // protocol
    uint32_t outChunk_ = 128, inChunk_ = 128, streamId_ = 0;
    uint64_t bytesIn_ = 0, lastAck_ = 0; uint32_t ackWindow_ = 2500000;
    struct Msg { uint8_t type = 0; uint32_t sid = 0, ts = 0; std::vector<uint8_t> data; };
    struct CS { uint32_t ts = 0, len = 0, sid = 0, delta = 0; uint8_t type = 0; bool ext = false; std::vector<uint8_t> buf; };
    std::vector<std::pair<uint32_t, CS>> cs_;
    CS& chunkState(uint32_t id);
    bool readMessage(Msg& m, int timeoutMs);
    bool sendMessage(uint32_t csid, uint32_t ts, uint8_t type, uint32_t sid, const std::vector<uint8_t>& payload);
    void sendAck(uint32_t seq);
    bool waitCommand(double txn, std::string& code, std::string& desc, double* num, int timeoutMs);
    // sender thread
    std::thread sender_, reader_;
    std::mutex qMu_; std::condition_variable qCv_; std::deque<Item> q_; size_t qBytes_ = 0; bool waitKey_ = false;
    std::atomic<bool> open_{false}, stop_{false};
    std::string ioWhy_; bool idle_ = false;
    std::atomic<uint64_t> bytes_{0}, dropped_{0};
    mutable std::mutex errMu_; std::string err_;
    void fail(const std::string& e);
    void senderLoop(); void readerLoop();
    int w_ = 1920, h_ = 1080, fps_ = 30, vk_ = 4500, ak_ = 128;
    std::vector<uint8_t> vcfg_;
};

}  // namespace rtmp
