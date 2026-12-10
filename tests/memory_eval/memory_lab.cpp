// =============================================================================
// tests/memory_eval/memory_lab.cpp — what recall hands the model, and what the
// model does with it
// =============================================================================
// memory_eval scores the top k against labels. This is the bench for asking
// *why*: it prints every candidate recall would rank (with the raw cosine
// beside the weighted score), and it can put a question to a real model under
// different memory conditions — none, today's top k, only the right memories,
// a similarity floor — so the answers can be compared side by side.
//
//   memory_lab retrieve (--fixture F | --db COPY [--user N]) --queries Q
//                       --embed-url U [--agent A] [--depth 12]
//   memory_lab answer   (same) --queries Q --embed-url U --llm-url L
//                       --prompt-file P --conditions none,top6,oracle,thr0.6_6
//                       [--date YYYY-MM-DD] [--prefix | --query-prefix S --doc-prefix S]
//
// --db is copied to a temporary file first; the original is never opened.
// Output is JSON lines on stdout, one per query (retrieve) or per query and
// condition (answer). Nothing here is a pass/fail test.
//
// Conditions:
//   none        no memory section
//   topK        what the agent does today with FUNES_MEMORY_RECALL_K=K
//   oracle      only the query's `relevant` memories (fixture mode)
//   thrT_K      top K, keeping only memories whose raw cosine is >= T
//   ctx…        prefix: the recall query is the last exchange of `history`
//               plus the message, instead of the message alone

#include "json.hpp"
#include "llm_client.h"
#include "memory.h"
#include "memory_prompt.h"
#include "memory_provenance.h"
#include "tool_budget.h"
#include "sqlite3.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Args {
    std::string mode, fixture, db, queries, embed_url, llm_url, prompt_file, date;
    std::string agent = "funes";
    std::string conditions = "none,top6";
    int64_t user = 1;
    int depth = 12;
    int max_tokens = 8192;
    bool prefix = false;
    std::string query_prefix, doc_prefix;
};

struct Condition {
    std::string name;
    bool ctx = false, oracle = false;
    int k = 0;
    double floor = -1.0;
};

Condition parse_condition(std::string s) {
    Condition c;
    c.name = s;
    if (s.rfind("ctx", 0) == 0) { c.ctx = true; s = s.substr(3); }
    if (s == "none") return c;
    if (s == "oracle") { c.oracle = true; return c; }
    if (s.rfind("top", 0) == 0) { c.k = std::atoi(s.c_str() + 3); return c; }
    if (s.rfind("thr", 0) == 0) {
        const auto us = s.find('_');
        c.floor = std::atof(s.substr(3, us - 3).c_str());
        c.k = us == std::string::npos ? 6 : std::atoi(s.c_str() + us + 1);
        return c;
    }
    throw std::runtime_error("unknown condition " + s);
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const auto comma = s.find(',', start);
        const std::string part = s.substr(start, comma - start);
        if (!part.empty()) out.push_back(part);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// Load a fixture pool into db_path through MemoryStore::remember, then give
// each memory the created_at the fixture names (the date shows in the prompt,
// and staleness is partly a matter of dates).
void load_fixture(const json& fixture, const std::string& db_path, EmbeddingClient* embedder,
                  const std::string& doc_prefix,
                  int64_t user, const std::string& agent, std::map<std::string, int64_t>& ids) {
    std::vector<std::pair<int64_t, std::string>> dates;
    {
        MemoryStore memory(db_path, embedder);
        memory.set_embedding_prefixes("", doc_prefix);
        for (const auto& m : fixture["memories"]) {
            funes::Provenance prov;
            prov.origin  = m.value("tainted_by", "fixture");
            prov.tainted = m.contains("tainted_by");
            const int64_t id = memory.remember(user, m.value("agent", agent), m["text"],
                                               m.value("source", "extracted"), prov);
            ids[m["key"]] = id;
            if (m.contains("date")) dates.emplace_back(id, m["date"].get<std::string>() + " 12:00:00");
        }
    }
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) throw std::runtime_error("reopen failed");
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(db, "UPDATE memories SET created_at = ? WHERE id = ?", -1, &st, nullptr);
    for (const auto& [id, date] : dates) {
        sqlite3_reset(st);
        sqlite3_bind_text(st, 1, date.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
}

// The score is the cosine since 7.26 (no source weights); kept as a name so
// the report's "raw" column means the same thing across versions.
double raw_similarity(const MemoryStore::Memory& m) { return m.score; }

std::string recall_query(const json& q, bool ctx) {
    std::string text = q["q"];
    if (!ctx || !q.contains("history") || q["history"].empty()) return text;
    // The last exchange: the assistant's turn and the user turn before it.
    const auto& h = q["history"];
    std::string prefix;
    for (size_t i = h.size() >= 2 ? h.size() - 2 : 0; i < h.size(); ++i)
        prefix += h[i]["content"].get<std::string>() + "\n";
    return prefix + text;
}

} // namespace

int main(int argc, char** argv) {
    Args a;
    if (argc < 2) { std::cerr << "usage: memory_lab retrieve|answer ...\n"; return 2; }
    a.mode = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if      (arg == "--fixture")     a.fixture = next();
        else if (arg == "--db")          a.db = next();
        else if (arg == "--user")        a.user = std::atoll(next().c_str());
        else if (arg == "--agent")       a.agent = next();
        else if (arg == "--queries")     a.queries = next();
        else if (arg == "--embed-url")   a.embed_url = next();
        else if (arg == "--llm-url")     a.llm_url = next();
        else if (arg == "--prompt-file") a.prompt_file = next();
        else if (arg == "--conditions")  a.conditions = next();
        else if (arg == "--depth")       a.depth = std::atoi(next().c_str());
        else if (arg == "--date")        a.date = next();
        else if (arg == "--max-tokens")  a.max_tokens = std::atoi(next().c_str());
        else if (arg == "--prefix")      { a.prefix = true; a.query_prefix = "search_query: "; a.doc_prefix = "search_document: "; }
        else if (arg == "--query-prefix") { a.prefix = true; a.query_prefix = next(); }
        else if (arg == "--doc-prefix")   { a.prefix = true; a.doc_prefix = next(); }
        else { std::cerr << "memory_lab: unknown argument " << arg << "\n"; return 2; }
    }
    if ((a.mode != "retrieve" && a.mode != "answer") || a.queries.empty()
        || (a.fixture.empty() == a.db.empty()) || a.embed_url.empty()
        || (a.mode == "answer" && (a.llm_url.empty() || a.prompt_file.empty()))) {
        std::cerr << "memory_lab: missing or conflicting arguments (see the header)\n";
        return 2;
    }

    const json queries = json::parse(std::ifstream(a.queries))["queries"];
    const fs::path tmp = fs::temp_directory_path() / ("funes_memory_lab_" + std::to_string(getpid()) + ".db");
    fs::remove(tmp);
    EmbeddingClient embedder(a.embed_url, "", "default");

    std::map<std::string, int64_t> ids;     // fixture key → id
    std::map<int64_t, std::string> keys;
    if (!a.fixture.empty()) {
        load_fixture(json::parse(std::ifstream(a.fixture)), tmp.string(), &embedder, a.doc_prefix,
                     a.user, a.agent, ids);
    } else {
        fs::copy_file(a.db, tmp);
    }
    if (a.prefix && a.fixture.empty()) {
        // A copied database keeps the vectors its own model made.
        std::cerr << "memory_lab: prefixes need --fixture\n";
        return 2;
    }
    for (const auto& [k, id] : ids) keys[id] = k;
    auto label = [&](int64_t id) {
        auto it = keys.find(id);
        return it == keys.end() ? std::to_string(id) : it->second;
    };
    auto hit_json = [&](const MemoryStore::Memory& m) {
        return json{{"key", label(m.id)}, {"source", m.source}, {"score", m.score},
                    {"raw", raw_similarity(m)}, {"date", m.created_at.substr(0, 10)},
                    {"text", m.presented().substr(0, 200)}};
    };

    int rc = 0;
    try {
        MemoryStore memory(tmp.string(), &embedder);
        memory.set_embedding_prefixes(a.query_prefix, a.doc_prefix);
        if (a.mode == "retrieve") {
            for (const auto& q : queries) {
                json hits = json::array(), ctx_hits = json::array();
                for (const auto& m : memory.recall(a.user, a.agent, q["q"], a.depth, false))
                    hits.push_back(hit_json(m));
                if (q.contains("history"))
                    for (const auto& m : memory.recall(a.user, a.agent, recall_query(q, true), a.depth, false))
                        ctx_hits.push_back(hit_json(m));
                json row = q;
                row["hits"] = hits;
                if (!ctx_hits.empty()) row["ctx_hits"] = ctx_hits;
                std::cout << row.dump() << "\n" << std::flush;
            }
        } else {
            std::ifstream pf(a.prompt_file);
            const std::string persona((std::istreambuf_iterator<char>(pf)), {});
            LLMClient llm(a.llm_url, "", "default", "openai");
            llm.set_max_tokens(a.max_tokens);   // the agent gives context_limit / 4; a thinking model spends it
            std::vector<Condition> conds;
            for (const auto& c : split(a.conditions)) conds.push_back(parse_condition(c));

            for (const auto& q : queries) {
                for (const auto& c : conds) {
                    std::vector<MemoryStore::Memory> shown;
                    if (c.oracle) {
                        std::set<int64_t> want;
                        for (const auto& r : q.value("relevant", json::array()))
                            if (ids.count(r.get<std::string>())) want.insert(ids[r.get<std::string>()]);
                        for (const auto& m : memory.list(a.user, a.agent, 100000))
                            if (want.count(m.id)) shown.push_back(m);
                    } else if (c.k > 0) {
                        for (const auto& m : memory.recall(a.user, a.agent, recall_query(q, c.ctx), c.k, false))
                            if (c.floor < 0 || raw_similarity(m) >= c.floor) shown.push_back(m);
                    }
                    std::string sys = persona;
                    if (!a.date.empty()) {
                        std::tm day{};
                        strptime(a.date.c_str(), "%Y-%m-%d", &day);
                        std::mktime(&day);   // fills in the weekday
                        sys += funes::today_section(day);
                    }
                    sys += funes::memory_prompt_section(funes::memory_list_text(shown));

                    std::vector<ChatMessage> msgs;
                    ChatMessage s; s.role = "system"; s.content = sys; msgs.push_back(s);
                    for (const auto& h : q.value("history", json::array())) {
                        ChatMessage m; m.role = h["role"]; m.content = h["content"]; msgs.push_back(m);
                    }
                    ChatMessage u; u.role = "user"; u.content = q["q"]; msgs.push_back(u);

                    json row = {{"id", q.value("id", "")}, {"q", q["q"]}, {"cond", c.name}};
                    json shown_keys = json::array();
                    for (const auto& m : shown) shown_keys.push_back(label(m.id));
                    row["shown"] = shown_keys;
                    // The recall tool funes has, same schema and output as
                    // tools/memory_tools.cpp, answered from this pool and this
                    // condition's embedder; any other tool is recorded and
                    // refused. Without it a model that wants to search its
                    // memory returns a tool call and no text.
                    const json tools = json::array({{
                        {"type", "function"},
                        {"function", {
                            {"name", "recall"},
                            {"description", "Search persistent memory for facts related to a query. "
                                            "Returns the most relevant memories with their dates."},
                            {"parameters", {{"type", "object"},
                                {"properties", {{"query", {{"type", "string"}, {"description", "What to search for"}}},
                                                {"k", {{"type", "integer"},
                                                       {"description", "How many memories to return (default 5, max 20)"}}}}},
                                {"required", json::array({"query"})}}}}}}});
                    json calls = json::array();
                    try {
                        for (int round = 0; round < 4; ++round) {
                            // The last round is the agent loop's last step:
                            // tools withheld with tool_choice "none" and the
                            // same notice, so a call written as text there is
                            // discarded as in production, not rescued. Until
                            // 7.27 this round just sent no tools, and its
                            // rescued text calls (59 of ~320) looked like a
                            // production fault that production does not have.
                            const bool last = round == 3;
                            llm.set_tool_choice(last ? "none" : "auto");
                            std::vector<ChatMessage> sent = msgs;
                            if (last) {
                                ChatMessage n; n.role = "user"; n.content = funes::withheld_notice();
                                sent.push_back(n);
                            }
                            const auto resp = llm.complete(sent, tools);
                            if (resp.tool_calls.empty()) { row["answer"] = resp.content; break; }
                            ChatMessage asst; asst.role = "assistant"; asst.content = resp.content;
                            asst.tool_calls = json::array();
                            for (const auto& tc : resp.tool_calls)
                                asst.tool_calls.push_back({{"id", tc.id}, {"type", "function"},
                                    {"function", {{"name", tc.name}, {"arguments", tc.arguments.dump()}}}});
                            msgs.push_back(asst);
                            for (const auto& tc : resp.tool_calls) {
                                std::string out = "Tool " + tc.name + " is not available.";
                                json got = json::array();
                                if (tc.name == "recall" && tc.arguments.contains("query")
                                    && tc.arguments["query"].is_string()) {
                                    int k = tc.arguments.value("k", 5);
                                    k = std::max(1, std::min(20, k));
                                    out.clear();
                                    for (const auto& m : memory.recall(a.user, a.agent,
                                             tc.arguments["query"].get<std::string>(), k, false)) {
                                        if (!out.empty()) out += "\n";
                                        out += "- [" + m.created_at + "] " + m.presented();
                                        got.push_back(label(m.id));
                                    }
                                    if (out.empty()) out = "No memories found for: " + tc.arguments["query"].get<std::string>();
                                }
                                calls.push_back({{"name", tc.name}, {"args", tc.arguments}, {"got", got}});
                                ChatMessage t; t.role = "tool"; t.tool_call_id = tc.id; t.name = tc.name;
                                t.content = out;
                                msgs.push_back(t);
                            }
                        }
                    } catch (const std::exception& e) {
                        row["error"] = e.what();
                    }
                    row["tool_calls"] = calls;
                    std::cout << row.dump() << "\n" << std::flush;
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "memory_lab: " << e.what() << "\n";
        rc = 1;
    }
    fs::remove(tmp);
    fs::remove(tmp.string() + "-wal");
    fs::remove(tmp.string() + "-shm");
    return rc;
}
