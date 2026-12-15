// =============================================================================
// src/core/tools/bounded_fetch.h — an HTTP response read under a cap and a deadline
// =============================================================================
// Shared by web_fetch (page_text.cpp) and generated HTTP tools
// (http_tool_runtime.cpp), so the two cannot drift apart.

#pragma once
#include "httplib.h"
#include "../funes_config.h"
#include <chrono>
#include <cstddef>
#include <string>

namespace funes::net {

// A response read with a byte cap and a wall-clock deadline (7.32.1). Before,
// httplib read the whole body into memory (no limit) and only each read had a
// timeout, so a page that never ended, or dripped a byte every few seconds,
// could exhaust the server's memory or hold a worker forever.
struct ResponseLimits {
    size_t max_bytes;                                    // FUNES_FETCH_MAX_BYTES, 2 MB
    std::chrono::steady_clock::time_point deadline;      // FUNES_FETCH_DEADLINE_SECONDS, 60
    bool too_large = false;                              // set when the cap stopped it
    bool too_slow  = false;                              // set when the deadline did
};
inline ResponseLimits default_response_limits() {
    ResponseLimits lim;
    const int max_bytes = funes::env_int("FUNES_FETCH_MAX_BYTES", 2 * 1024 * 1024);
    const int seconds   = funes::env_int("FUNES_FETCH_DEADLINE_SECONDS", 60);
    lim.max_bytes = static_cast<size_t>(max_bytes > 0 ? max_bytes : 2 * 1024 * 1024);
    lim.deadline  = std::chrono::steady_clock::now() + std::chrono::seconds(seconds > 0 ? seconds : 60);
    return lim;
}

inline int deadline_seconds_setting() {
    const int s = funes::env_int("FUNES_FETCH_DEADLINE_SECONDS", 60);
    return s > 0 ? s : 60;
}

// cli.send(req) with the body collected into `body` under `lim` — the
// connection is dropped the moment either is exceeded. The result's own
// body stays empty.
template <class Client>
httplib::Result send_bounded(Client& cli, httplib::Request req, std::string& body,
                             ResponseLimits& lim) {
    body.clear();
    req.content_receiver = [&body, &lim](const char* data, size_t n, uint64_t, uint64_t) {
        if (std::chrono::steady_clock::now() > lim.deadline) { lim.too_slow = true; return false; }
        if (body.size() + n > lim.max_bytes) { lim.too_large = true; return false; }
        body.append(data, n);
        return true;
    };
    req.progress = [&lim](uint64_t, uint64_t) {
        if (std::chrono::steady_clock::now() > lim.deadline) { lim.too_slow = true; return false; }
        return true;
    };
    return cli.send(req);
}

} // namespace funes::net
