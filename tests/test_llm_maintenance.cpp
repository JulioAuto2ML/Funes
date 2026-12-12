// =============================================================================
// tests/test_llm_maintenance.cpp — "Funes is away, back in N minutes"
// =============================================================================
// run_images.sh lends the GPU to ComfyUI for ~20 minutes and writes a marker
// saying until when. A message that arrives meanwhile gets that answer from the
// code instead of a connection error. A marker that outlived its run (the
// script was SIGKILLed before its trap) must not keep Funes "away" for ever.

#include "llm_maintenance.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

namespace fs = std::filesystem;
using funes::maintenance::Window;

static bool has(const std::string& s, const std::string& needle) {
    return s.find(needle) != std::string::npos;
}

static void write(const fs::path& p, const std::string& body) {
    std::ofstream(p) << body;
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("funes_maint_" + std::to_string(getpid()));
    fs::create_directories(dir);
    const fs::path file = dir / "llm_maintenance.json";
    const int64_t now = 1'800'000'000;

    // No marker: Funes is available.
    CHECK(!funes::maintenance::read(file.string(), now));

    // A live window.
    write(file, R"({"reason":"newsletter_images","since":1799999700,"until":1800001200,"model":"qwen27b"})");
    auto w = funes::maintenance::read(file.string(), now);
    CHECK(w);
    CHECK(w->reason == "newsletter_images");
    CHECK(w->until == 1800001200);

    // Minutes left round up: 1200 s → 20 min, never "back in 0 minutes".
    CHECK(funes::maintenance::minutes_left(*w, now) == 20);
    CHECK(funes::maintenance::minutes_left(*w, now + 1199) == 1);

    const std::string es = funes::maintenance::notice(*w, now, true);
    CHECK(has(es, "imágenes del newsletter"));
    CHECK(has(es, "20 minutos"));
    const std::string en = funes::maintenance::notice(*w, now, false);
    CHECK(has(en, "newsletter images"));
    CHECK(has(en, "20 minutes"));

    // Past the estimate but within the grace: "any minute now", not a negative.
    const std::string late = funes::maintenance::notice(*w, now + 1300, true);
    CHECK(has(late, "en cualquier momento"));
    CHECK(!has(late, "-"));

    // Long past the estimate: a leftover marker, ignored.
    CHECK(!funes::maintenance::read(file.string(), w->until + funes::maintenance::kStaleAfterSeconds + 1));

    // An unknown reason still gets a notice, in general words.
    write(file, R"({"reason":"something_else","since":1799999700,"until":1800000600})");
    w = funes::maintenance::read(file.string(), now);
    CHECK(w);
    CHECK(has(funes::maintenance::notice(*w, now, true), "mantenimiento"));

    // Garbage or a missing `until` is not a window: a broken file must not
    // take Funes offline.
    write(file, "not json");
    CHECK(!funes::maintenance::read(file.string(), now));
    write(file, R"({"reason":"newsletter_images"})");
    CHECK(!funes::maintenance::read(file.string(), now));
    write(file, R"({"reason":"newsletter_images","until":"soon"})");
    CHECK(!funes::maintenance::read(file.string(), now));

    fs::remove_all(dir);
    std::cout << "llm_maintenance: all checks passed\n";
    return 0;
}
