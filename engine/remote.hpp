#pragma once
// Wi-Fi remote control surface: a second, separate HTTP listener (all interfaces) that serves a phone/tablet web app and a
// deliberately small, PIN-paired command API. The full local API (settings, stream keys, projects) is never exposed on it.
#include <nlohmann/json.hpp>
#include <functional>
#include <string>

namespace remote {

struct Hooks {
    std::function<nlohmann::json()> state;                    // compact state for the remote
    std::function<bool(const nlohmann::json&)> command;       // runs a (whitelisted) command
};

void init(Hooks h, const std::string& webDir, int port);     // loads ~/.vectis-studio/remote.json; starts the listener if it was left enabled
nlohmann::json status();                                      // for the desktop UI: enabled, port, urls, pin, devices, error
bool setEnabled(bool on);
void resetPin();                                              // new PIN (paired devices stay paired)
void revokeAll();                                             // forget every paired device and rotate the PIN

}  // namespace remote
