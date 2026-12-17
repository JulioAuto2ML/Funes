// =============================================================================
// src/core/memory.h — Funes memory engine (SQLite + sqlite-vec)
// =============================================================================
//
// One SQLite file holds everything Funes knows:
//   memories      — long-term facts, one row each, with source and timestamp
//   vec_memories  — sqlite-vec virtual table with one embedding per memory
//   turns         — conversation history per session (short-term memory)
//   tool_results  — large tool outputs kept out of the transcript, by session
//   cron_jobs     — scheduled recurring jobs (see core/cron_schedule.h)
//   meta          — key/value store (embedding dimension, schema version)
//
// Degrades gracefully: with no embedding endpoint (or while it is down),
// remember() stores text without a vector and recall() falls back to keyword
// search. backfill_embeddings() fills in missing vectors once the endpoint
// is available again.
//
// Thread-safe: one connection guarded by a mutex (personal-assistant scale).
//
// Multi-user (4.0): every row belongs to a user, and every method takes the
// user_id it operates as. Isolation is enforced in the SQL — a `WHERE user_id
// = ?` on each query — rather than at the API layer, so a handler that forgets
// to check still cannot read across accounts. There is deliberately no default
// value for the parameter: a default would make "forgot to pass it" silently
// attribute data to somebody instead of failing to compile.
// =============================================================================

#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "llm_client.h"   // EmbeddingClient, ChatMessage
#include "memory_provenance.h"

struct sqlite3;

class MemoryStore {
public:
    // Every existing row is attributed to this id by the 4.0 migration, and
    // it is the account the single-user install becomes. Also what background
    // work with no user of its own (the startup result sweep) runs as.
    static constexpr int64_t ADMIN_USER_ID = 1;

    struct Memory {
        int64_t     id = 0;
        int64_t     user_id = 0;
        std::string agent;
        std::string text;
        std::string source;      // "user" | "auto" | "tool" | "consolidated"
        std::string created_at;  // UTC "YYYY-MM-DD HH:MM:SS"
        // Ranking score: the cosine similarity to the query when recalled
        // semantically, and nothing else (7.26 — source weights inverted
        // relevance, see recall_semantic). 1.0 for every keyword hit; lower
        // for a memory reached through a link or a term match.
        double      score = 0.0;
        int64_t     recall_count = 0;  // times this memory has been recalled
        // Where it came from and whether the writing run had read third-party
        // content first (memory_provenance.h). Tainted memories rank at 1.0
        // whatever their source and anchor no link expansion.
        std::string origin;
        bool        tainted = false;
        // Retired from recall but kept (7.2): the memory that replaced this
        // one (0 = none), and whether its facts were extracted (phase 6).
        // Only list() fills these; recall never returns a retired memory.
        int64_t     superseded_by = 0;
        bool        archived = false;
        int64_t     cited_count = 0;   // replies that drew on it (citation.h); list() only

        // The text as the model and the person should read it: a tainted
        // memory is shown as its source's claim ("per <origin>: …"). Added
        // here rather than stored, so the vector, the FTS index and the
        // duplicate check all see the claim itself — a stored prefix moved
        // the embedding enough to bury the memory for the questions it
        // answers (tests/memory_eval).
        std::string presented() const {
            return tainted ? funes::attributed(text, origin) : text;
        }
    };

    // embedder may be null — memory then works in keyword-only mode.
    // Throws std::runtime_error if the database cannot be opened/migrated.
    MemoryStore(const std::string& db_path, EmbeddingClient* embedder);
    ~MemoryStore();

    MemoryStore(const MemoryStore&)            = delete;
    MemoryStore& operator=(const MemoryStore&) = delete;

    // ── Long-term memory ──────────────────────────────────────────────────────

    // What the embedding model expects in front of a question and of a stored
    // text (FUNES_EMBED_QUERY_PREFIX / FUNES_EMBED_DOC_PREFIX). Qwen3-Embedding
    // takes an instruction on the query and nothing on the document; nomic
    // v1.5 takes "search_query: " / "search_document: ". Set before use.
    void set_embedding_prefixes(std::string query, std::string document);

    // Is the index made by the embedder in use? The store keeps the vector of
    // a fixed text; when the embedder no longer reproduces it (another model,
    // quantisation or document prefix) every stored vector is dropped and the
    // backfill re-embeds the pool. Unchecked: the embedder could not be
    // reached, nothing was decided — call again later.
    enum class EmbedSync { Unchecked, Same, Rebuilt };
    EmbedSync sync_embedding_model();

    // Store one memory. Duplicate (user_id, agent, text) triples are ignored
    // and the existing id is returned. Embedding failures are non-fatal
    // (stored without a vector, picked up later by backfill_embeddings).
    //
    // prov records where the text came from (memory_provenance.h). The text
    // is stored as given; a tainted memory is attributed when it is read back
    // (Memory::presented), not here.
    // created_at ("YYYY-MM-DD HH:MM:SS", UTC) dates the memory when it was
    // learned earlier than it is stored: an extracted fact carries the date of
    // the exchange it came from (7.27), not of the pass that read it. Empty =
    // now.
    // The same text again returns the existing row's id; a retired one is
    // brought back (7.32.2, see the comment in remember()).
    int64_t remember(int64_t user_id, const std::string& agent,
                     const std::string& text, const std::string& source,
                     const funes::Provenance& prov = {},
                     const std::string& created_at = "");

    // Semantic search when embeddings are available, keyword search otherwise.
    // agent filters to that agent's memories; empty = all of this user's agents.
    // touch=false skips the recall bookkeeping consolidate() prunes on — for
    // callers that are browsing (the UI's memory search) rather than feeding
    // an agent, where counting the hit would protect memories nothing used.
    std::vector<Memory> recall(int64_t user_id, const std::string& agent,
                               const std::string& query, int k = 5, bool touch = true);

    // Newest first. agent empty = all agents.
    std::vector<Memory> list(int64_t user_id, const std::string& agent,
                             int limit = 50, int offset = 0);

    // Deletes only if the memory belongs to user_id — returns false otherwise,
    // indistinguishable from "no such id". Memory ids are sequential integers
    // exposed straight to the UI as DELETE /api/memories/<id>, so without the
    // ownership predicate any account could delete another's memories by
    // counting upwards.
    bool    forget(int64_t user_id, int64_t id);

    // ── Supersession (7.2, memory plan phase 5) ──────────────────────────────
    // `newer` makes `older` outdated: older leaves recall, stays in the table,
    // and records what replaced it. False — and nothing changes — unless both
    // belong to user_id, they differ, older is not already retired, and the
    // two guards hold: a tainted memory never retires an untainted one (a page
    // does not get to overrule the person), and a `user` memory is retired
    // only by another `user` memory (what the person taught by hand is changed
    // by hand). Implemented in memory_facts.cpp.
    bool supersede(int64_t user_id, int64_t older, int64_t newer);
    // The live memory (not superseded, not archived) of user_id and agent
    // most similar to `text`, and its cosine similarity. {0, 0} without an
    // embedder or a vector index. Raw similarity, no source weighting: the
    // extraction pass asks "has this already been said?", not "what ranks?".
    // exclude_id: a memory not to count (the exchange log a fact came from,
    // during migration — the fact always resembles its own source).
    std::pair<int64_t, double> nearest_live(int64_t user_id, const std::string& agent,
                                            const std::string& text, int64_t exclude_id = 0);
    // Undo: brings `id` back into recall. False if it is not this user's or
    // was not superseded.
    bool unsupersede(int64_t user_id, int64_t id);

    // 7.33: the person approved an action that rested on these tainted
    // memories (the identifier gate, proposals.h): they are no longer tainted,
    // and their origin says when ("…, verified:2026-12-16"). Only the
    // caller's own rows — `WHERE id = ? AND user_id = ?` — and only ones still
    // tainted, so it is idempotent. Returns how many changed. The text and the
    // vector are untouched; a rejection never calls this.
    int verify_memories(int64_t user_id, const std::vector<int64_t>& ids);
    // user_id < 0 counts every user's memories — for the startup banner and
    // other server-wide reporting, never for anything a user sees about
    // themselves.
    int64_t count(int64_t user_id, const std::string& agent = "");

    // Embed memories that have no vector yet (up to max_items). Returns how
    // many were embedded. Safe to call from a background thread.
    //
    // Capped on purpose — it holds the write lock per row and runs while the
    // server is already serving. One call is therefore not "the backfill";
    // the caller drains it, which is what the startup thread in main.cpp
    // does. A return of 0 means either nothing left or the embedding endpoint
    // is unreachable, and those need different responses: pair it with
    // count_missing_vectors() to tell them apart.
    size_t backfill_embeddings(size_t max_items = 256);

    // How many memories still have no vector. 0 when no embedder is
    // configured — with keyword-only recall there is nothing missing, only a
    // feature that is off.
    int64_t count_missing_vectors();

    // True if an embedder is configured and the last embed attempt succeeded.
    bool semantic_available() const { return embedder_ != nullptr && embedder_ok_; }

    // ── Connected memories (5.0) ──────────────────────────────────────────────
    // Before 5.0 a fact was retrievable only if the query resembled its
    // wording. Two facts about the same thing, phrased differently, never
    // reinforced each other: ask about one and the other stayed invisible,
    // however obviously related a person would find them.
    //
    // A link is an explicit "these belong together", stored alongside the
    // memories rather than inferred at query time; recall() expands one hop
    // through them. Since 7.27 only code writes links — the host collector's
    // "this failure followed this change" (main.cpp). The model-judged ones
    // the 5.0 backfill wrote were removed: on yoda's traffic they changed 21
    // of 648 top-6 slots and improved none (docs/memory-plan.md).
    //
    // Both endpoints must belong to the caller, checked in the SQL like every
    // other predicate here (see the class comment). A link is written directed
    // but read symmetrically: the relation is symmetric to a person, so asking
    // either endpoint finds it.

    struct Link {
        int64_t     other_id = 0;   // the endpoint that is not the one asked about
        std::string rel_type;       // "related" | "elaborates" | "contradicts" | …
        double      weight = 1.0;   // 0–1; scales the score an expanded hit inherits
        std::string created_at;
    };

    // False if either id is missing or belongs to another account — the same
    // answer for both, so ids cannot be probed. Calling it twice is not an
    // error: the second call updates the weight rather than failing.
    bool link_memories(int64_t user_id, int64_t from_id, int64_t to_id,
                       const std::string& rel_type = "related", double weight = 1.0);
    bool unlink_memories(int64_t user_id, int64_t from_id, int64_t to_id,
                         const std::string& rel_type = "related");
    // Every link touching `id`, in either direction. Empty when `id` is not
    // this user's — indistinguishable from "no links", deliberately.
    std::vector<Link> links_of(int64_t user_id, int64_t id);
    int64_t count_links(int64_t user_id);

    // ── Fact extraction queue (7.2, docs/memory-plan.md phase 4) ─────────────
    // A person's exchange is not stored as a memory any more; it is queued,
    // and a background pass (fact_extraction.h) asks the model which durable
    // facts it established. Queued in the database rather than in memory so a
    // restart loses nothing, and so phase 6 can feed the existing `auto` rows
    // through the same path. Implemented in memory_facts.cpp.
    struct PendingExchange {
        int64_t     id = 0;
        int64_t     user_id = 0;
        std::string agent;        // memory scope the facts land in
        std::string session;
        std::string user_text;    // bounded: attachments by name, see auto_memory.h
        std::string reply;
        std::string origin;       // provenance of the run (memory_provenance.h)
        bool        tainted = false;
        int64_t     source_memory = 0;   // an `auto` row being migrated (phase 6), else 0
        int         attempts = 0;
        std::string created_at;   // UTC; the date "tomorrow" in the exchange meant
        // "exchange", or "note": a migrated consolidated memory that is not in
        // exchange shape (several merged logs, in the assistant's words) —
        // only `reply` is set, and the prompt says what it is reading.
        std::string kind = "exchange";
    };

    int64_t enqueue_exchange(int64_t user_id, const std::string& agent,
                             const std::string& session, const std::string& user_text,
                             const std::string& reply, const funes::Provenance& prov,
                             int64_t source_memory = 0);
    // Oldest first; every user's. Only `pending` rows queued at least
    // min_age_seconds ago — a conversation still under way is left alone
    // rather than competing with itself for the model.
    std::vector<PendingExchange> pending_exchanges(size_t limit, int min_age_seconds = 0);
    // ok: the model answered and its answer was used (facts may be 0, the
    // common case). !ok: a failed call or an unusable answer; the row is
    // retried until kMaxExtractAttempts, then left as `failed` for a person
    // to look at rather than asked forever.
    void finish_exchange(int64_t id, bool ok, int facts);
    int64_t count_pending_exchanges();
    static constexpr int kMaxExtractAttempts = 3;

    // ── Migrating stored exchange logs (7.3, memory plan phase 6) ────────────
    // Queues live `auto` rows — the pre-7.2 `User said … I replied …`
    // memories — and live `consolidated` rows, which on yoda were mostly
    // exchange logs merged by consolidate() (a copy of the pool showed them
    // taking the top-4 slots the archived logs left). A consolidated row in
    // exchange shape is queued as one; otherwise as a "note". Both go to the
    // same extraction pass, each carrying its own date and
    // provenance and pointing back at its row (source_memory). When the pass
    // has handled one, that row is archived: out of recall, still in the
    // table. A row already queued once (whatever the outcome) is not queued
    // again, so this is resumable and idempotent. user_id < 0 = every user.
    struct MigrationReport {
        int candidates = 0;   // live rows not yet queued (exchanges + notes)
        int notes      = 0;   // of which consolidated rows queued as notes
        int queued     = 0;   // 0 on a dry run
        int unparsed   = 0;   // auto rows not in the exchange-log shape; left alone
    };
    MigrationReport enqueue_auto_migration(int64_t user_id, size_t limit, bool dry_run);
    // Out of recall / back into it. Owner-checked like everything else.
    bool archive(int64_t user_id, int64_t id);
    // Whether any of this user's memories — live, archived or retired, but
    // not one the extraction pass itself wrote (7.27) — contains `term`
    // (ASCII case-insensitive). The extraction pass's grounding check: a name
    // the person has used before is not invented.
    bool mentions(int64_t user_id, const std::string& term);
    // A reply drew on these (citation.h): cited_count + 1, last_cited_at.
    void mark_cited(int64_t user_id, const std::vector<int64_t>& ids);
    // Undo the migration: every row archived because its exchange was
    // extracted comes back. The facts extracted from them stay. Returns rows.
    int unarchive_migrated(int64_t user_id);

    // ── Consolidation (offline reflection pass) ───────────────────────────────
    // remember() never merges and never forgets: near-duplicates accumulate and
    // recall precision decays. consolidate() is the periodic cleanup — merge
    // near-identical memories, drop auto-captured ones nobody ever recalled.
    // No importance scores, no activation graph: just the two operations with
    // a measurable payoff and no new model-facing surface.

    // Given a cluster of near-identical memory texts, return one merged
    // sentence — or a string starting with "KEEP ALL" to leave them alone.
    // Throwing is allowed and safe: that cluster is skipped, the run goes on.
    using MergeFn = std::function<std::string(const std::vector<std::string>&)>;

    struct ConsolidationOptions {
        // Which user's pool to consolidate. Merging is always within one user:
        // two accounts stating the same fact are two facts, and handing both
        // to the model to merge would write one user's wording into the
        // other's memory. <0 means "every user, one pool at a time".
        int64_t     user_id = -1;
        std::string agent;                  // empty = every agent
        double      min_similarity = 0.92;  // cosine; below this they're distinct facts
        int         prune_after_days = 30;  // age threshold for step 2; <0 disables it
        // Step 3 (7.3): `extracted` and `auto` memories never cited by a
        // reply (citation.h) and not linked to anything, older than this,
        // are archived — kept, out of recall. Not judged at all until
        // citations have been counted for this long (meta `cited_since`), so
        // an upgrade does not archive a pool that had no chance to be cited.
        // <0 disables it.
        int         archive_uncited_after_days = 90;
        size_t      max_clusters = 20;      // cap LLM calls per run; the next run continues
    };

    struct ConsolidationReport {
        int clusters_seen = 0;  // near-duplicate clusters found
        int merged        = 0;  // memories replaced by a merged row
        int pruned        = 0;  // stale, never-recalled auto memories deleted
        int archived      = 0;  // never-cited extracted/auto memories archived (step 3)
        int kept          = 0;  // clusters the merge function declined to merge
    };

    // Safe to call from a background thread. Each cluster is committed in its
    // own transaction, so a crash or a merge failure mid-run leaves the store
    // consistent and the next run picks up where this one stopped.
    // Without an embedder the near-duplicate step is skipped (there are no
    // vectors to cluster on) and only the prune step runs.
    // (Two overloads rather than a defaulted argument: a default argument may
    // not use a nested class's member initializers before the enclosing class
    // is complete.)
    ConsolidationReport consolidate(const MergeFn& merge, const ConsolidationOptions& opt);
    ConsolidationReport consolidate(const MergeFn& merge) {
        return consolidate(merge, ConsolidationOptions{});
    }

    // ── Tool results (session-scoped, out-of-transcript) ──────────────────────
    // Large tool outputs live here instead of in the conversation; the model
    // sees a preview plus the id (see core/result_store.h). Scoped to a chat
    // session: get_result filters by it, so an agent can never dereference
    // another session's results. Delegated sub-agents share the caller's
    // session, so handles cross the delegation boundary for free.

    int64_t store_result(int64_t user_id, const std::string& session,
                         const std::string& agent, const std::string& tool,
                         const std::string& text);

    // Scoped by user *and* session. The session alone was the boundary before
    // 4.0, but a session id is a client-supplied string: two accounts can pick
    // the same one, by accident or on purpose.
    std::optional<std::string> get_result(int64_t user_id, const std::string& session,
                                          int64_t id);

    // Drops every result of a session (call when the session is deleted).
    int prune_results(int64_t user_id, const std::string& session);

    // Drops results older than `days` regardless of session — a startup sweep,
    // since results are only useful for the turn that produced them.
    int prune_results_older_than(int days);

    // ── Conversation history (short-term memory) ──────────────────────────────

    // `origin`: what the run that wrote it had read (RunProvenance sources,
    // comma-joined), "" for a clean one.
    void append_turn(int64_t user_id, const std::string& session,
                     const std::string& agent, const std::string& role,
                     const std::string& content, const std::string& origin = "");

    // The origins recorded on the last n turns (the window recent_turns
    // loads) and, with_summary, on the session's summary — the outside content
    // a run that loads this history will have in front of it.
    std::set<std::string> history_origins(int64_t user_id, const std::string& session,
                                          int n, bool with_summary);

    // Last n user/assistant turns of a session, oldest first.
    std::vector<ChatMessage> recent_turns(int64_t user_id, const std::string& session,
                                          int n = 10);

    // Total user/assistant turns stored for a session (ignores the n cap above).
    int64_t turn_count(int64_t user_id, const std::string& session);

    // Delete all but the most recent `keep` turns of a session. Used after
    // folding the older turns into the running summary below.
    void prune_turns(int64_t user_id, const std::string& session, int keep);

    // Remove a whole conversation: its turns, its rolling summary, and any
    // tool results stored against it. Returns the number of turns removed, so
    // a caller can tell "deleted" from "no such session" — which is what lets
    // the endpoint answer 404 rather than reporting success for a session name
    // that belongs to somebody else.
    //
    // Memories are deliberately untouched. A conversation and the facts
    // learned from it are different things, and the whole point of Funes is
    // that forgetting the chat does not forget the person. Use forget() for
    // the other half.
    int64_t delete_session(int64_t user_id, const std::string& session);

    // ── Rolling conversation summary (context compression) ────────────────────
    // One summary per session, replaced (not appended) each time it is
    // recompressed so it stays roughly constant size regardless of how long
    // the conversation runs.

    std::string get_summary(int64_t user_id, const std::string& session);
    void set_summary(int64_t user_id, const std::string& session,
                     const std::string& agent, const std::string& summary);

    // ── Sessions (the UI's conversation list) ─────────────────────────────────

    struct SessionSummary {
        std::string session;
        std::string last_message_at;  // UTC "YYYY-MM-DD HH:MM:SS" of the newest turn
        std::string preview;          // the session's first user message, as a title
        int64_t     turn_count = 0;   // user+assistant turns, not counting the preview lookup
    };

    // Every session of this user that has at least one turn, newest first.
    //
    // Scheduled runs are excluded by default. Each firing gets its own
    // session ("cron-<id>-<epoch>", one per run by design so tool budgets do
    // not carry over), which on the deployment meant 18% of the conversation
    // list was two-turn transcripts nobody had held — enough that they were
    // being deleted by hand. They are still worth keeping (they are the only
    // record of what a failed run actually did), so this hides rather than
    // drops them, and `include_cron` is how the job history is reached: the
    // per-run epoch makes the session name unguessable, so without a listing
    // there is no way back to it.
    std::vector<SessionSummary> list_sessions(int64_t user_id, int limit = 50,
                                              bool include_cron = false);

    // The prefix every scheduled run's session name starts with. One place,
    // because cron_runner.cpp composes it and list_sessions filters on it —
    // if those two ever disagreed the filter would silently stop working.
    static constexpr const char* CRON_SESSION_PREFIX = "cron-";

    // The preamble cron_runner.cpp prepends to every scheduled agent task.
    // It lives beside CRON_SESSION_PREFIX for the same reason: it is also the
    // only marker distinguishing an auto-memory a scheduled run wrote from one
    // a person's conversation wrote, so cleanup_cron_history() matches on it.
    // Two copies of this string and the cleanup silently finds nothing.
    static constexpr const char* CRON_TASK_PREAMBLE =
        "[You are running as a scheduled job — there is no interactive user. "
        "Execute the task directly; do not ask for confirmation.]";

    // ── Maintenance: clearing out what the scheduler wrote before 4.0 ─────────
    //
    // Until the Persist::TurnsOnly change (src/core/cron_runner.cpp) every
    // scheduled firing also wrote an auto-memory phrased `User said: "<the
    // job's task>" — I replied: "..."`. Those get *recalled*: on the
    // deployment two of them had been injected into real conversations 13 and
    // 15 times, presenting the scheduler talking to itself as something the
    // person had said. The code change stops new ones; this removes the ones
    // already there.
    //
    // Lives here rather than in the CLI as a SQL script because a raw DELETE
    // against `memories` leaves the vec0 index holding an orphan vector —
    // forget() and delete_session() are the only correct way to remove either.
    struct CronCleanup {
        int64_t sessions = 0;   // cron-* sessions removed (or that would be)
        int64_t turns    = 0;
        int64_t memories = 0;   // auto-memories authored by a scheduled run
    };

    struct CronCleanupOptions {
        // Counts without deleting. Defaults to true because this is not
        // reversible, there is no downgrade, and the operator should see the
        // numbers before agreeing to them.
        bool dry_run = true;

        // The transcripts are NOT dropped by default. They are already hidden
        // from the conversation list, which was the whole complaint, and they
        // are the only per-run record a failed job leaves — cron_jobs
        // .last_output keeps a preview of the *last* run only, which is no
        // help the morning after a failure two runs ago. Dropping them is a
        // deliberate "I want the disk space" choice, not part of the fix.
        bool drop_sessions = false;

        int64_t user_id = -1;   // < 0 = every account
    };

    // The auto-memories are always what this removes; sessions only if asked.
    CronCleanup cleanup_cron_history(const CronCleanupOptions& opt);

    // Sessions whose name starts with `prefix`, for `funes session-cleanup`.
    // user_id < 0 means every account (the CLI is the admin path). The match
    // is substr(), not LIKE: '_' in "whatsapp_" would be a wildcard.
    struct SessionRef { int64_t user_id = 0; std::string session; int64_t turns = 0; };
    std::vector<SessionRef> sessions_with_prefix(int64_t user_id, const std::string& prefix);

    // ── Purging a deleted account (7.32.2, `funes userdel --purge`) ───────────
    // Everything a *retired* account left on this file: every row of every
    // table with a user_id column (found by asking SQLite, like
    // UserStore::next_user_id), its vectors — removed through the vec0 table,
    // never its shadow tables — and, through `memories`, what hangs off a
    // memory without a user_id of its own: the FTS5 index (its triggers) and
    // memory_links (ON DELETE CASCADE). `apply` is refused for an id that is a
    // live account or is not in retired_user_ids: this is for after userdel,
    // never instead of it. The id stays retired. Without `apply` it only
    // counts (any id). The counts are what is (or was) there, and the
    // deletion is one transaction.
    struct PurgeReport {
        std::string refused;                                  // empty = ok
        std::vector<std::pair<std::string, int64_t>> rows;    // table → rows
    };
    PurgeReport purge_user(int64_t user_id, bool apply);

    // ── Cron jobs (scheduled recurring work) ──────────────────────────────────
    // See core/cron_schedule.h for the expression syntax and core/cron_runner.h
    // for what actually executes a due job. This class only owns the table.

    struct CronJob {
        int64_t     id = 0;
        // Whose job this is. The runner has no request to take an identity
        // from, so it adopts this one for the duration of the run — otherwise
        // a scheduled agent's remember() calls would land in nobody's pool.
        int64_t     user_id = ADMIN_USER_ID;
        std::string name;
        std::string kind;      // "agent" | "shell" | "script"
        std::string agent;     // kind=agent; also kind=script, see below
        std::string task;      // kind=agent
        std::string command;   // kind=shell
        // kind=script: a program from the central library (core/script_library.h)
        // and the JSON arguments object it is called with. `agent` carries the
        // agent whose `scripts:` grant authorized it, because the grant is
        // re-checked when the job fires, not only when it was scheduled — an
        // agent that loses a script must stop running it on a timer too.
        std::string script;
        std::string script_args;
        std::string schedule;  // 5-field cron expression
        bool        running = false;
        int64_t     next_run_at = 0;  // unix time
        int64_t     last_run_at = 0;  // 0 = never run
        std::string last_status;      // "ok" | "error", empty if never run
        std::string last_output;      // bounded preview of the last run
        // kind=agent: tools the run must have called successfully, on top of
        // the agent's own require_tools (cron_runner.h, apply_job_contract).
        // A reminder that answered without sending anything is a failed run.
        std::vector<std::string> require_tools;
        // A single run (7.22): a reminder for a date is a cron expression that
        // matches once a year, and "0 9 23 12 *" fired again every December.
        // After a successful run done_at is set and it is never due again;
        // the row stays, so the run is still on record. A failed scheduled
        // run is counted in once_failures and the job stays due at the next
        // match, until MAX_ONCE_ATTEMPTS failures make it done (7.32.2 —
        // before, a reminder whose send failed was consumed all the same).
        bool        once = false;
        int64_t     done_at = 0;
        int64_t     once_failures = 0;
        // 7.35, kind=agent: the call keys (funes::call_keys, like require_tools)
        // this job may make *after its run has read outside content*; any other
        // host/external call then becomes a proposal sent to the owner
        // (effects.h). {"*"} is everything — what every job that existed
        // before 7.35 keeps until `funes cron-allow` tightens it. Empty is
        // nothing: a reminder that only sends one message lists notify_user.
        std::vector<std::string> allow = {"*"};
    };

    // Returns the new job's id.
    int64_t create_cron_job(const CronJob& job);

    // Newest first. user_id < 0 lists every user's jobs (admin view).
    std::vector<CronJob> list_cron_jobs(int64_t user_id);

    bool delete_cron_job(int64_t user_id, int64_t id);

    // Replaces a job's `allow` list (7.35; `funes cron-allow`). user_id < 0 is
    // the admin path; otherwise the owner predicate is on the UPDATE. False
    // when no such job (for that owner).
    bool set_cron_job_allow(int64_t user_id, int64_t id, const std::vector<std::string>& allow);

    // Replaces a job's schedule and its next fire time together — the runner
    // reads `schedule` only after a run, so changing one without the other
    // fires once more on the old timetable. user_id < 0 is the admin path
    // (`funes cron-schedule`); otherwise the owner predicate is on the UPDATE,
    // as with delete_cron_job. False when no such job (for that owner).
    bool reschedule_cron_job(int64_t user_id, int64_t id, const std::string& schedule,
                             int64_t next_run_at);

    // Not currently running, and due at or before `now`. Deliberately spans
    // every user: the poll loop serves all of them, and each returned job
    // carries the owner the runner must act as.
    std::vector<CronJob> due_cron_jobs(int64_t now);

    // Fetches one job by id regardless of running state — used by
    // run_job_now, which runs a job out of band from the poll loop.
    std::optional<CronJob> get_cron_job(int64_t user_id, int64_t id);

    void mark_cron_job_running(int64_t id, bool running);
    // running = 1 only if it was 0, in one statement: true if this caller now
    // owns the run. What the poller and run_job_now both start a job with, so
    // neither starts one the other already has (7.32.1).
    bool claim_cron_job(int64_t id);

    // Clears every `running` flag; returns how many were set. Only correct at
    // startup, before the runner fires anything: runs are threads of this
    // process, so a flag that survived a restart has no run behind it, and
    // due_cron_jobs would skip that job forever.
    int clear_stale_cron_runs();

    // Records the outcome of a run and advances next_run_at for the next tick.
    // `scheduled` = false for a run_job_now run: a one-shot is still done if
    // it succeeds, but its failure is not counted against MAX_ONCE_ATTEMPTS.
    static constexpr int MAX_ONCE_ATTEMPTS = 3;
    void record_cron_job_run(int64_t id, bool ok, const std::string& output_preview,
                             int64_t next_run_at, bool scheduled = true);

private:
    sqlite3*         db_ = nullptr;
    std::mutex       mu_;
    EmbeddingClient* embedder_;
    bool             embedder_ok_ = true;  // false after a failed embed
    int              dim_ = 0;             // 0 until the vec table exists

    void migrate();
    void migrate_facts();   // memory_facts.cpp
    void ensure_vec_table(int dim);        // creates/recreates vec_memories
    // query=true adds the query prefix, otherwise the document one.
    bool try_embed(const std::string& text, std::vector<float>& out, bool query = false);
    std::string query_prefix_, doc_prefix_;
    void insert_vector(int64_t user_id, int64_t memory_id, const std::vector<float>& vec);
    void touch_recalled(const std::vector<Memory>& hits);  // recall bookkeeping
    int  prune_stale(const ConsolidationOptions& opt);      // consolidate() step 2
    int  archive_uncited(const ConsolidationOptions& opt);  // step 3, memory_facts.cpp
    std::vector<Memory> recall_semantic(int64_t user_id, const std::string& agent,
                                        const std::vector<float>& qvec, int k);
    std::vector<Memory> recall_keyword(int64_t user_id, const std::string& agent,
                                       const std::string& query, int k);
    // Called with mu_ held; *appends* to `hits` and never reorders or drops
    // what is already there, so the worst case of a bad link is a wasted slot
    // at the bottom of the list rather than a lost answer at the top.
    void expand_links(int64_t user_id, const std::string& agent,
                      std::vector<Memory>& hits, int k);
    // Keyword mode only (7.27): FTS5 term matches appended below `hits`.
    void fts_fill(int64_t user_id, const std::string& agent,
                  const std::string& query, std::vector<Memory>& hits, int k);
    // True once memories_fts exists and is usable. False on a build whose
    // SQLite lacks FTS5, which is a degraded feature, not an error.
    bool fts_available_ = false;
    // Every user that owns at least one memory — consolidate() iterates it
    // when no single user was named.
    std::vector<int64_t> user_ids_with_memories();
};
