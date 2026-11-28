// Simple stereo-linked compressor + peak limiter for the program (master) bus.
#pragma once
#include <algorithm>
#include <cmath>

struct DynParams {
    bool compOn = false;
    float threshDb = -18.f;   // compressor threshold
    float ratio = 3.f;        // N:1
    float attackMs = 10.f;
    float releaseMs = 150.f;
    float makeupDb = 0.f;
    bool limOn = false;
    float ceilingDb = -1.f;   // limiter ceiling (sample peak)
};

class Dynamics {
public:
    // Processes n samples in place. grComp / grLim return the largest gain reduction (dB, >= 0) seen in this block.
    void process(float* L, float* R, int n, const DynParams& p, int rate, float& grComp, float& grLim) {
        grComp = grLim = 0.f;
        const float aA = coef(p.attackMs, rate), aR = coef(p.releaseMs, rate), aL = coef(60.f, rate);
        const float ratio = std::max(1.f, p.ratio), slope = 1.f - 1.f / ratio, makeup = fromDb(p.makeupDb);
        const float ceil = fromDb(std::min(p.ceilingDb, 0.f));
        constexpr float kKnee = 6.f;
        for (int i = 0; i < n; i++) {
            float l = L[i], r = R[i];
            if (p.compOn) {
                const float lvl = toDb(std::max(std::fabs(l), std::fabs(r)));
                const float over = lvl - p.threshDb;
                float target = 0.f;  // dB of gain reduction wanted
                if (over > kKnee / 2) target = over * slope;
                else if (over > -kKnee / 2) { const float x = over + kKnee / 2; target = slope * x * x / (2.f * kKnee); }
                const float a = target > grDb_ ? aA : aR;       // attack while reduction is increasing
                grDb_ = a * grDb_ + (1.f - a) * target;
                const float g = fromDb(-grDb_) * makeup;
                l *= g; r *= g;
                grComp = std::max(grComp, grDb_);
            } else grDb_ = 0.f;
            if (p.limOn) {
                const float pk = std::max(std::fabs(l), std::fabs(r));
                limGain_ = 1.f - aL * (1.f - limGain_);                      // release toward unity
                if (pk * limGain_ > ceil) limGain_ = ceil / pk;              // instant attack: never exceeds ceiling
                l *= limGain_; r *= limGain_;
                grLim = std::max(grLim, -toDb(limGain_));
            } else limGain_ = 1.f;
            L[i] = l; R[i] = r;
        }
    }
    void reset() { grDb_ = 0.f; limGain_ = 1.f; }

private:
    float grDb_ = 0.f, limGain_ = 1.f;
    static float coef(float ms, int rate) { return std::exp(-1.f / (std::max(0.1f, ms) * 0.001f * rate)); }
    static float toDb(float x) { return 20.f * std::log10(std::max(x, 1e-5f)); }
    static float fromDb(float d) { return std::pow(10.f, d / 20.f); }
};
