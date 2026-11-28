#pragma once
// Live streaming of the program feed to RTMP(S) destinations (YouTube, Facebook, custom).
#include "common.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace stream {

void init();                                              // loads ~/.vectis-studio/streams.json (stream keys; mode 0600)
void setSourceFps(int fps);                               // the mixer's frame rate
nlohmann::json settings();                                // destinations (keys masked) + quality presets
bool configure(const nlohmann::json& c, std::string& err);
bool start(std::string& err);                             // go live to every enabled destination
void stop();
bool active();
nlohmann::json status();                                  // per-destination state, bitrate, drops, uptime
void feedVideo(const FramePtr& f);                        // called by the mixer each frame (cheap)
void feedAudio(const float* L, const float* R, int n);

}  // namespace stream
