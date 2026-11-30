// =============================================================================
// tests/test_text_utils.cpp — looks_like_text / truncate_utf8_safe
// =============================================================================

#include "text_utils.h"
#include <iostream>
#include <string>

using json = nlohmann::json;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

int test_looks_like_text() {
    CHECK(funes::looks_like_text(""));
    CHECK(funes::looks_like_text("hello, world"));
    CHECK(funes::looks_like_text("café \xc3\xa9 \xe4\xb8\xad\xe6\x96\x87"));  // é, 中文

    std::string with_nul = "hello";
    with_nul += '\0';
    with_nul += "world";
    CHECK(!funes::looks_like_text(with_nul));

    CHECK(!funes::looks_like_text(std::string("\xff\xfe\x00\x01\x02", 5)));  // typical binary header
    CHECK(!funes::looks_like_text(std::string("\xc3")));                     // truncated 2-byte sequence
    CHECK(!funes::looks_like_text(std::string("\x80")));                     // stray continuation byte
    return 0;
}

int test_truncate_utf8_safe() {
    std::string s = "abcdef";
    funes::truncate_utf8_safe(s, 10);
    CHECK(s == "abcdef");  // no-op, already under the cap

    s = "abcdef";
    funes::truncate_utf8_safe(s, 3);
    CHECK(s == "abc");

    // 3-byte UTF-8 sequence (e.g. 中, E4 B8 AD) cut right in the middle.
    s = "ab\xe4\xb8\xad" "cd";
    funes::truncate_utf8_safe(s, 3);  // lands after "ab" + first byte of the sequence
    CHECK(s == "ab");
    CHECK(funes::looks_like_text(s));

    s = "ab\xe4\xb8\xad" "cd";
    funes::truncate_utf8_safe(s, 4);  // lands after "ab" + first 2 bytes of the sequence
    CHECK(s == "ab");
    CHECK(funes::looks_like_text(s));

    s = "ab\xe4\xb8\xad" "cd";
    funes::truncate_utf8_safe(s, 5);  // lands exactly on the full sequence boundary
    CHECK(s == "ab\xe4\xb8\xad");
    CHECK(funes::looks_like_text(s));
    return 0;
}

int test_dump_safe() {
    // Valid content dumps normally.
    const json good = {{"text", "hello"}};
    CHECK(funes::dump_safe(good) == good.dump());

    // Invalid UTF-8 would make a bare .dump() throw json::type_error.316 —
    // dump_safe must not throw, and must still produce valid JSON output.
    const json bad = {{"text", std::string("caf\xe9")}};
    std::string out;
    bool threw = false;
    try { out = funes::dump_safe(bad); }
    catch (...) { threw = true; }
    CHECK(!threw);
    CHECK(!out.empty());
    // The result itself must be valid, re-parseable JSON.
    bool reparse_threw = false;
    json reparsed;
    try { reparsed = json::parse(out); } catch (...) { reparse_threw = true; }
    CHECK(!reparse_threw);
    CHECK(reparsed.is_object());

    // A bare dump() on the same value really does throw — confirms the test
    // is exercising the actual failure mode, not a no-op.
    bool bare_dump_threw = false;
    try { (void)bad.dump(); } catch (const json::type_error&) { bare_dump_threw = true; }
    CHECK(bare_dump_threw);

    return 0;
}

// ── json_string: the null-vs-absent trap ─────────────────────────────────────

int test_json_string_survives_a_null_field() {
    // The 2026-08-26 outage. nlohmann's obj.value(key, default) falls back only
    // when the key is ABSENT; a key present and null throws type_error.302.
    // Tavily returns "published_date": null for some results, which killed
    // harvest_candidates on two consecutive days.
    const nlohmann::json r = {
        {"title", "A headline"},
        {"published_date", nullptr},
        {"score", 0.7},
        {"tags", nlohmann::json::array()}
    };

    CHECK(funes::json_string(r, "title") == "A headline");
    CHECK(funes::json_string(r, "published_date") == "");        // null, not a throw
    CHECK(funes::json_string(r, "missing") == "");               // absent
    CHECK(funes::json_string(r, "score") == "");                 // wrong type
    CHECK(funes::json_string(r, "tags") == "");                  // wrong type
    CHECK(funes::json_string(r, "published_date", "unknown") == "unknown");
    CHECK(funes::json_string(nlohmann::json::array(), "title") == "");  // not an object
    CHECK(funes::json_string(nlohmann::json(), "title") == "");         // null document
    return 0;
}

// ── json_int / json_bool: a model's numbers arrive as strings ────────────────

int test_json_int_reads_a_numeric_string() {
    // 2026-11-26: the curator sent a number as a string, args.value(key, int)
    // threw type_error.302, and publish_issue failed twice with "type must be
    // number, but is string" — the ES issue never went out.
    const nlohmann::json a = {
        {"n", 4}, {"s", "4"}, {"neg", "-2"}, {"f", 4.7}, {"pad", " 7 "},
        {"word", "four"}, {"mixed", "4 items"}, {"empty", ""}, {"null", nullptr},
        {"b", true}, {"huge", "99999999999999999999"}
    };
    CHECK(funes::json_int(a, "n", 0) == 4);
    CHECK(funes::json_int(a, "s", 0) == 4);
    CHECK(funes::json_int(a, "neg", 0) == -2);
    CHECK(funes::json_int(a, "f", 0) == 4);          // truncated, as get<int> would
    CHECK(funes::json_int(a, "pad", 0) == 7);
    CHECK(funes::json_int(a, "word", 9) == 9);       // not a number: the default
    CHECK(funes::json_int(a, "mixed", 9) == 9);
    CHECK(funes::json_int(a, "empty", 9) == 9);
    CHECK(funes::json_int(a, "null", 9) == 9);
    CHECK(funes::json_int(a, "b", 9) == 9);
    CHECK(funes::json_int(a, "huge", 9) == 9);       // out of range: the default
    CHECK(funes::json_int(a, "missing", 9) == 9);
    CHECK(funes::json_int(nlohmann::json::array(), "n", 9) == 9);
    return 0;
}

int test_json_bool_reads_a_string() {
    const nlohmann::json a = {
        {"t", true}, {"f", false}, {"st", "true"}, {"sf", "False"},
        {"one", 1}, {"zero", 0}, {"s1", "1"}, {"s0", "0"},
        {"word", "maybe"}, {"null", nullptr}
    };
    CHECK(funes::json_bool(a, "t", false) == true);
    CHECK(funes::json_bool(a, "f", true) == false);
    CHECK(funes::json_bool(a, "st", false) == true);
    CHECK(funes::json_bool(a, "sf", true) == false);
    CHECK(funes::json_bool(a, "one", false) == true);
    CHECK(funes::json_bool(a, "zero", true) == false);
    CHECK(funes::json_bool(a, "s1", false) == true);
    CHECK(funes::json_bool(a, "s0", true) == false);
    CHECK(funes::json_bool(a, "word", true) == true);    // unreadable: the default
    CHECK(funes::json_bool(a, "null", false) == false);
    CHECK(funes::json_bool(a, "missing", true) == true);
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_looks_like_text();
    rc |= test_truncate_utf8_safe();
    rc |= test_dump_safe();
    rc |= test_json_string_survives_a_null_field();
    rc |= test_json_int_reads_a_numeric_string();
    rc |= test_json_bool_reads_a_string();
    if (rc == 0) std::cout << "test_text_utils: all tests passed\n";
    return rc;
}
