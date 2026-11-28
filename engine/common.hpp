#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <algorithm>
#include <cmath>
#include <vector>

static constexpr int kRate = 48000;

struct Frame {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // BGRA, tightly packed (premultiplied when it carries alpha)
    Frame(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * h_ * 4, 0) {}
};
using FramePtr = std::shared_ptr<Frame>;

// Stereo float ring, 48 kHz. Overflow drops the oldest samples to bound latency.
struct AudioRing {
    static constexpr size_t kCap = kRate / 5;  // 200 ms
    std::mutex m;
    std::vector<float> l = std::vector<float>(kCap), r = std::vector<float>(kCap);
    size_t rd = 0, count = 0;

    void push(float a, float b) {  // lock held
        if (count == kCap) { rd = (rd + 1) % kCap; count--; }
        size_t wr = (rd + count) % kCap;
        l[wr] = a; r[wr] = b; count++;
    }
    void pop(int n, float* L, float* R) {
        std::lock_guard<std::mutex> g(m);
        for (int i = 0; i < n; i++) {
            if (count) { L[i] = l[rd]; R[i] = r[rd]; rd = (rd + 1) % kCap; count--; }
            else L[i] = R[i] = 0.f;
        }
    }
    void clear() { std::lock_guard<std::mutex> g(m); rd = count = 0; }
};

// Bilinear resize (BGRA), used when streaming/recording at a size other than the 1920x1080 program frame.
inline void scaleBilinear(const Frame& s, Frame& d) {
    std::vector<int> x0(d.w), x1(d.w), wx(d.w);
    for (int x = 0; x < d.w; x++) { float fx = (x + 0.5f) * s.w / d.w - 0.5f; int i = std::max(0, int(std::floor(fx))); x0[x] = std::min(i, s.w - 1); x1[x] = std::min(i + 1, s.w - 1); wx[x] = int(std::clamp(fx - i, 0.f, 1.f) * 256); }
    for (int y = 0; y < d.h; y++) {
        float fy = (y + 0.5f) * s.h / d.h - 0.5f; int i = std::max(0, int(std::floor(fy))); int y0 = std::min(i, s.h - 1), y1 = std::min(i + 1, s.h - 1); int wy = int(std::clamp(fy - i, 0.f, 1.f) * 256);
        const uint8_t* r0 = &s.px[size_t(y0) * s.w * 4]; const uint8_t* r1 = &s.px[size_t(y1) * s.w * 4]; uint8_t* o = &d.px[size_t(y) * d.w * 4];
        for (int x = 0; x < d.w; x++) {
            const uint8_t *a = r0 + x0[x] * 4, *b = r0 + x1[x] * 4, *c = r1 + x0[x] * 4, *e = r1 + x1[x] * 4; int w = wx[x];
            for (int k = 0; k < 4; k++) { int t = (a[k] * (256 - w) + b[k] * w), bt = (c[k] * (256 - w) + e[k] * w); o[x * 4 + k] = uint8_t((t * (256 - wy) + bt * wy) >> 16); }
        }
    }
}
