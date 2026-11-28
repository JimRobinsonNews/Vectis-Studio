#pragma once
// Records the program feed to MP4 files and manages the clip library (list, reveal, open, trash).
#include "common.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace record {

void init();                                               // loads ~/.vectis-studio/record.json
void setSourceFps(int fps);
nlohmann::json settings();                                 // folder, quality presets
bool configure(const nlohmann::json& c, std::string& err); // folder / quality (not while recording)
bool start(std::string& err);
void stop();
bool active();
nlohmann::json status();                                   // recording?, seconds, bytes, file, free space, dropped
nlohmann::json clips();                                    // newest first: name, path, bytes, modified, duration
bool clipAction(const std::string& op, const std::string& path, std::string& err);   // reveal | open | trash (path must be in the folder)
std::string chooseFolder();                                // native folder chooser (blocks)
void feedVideo(const FramePtr& f);                         // from the mixer, cheap
void feedAudio(const float* L, const float* R, int n);

}  // namespace record
