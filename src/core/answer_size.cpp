// =============================================================================
// src/core/answer_size.cpp — see answer_size.h
// =============================================================================

#include "answer_size.h"
#include "run_outcome.h"
#include <algorithm>

namespace funes {

namespace {
// The number the model is told: three quarters of the hard limit, rounded
// down to a hundred. Models count characters loosely, and a Spanish answer
// spends two bytes on every accent.
size_t told(size_t limit) {
    return std::max<size_t>(100, limit * 3 / 4 / 100 * 100);
}
} // namespace

size_t delegated_answer_limit(int caller_context_limit) {
    if (caller_context_limit <= 0) return kMinDelegatedAnswer;
    const size_t bytes = static_cast<size_t>(caller_context_limit) / 2;
    return std::clamp(bytes, kMinDelegatedAnswer, kMaxDelegatedAnswer);
}

bool answer_too_long(const std::string& answer, size_t limit) {
    return limit > 0 && answer.size() > limit;
}

std::string answer_size_brief(size_t limit) {
    return "\n\n(Your answer goes back to the agent that asked, which has little "
           "room: keep the whole answer under " + std::to_string(told(limit)) +
           " characters. Give the result itself — one line per item when there "
           "are several, the figures and names that matter — with no preamble "
           "and no restating of the task. A longer answer is sent back to you to "
           "shorten.)";
}

std::string answer_size_nudge(size_t size, size_t limit) {
    return "Stop. Your answer is " + std::to_string(size) + " characters; the agent "
           "that asked can take at most " + std::to_string(told(limit)) + ". Send "
           "the same result again, shorter: keep every item and figure, drop "
           "explanations, tables, headings and source lists. Do not apologize; "
           "send only the shortened answer.";
}

std::string answer_size_failure(size_t size, size_t limit) {
    return std::string(kFailureMarker) +
           "this run's answer was too long to hand back: " + std::to_string(size) +
           " bytes, where the agent that asked can take " + std::to_string(limit) +
           ", and it did not come back shorter when asked. Nothing from it is "
           "relayed — ask for less (fewer items, or one question at a time).";
}

} // namespace funes
