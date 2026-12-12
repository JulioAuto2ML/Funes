// =============================================================================
// src/core/llm_maintenance.h — the model is away on purpose, and until when
// =============================================================================
// One GPU holds both Funes's model and the image model, so on newsletter days
// publishing/run_images.sh stops the model for ~20 minutes. A message that came
// in meanwhile used to fail with a connection error (or, from WhatsApp, get no
// answer at all). The script now writes a marker before it stops the model —
//
//   data/llm_maintenance.json  {"reason": "newsletter_images",
//                               "since": <epoch>, "until": <epoch estimate>}
//
// — and removes it once the model is healthy again. /api/chat and funes.sock
// read it before starting a run and answer in the code's words, with how long
// is left: no model is asked, nothing is stored.
//
// The marker is a hint, never a lock: a file that cannot be parsed, has no
// `until`, or is more than kStaleAfterSeconds past its estimate (the script
// was SIGKILLed before its trap ran) is ignored, and Funes tries the model.

#pragma once
#include <cstdint>
#include <optional>
#include <string>

namespace funes::maintenance {

// How long past `until` a marker is still believed. Past this it is a leftover.
constexpr int64_t kStaleAfterSeconds = 30 * 60;

struct Window {
    std::string reason;   // "newsletter_images", or anything else (worded generally)
    int64_t since = 0;
    int64_t until = 0;
};

// The window the marker at `path` describes, if it is live at `now`.
std::optional<Window> read(const std::string& path, int64_t now);

// Whole minutes until `until`, rounded up; 0 once it has passed.
int minutes_left(const Window& w, int64_t now);

// The answer a person gets, in Spanish or English.
std::string notice(const Window& w, int64_t now, bool spanish);

// Where the server looks: FUNES_LLM_MAINTENANCE_FILE, else <data_dir>/llm_maintenance.json.
// Set once at startup (main.cpp); empty means "never in maintenance".
void set_path(const std::string& path);
const std::string& path();

// read(path(), now()) — what the chat entry points call.
std::optional<Window> current();

} // namespace funes::maintenance
