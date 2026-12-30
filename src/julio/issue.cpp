// =============================================================================
// src/core/tools/issue.cpp — publish_issue
// =============================================================================
// See issue.h for why the checks below are checks and not prompt sentences.

#include "issue.h"
#include "publication.h"
#include "text_utils.h"
#include "tools.h"
#include "harvest.h"
#include "process_runner.h"
#include <algorithm>
#include <iostream>
#include <cctype>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <unistd.h>
#include <unordered_set>

namespace funes::issue {
namespace {

// Typographic characters a model reproduces without being asked to. Each maps
// to the ASCII form the extracted page text is likely to carry.
const std::pair<const char*, const char*> kPunctuation[] = {
    {"‘", "'"}, {"’", "'"},                  // ' '
    {"“", "\""}, {"”", "\""},                // " "
    {"–", "-"}, {"—", "-"}, {"−", "-"}, // – — −
    {" ", " "},                                    // non-breaking space
};

// Both spellings of an elision, so a model that types three dots and one that
// types the character are treated the same.
const char* kEllipsis[] = {"…", "..."};

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b-1]))) --b;
    return s.substr(a, b - a);
}

// Characters, not bytes — the limit that matters is what a reader sees, and a
// post full of emoji would otherwise be rejected for being two lines long.

std::string two(int n) { return (n < 10 ? "0" : "") + std::to_string(n); }

// Local time, matching harvest.cpp's today_local(): the two have to agree on
// what "today" is or publish_issue would look for a pool harvest never named.
std::string today_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    return std::to_string(tm.tm_year + 1900) + "-" + two(tm.tm_mon + 1) + "-" +
           two(tm.tm_mday);
}

std::string now_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    return std::to_string(tm.tm_year + 1900) + "-" + two(tm.tm_mon + 1) + "-" +
           two(tm.tm_mday) + "T" + two(tm.tm_hour) + ":" + two(tm.tm_min) + ":" +
           two(tm.tm_sec);
}

} // namespace

std::string normalize_for_match(const std::string& s) {
    std::string out = s;
    for (const auto& [from, to] : kPunctuation)
        out = replace_all(out, from, to);

    std::string folded;
    folded.reserve(out.size());
    bool in_space = true;                   // leading whitespace is dropped
    for (unsigned char c : out) {
        if (std::isspace(c)) {
            if (!in_space) folded += ' ';
            in_space = true;
        } else {
            folded += static_cast<char>(std::tolower(c));
            in_space = false;
        }
    }
    while (!folded.empty() && folded.back() == ' ') folded.pop_back();
    return folded;
}

// ── Stop words: common English and Spanish words that carry no topical signal ─
// One union set rather than one per publication: no language has to be threaded
// into the gate, and no Spanish word of four letters or more is also a topical
// English one, so the union costs nothing. Without the Spanish half, "para",
// "como", "sobre" and "tambi" (accents split a word here — see below) count as
// evidence a post matches its page, and the check passes posts it should not.
// Mirrored in publishing/publish_issue.py — keep the two in sync.
const std::unordered_set<std::string> kStopWords = {
    "the", "a", "an", "and", "or", "but", "in", "on", "at", "to", "for",
    "of", "is", "are", "was", "were", "be", "been", "has", "have", "had",
    "will", "can", "its", "this", "that", "with", "from", "by", "not",
    "also", "than", "more", "most", "into", "over", "just", "about",
    "after", "before", "between", "through", "under", "such", "very",
    "only", "even", "both", "each", "all", "any", "some", "new", "first",
    "last", "other", "same", "which", "their", "them", "they", "what",
    "when", "where", "how", "who", "would", "could", "should", "does",
    "did", "being", "here", "there", "then", "now", "out", "own", "these",
    "those", "said", "says", "one", "two", "may", "like", "well", "use",
    "used", "using", "make", "made", "get", "got", "set", "way", "many",
    // Spanish, accent-folded (see fold_accents). Entries under four letters are
    // omitted: the length floor already drops them.
    "para", "como", "pero", "esta", "este", "esto", "estos", "estas", "sobre",
    "entre", "desde", "hasta", "cuando", "donde", "tiene", "tienen", "puede",
    "pueden", "porque", "otro", "otra", "otros", "otras", "cada", "ellos",
    "ellas", "nuestro", "nuestra", "sido", "sera", "seran", "sino", "tras",
    "solo", "mismo", "misma", "todo", "todos", "toda", "todas", "algo",
    "luego", "ahora", "aqui", "habia", "hace", "hacen", "hizo", "dice",
    "dijo", "segun", "tambien", "ademas", "aunque", "mientras", "durante",
    "contra", "hacia", "nuevo", "nueva", "nuevos", "nuevas", "primer",
    "primera", "ante", "bajo", "cual", "cuales", "quien", "quienes", "estar",
    "estan", "estaba", "fueron", "fuera", "unos", "unas", "esos", "esas",
    "aquel", "menos", "casi", "veces", "parte", "partir", "lugar", "caso",
    "anos"
};

constexpr size_t kMinWordLen = 4;

// Spanish accents and ñ to plain ASCII (UTF-8 two-byte sequences C3 xx). The
// tokenizer below splits on any byte that is not ASCII alphanumeric, so without
// this "también" becomes "tambi" and "según" becomes "seg" — neither of which a
// stop list could name — and a post that says "decisión" would fail to match a
// page that says "decision". Folding both sides makes the match accent-blind.
std::string fold_accents(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == 0xC3 && i + 1 < text.size()) {
            const unsigned char d = static_cast<unsigned char>(text[i + 1]);
            char plain = 0;
            switch (d) {
                case 0x81: case 0xA1: plain = 'a'; break;   // Á á
                case 0x89: case 0xA9: plain = 'e'; break;   // É é
                case 0x8D: case 0xAD: plain = 'i'; break;   // Í í
                case 0x93: case 0xB3: plain = 'o'; break;   // Ó ó
                case 0x9A: case 0xBA: case 0x9C: case 0xBC: plain = 'u'; break;  // Ú ú Ü ü
                case 0x91: case 0xB1: plain = 'n'; break;   // Ñ ñ
                default: break;
            }
            if (plain) {
                out += plain;
                ++i;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

std::set<std::string> content_words(const std::string& raw) {
    const std::string text = fold_accents(raw);
    std::set<std::string> words;
    std::string word;
    for (unsigned char c : text) {
        if (std::isalnum(c)) {
            word += static_cast<char>(std::tolower(c));
        } else if (!word.empty()) {
            if (word.size() >= kMinWordLen && kStopWords.find(word) == kStopWords.end())
                words.insert(word);
            word.clear();
        }
    }
    if (word.size() >= kMinWordLen && kStopWords.find(word) == kStopWords.end())
        words.insert(word);
    return words;
}

constexpr size_t kMinSentenceChars = 40;

std::vector<std::string> split_sentences(const std::string& text) {
    std::vector<std::string> sentences;
    std::string current;
    for (size_t i = 0; i < text.size(); ++i) {
        current += text[i];
        bool is_break = false;
        if (text[i] == '.' || text[i] == '!' || text[i] == '?') {
            if (i + 1 >= text.size() || std::isspace(static_cast<unsigned char>(text[i + 1])))
                is_break = true;
        }
        // Every newline is a structural break in extracted web text — it marks
        // a different HTML element. Without this, nav items ("Ireland\nScotland
        // \nWales\n...") get concatenated into one blob that scores well because
        // real article text is buried at the end of it.
        if (text[i] == '\n')
            is_break = true;
        if (is_break) {
            std::string s = trim(current);
            if (s.size() >= kMinSentenceChars) sentences.push_back(std::move(s));
            current.clear();
        }
    }
    std::string s = trim(current);
    if (s.size() >= kMinSentenceChars) sentences.push_back(std::move(s));
    return sentences;
}

// ── Specifics: the numbers and names a post could only have from its page ────
// Mirrored in publishing/publish_issue.py (_specifics) — keep the two in sync.

namespace {

// Capitalised words that say nothing about which story a page is: a model adds
// them to any post about any page.
const std::unordered_set<std::string> kGenericNames = {
    "api", "apis", "ceo", "ceos", "cfo", "cto", "cpu", "gpu", "gpus",
    "llm", "llms", "saas", "ais"
};

bool ascii_alnum(unsigned char c) { return c < 0x80 && std::isalnum(c); }
bool ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }

// Every number in `text` by its digits alone: "80.700", "80,700" and "80700"
// are one number, which is what a Spanish post about an English page needs.
std::set<std::string> number_digits(const std::string& text) {
    std::set<std::string> out;
    std::string digits;
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (ascii_digit(c)) {
            digits += static_cast<char>(c);
        } else if ((c == '.' || c == ',') && !digits.empty() && i + 1 < text.size() &&
                   ascii_digit(static_cast<unsigned char>(text[i + 1]))) {
            continue;                       // a separator inside the number
        } else if (!digits.empty()) {
            out.insert(digits);
            digits.clear();
        }
    }
    if (!digits.empty()) out.insert(digits);
    return out;
}

// Lower-cased, accent-folded words of `text`, split on anything that is not an
// ASCII letter or digit.
std::vector<std::string> folded_words(const std::string& text) {
    std::vector<std::string> out;
    std::string word;
    for (unsigned char c : fold_accents(text)) {
        if (ascii_alnum(c)) {
            word += static_cast<char>(std::tolower(c));
        } else if (!word.empty()) {
            out.push_back(word);
            word.clear();
        }
    }
    if (!word.empty()) out.push_back(word);
    return out;
}

struct Specifics {
    std::set<std::string> numbers;   // digits only
    std::set<std::string> names;     // as written
    size_t size() const { return numbers.size() + names.size(); }
};

Specifics specifics_of(const std::string& post) {
    Specifics s;
    s.numbers = number_digits(post);
    // Whitespace-separated tokens; a token opens a sentence when it is the
    // first, follows a line break, or follows a token ending in . ! ? or :.
    bool sentence_start = true;
    size_t i = 0;
    while (i < post.size()) {
        if (std::isspace(static_cast<unsigned char>(post[i]))) {
            if (post[i] == '\n') sentence_start = true;
            ++i;
            continue;
        }
        size_t j = i;
        while (j < post.size() && !std::isspace(static_cast<unsigned char>(post[j]))) ++j;
        const std::string token = post.substr(i, j - i);
        // Parts: runs of ASCII letters/digits. "Anthropic's" → Anthropic, s;
        // "GPT-6" → GPT, 6; "AI-generated" → AI, generated.
        bool first_part = true;
        std::string part;
        auto take = [&](const std::string& p) {
            const bool opener = sentence_start && first_part;
            first_part = false;
            if (opener || p.size() < 3) return;
            if (!(p[0] >= 'A' && p[0] <= 'Z')) return;
            for (unsigned char c : p) if (ascii_digit(c)) return;
            std::string lower;
            for (unsigned char c : p) lower += static_cast<char>(std::tolower(c));
            if (kGenericNames.count(lower)) return;
            s.names.insert(p);
        };
        for (unsigned char c : token) {
            if (ascii_alnum(c)) {
                part += static_cast<char>(c);
            } else if (!part.empty()) {
                take(part);
                part.clear();
            }
        }
        if (!part.empty()) take(part);
        const char last = token.back();
        sentence_start = last == '.' || last == '!' || last == '?' || last == ':';
        i = j;
    }
    return s;
}

Specifics post_specifics(const std::string& post) { return specifics_of(post); }

} // namespace

std::vector<std::string> missing_specifics(const std::string& post_text,
                                           const std::string& page_text) {
    const Specifics s = specifics_of(post_text);
    std::vector<std::string> missing;
    if (s.size() == 0) return missing;

    const auto page_numbers = number_digits(page_text);
    const auto page_words = folded_words(page_text);
    const std::unordered_set<std::string> page_set(page_words.begin(), page_words.end());

    for (const auto& n : s.numbers)
        if (!page_numbers.count(n)) missing.push_back(n);
    for (const auto& name : s.names) {
        const auto folded = folded_words(name);
        if (folded.empty()) continue;
        const std::string& w = folded.front();
        if (page_set.count(w)) continue;
        bool found = false;
        if (w.size() >= 6) {
            const std::string stem = w.substr(0, std::max<size_t>(4, w.size() - 3));
            for (const auto& pw : page_set)
                if (pw.compare(0, stem.size(), stem) == 0) { found = true; break; }
        }
        if (!found) missing.push_back(name);
    }
    return missing;
}

std::pair<std::string, std::string> extract_evidence(
    const std::string& post_text, const std::string& page_text) {
    if (page_text.empty())
        return {"", "the candidate's page text is empty"};

    const auto post_words = content_words(post_text);
    if (post_words.empty())
        return {"", "the post text has no content words to match against"};

    auto sentences = split_sentences(page_text);
    if (sentences.empty())
        return {"", "the candidate's page has no extractable sentences"};

    std::string best;
    int best_score = 0;
    for (const auto& sentence : sentences) {
        const auto sent_words = content_words(sentence);
        int overlap = 0;
        for (const auto& w : post_words)
            if (sent_words.count(w)) ++overlap;
        if (overlap > best_score) {
            best_score = overlap;
            best = sentence;
        }
    }

    if (best_score < kMinOverlap)
        return {"", "the post does not appear to be about this page — the best "
                    "sentence shares only " + std::to_string(best_score) +
                    " content word(s) with the post (need " +
                    std::to_string(kMinOverlap) + ")"};

    const auto missing = missing_specifics(post_text, page_text);
    if (missing.size() >= kMinMissingSpecifics) {
        const size_t total = post_specifics(post_text).size();
        if (total > 0 && static_cast<double>(missing.size()) / total >= kMaxMissingShare) {
            std::string list;
            for (const auto& m : missing) list += (list.empty() ? "" : ", ") + m;
            return {"", "the post names " + list + ", which this page never "
                        "mentions — it is not this page's story"};
        }
    }

    return {best, ""};
}

PoolChoice resolve_pool_date(const std::vector<std::string>& available_dates,
                             const std::string& requested,
                             const std::string& today) {
    std::string newest;
    for (const auto& d : available_dates)
        if (d > newest) newest = d;

    if (available_dates.empty())
        return {"", "there is no candidate pool in the workspace at all. Call "
                    "harvest_candidates first — publishing resolves your ids "
                    "against the pool it writes."};

    if (!requested.empty()) {
        for (const auto& d : available_dates)
            if (d == requested) return {requested, ""};
        return {"", "no candidate pool for " + requested + " (the newest is " +
                    newest + "). Call harvest_candidates for that date, or "
                    "publish the day a pool exists for."};
    }

    for (const auto& d : available_dates)
        if (d == today) return {today, ""};

    // Deliberately NOT falling back to `newest`. See the header: this is the
    // path that published today's text against yesterday's pages.
    return {"", "no candidate pool for today (" + today + "); the newest is " +
                newest + ". harvest_candidates has not run successfully today, "
                "so there is nothing to publish. Run it, and only pass "
                "date=" + newest + " if you really mean to republish that day."};
}

std::string publication_from_pool_filename(const std::string& filename) {
    // harvest_<publication>_<YYYY-MM-DD>.json — the date is fixed-width, so the
    // publication is whatever sits between the prefix and it, underscores and all.
    static const std::string prefix = "harvest_", suffix = ".json";
    constexpr size_t kDateTail = 1 + 10;   // "_YYYY-MM-DD"
    if (filename.size() <= prefix.size() + kDateTail + suffix.size()) return "";
    if (filename.rfind(prefix, 0) != 0) return "";
    if (filename.compare(filename.size() - suffix.size(), suffix.size(), suffix) != 0) return "";
    const size_t date_at = filename.size() - suffix.size() - 10;
    const std::string date = filename.substr(date_at, 10);
    if (filename[date_at - 1] != '_') return "";
    for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9})
        if (!std::isdigit(static_cast<unsigned char>(date[i]))) return "";
    if (date[4] != '-' || date[7] != '-') return "";
    return filename.substr(prefix.size(), date_at - 1 - prefix.size());
}

std::string infer_publication(const std::vector<std::pair<std::string, int64_t>>& pools,
                              const std::string& fallback) {
    const std::pair<std::string, int64_t>* newest = nullptr;
    for (const auto& p : pools)
        if (!newest || p.second > newest->second) newest = &p;
    return newest ? newest->first : fallback;
}

PublishOutcome publish_exit_outcome(int exit_code, const std::string& publication,
                                    const std::string& date, const std::string& output) {
    const std::string issue = publication + " " + date;
    switch (exit_code) {
    case 3:
        return {"PARTIALLY SENT: some subscribers of " + issue + " have the issue and some "
                "do not (the output below says how many, and who failed). Do not say it was "
                "sent, and do not say nothing was sent. Calling publish_issue again for this "
                "issue sends only to the subscribers who do not have it yet.\n" + output};
    case 4:
        return {"Another publish of " + issue + " is running right now; this call did "
                "nothing and sent nothing. Do not call publish_issue again for it — report "
                "that it is already being published.", true, true};
    case 5:
        return {"The " + issue + " issue was already sent. Nothing was sent again. "
                "Publishing is done: write your final report now, without calling "
                "publish_issue.", false, true};
    default:
        return {"Not published (publish_issue.py exit " + std::to_string(exit_code) +
                "). Nothing was sent by this call.\n" + output};
    }
}

IssueLock::IssueLock(const std::filesystem::path& lock_path) {
    std::error_code ec;
    std::filesystem::create_directories(lock_path.parent_path(), ec);
    fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ >= 0 && ::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

IssueLock::~IssueLock() {
    if (fd_ >= 0) ::close(fd_);
}

bool record_is_final(const nlohmann::json& record) {
    return record.is_object() && record.value("status", "") == "sent";
}

std::string already_sent_message(const nlohmann::json& record,
                                 const std::string& publication,
                                 const std::string& date) {
    if (!record_is_final(record)) return "";
    return "The " + publication + " issue for " + date + " was already sent" + (record.contains("recipients")
               ? " (to " + record["recipients"].dump() + " recipient(s))" : "") +
           ". Nothing was sent again. Publishing is done: write your final "
           "report now, without calling publish_issue.";
}

std::string headline_from_title(const std::string& title, size_t max_chars) {
    std::string clean = trim(title);
    // Outlets append their own name after a separator; the link already says
    // which site it points at.
    for (const char* sep : {" | ", " - ", " – ", " — "}) {
        const size_t at = clean.find(sep);
        if (at != std::string::npos && at >= 20) clean = clean.substr(0, at);
    }
    if (utf8_length(clean) <= max_chars) return clean;

    std::string cut = clean;
    funes::truncate_utf8_safe(cut, max_chars * 4);
    while (utf8_length(cut) > max_chars) cut.pop_back();
    while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80)
        cut.pop_back();
    const size_t space = cut.find_last_of(' ');
    if (space != std::string::npos && space > max_chars / 2) cut.resize(space);
    return trim(cut) + "…";
}

size_t utf8_length(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;
    return n;
}

// Which publication+date have already had a post rejected for length. A
// function-local static rather than a global so there is no initialization
// order to reason about, and so the mutex and the set cannot be separated.
static std::set<std::string>& length_retries() {
    static std::set<std::string> s;
    return s;
}
static std::mutex& length_retry_mu() {
    static std::mutex m;
    return m;
}

std::string shorten_post(const std::string& text, size_t max_chars) {
    std::string clean = trim(text);
    if (utf8_length(clean) <= max_chars) return clean;

    // Leave room for the ellipsis up front, so the word-boundary branch cannot
    // land back over the limit by adding it.
    const size_t budget = max_chars > 1 ? max_chars - 1 : max_chars;

    std::string cut = clean;
    funes::truncate_utf8_safe(cut, budget * 4);
    while (utf8_length(cut) > budget) cut.pop_back();
    while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80)
        cut.pop_back();

    // A sentence boundary is the only cut that reads as deliberate. Require it
    // to be past the halfway mark, or "trimming" a long first sentence would
    // throw away most of the post.
    const size_t floor = utf8_length(cut) / 2;
    size_t best = std::string::npos;
    for (size_t i = 0; i < cut.size(); ++i) {
        if (cut[i] != '.' && cut[i] != '!' && cut[i] != '?') continue;
        // Not a decimal point or an ellipsis mid-sentence.
        if (i + 1 < cut.size() && cut[i + 1] != ' ') continue;
        if (utf8_length(cut.substr(0, i + 1)) < floor) continue;
        best = i + 1;
    }
    if (best != std::string::npos) return trim(cut.substr(0, best));

    const size_t space = cut.find_last_of(' ');
    if (space != std::string::npos && utf8_length(cut.substr(0, space)) >= floor)
        cut.resize(space);
    return trim(cut) + "…";
}

// The one pool candidate whose title a selection's `title` names: equal after
// normalisation, or one contains the other (a model may drop the " | Reuters"
// suffix). Containment needs 20+ characters so a short word names nothing, and
// two candidates matching is no match.
static std::string page_title(const nlohmann::json& c) {
    std::string t = funes::json_string(c, "title");
    if (utf8_length(t) > 70) { funes::truncate_utf8_safe(t, 70); t += "…"; }
    return t;
}

static const nlohmann::json* candidate_for_title(const nlohmann::json& pool,
                                                 const std::string& title) {
    const std::string want = normalize_for_match(title);
    if (want.size() < 20) return nullptr;
    const nlohmann::json* found = nullptr;
    for (const auto& c : pool["candidates"]) {
        const std::string have = normalize_for_match(funes::json_string(c, "title"));
        if (have.empty()) continue;
        const bool hit = have == want ||
            (have.find(want) != std::string::npos) || (want.find(have) != std::string::npos);
        if (!hit) continue;
        if (found) return nullptr;
        found = &c;
    }
    return found;
}

std::string build_issue(const nlohmann::json& pool,
                        const std::vector<Selection>& selection,
                        nlohmann::json& out,
                        int min_items,
                        std::vector<std::string>* dropped,
                        bool trim_over_length,
                        const std::map<std::string, int>& max_per_topic) {
    if (!pool.contains("candidates") || !pool["candidates"].is_array())
        return "the candidate pool is unreadable — run harvest_candidates again";
    if (selection.empty())
        return "no items were given";

    std::map<int, int> used;               // candidate id → the item that took it
    nlohmann::json items = nlohmann::json::array();
    std::vector<std::string> errors;
    // Always collected, whether or not the caller asked for them: a rejection
    // has to carry the reasons even when `dropped` is null.
    std::vector<std::string> drops;
    int n = 0;

    for (const auto& sel : selection) {
        ++n;
        const std::string where = "item " + std::to_string(n) + " (id " +
                                  std::to_string(sel.candidate_id) + "): ";

        // Pool id first, always: if a number is both a valid pool id and some
        // other candidate's result_id, the pool id is what was meant.
        const nlohmann::json* candidate = nullptr;
        int effective_id = sel.candidate_id;
        for (const auto& c : pool["candidates"])
            if (c.value("id", 0) == sel.candidate_id) { candidate = &c; break; }
        if (!candidate) {
            // A result_id names exactly one candidate in this pool, so the
            // intent is unambiguous — accept it and carry on rather than
            // spending a round trip telling the model a number it already
            // gave us. This used to be a rejection listing the right id for
            // each item; on 2026-08-29 all eight items came back as
            // result_ids, the model applied all eight corrections perfectly,
            // and the only thing the round trip bought was one more chance to
            // run out of steps. read_result is what puts these numbers in
            // front of it in the first place.
            for (const auto& c : pool["candidates"]) {
                if (c.value("result_id", static_cast<int64_t>(0)) ==
                    static_cast<int64_t>(sel.candidate_id)) {
                    candidate = &c;
                    effective_id = c.value("id", 0);
                    std::cerr << "[publish_issue] item " << n << ": id "
                              << sel.candidate_id << " is a result_id; using pool id "
                              << effective_id << "\n";
                    break;
                }
            }
        }
        // The title, when given and unambiguous, outranks the number.
        if (!sel.title.empty()) {
            if (const auto* named = candidate_for_title(pool, sel.title)) {
                if (named != candidate) {
                    std::cerr << "[publish_issue] item " << n << ": id " << sel.candidate_id
                              << (candidate ? " is \"" + funes::json_string(*candidate, "title") + "\""
                                            : std::string(" is not in the pool"))
                              << " but the title names id " << named->value("id", 0)
                              << "; using the title's\n";
                    candidate = named;
                    effective_id = named->value("id", 0);
                }
            }
        }
        if (!candidate) {
            errors.push_back(where + "there is no candidate with that id in today's pool "
                           "(pool ids run 1 to " +
                   std::to_string(pool["candidates"].size()) +
                   "). Use only the small `id` field from the candidate list");
            continue;
        }
        // Keyed on the resolved id, so naming one candidate twice — once by
        // pool id and once by result_id — is still caught as a duplicate.
        const auto [taken, is_new] = used.emplace(effective_id, n);
        if (!is_new) {
            // A repeat is dropped, like a post no page supports, not a reason
            // to refuse the issue: the model naming one page twice (or tagging
            // a second post with the first one's id) cannot be told anything
            // it can act on that the drop has not already done. On 2026-12-10
            // seven items, one ungroundable and one a repeat, left exactly the
            // floor of five — and the issue was refused for the repeat; the
            // model sent the same call ten times. The floor still bounds it.
            const std::string reason = where + "that candidate (\"" + page_title(*candidate) +
                   "\") is already item " +
                   std::to_string(taken->second) +
                   " — every item must be a different story; dropped";
            std::cerr << "[publish_issue] dropped " << reason << "\n";
            drops.push_back(reason);
            continue;
        }

        if (trim(sel.text).empty()) {
            errors.push_back(where + "the post text is empty");
            continue;
        }
        // Over-length is the one violation the model has proved it cannot fix
        // from a description (see the header). So: name the problem *and* hand
        // it the fixed text, and if it comes back over the limit again, apply
        // that text ourselves rather than lose the issue.
        std::string post_text = sel.text;
        const size_t length = utf8_length(post_text);
        if (length > kMaxPostChars) {
            if (length > kMaxTrimmablePostChars) {
                // Far past the limit is not a long post, it is the wrong text
                // in the field. Trimming would publish a stub, so refuse.
                errors.push_back(where + "the post text is " + std::to_string(length) +
                       " characters, far past the " + std::to_string(kMaxPostChars) +
                       " limit — that looks like the article rather than a post. "
                       "Write one or two sentences about this story.");
                continue;
            }
            const std::string shorter = shorten_post(post_text, kMaxPostChars);
            if (!trim_over_length) {
                errors.push_back(where + "the post text is " + std::to_string(length) +
                       " characters; the limit is " + std::to_string(kMaxPostChars) +
                       ". Use exactly this text instead, or write your own shorter "
                       "one: " + shorter);
                continue;
            }
            std::cerr << "[publish_issue] item " << n << " (id " << effective_id
                      << "): post text was " << length << " characters after a second "
                         "attempt; trimmed to " << utf8_length(shorter) << "\n";
            post_text = shorter;
        }
        if (trim(sel.emoji).empty()) {
            errors.push_back(where + "no emoji was given");
            continue;
        }

        // post_text, not sel.text: if it was trimmed above, the trimmed
        // version is what ships, so that is what has to be grounded.
        auto extraction = extract_evidence(post_text, funes::json_string(*candidate, "text"));
        std::string evidence = extraction.first;
        std::string problem = extraction.second;

        if (!problem.empty()) {
            // The declared candidate's page doesn't support this text. Before
            // rejecting, check whether some OTHER unused candidate in the
            // pool does — a model that wrote an accurate post but named the
            // wrong id for it is a content-matching mistake, not a writing
            // one, and exactly as fixable in code as a broken link is (see
            // publish_issue.py's repair_and_check, the same idea one stage
            // later for a link that dies between here and send time). Not
            // restricted to the same `story`: the id is simply wrong, not
            // usefully "close."
            const nlohmann::json* substitute = nullptr;
            std::string substitute_evidence;
            for (const auto& c : pool["candidates"]) {
                const int cid = c.value("id", 0);
                if (cid == effective_id || used.count(cid)) continue;
                auto alt = extract_evidence(post_text, funes::json_string(c, "text"));
                if (alt.second.empty()) {
                    substitute = &c;
                    substitute_evidence = alt.first;
                    break;
                }
            }
            if (!substitute) {
                // Every unused candidate has now been checked and none
                // supports this text. Telling the model to "pick a different
                // candidate" here would be asking for something just proved
                // impossible — which is exactly what it used to do, and why
                // it resubmitted identical arguments until the loop detector
                // fired. Drop the item instead and keep the issue.
                const std::string reason = where + problem + " [the page for id " +
                    std::to_string(effective_id) + " is \"" + page_title(*candidate) + "\"]";
                std::cerr << "[publish_issue] dropped " << reason << "\n";
                drops.push_back(reason);
                used.erase(effective_id);
                continue;
            }
            std::cerr << "[publish_issue] item " << n << ": candidate "
                      << effective_id << " didn't support the text; "
                      << "substituted candidate " << substitute->value("id", 0)
                      << " instead\n";
            used.erase(effective_id);
            used.emplace(substitute->value("id", 0), n);
            candidate = substitute;
            evidence = substitute_evidence;
        }

        nlohmann::json item = {
            {"n",            n},
            {"emoji",        trim(sel.emoji)},
            {"text",         trim(post_text)},
            {"url",          funes::json_string(*candidate, "url")},
            {"headline",     headline_from_title(funes::json_string(*candidate, "title"))},
            {"source",       funes::json_string(*candidate, "source")},
            {"published",    funes::json_string(*candidate, "published")},
            {"evidence",     evidence},
            {"candidate_id", candidate->value("id", 0)}
        };
        if (!sel.topic.empty()) item["topic"] = sel.topic;
        const std::string image_prompt = trim(sel.image_prompt);
        if (utf8_length(image_prompt) > kMaxImagePromptChars) {
            std::cerr << "[publish_issue] item " << n << ": image prompt is "
                      << utf8_length(image_prompt) << " characters (limit "
                      << kMaxImagePromptChars << "); dropped, item kept\n";
        } else if (!image_prompt.empty()) {
            item["image_prompt"] = image_prompt;
        }
        items.push_back(std::move(item));
    }

    if (!errors.empty()) {
        out = nlohmann::json();
        std::string combined;
        for (size_t i = 0; i < errors.size(); ++i) {
            if (i > 0) combined += "\n";
            combined += errors[i];
        }
        // The drops travel with a contract rejection too. On 2026-10-30 one
        // duplicate id was the only thing named while four other posts were
        // ungroundable; the model fixed nothing and resubmitted until the
        // loop detector fired. Everything wrong goes in the one round trip.
        if (!drops.empty()) {
            combined += "\nThese would also be dropped — no page in the pool supports them:";
            for (const auto& d : drops) combined += "\n" + d;
        }
        return combined;
    }

    // Dropping is bounded. Below the publication's floor there is no issue
    // worth sending, and the reasons have to travel with the rejection — the
    // model cannot fix what it is not told.
    if (static_cast<int>(items.size()) < std::max(1, min_items)) {
        out = nlohmann::json();
        std::string combined = "only " + std::to_string(items.size()) +
            " item(s) could be grounded in the pool; this publication needs at "
            "least " + std::to_string(std::max(1, min_items)) + ".";
        for (const auto& d : drops) combined += "\n" + d;
        combined += "\nRewrite these posts so they say what the candidate's page "
                    "actually says, or choose different stories from the pool.";
        return combined;
    }

    // Topic caps, last item first: the curator's order is its ranking. After
    // the floor check, so a cap can shorten an issue but never refuse one.
    if (!max_per_topic.empty()) {
        std::map<std::string, int> per_topic;
        for (const auto& item : items) ++per_topic[funes::json_string(item, "topic")];
        for (size_t i = items.size(); i-- > 0 &&
                 static_cast<int>(items.size()) > std::max(1, min_items);) {
            const std::string topic = funes::json_string(items[i], "topic");
            const auto cap = max_per_topic.find(topic);
            if (cap == max_per_topic.end() || per_topic[topic] <= cap->second) continue;
            const std::string reason = "item " + std::to_string(items[i].value("n", 0)) +
                " (id " + std::to_string(items[i].value("candidate_id", 0)) +
                "): this publication runs at most " + std::to_string(cap->second) + " " +
                topic + " item(s) an issue; dropped";
            std::cerr << "[publish_issue] dropped " << reason << "\n";
            drops.push_back(reason);
            items.erase(i);
            --per_topic[topic];
        }
    }

    if (dropped) *dropped = drops;

    // Renumber: a gap left by a drop would misalign post_tweet.py, which
    // addresses items by their 1-based position.
    for (size_t i = 0; i < items.size(); ++i)
        items[i]["n"] = static_cast<int>(i) + 1;

    out = {
        {"publication", funes::json_string(pool, "publication")},
        {"date",        funes::json_string(pool, "date")},
        {"generated",   now_iso()},
        {"harvested",   pool["candidates"].size()},
        {"items",       items}
    };
    return {};
}

// ── The tool ─────────────────────────────────────────────────────────────────

namespace {

constexpr int    kPublishTimeoutSeconds = 300;
constexpr size_t kMaxScriptOutput       = 16 * 1024;

std::string safe_id(const std::string& raw) {
    std::string out;
    for (char c : raw)
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
            out += static_cast<char>(std::tolower(c));
    return out;
}

// A blocked run must leave something behind. A scheduled run that fails
// silently is indistinguishable from one that never started, and the whole
// point of a run record is that a human finds it the next morning.
void write_blocked_record(const std::filesystem::path& path,
                          const std::string& publication, const std::string& date,
                          const std::string& reason) {
    {
        // A later failed attempt for the same day — a retry, or another
        // publication's run that resolved to this one — must not erase the
        // record of an issue that already went out: the LinkedIn slots refuse
        // to post from anything but `sent`.
        std::ifstream in(path);
        const nlohmann::json existing = nlohmann::json::parse(in, nullptr, false);
        // A "partial" one too (7.32.1): some subscribers have the issue, and a
        // later refusal of a retry does not make that untrue.
        if (record_is_final(existing)
            || (existing.is_object() && existing.value("status", "") == "partial")) {
            std::cerr << "[publish_issue] kept the '" << existing.value("status", "")
                      << "' record at " << path.string()
                      << "; not replacing it with: " << reason.substr(0, 200) << "\n";
            return;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path);
    if (!out) return;
    out << funes::dump_safe(nlohmann::json{
        {"publication", publication},
        {"date",        date},
        {"status",      "blocked"},
        {"at",          now_iso()},
        {"reason",      reason}
    });
}

ToolResult publish_issue_handler(const std::string& default_workspace,
                                 const std::string& publishing_dir,
                                 const std::string& publications_dir,
                                 const json& args, const ToolContext& ctx) {
    if (!args.contains("items") || !args["items"].is_array())
        return {"Missing 'items': an array of {id, emoji, text, evidence}.", true};

    const std::filesystem::path workspace =
        ctx.workspace_dir.empty() ? default_workspace : ctx.workspace_dir;

    std::string requested = funes::json_string(args, "publication");
    if (requested.empty()) {
        std::vector<std::pair<std::string, int64_t>> pools;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(workspace, ec)) {
            const std::string pub_id = publication_from_pool_filename(e.path().filename().string());
            if (pub_id.empty()) continue;
            const auto mtime = std::filesystem::last_write_time(e.path(), ec);
            if (ec) continue;
            pools.emplace_back(pub_id, mtime.time_since_epoch().count());
        }
        requested = infer_publication(pools, "ai-pulse");
        std::cerr << "[publish_issue] no 'publication' given; using the newest pool's: "
                  << requested << "\n";
    }
    const std::string publication = safe_id(requested);
    if (publication.empty())
        return {"'publication' must contain at least one letter or digit.", true};

    funes::Publication pub;
    const bool configured = funes::Publication::exists(publications_dir, publication);
    if (configured) {
        const std::string problem =
            funes::Publication::load(publications_dir, publication, pub);
        if (!problem.empty())
            return {"Publication '" + publication + "' is misconfigured: " + problem +
                    ". Nothing was sent.", true};
    }

    // The date comes from the pool, not from the model: the pool is the thing
    // being published, and a mismatch would publish yesterday's candidates
    // under today's headline. It used to do exactly that whenever harvest had
    // failed — see resolve_pool_date in issue.h.
    std::vector<std::string> available;
    {
        std::error_code ec;
        const std::string prefix = "harvest_" + publication + "_";
        for (const auto& e : std::filesystem::directory_iterator(workspace, ec)) {
            const std::string name = e.path().filename().string();
            if (name.rfind(prefix, 0) == 0 && e.path().extension() == ".json")
                available.push_back(name.substr(prefix.size(), 10));
        }
    }
    const PoolChoice choice =
        resolve_pool_date(available, funes::json_string(args, "date"), today_iso());
    if (!choice.error.empty()) {
        std::cerr << "[publish_issue] refused: " << choice.error << "\n";
        return {"Not published — " + choice.error, true};
    }
    const std::string date = choice.date;

    const std::filesystem::path pool_path =
        workspace / ("harvest_" + publication + "_" + date + ".json");
    nlohmann::json pool;
    {
        std::ifstream in(pool_path);
        if (!in)
            return {"No candidate pool at " + pool_path.filename().string() +
                    ". Call harvest_candidates first.", true};
        try { in >> pool; }
        catch (const std::exception& e) {
            return {std::string("The candidate pool is corrupt (") + e.what() +
                    "). Run harvest_candidates again.", true};
        }
    }

    std::vector<Selection> selection;
    for (const auto& item : args["items"]) {
        if (!item.is_object())
            return {"Every entry in 'items' must be an object with id, emoji, and text.", true};
        Selection sel;
        if (!item.contains("id") || !item["id"].is_number_integer())
            return {"Every item needs an integer 'id' from the candidate pool.", true};
        sel.candidate_id = item["id"].get<int>();
        sel.title        = funes::json_string(item, "title");
        sel.emoji        = funes::json_string(item, "emoji");
        sel.text         = funes::json_string(item, "text");
        sel.image_prompt = funes::json_string(item, "image_prompt");
        // Anything not on the list is no label, not an error.
        const std::string topic = funes::json_string(item, "topic");
        if (std::find(funes::kTopics.begin(), funes::kTopics.end(), topic) != funes::kTopics.end())
            sel.topic = topic;
        selection.push_back(std::move(sel));
    }

    const std::filesystem::path run_path =
        workspace / "runs" / publication / (date + ".json");

    // One call per issue at a time, held through publish_issue.py (which is
    // told --lock-held and does not take it again): before 7.32.1 two calls —
    // a slow cron run and a person asking — both passed the check below and
    // both mailed every subscriber. Taken before the issue file is rewritten,
    // so the one that is sending keeps the issue it is sending.
    const IssueLock lock(workspace / "runs" / publication / (date + ".lock"));
    if (!lock.held()) {
        std::cerr << "[publish_issue] refused: " << publication << " " << date
                  << " is being published by another call\n";
        const PublishOutcome busy = publish_exit_outcome(4, publication, date, "");
        ToolResult r{busy.text, busy.error};
        r.nothing_done = true;
        return r;
    }

    // Checked before anything else can run: a second call re-checks links and
    // mails every subscriber again. A dry run or render-only call sends
    // nothing, so it may still go ahead.
    if (funes::json_bool(args, "send", true) && !funes::json_bool(args, "dry_run", false)) {
        std::ifstream in(run_path);
        const nlohmann::json existing = nlohmann::json::parse(in, nullptr, false);
        const std::string sent = already_sent_message(existing, publication, date);
        if (!sent.empty()) {
            std::cerr << "[publish_issue] refused a re-send: " << publication << " "
                      << date << " is already 'sent'\n";
            ToolResult r{sent};
            r.nothing_done = true;
            return r;
        }
    }

    // The publication's floor, never the model's (7.37.2): on a thin day a
    // settable floor is the one the model lowers to 1.
    const int min_items = std::max(1, pub.min_count);
    // One line per call, before any check can refuse it: on 2026-10-21 an
    // issue went out with 6 of 9 items and nothing recorded how many each
    // attempt had submitted, so "the model picked too few" and "the checks
    // dropped them" could not be told apart.
    {
        std::string ids;
        for (const auto& sel : selection)
            ids += (ids.empty() ? "" : ",") + std::to_string(sel.candidate_id);
        std::cerr << "[publish_issue] called: publication=" << publication
                  << " date=" << date << " items=" << selection.size() << "/"
                  << pub.count << " min=" << min_items << " ids=[" << ids << "]\n";
    }
    if (static_cast<int>(selection.size()) < min_items) {
        const std::string why = "only " + std::to_string(selection.size()) +
                                " items selected; this publication needs at least " +
                                std::to_string(min_items);
        write_blocked_record(run_path, publication, date, why);
        return {"Not published: " + why + ". Pick more from the pool.", true};
    }

    nlohmann::json issue;
    std::vector<std::string> dropped;
    // One chance to shorten its own prose, then the tool does it. See
    // build_issue's `trim_over_length` in issue.h for why the second attempt
    // is not left to the model. Keyed per publication+date because that is the
    // unit being published; in-process because the alternative is filesystem
    // state for something whose worst failure mode is granting one extra
    // attempt after a restart.
    const std::string attempt_key = publication + "|" + date;
    bool trim_over_length = false;
    {
        std::lock_guard<std::mutex> lock(length_retry_mu());
        trim_over_length = length_retries().count(attempt_key) > 0;
    }

    const std::string problem = build_issue(pool, selection, issue, min_items, &dropped,
                                            trim_over_length,
                                            pub.topic_caps_active(date)
                                                ? pub.max_per_topic
                                                : std::map<std::string, int>{});
    if (!problem.empty()) {
        std::cerr << "[publish_issue] rejected: " << problem << "\n";
        // Only a length rejection arms the trim: any other reason is one the
        // model can actually act on, and arming it there would let a single
        // unrelated rejection silently license editing the copy later.
        if (problem.find("the limit is " + std::to_string(kMaxPostChars)) != std::string::npos) {
            std::lock_guard<std::mutex> lock(length_retry_mu());
            length_retries().insert(attempt_key);
            std::cerr << "[publish_issue] a further over-length post for " << attempt_key
                      << " will be trimmed rather than rejected\n";
        }
        write_blocked_record(run_path, publication, date, problem);
        return {"Not published — " + problem + "\nNothing was sent.", true};
    }

    // publish_issue.py's own link re-check can drop an item whose link has
    // gone bad since harvest (swapping in a same-story pool alternate, or
    // dropping it outright) — it needs this floor to know whether the
    // survivors still make a publishable issue, the same way this handler
    // just did above.
    issue["min_items"] = min_items;

    if (configured) {
        // The scripts read their settings out of the issue rather than parsing
        // the config themselves: one YAML dialect, in one language, in one
        // place. The issue is already the source of truth for what goes out;
        // this makes it the source of truth for how, too.
        issue["title"]   = pub.title;
        issue["subject"] = pub.subject;
        if (!pub.cta.empty()) issue["cta"] = pub.cta;
        issue["language"] = pub.language;
        issue["artifacts"] = nlohmann::json::array();
        for (const auto& a : pub.artifacts)
            issue["artifacts"].push_back({{"kind", a.kind},
                                          {"path", a.path},
                                          {"template", a.html_template}});
        issue["channels"] = nlohmann::json::array();
        for (const auto& c : pub.channels)
            issue["channels"].push_back({{"kind", c.kind},
                                         {"recipients_file", c.recipients_file}});
    }

    const std::filesystem::path issue_path =
        workspace / "issues" / publication / (date + ".json");
    {
        std::error_code ec;
        std::filesystem::create_directories(issue_path.parent_path(), ec);
        std::ofstream out(issue_path);
        if (!out)
            return {"Could not write the issue at " + issue_path.string() +
                    " — nothing was sent.", true};
        out << funes::dump_safe(issue);
    }

    // Everything from here — rendering the artifacts, re-checking every link,
    // sending — is publishing/publish_issue.py, and its exit code is what makes
    // "it was sent" a fact rather than a claim.
    std::vector<std::string> argv = {
        "python3", (std::filesystem::path(publishing_dir) / "publish_issue.py").string(),
        "--dir", workspace.string(),
        "--publication", publication,
        "--lock-held",
        date
    };
    if (funes::json_bool(args, "send", true)) argv.push_back("--send");
    if (funes::json_bool(args, "dry_run", false)) argv.push_back("--dry-run");

    const funes::proc::Result run =
        funes::proc::run_argv(argv, workspace, kPublishTimeoutSeconds, kMaxScriptOutput);

    if (run.timed_out) {
        write_blocked_record(run_path, publication, date, "publish_issue.py timed out");
        return {"publish_issue.py did not finish within " +
                std::to_string(kPublishTimeoutSeconds) + "s. Whether anything was "
                "sent is unknown — do not claim it was.", true};
    }
    if (run.exit_code != 0) {
        const PublishOutcome o = publish_exit_outcome(run.exit_code, publication, date, run.output);
        ToolResult r{o.text, o.error};
        r.nothing_done = o.nothing_done;
        return r;
    }

    // Say what was lost as well as what shipped. A model that asked for ten
    // and got nine has to learn that from the tool result, not from the
    // subscriber who notices.
    std::string summary = "Published " + std::to_string(issue["items"].size()) +
                          " items for " + publication + " " + date + ".";
    if (!dropped.empty()) {
        summary += "\n" + std::to_string(dropped.size()) +
                   " item(s) were dropped:";
        for (const auto& d : dropped) summary += "\n  " + d;
    }
    return {summary + "\n" + run.output};
}

} // namespace
} // namespace funes::issue

void register_publish_issue_tool(ToolRegistry& reg,
                                 const std::string& workspace_dir,
                                 const std::string& publishing_dir,
                                 const std::string& publications_dir) {
    reg.add({
        "publish_issue",
        "Publish the day's issue from candidates you picked out of harvest_candidates. "
        "Give one entry per item: the candidate's `id`, an emoji, the post text, and an "
        "`image_prompt` describing an illustration for it. "
        "You never supply a URL — each id is resolved against the pool, so the link that "
        "ships is the one that was fetched and checked. "
        "Each post is automatically checked against its candidate's page text; if the post "
        "doesn't match the page (too few content words in common), the item is rejected and "
        "you are told to pick a different candidate. "
        "On success this has rendered the posts file and the newsletter, re-checked every "
        "link, and sent the mail.",
        {
            {"type", "object"},
            {"properties", {
                {"items", {
                    {"type", "array"},
                    {"minItems", 1},
                    {"description", "The selected items, in the order they should appear."},
                    {"items", {
                        {"type", "object"},
                        {"properties", {
                            {"id", {{"type", "integer"},
                                    {"description", "Candidate id from the pool"}}},
                            {"title", {{"type", "string"},
                                       {"description", "The candidate's title, copied exactly "
                                                       "from the pool. A check on the id: if "
                                                       "they name different candidates, the "
                                                       "title is used."}}},
                            {"emoji", {{"type", "string"},
                                       {"description", "One emoji to open the post with"}}},
                            {"text", {{"type", "string"},
                                      {"description", "The post, under 280 characters, "
                                                      "written for X/LinkedIn"}}},
                            {"topic", {{"type", "string"},
                                       {"enum", funes::kTopics},
                                       {"description",
                                        "What the story is about: business (funding, "
                                        "acquisitions, revenue, layoffs, spending), policy "
                                        "(laws, regulators, governments, lawsuits, calls for "
                                        "rules), product (a model or tool released), safety "
                                        "(incidents, attacks, model behaviour), research, "
                                        "other."}}},
                            {"image_prompt", {{"type", "string"},
                                              {"description",
                                               "Two or three sentences describing "
                                               "a picture for this story, for a "
                                               "text-to-image model, as a photograph: a "
                                               "concrete visual metaphor (not a headline) "
                                               "with materials, lighting and framing. No "
                                               "real people, logos or text in the picture. "
                                               "The photorealistic, futuristic look is "
                                               "added for you."}}}
                        }},
                        {"required", json::array({"id", "emoji", "text", "topic", "image_prompt"})}
                    }}
                }},
                {"publication", {{"type", "string"},
                                 {"description", "Publication id — the same one you passed "
                                                 "to harvest_candidates (default: the "
                                                 "publication harvested last)"}}},
                {"date", {{"type", "string"},
                          {"description", "Issue date YYYY-MM-DD (default: the newest pool)"}}},
                {"send", {{"type", "boolean"},
                          {"description", "Send the mail (default true). false renders and "
                                          "checks only."}}},
                {"dry_run", {{"type", "boolean"},
                             {"description", "Go through the send without delivering "
                                             "(default false)"}}}
            }},
            {"required", json::array({"items"})}
        },
        [workspace_dir, publishing_dir, publications_dir](const json& args,
                                                           const ToolContext& ctx) {
            return funes::issue::publish_issue_handler(workspace_dir, publishing_dir,
                                                       publications_dir, args, ctx);
        }
    });
}
