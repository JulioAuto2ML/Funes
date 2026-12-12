// =============================================================================
// tests/test_answer_size.cpp — how long a delegated answer may be
// =============================================================================
// On 2026-12-12 researcher handed funes an ~8 KB comparison of nine flats.
// funes (context_limit 8192) read it 2 KB at a time, the in-run context budget
// dropped each page before the next, and the final answer invented four
// properties. The limit is what makes a specialist's answer fit whole in the
// caller's window. See core/answer_size.h.

#include "answer_size.h"
#include "run_outcome.h"
#include <iostream>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

static bool mentions(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

int main() {
    using namespace funes;

    // Scales with the caller's window, inside a floor and a ceiling.
    CHECK(delegated_answer_limit(8192) == 4096);
    CHECK(delegated_answer_limit(6144) == 3072);
    CHECK(delegated_answer_limit(1024) == kMinDelegatedAnswer);
    CHECK(delegated_answer_limit(0) == kMinDelegatedAnswer);
    CHECK(delegated_answer_limit(-5) == kMinDelegatedAnswer);
    CHECK(delegated_answer_limit(1 << 20) == kMaxDelegatedAnswer);

    // The brief names a number below the hard limit, so text measured in
    // characters still fits a limit counted in bytes (accents are two).
    const std::string brief = answer_size_brief(4096);
    CHECK(mentions(brief, "3000"));
    CHECK(!mentions(brief, "4096"));

    // The nudge says how long it was and asks for the same result, shorter.
    const std::string nudge = answer_size_nudge(8123, 4096);
    CHECK(mentions(nudge, "8123"));
    CHECK(mentions(nudge, "3000"));

    // The failure is a run failure, so delegation turns it into a tool error,
    // and it carries none of the answer — the no-answer contract.
    const std::string fail = answer_size_failure(9000, 4096);
    CHECK(is_run_failure(fail));
    CHECK(mentions(fail, "9000"));

    // No limit means any length.
    CHECK(!answer_too_long(std::string(100000, 'x'), 0));
    CHECK(!answer_too_long(std::string(4096, 'x'), 4096));
    CHECK(answer_too_long(std::string(4097, 'x'), 4096));

    std::cout << "answer_size: all checks passed\n";
    return 0;
}
