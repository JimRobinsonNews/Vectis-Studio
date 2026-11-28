#pragma once
// Meteomatics-backed weather: ZIP -> location, hourly forecast -> current conditions + 5 local days.
#include <nlohmann/json.hpp>
#include <string>

namespace weather {

struct Settings { std::string zip, country = "us", unit = "F"; };  // unit: F | C

void start();                                  // launches the refresh thread
Settings settings();
void setSettings(const Settings& s);           // triggers a refresh when the location changes
bool saveCredentials(const std::string& user, const std::string& pass);  // ~/.vectis-studio/meteomatics.json (0600), never in projects
nlohmann::json data();                         // public snapshot for the UI and graphics (no secrets)
void refreshNow();

// Exposed for tests: turn a Meteomatics hourly response into {current, days}.
nlohmann::json buildForecast(const nlohmann::json& response, const std::string& unit);

}  // namespace weather
