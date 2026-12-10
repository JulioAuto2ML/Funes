// =============================================================================
// tests/test_memory_prompt.cpp — what reaches the prompt from recall
// =============================================================================
// 7.26: memories are injected only above a similarity floor. Before, the top k
// were injected whatever their score, so "Perfecto!" arrived with six notes
// about a music school (tests/memory_eval/memory_lab, yoda's pool: one note
// reached 56% of real messages).

#include "memory_prompt.h"
#include <iostream>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

static MemoryStore::Memory mem(int64_t id, double score) {
    MemoryStore::Memory m;
    m.id = id; m.score = score; m.text = "m" + std::to_string(id); m.created_at = "2026-12-01 10:00:00";
    return m;
}

int test_floor_keeps_order_and_drops_below() {
    const auto kept = funes::memories_for_prompt({mem(1, 0.71), mem(2, 0.52), mem(3, 0.31)}, 0.45);
    CHECK(kept.size() == 2);
    CHECK(kept[0].id == 1 && kept[1].id == 2);
    return 0;
}

int test_no_floor_keeps_everything() {
    CHECK(funes::memories_for_prompt({mem(1, 0.1), mem(2, 0.05)}, 0.0).size() == 2);
    return 0;
}

int test_nothing_relevant_means_no_section() {
    const auto kept = funes::memories_for_prompt({mem(1, 0.2)}, 0.45);
    CHECK(kept.empty());
    CHECK(funes::memory_prompt_section(funes::memory_list_text(kept)).empty());
    return 0;
}

// 7.27: the day, not the UTC second, and the prompt says what day it is.
int test_dates_in_the_prompt() {
    const std::string list = funes::memory_list_text({mem(1, 0.9)});
    CHECK(list == "- [2026-12-01] m1\n");
    CHECK(funes::memory_prompt_section(list).find("the later one is the one that holds now")
          != std::string::npos);
    std::tm day{};
    day.tm_year = 2026 - 1900; day.tm_mon = 11; day.tm_mday = 10;
    std::mktime(&day);
    CHECK(funes::today_section(day) == "\n\n## Today\nToday is Thursday, 2026-12-10.");
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_floor_keeps_order_and_drops_below();
    rc |= test_no_floor_keeps_everything();
    rc |= test_nothing_relevant_means_no_section();
    rc |= test_dates_in_the_prompt();
    if (rc == 0) std::cout << "test_memory_prompt: all tests passed\n";
    return rc;
}
