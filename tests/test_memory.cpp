// =============================================================================
// tests/test_memory.cpp — MemoryStore unit tests
// =============================================================================
// Covers: keyword-only mode (no embedder), semantic mode (fake deterministic
// embedder), dedup, forget, turns, backfill.

#include "memory.h"
#include "memory_provenance.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

// The user every fixture below acts as. Multi-user isolation gets its
// own explicit two-user tests; everything else just needs an owner.
static constexpr int64_t U1 = 1;

// Deterministic fake embedder: normalized letter histogram (26 dims).
// Texts sharing words get high cosine similarity; identical text → 1.0.
class FakeEmbedder : public EmbeddingClient {
public:
    FakeEmbedder() : EmbeddingClient("http://unused:1", "", "fake") {}
    bool fail = false;

    std::vector<float> embed(const std::string& text) override {
        if (fail) throw std::runtime_error("fake embedder down");
        std::vector<float> v(26, 0.0f);
        for (char c : text) {
            if (c >= 'a' && c <= 'z') v[c - 'a'] += 1.0f;
            if (c >= 'A' && c <= 'Z') v[c - 'A'] += 1.0f;
        }
        float norm = 0;
        for (float x : v) norm += x * x;
        norm = std::sqrt(norm);
        if (norm > 0) for (float& x : v) x /= norm;
        else v[0] = 1.0f;
        return v;
    }
};

static std::string temp_db(const char* name) {
    fs::path p = fs::temp_directory_path() / (std::string("funes_test_") + name + ".db");
    fs::remove(p);
    fs::remove(fs::path(p.string() + "-wal"));
    fs::remove(fs::path(p.string() + "-shm"));
    return p.string();
}

int test_keyword_only() {
    MemoryStore store(temp_db("kw"), nullptr);
    CHECK(!store.semantic_available());

    int64_t id1 = store.remember(U1, "funes", "The user's favorite color is blue", "user");
    int64_t id2 = store.remember(U1, "funes", "The user lives in Buenos Aires", "auto");
    CHECK(id1 > 0 && id2 > 0 && id1 != id2);

    // Dedup: same (agent, text) returns the same id.
    CHECK(store.remember(U1, "funes", "The user's favorite color is blue", "user") == id1);
    CHECK(store.count(U1, "funes") == 2);
    CHECK(store.count(U1) == 2);

    // Keyword recall.
    auto r = store.recall(U1, "funes", "favorite color", 5);
    CHECK(r.size() == 1);
    CHECK(r[0].id == id1);
    CHECK(r[0].source == "user");

    // Agent scoping.
    store.remember(U1, "other", "Something about color theory", "user");
    CHECK(store.recall(U1, "funes", "color", 5).size() == 1);
    CHECK(store.recall(U1, "", "color", 5).size() == 2);

    // LIKE wildcards in the query must not act as wildcards.
    CHECK(store.recall(U1, "funes", "%", 5).empty());

    // list is newest-first.
    auto all = store.list(U1, "funes");
    CHECK(all.size() == 2);
    CHECK(all[0].id == id2);

    // forget.
    CHECK(store.forget(U1, id1));
    CHECK(!store.forget(U1, id1));
    CHECK(store.count(U1, "funes") == 1);
    return 0;
}

int test_semantic() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("sem"), &emb);

    store.remember(U1, "funes", "zzzz qqqq jjjj", "user");                  // letter-distant
    int64_t id = store.remember(U1, "funes", "the cat sat on the mat", "user");

    auto r = store.recall(U1, "funes", "the cat sat on the mat", 2);
    CHECK(!r.empty());
    CHECK(r[0].id == id);            // exact text ranks first
    CHECK(r[0].score > 0.99);        // cosine similarity ≈ 1

    // Embedder failure mid-flight → keyword fallback, no crash.
    emb.fail = true;
    auto r2 = store.recall(U1, "funes", "cat", 5);
    CHECK(!r2.empty());
    CHECK(!store.semantic_available());

    // Memory stored while the embedder is down has no vector...
    int64_t id3 = store.remember(U1, "funes", "dogs bark loudly", "user");
    CHECK(id3 > 0);

    // ...until backfill runs after the embedder recovers.
    emb.fail = false;
    CHECK(store.backfill_embeddings() >= 1);
    auto r3 = store.recall(U1, "funes", "dogs bark loudly", 1);
    CHECK(!r3.empty());
    CHECK(r3[0].id == id3);
    return 0;
}

// 7.26: the score is the cosine similarity and nothing else. Until 7.x a
// "tool"/"user" memory was multiplied by 1.3, which on yoda's pool pushed
// relevant memories out of the window in favour of long, loosely related
// taught notes (tests/memory_eval/memory_lab: recall@6 0.55 weighted, 0.77
// unweighted). A memory closer to the question ranks first, whatever its
// source. FakeEmbedder is a bag-of-letters histogram: same letters in a
// different order embed identically, which gives an exact tie on demand.
int test_similarity_alone_ranks() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("simrank"), &emb);

    const int64_t id_auto = store.remember(U1, "funes", "the cat sat on the mat", "auto");
    const int64_t id_tool = store.remember(U1, "funes", "zebras run in the zoo", "tool");

    auto r = store.recall(U1, "funes", "the cat sat on the mat", 2);
    CHECK(r.size() == 2);
    CHECK(r[0].id == id_auto);            // closer wins, though it is a log
    CHECK(r[1].id == id_tool);
    CHECK(r[0].score <= 1.0 + 1e-6);      // a cosine, not a weighted product

    // An exact tie stays a tie: no source moves a score.
    MemoryStore tie(temp_db("simtie"), &emb);
    tie.remember(U1, "funes", "the cat sat on the mat", "auto");
    tie.remember(U1, "funes", "mat the cat on sat the", "user");
    auto t = tie.recall(U1, "funes", "the cat sat on the mat", 2);
    CHECK(t.size() == 2);
    CHECK(std::abs(t[0].score - t[1].score) < 1e-6);
    return 0;
}

// Embedding models trained for retrieval (nomic, Qwen3-Embedding, e5) expect
// the question and the stored text to be marked differently. The store adds
// the configured prefix: the query one to what recall searches with, the
// document one to everything it stores a vector for.
class RecordingEmbedder : public FakeEmbedder {
public:
    std::vector<std::string> seen;
    std::vector<float> embed(const std::string& text) override {
        seen.push_back(text);
        return FakeEmbedder::embed(text);
    }
};

int test_embedding_prefixes() {
    RecordingEmbedder emb;
    MemoryStore store(temp_db("prefixes"), &emb);
    store.set_embedding_prefixes("Query: ", "");
    store.remember(U1, "funes", "the cat sat on the mat", "user");
    CHECK(std::find(emb.seen.begin(), emb.seen.end(), "the cat sat on the mat") != emb.seen.end());
    emb.seen.clear();
    store.recall(U1, "funes", "where is the cat", 2);
    CHECK(std::find(emb.seen.begin(), emb.seen.end(), "Query: where is the cat") != emb.seen.end());

    MemoryStore both(temp_db("prefixes2"), &emb);
    both.set_embedding_prefixes("search_query: ", "search_document: ");
    emb.seen.clear();
    both.remember(U1, "funes", "a dog in the park", "user");
    CHECK(std::find(emb.seen.begin(), emb.seen.end(), "search_document: a dog in the park") != emb.seen.end());
    return 0;
}

// A different embedding model makes every stored vector meaningless, even at
// the same dimension. The store keeps the vector of a fixed text (a canary);
// when the embedder no longer reproduces it, the index is dropped and the
// backfill re-embeds every memory. Before 7.26 only a change of *dimension*
// was noticed, and only at the first write — recall ran on keyword until then.
class PermutedEmbedder : public FakeEmbedder {
public:
    std::vector<float> embed(const std::string& text) override {
        auto v = FakeEmbedder::embed(text);
        std::rotate(v.begin(), v.begin() + 7, v.end());   // same dimension, other space
        return v;
    }
};

int test_embedder_change_rebuilds_index() {
    const std::string db = temp_db("canary");
    FakeEmbedder a;
    {
        MemoryStore store(db, &a);
        CHECK(store.sync_embedding_model() == MemoryStore::EmbedSync::Same);   // first sight: recorded
        store.remember(U1, "funes", "the cat sat on the mat", "user");
        store.remember(U1, "funes", "zebras run in the zoo", "user");
        store.remember(U1, "funes", "a dog in the park", "user");
    }
    {
        MemoryStore same(db, &a);
        CHECK(same.sync_embedding_model() == MemoryStore::EmbedSync::Same);    // same model: keep the index
        CHECK(same.count_missing_vectors() == 0);
    }
    PermutedEmbedder b;
    {
        MemoryStore changed(db, &b);
        CHECK(changed.sync_embedding_model() == MemoryStore::EmbedSync::Rebuilt);
        CHECK(changed.count_missing_vectors() == 3);
        CHECK(changed.backfill_embeddings() == 3);
        auto r = changed.recall(U1, "funes", "zebras in a zoo", 1);
        CHECK(r.size() == 1 && r[0].text == "zebras run in the zoo");
        CHECK(changed.sync_embedding_model() == MemoryStore::EmbedSync::Same); // stable afterwards
    }
    // An embedder that is down decides nothing.
    FakeEmbedder down; down.fail = true;
    {
        MemoryStore store(db, &down);
        CHECK(store.sync_embedding_model() == MemoryStore::EmbedSync::Unchecked);
    }
    return 0;
}

// funes session-cleanup's lookup. A prefix, compared literally: '_' in
// "whatsapp_" is a LIKE wildcard and would take "whatsappX…" with it.
int test_sessions_with_prefix() {
    MemoryStore store(temp_db("prefix"), nullptr);
    store.append_turn(U1, "whatsapp_123", "funes", "user", "a real chat");
    store.append_turn(U1, "whatsappX9", "funes", "user", "not a match");
    store.append_turn(U1, "ask-1-2", "funes", "user", "q");
    store.append_turn(U1, "ask-1-2", "funes", "assistant", "a");
    store.append_turn(2, "ask-9-9", "funes", "user", "other account");

    auto w = store.sessions_with_prefix(U1, "whatsapp_");
    CHECK(w.size() == 1 && w[0].session == "whatsapp_123");
    auto a = store.sessions_with_prefix(U1, "ask-");
    CHECK(a.size() == 1 && a[0].turns == 2);
    CHECK(store.sessions_with_prefix(-1, "ask-").size() == 2);   // every account
    CHECK(store.sessions_with_prefix(-1, "").empty());           // never "all"
    return 0;
}

int test_turns() {
    MemoryStore store(temp_db("turns"), nullptr);

    store.append_turn(U1, "s1", "funes", "user", "hello");
    store.append_turn(U1, "s1", "funes", "assistant", "hi there");
    store.append_turn(U1, "s2", "funes", "user", "other session");

    auto turns = store.recent_turns(U1, "s1", 10);
    CHECK(turns.size() == 2);
    CHECK(turns[0].role == "user" && turns[0].content == "hello");
    CHECK(turns[1].role == "assistant");

    // Limit keeps the LAST n turns, in chronological order.
    store.append_turn(U1, "s1", "funes", "user", "second question");
    auto limited = store.recent_turns(U1, "s1", 2);
    CHECK(limited.size() == 2);
    CHECK(limited[1].content == "second question");
    return 0;
}

// 7.14: what the run that wrote a turn had read stays with the turn while it
// is in the window a later run loads, moves to the summary when the turn is
// folded into it, and is the owner's alone.
int test_turn_origins() {
    MemoryStore store(temp_db("turn_origins"), nullptr);
    store.append_turn(2, "s1", "funes", "user", "same session name, other account", "url:evil.example");
    store.append_turn(U1, "s1", "funes", "user", "read my mail", "tool:read_mail,url:example.com");
    store.append_turn(U1, "s1", "funes", "assistant", "you have one", "tool:read_mail,url:example.com");
    for (int i = 0; i < 4; ++i) store.append_turn(U1, "s1", "funes", i % 2 ? "assistant" : "user", "clean");

    auto o = store.history_origins(U1, "s1", 10, true);
    CHECK(o == std::set<std::string>({"tool:read_mail", "url:example.com"}));
    CHECK(store.history_origins(U1, "s1", 4, true).empty());      // out of the window
    CHECK(store.history_origins(U1, "s2", 10, true).empty());
    CHECK(store.history_origins(2, "s1", 10, true) == std::set<std::string>({"url:evil.example"}));

    // Folded into the summary: the window no longer holds it, the summary does.
    store.set_summary(U1, "s1", "funes", "they read mail");
    store.prune_turns(U1, "s1", 4);
    CHECK(store.recent_turns(U1, "s1", 10).size() == 4);
    CHECK(store.history_origins(U1, "s1", 10, true).count("url:example.com") == 1);
    CHECK(store.history_origins(U1, "s1", 10, false).empty());    // a run that does not load the summary
    return 0;
}

int test_list_sessions() {
    MemoryStore store(temp_db("sessions"), nullptr);

    // s1: two full exchanges, s2: one, created after s1 so it sorts first.
    store.append_turn(U1, "s1", "funes", "user", "what's the weather like");
    store.append_turn(U1, "s1", "funes", "assistant", "sunny");
    store.append_turn(U1, "s1", "funes", "user", "and tomorrow");
    store.append_turn(U1, "s1", "funes", "assistant", "rain");
    store.append_turn(U1, "s2", "operator", "user", "check disk space");
    store.append_turn(U1, "s2", "operator", "assistant", "42GB free");

    auto sessions = store.list_sessions(U1);
    CHECK(sessions.size() == 2);

    // Most recently active session first (s2, created after s1's turns).
    CHECK(sessions[0].session == "s2");
    CHECK(sessions[0].turn_count == 2);
    CHECK(sessions[0].preview == "check disk space");

    CHECK(sessions[1].session == "s1");
    CHECK(sessions[1].turn_count == 4);
    // Preview is the FIRST user turn, not the latest.
    CHECK(sessions[1].preview == "what's the weather like");

    // A long first message gets truncated with an ellipsis.
    store.append_turn(U1, "s3", "funes", "user", std::string(200, 'x'));
    store.append_turn(U1, "s3", "funes", "assistant", "ok");
    auto with_long = store.list_sessions(U1);
    auto it = std::find_if(with_long.begin(), with_long.end(),
                           [](const auto& s) { return s.session == "s3"; });
    CHECK(it != with_long.end());
    CHECK(it->preview.size() < 200);
    CHECK(it->preview.find("…") != std::string::npos);

    // limit is respected.
    CHECK(store.list_sessions(U1, 1).size() == 1);
    return 0;
}

// ── consolidation ─────────────────────────────────────────────────────────────

int test_recall_count() {
    MemoryStore store(temp_db("recall_count"), nullptr);
    int64_t id = store.remember(U1, "funes", "the user prefers dark roast coffee", "auto");

    CHECK(store.list(U1, "funes")[0].recall_count == 0);

    store.recall(U1, "funes", "coffee", 5);
    CHECK(store.list(U1, "funes")[0].recall_count == 1);
    store.recall(U1, "funes", "coffee", 5);
    CHECK(store.list(U1, "funes")[0].recall_count == 2);

    // Browsing (touch=false) is not a recall: it must not shield a memory
    // from the prune below.
    store.recall(U1, "funes", "coffee", 5, /*touch=*/false);
    CHECK(store.list(U1, "funes")[0].recall_count == 2);

    // A miss touches nothing.
    store.recall(U1, "funes", "nothing matches this", 5);
    CHECK(store.list(U1, "funes")[0].recall_count == 2);
    CHECK(id > 0);
    return 0;
}

int test_prune_respects_source_age_and_recall() {
    MemoryStore store(temp_db("prune"), nullptr);   // keyword-only: merge step skipped

    store.remember(U1, "funes", "explicitly remembered fact", "user");
    store.remember(U1, "funes", "auto captured and never used", "auto");
    store.remember(U1, "funes", "auto captured but recalled later", "auto");
    store.recall(U1, "funes", "recalled later", 5);     // → recall_count 1

    bool merge_called = false;
    auto merge = [&](const std::vector<std::string>&) {
        merge_called = true;
        return std::string("merged");
    };

    // Nothing is old enough yet.
    MemoryStore::ConsolidationOptions young;
    young.prune_after_days = 1;
    CHECK(store.consolidate(merge, young).pruned == 0);
    CHECK(store.count(U1, "funes") == 3);

    // Age floor removed: only the auto memory nobody ever recalled goes.
    MemoryStore::ConsolidationOptions now;
    now.prune_after_days = 0;
    auto report = store.consolidate(merge, now);
    CHECK(report.pruned == 1);
    CHECK(store.count(U1, "funes") == 2);

    auto left = store.list(U1, "funes");
    for (const auto& m : left)
        CHECK(m.text != "auto captured and never used");

    // Without an embedder there is nothing to cluster on, so the LLM is never
    // called — a keyword-only install still gets the prune, for free.
    CHECK(!merge_called);
    CHECK(report.clusters_seen == 0);

    // Negative = pruning off entirely.
    MemoryStore::ConsolidationOptions off;
    off.prune_after_days = -1;
    store.remember(U1, "funes", "another never-recalled auto memory", "auto");
    CHECK(store.consolidate(merge, off).pruned == 0);
    CHECK(store.count(U1, "funes") == 3);
    return 0;
}

int test_merge_near_duplicates() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("merge"), &emb);

    // Same letters → identical vector under FakeEmbedder → cosine 1.0. Two
    // rows saying the same thing in different words is exactly the case.
    store.remember(U1, "funes", "the cat sat on the mat", "auto");
    store.remember(U1, "funes", "the mat sat on the cat", "auto");
    store.remember(U1, "funes", "zzzz qqqq jjjj", "auto");   // distant, untouched

    MemoryStore::ConsolidationOptions opt;
    opt.prune_after_days = -1;   // isolate the merge step

    int calls = 0;
    size_t cluster_size = 0;
    auto report = store.consolidate([&](const std::vector<std::string>& texts) {
        ++calls;
        cluster_size = texts.size();
        return std::string("A cat and a mat sat on each other");
    }, opt);

    CHECK(calls == 1);
    CHECK(cluster_size == 2);
    CHECK(report.clusters_seen == 1);
    CHECK(report.merged == 2);
    CHECK(store.count(U1, "funes") == 2);           // 3 − 2 originals + 1 merged

    bool found = false;
    for (const auto& m : store.list(U1, "funes")) {
        if (m.text == "A cat and a mat sat on each other") {
            found = true;
            CHECK(m.source == "consolidated");
        }
    }
    CHECK(found);

    // The merged row is searchable, i.e. it got its own embedding.
    auto r = store.recall(U1, "funes", "A cat and a mat sat on each other", 1);
    CHECK(!r.empty());
    CHECK(r[0].source == "consolidated");
    return 0;
}

int test_merge_keep_all_and_failure() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("keepall"), &emb);

    store.remember(U1, "funes", "the cat sat on the mat", "auto");
    store.remember(U1, "funes", "the mat sat on the cat", "auto");

    MemoryStore::ConsolidationOptions opt;
    opt.prune_after_days = -1;

    // "KEEP ALL" means they only looked alike — nothing is touched.
    auto kept = store.consolidate(
        [](const std::vector<std::string>&) { return std::string("KEEP ALL"); }, opt);
    CHECK(kept.clusters_seen == 1);
    CHECK(kept.kept == 1);
    CHECK(kept.merged == 0);
    CHECK(store.count(U1, "funes") == 2);

    // A merge call that throws (LLM down mid-run) must leave the cluster
    // exactly as it was: no half-applied merge, no lost memory.
    auto failed = store.consolidate(
        [](const std::vector<std::string>&) -> std::string {
            throw std::runtime_error("LLM unavailable");
        }, opt);
    CHECK(failed.merged == 0);
    CHECK(store.count(U1, "funes") == 2);
    CHECK(store.recall(U1, "funes", "the cat sat on the mat", 1).size() == 1);

    // And the run after recovery still works — nothing was left claimed or
    // locked by the failure.
    auto ok = store.consolidate(
        [](const std::vector<std::string>&) { return std::string("cats and mats, together"); }, opt);
    CHECK(ok.merged == 2);
    CHECK(store.count(U1, "funes") == 1);
    return 0;
}

int test_consolidation_scoping() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("scope"), &emb);

    // Identical text under two agents is not a duplicate: the same sentence
    // means different things in two agents' histories.
    store.remember(U1, "funes", "the cat sat on the mat", "auto");
    store.remember(U1, "operator", "the mat sat on the cat", "auto");

    MemoryStore::ConsolidationOptions opt;
    opt.prune_after_days = -1;
    auto report = store.consolidate(
        [](const std::vector<std::string>&) { return std::string("merged across agents"); }, opt);
    CHECK(report.clusters_seen == 0);
    CHECK(store.count(U1) == 2);

    // max_clusters caps the LLM calls per run; the next run continues.
    store.remember(U1, "funes", "the mat sat on the cat", "auto");
    store.remember(U1, "funes", "alpha beta gamma", "auto");
    store.remember(U1, "funes", "gamma beta alpha", "auto");
    opt.max_clusters = 1;
    int calls = 0;
    store.consolidate([&](const std::vector<std::string>&) {
        ++calls;
        return std::string("merged " + std::to_string(calls));
    }, opt);
    CHECK(calls == 1);
    return 0;
}

// The backfill is capped per call, so ONE call is not "the backfill" — the
// caller has to drain it. That distinction was invisible until 4.0's migration
// dropped every vector at once and a restart came back with the first 256
// embedded and the rest on keyword-only recall. Also covers the ambiguity the
// drain loop in main.cpp has to resolve: a pass returning 0 means "nothing
// left" or "endpoint down", and only count_missing_vectors() tells them apart.
int test_backfill_drains() {
    const std::string db = temp_db("backfill_drain");
    FakeEmbedder emb;
    MemoryStore store(db, &emb);

    // Nothing stored yet, and nothing missing.
    CHECK(store.count_missing_vectors() == 0);

    // Store while the endpoint is down: rows land without vectors.
    emb.fail = true;
    const int kTotal = 5;
    for (int i = 0; i < kTotal; ++i)
        CHECK(store.remember(U1, "funes", "memory number " + std::to_string(i), "user") > 0);
    CHECK(store.count_missing_vectors() == kTotal);

    // Still down: a pass writes nothing, but the work is emphatically not
    // done. This is the pair of facts the startup loop branches on.
    CHECK(store.backfill_embeddings() == 0);
    CHECK(store.count_missing_vectors() == kTotal);

    // Endpoint back. A capped pass takes its cap and no more — the bug.
    emb.fail = false;
    CHECK(store.backfill_embeddings(2) == 2);
    CHECK(store.count_missing_vectors() == kTotal - 2);

    // Draining is what finishes it, and the drain terminates.
    int passes = 0;
    while (store.backfill_embeddings(2) > 0)
        CHECK(++passes < 10);
    CHECK(store.count_missing_vectors() == 0);

    // A drained store keeps returning 0 rather than looping forever.
    CHECK(store.backfill_embeddings() == 0);
    return 0;
}

// Scheduled runs are kept but hidden, and the memories they used to write are
// removable. Two separate behaviours, one origin: before Persist::TurnsOnly a
// cron firing persisted exactly like a person's conversation, so its two-turn
// transcripts filled the conversation list and its auto-memories — phrased
// `User said: "<the job's task>"` — were recalled into real conversations as
// things the person had said.
int test_cron_sessions_and_cleanup() {
    const std::string db = temp_db("cron_cleanup");
    FakeEmbedder emb;
    MemoryStore store(db, &emb);

    const int64_t U2 = 2;
    const std::string preamble = MemoryStore::CRON_TASK_PREAMBLE;
    const std::string cron_session = std::string(MemoryStore::CRON_SESSION_PREFIX) + "7-1756000000";

    // A real conversation, and a scheduled run, for two different accounts.
    store.append_turn(U1, "morning-chat", "funes", "user", "what is on today");
    store.append_turn(U1, "morning-chat", "funes", "assistant", "two meetings");
    store.append_turn(U1, cron_session, "funes", "user", preamble + "\n\nsend the reminder");
    store.append_turn(U1, cron_session, "funes", "assistant", "reminder sent");
    store.append_turn(U2, cron_session, "funes", "user", preamble + "\n\nother account's job");
    store.append_turn(U2, cron_session, "funes", "assistant", "done");

    // Hidden by default, reachable on request. Both halves matter: hiding a
    // record with an unguessable name and no way to list it is losing it.
    auto listed = store.list_sessions(U1, 50);
    CHECK(listed.size() == 1);
    CHECK(listed[0].session == "morning-chat");
    auto listed_all = store.list_sessions(U1, 50, /*include_cron=*/true);
    CHECK(listed_all.size() == 2);

    // The exclusion belongs inside the grouping, not after the LIMIT: with a
    // limit of 1 and the scheduled run being the newest session, filtering
    // afterwards would return an empty page rather than the real conversation.
    auto limited = store.list_sessions(U1, 1);
    CHECK(limited.size() == 1);
    CHECK(limited[0].session == "morning-chat");

    // Three memories that all mention the preamble, of which exactly one is
    // the transcript-echo this removes.
    const int64_t echo = store.remember(
        U1, "funes", "User said: \"" + preamble + "\n\nsend the reminder\" — I replied: \"sent\"", "auto");
    const int64_t ordinary = store.remember(
        U1, "funes", "User said: \"what is on today\" — I replied: \"two meetings\"", "auto");
    // Deliberately taught, and deliberately about the job. source='user' is
    // the guard: a fact a scheduled run chose to store is not an echo.
    const int64_t taught = store.remember(
        U1, "funes", "User said: \"" + preamble + "\" is the job preamble", "user");
    const int64_t other_user_echo = store.remember(
        U2, "funes", "User said: \"" + preamble + "\n\nother account's job\" — I replied: \"ok\"", "auto");
    CHECK(echo > 0 && ordinary > 0 && taught > 0 && other_user_echo > 0);

    // Dry run: reports, deletes nothing. The default, because there is no undo.
    MemoryStore::CronCleanupOptions opt;
    CHECK(opt.dry_run);
    CHECK(!opt.drop_sessions);
    auto report = store.cleanup_cron_history(opt);
    CHECK(report.memories == 2);   // both accounts' echoes
    CHECK(report.sessions == 2);   // one per account, same session name
    CHECK(report.turns == 4);
    CHECK(store.count(U1) == 3);
    CHECK(store.list_sessions(U1, 50, true).size() == 2);

    // Scoped to one account, the way a per-user cleanup would run.
    opt.user_id = U1;
    report = store.cleanup_cron_history(opt);
    CHECK(report.memories == 1);
    CHECK(report.sessions == 1);

    // Apply, still keeping the transcripts.
    opt.dry_run = false;
    report = store.cleanup_cron_history(opt);
    CHECK(report.memories == 1);
    CHECK(store.count(U1) == 2);                        // echo gone
    CHECK(store.count(U2) == 1);                        // the other account untouched
    CHECK(store.list_sessions(U1, 50, true).size() == 2);   // transcript kept

    // The surviving two are the ordinary auto-memory and the taught one — the
    // point being that "mentions the preamble" alone was never the test.
    bool saw_ordinary = false, saw_taught = false;
    for (const auto& m : store.list(U1, "", 50)) {
        if (m.id == ordinary) saw_ordinary = true;
        if (m.id == taught)   saw_taught = true;
        CHECK(m.id != echo);
    }
    CHECK(saw_ordinary && saw_taught);

    // Deleting through forget() rather than raw SQL is what keeps the vec0
    // index consistent: an orphaned vector would leave nothing missing here
    // while pointing at a row that no longer exists.
    CHECK(store.count_missing_vectors() == 0);
    auto still_recalls = store.recall(U1, "funes", "what is on today", 3);
    CHECK(!still_recalls.empty());

    // Now the transcripts, opted into explicitly.
    opt.drop_sessions = true;
    report = store.cleanup_cron_history(opt);
    CHECK(report.sessions == 1);
    CHECK(report.memories == 0);                            // already gone
    auto after = store.list_sessions(U1, 50, true);
    CHECK(after.size() == 1);
    CHECK(after[0].session == "morning-chat");              // the real one survives
    CHECK(store.list_sessions(U2, 50, true).size() == 1);   // other account still has its own

    return 0;
}

// 7.32.2: saying again a fact that was retired brings it back. Before, the
// INSERT OR IGNORE found the retired row and returned its id — the person
// said "Madrid" and recall kept answering "Lisbon".
static MemoryStore::Memory row_of(MemoryStore& store, int64_t user, int64_t id) {
    for (const auto& m : store.list(user, "", 100)) if (m.id == id) return m;
    return {};
}

int test_restating_a_retired_fact_revives_it() {
    FakeEmbedder emb;
    MemoryStore store(temp_db("restate"), &emb);
    const int64_t U = 1;
    funes::Provenance email{"email", true};

    const int64_t madrid = store.remember(U, "funes", "I live in Madrid", "user");
    const int64_t lisbon = store.remember(U, "funes", "I live in Lisbon", "user");
    CHECK(store.supersede(U, madrid, lisbon));
    CHECK(row_of(store, U, madrid).superseded_by == lisbon);

    // A page saying Madrid does not overrule what the person said last.
    CHECK(store.remember(U, "funes", "I live in Madrid", "user", email) == madrid);
    CHECK(row_of(store, U, madrid).superseded_by == lisbon);
    CHECK(row_of(store, U, lisbon).superseded_by == 0);

    // The person saying it does: Madrid is live and Lisbon is what it replaced.
    CHECK(store.remember(U, "funes", "I live in Madrid", "user") == madrid);
    CHECK(row_of(store, U, madrid).superseded_by == 0);
    CHECK(row_of(store, U, lisbon).superseded_by == madrid);
    auto hits = store.recall(U, "funes", "I live in", 5);
    CHECK(!hits.empty());
    for (const auto& m : hits) CHECK(m.id != lisbon);
    CHECK(std::any_of(hits.begin(), hits.end(), [&](const auto& m) { return m.id == madrid; }));

    // An extracted fact does not bring back a taught one a taught one retired.
    const int64_t porto = store.remember(U, "funes", "I live in Porto", "user");
    CHECK(store.supersede(U, madrid, porto));
    CHECK(store.remember(U, "funes", "I live in Madrid", "extracted") == madrid);
    CHECK(row_of(store, U, madrid).superseded_by == porto);

    // Archived (uncited, or a handled log): stated again, it is back.
    const int64_t cat = store.remember(U, "funes", "the cat is called Miso", "extracted");
    CHECK(store.archive(U, cat));
    CHECK(row_of(store, U, cat).archived);
    CHECK(store.remember(U, "funes", "the cat is called Miso", "extracted") == cat);
    CHECK(!row_of(store, U, cat).archived);

    // A tainted row brought back by the person is the person's now.
    const int64_t dog = store.remember(U, "funes", "the dog is called Tofu", "extracted", email);
    CHECK(store.archive(U, dog));
    CHECK(store.remember(U, "funes", "the dog is called Tofu", "user") == dog);
    const auto d = row_of(store, U, dog);
    CHECK(!d.archived && !d.tainted && d.source == "user");

    // A tainted restatement does not revive an untainted row.
    const int64_t fish = store.remember(U, "funes", "the fish is called Koi", "extracted");
    CHECK(store.archive(U, fish));
    CHECK(store.remember(U, "funes", "the fish is called Koi", "extracted", email) == fish);
    CHECK(row_of(store, U, fish).archived);
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_keyword_only();
    rc |= test_restating_a_retired_fact_revives_it();
    rc |= test_semantic();
    rc |= test_similarity_alone_ranks();
    rc |= test_embedding_prefixes();
    rc |= test_embedder_change_rebuilds_index();
    rc |= test_turns();
    rc |= test_turn_origins();
    rc |= test_list_sessions();
    rc |= test_recall_count();
    rc |= test_prune_respects_source_age_and_recall();
    rc |= test_merge_near_duplicates();
    rc |= test_merge_keep_all_and_failure();
    rc |= test_consolidation_scoping();
    rc |= test_backfill_drains();
    rc |= test_cron_sessions_and_cleanup();
    rc |= test_sessions_with_prefix();
    if (rc == 0) std::cout << "test_memory: all tests passed\n";
    return rc;
}
