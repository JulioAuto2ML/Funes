// src/core/llm_maintenance.cpp — see llm_maintenance.h

#include "llm_maintenance.h"
#include "json.hpp"
#include <chrono>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>

namespace funes::maintenance {

namespace {
std::string g_path;

std::string clock_time(int64_t epoch) {
    std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[8];
    std::strftime(buf, sizeof buf, "%H:%M", &tm);
    return buf;
}
} // namespace

std::optional<Window> read(const std::string& path, int64_t now) {
    if (path.empty()) return std::nullopt;
    std::ifstream in(path);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    const auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object() || !j.contains("until") || !j["until"].is_number_integer()) {
        std::cerr << "[maintenance] ignoring unreadable marker " << path << "\n";
        return std::nullopt;
    }
    Window w;
    w.until = j["until"].get<int64_t>();
    if (j.contains("since") && j["since"].is_number_integer()) w.since = j["since"].get<int64_t>();
    if (j.contains("reason") && j["reason"].is_string()) w.reason = j["reason"].get<std::string>();
    if (now > w.until + kStaleAfterSeconds) return std::nullopt;   // a leftover
    return w;
}

int minutes_left(const Window& w, int64_t now) {
    const int64_t s = w.until - now;
    return s <= 0 ? 0 : static_cast<int>((s + 59) / 60);
}

std::string notice(const Window& w, int64_t now, bool es) {
    const bool images = w.reason == "newsletter_images";
    std::string why = images
        ? (es ? "el modelo está prestado para generar las imágenes del newsletter"
              : "the model is lent out to draw the newsletter images")
        : (es ? "el modelo está en mantenimiento" : "the model is down for maintenance");
    const int m = minutes_left(w, now);
    std::string when;
    if (m == 0)
        when = es ? "Debería volver en cualquier momento." : "It should be back any minute now.";
    else if (es)
        when = "Vuelvo en unos " + std::to_string(m) + (m == 1 ? " minuto" : " minutos") +
               " (cerca de las " + clock_time(w.until) + ").";
    else
        when = "Back in about " + std::to_string(m) + (m == 1 ? " minute" : " minutes") +
               " (around " + clock_time(w.until) + ").";
    return es ? "Funes no está disponible ahora: " + why + ". " + when +
                    " Tu mensaje no se procesó; mandalo de nuevo cuando vuelva."
              : "Funes is not available right now: " + why + ". " + when +
                    " Your message was not processed; send it again then.";
}

void set_path(const std::string& p) { g_path = p; }
const std::string& path() { return g_path; }

std::optional<Window> current() {
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return read(g_path, now);
}

} // namespace funes::maintenance
