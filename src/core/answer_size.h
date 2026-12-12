#pragma once
// =============================================================================
// src/core/answer_size.h — how long a delegated answer may be
// =============================================================================
// A specialist's answer goes back to the agent that asked, and that agent has
// to hold all of it at once to relay it. Before this a long answer was stored
// (result_store.h) and the caller paged through it with read_result — but the
// in-run context budget (context_budget.h) trims the oldest tool result before
// each completion, so in an 8K window each page pushed out the one before.
// On 2026-12-12 funes read researcher's ~8 KB comparison of nine flats that
// way, never had more than a third of it in view, and answered with four
// properties that were not in the email and a verdict reversed on another.
//
// So the size is settled where the content is: delegate_to_agent tells the
// specialist how much room the caller has (answer_size_brief, appended to the
// task), the run rejects a longer answer and asks for the same result shorter
// (answer_size_nudge, sharing the nudge budget with the contract and the
// schema), and if it still doesn't fit the run fails (answer_size_failure)
// rather than handing up something the caller will only see in pieces. An
// answer within the limit then travels inline, whole (delegation.cpp).
//
// Only a delegated run has a limit (AgentConfig::answer_limit, 0 = none): an
// agent answering a person directly may be as long as it needs.

#include <cstddef>
#include <string>

namespace funes {

constexpr size_t kMinDelegatedAnswer = 1500;
constexpr size_t kMaxDelegatedAnswer = 12000;

// Bytes a delegated answer may take, for a caller whose context_limit is
// `caller_context_limit` tokens: an eighth of its window at ~4 bytes a token
// (the estimate context_compressor.h uses), clamped.
size_t delegated_answer_limit(int caller_context_limit);

// True if `answer` is over `limit` bytes. A limit of 0 means none.
bool answer_too_long(const std::string& answer, size_t limit);

// Appended to the task a specialist receives.
std::string answer_size_brief(size_t limit);

// Injected as a user turn when the answer is over the limit.
std::string answer_size_nudge(size_t size, size_t limit);

// The run's result when the nudges are spent. Carries none of the answer.
std::string answer_size_failure(size_t size, size_t limit);

} // namespace funes
