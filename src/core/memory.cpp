// =============================================================================
// src/core/memory.cpp — Funes memory engine (implementation)
// =============================================================================
//
// sqlite-vec notes:
//   - Statically linked; registered process-wide via sqlite3_auto_extension.
//   - vec_memories is a vec0 virtual table: KNN queries use
//       WHERE embedding MATCH ?  AND k = ?
//     with the query vector bound as a float32 blob.
//   - cosine distance is declared in the table DDL; similarity = 1 - distance.
//   - The embedding dimension is fixed per table. If the configured embedding
//     model changes dimension, the vec table is rebuilt and vectors are
//     re-created by backfill_embeddings(); memory texts are never touched.
// =============================================================================

#include "memory.h"
#include "effects.h"
#include <cmath>
#include <sstream>
#include "sqlite3.h"
#include "sqlite-vec.h"
#include "sqlite_util.h"
#include "text_utils.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>

// ── small sqlite helpers ──────────────────────────────────────────────────────

namespace {

void register_vec_extension() {
    static bool done = [] {
        sqlite3_auto_extension(reinterpret_cast<void (*)(void)>(sqlite3_vec_init));
        return true;
    }();
    (void)done;
}

using funes::sqlite::Stmt;
using funes::sqlite::exec_or_throw;
using funes::sqlite::add_column_if_missing;

// Escape LIKE wildcards in user-supplied search text.
std::string like_pattern(const std::string& query) {
    std::string out = "%";
    for (char c : query) {
        if (c == '%' || c == '_' || c == '\\') out += '\\';
        out += c;
    }
    out += '%';
    return out;
}

} // namespace

// ── construction / schema ─────────────────────────────────────────────────────

MemoryStore::MemoryStore(const std::string& db_path, EmbeddingClient* embedder)
    : embedder_(embedder)
{
    register_vec_extension();

    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        throw std::runtime_error("Cannot open memory database '" + db_path + "': " + msg);
    }

    exec_or_throw(db_, "PRAGMA journal_mode=WAL;");
    exec_or_throw(db_, "PRAGMA busy_timeout=5000;");
    exec_or_throw(db_, "PRAGMA foreign_keys=ON;");
    migrate();
}

MemoryStore::~MemoryStore() {
    if (db_) sqlite3_close(db_);
}

void MemoryStore::migrate() {
    exec_or_throw(db_, R"sql(
        CREATE TABLE IF NOT EXISTS meta (
            key   TEXT PRIMARY KEY,
            value TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS memories (
            id         INTEGER PRIMARY KEY,
            agent      TEXT NOT NULL,
            text       TEXT NOT NULL,
            source     TEXT NOT NULL DEFAULT 'auto',
            created_at TEXT NOT NULL DEFAULT (datetime('now')),
            UNIQUE(agent, text)
        );
        CREATE INDEX IF NOT EXISTS idx_memories_agent ON memories(agent, id DESC);
        CREATE TABLE IF NOT EXISTS turns (
            id         INTEGER PRIMARY KEY,
            session    TEXT NOT NULL,
            agent      TEXT NOT NULL,
            role       TEXT NOT NULL,
            content    TEXT NOT NULL,
            created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%d %H:%M:%f', 'now'))
        );
        CREATE INDEX IF NOT EXISTS idx_turns_session ON turns(session, id);
        CREATE TABLE IF NOT EXISTS session_summaries (
            session    TEXT PRIMARY KEY,
            agent      TEXT NOT NULL,
            summary    TEXT NOT NULL,
            updated_at TEXT NOT NULL DEFAULT (datetime('now'))
        );
        CREATE TABLE IF NOT EXISTS tool_results (
            id         INTEGER PRIMARY KEY,
            session    TEXT NOT NULL,
            agent      TEXT NOT NULL,
            tool       TEXT NOT NULL,
            text       TEXT NOT NULL,
            created_at TEXT NOT NULL DEFAULT (datetime('now'))
        );
        CREATE INDEX IF NOT EXISTS idx_tool_results_session ON tool_results(session);
        CREATE TABLE IF NOT EXISTS cron_jobs (
            id          INTEGER PRIMARY KEY,
            name        TEXT NOT NULL,
            kind        TEXT NOT NULL,
            agent       TEXT NOT NULL DEFAULT '',
            task        TEXT NOT NULL DEFAULT '',
            command     TEXT NOT NULL DEFAULT '',
            script      TEXT NOT NULL DEFAULT '',
            script_args TEXT NOT NULL DEFAULT '',
            schedule    TEXT NOT NULL,
            running     INTEGER NOT NULL DEFAULT 0,
            created_at  INTEGER NOT NULL,
            next_run_at INTEGER NOT NULL,
            last_run_at INTEGER NOT NULL DEFAULT 0,
            last_status TEXT NOT NULL DEFAULT '',
            last_output TEXT NOT NULL DEFAULT ''
        );
        CREATE INDEX IF NOT EXISTS idx_cron_jobs_due ON cron_jobs(running, next_run_at);
    )sql");

    // Recall bookkeeping, added in 2.0 — consolidate() prunes on it, so it has
    // to exist on databases created before it did.
    add_column_if_missing(db_, "memories", "recall_count", "INTEGER NOT NULL DEFAULT 0");
    add_column_if_missing(db_, "memories", "last_recalled_at", "TEXT");

    // ── 4.0: multi-user ───────────────────────────────────────────────────────
    // DEFAULT 1 attributes every pre-4.0 row to the admin account, which is
    // what the single-user install becomes. See ADMIN_USER_ID in memory.h.
    const char* const USER_ID_DECL = "INTEGER NOT NULL DEFAULT 1";
    add_column_if_missing(db_, "memories",          "user_id", USER_ID_DECL);
    add_column_if_missing(db_, "turns",             "user_id", USER_ID_DECL);
    add_column_if_missing(db_, "session_summaries", "user_id", USER_ID_DECL);
    add_column_if_missing(db_, "tool_results",      "user_id", USER_ID_DECL);
    add_column_if_missing(db_, "cron_jobs",         "user_id", USER_ID_DECL);

    // kind="script" (script library): a library script on a schedule, so unattended work
    // no longer has to go through kind="shell" and therefore no longer needs
    // FUNES_ALLOW_SHELL. Added as columns rather than by overloading `command`
    // — a row whose meaning depends on its kind is how a scheduler starts
    // running the wrong thing.
    add_column_if_missing(db_, "cron_jobs", "script",      "TEXT NOT NULL DEFAULT ''");
    add_column_if_missing(db_, "cron_jobs", "script_args", "TEXT NOT NULL DEFAULT ''");
    // Comma-separated tool names (they cannot contain one).
    add_column_if_missing(db_, "cron_jobs", "require_tools", "TEXT NOT NULL DEFAULT ''");
    add_column_if_missing(db_, "cron_jobs", "once",    "INTEGER NOT NULL DEFAULT 0");
    add_column_if_missing(db_, "cron_jobs", "done_at", "INTEGER NOT NULL DEFAULT 0");
    // 7.32.2: failed scheduled runs of a one-shot, so it can retry, boundedly.
    add_column_if_missing(db_, "cron_jobs", "once_failures", "INTEGER NOT NULL DEFAULT 0");
    // 7.35: what a job may do after its run has read outside content. The
    // column's default is the legacy behaviour, and SQLite gives it to the rows
    // that already exist — so a database from before 7.35 keeps every job
    // working until the owner tightens it (`funes cron-allow`), and the
    // statement is a no-op the second time.
    add_column_if_missing(db_, "cron_jobs", "allow", "TEXT NOT NULL DEFAULT '[\"*\"]'");

    // The pre-4.0 unique constraint was UNIQUE(agent, text), which would make
    // one user storing a fact block every other user from storing it — and
    // silently hand back the first user's row id. SQLite cannot alter a
    // constraint in place, so the table is rebuilt. Guarded by a marker in
    // `meta` rather than by inspecting the constraint, and wrapped in one
    // transaction: a crash mid-rebuild must not leave the memories behind.
    {
        Stmt check(db_, "SELECT value FROM meta WHERE key='schema_user_scoped'");
        const bool done = check.step();
        if (!done) {
            exec_or_throw(db_, R"sql(
                BEGIN IMMEDIATE;
                CREATE TABLE memories_new (
                    id         INTEGER PRIMARY KEY,
                    user_id    INTEGER NOT NULL DEFAULT 1,
                    agent      TEXT NOT NULL,
                    text       TEXT NOT NULL,
                    source     TEXT NOT NULL DEFAULT 'auto',
                    created_at TEXT NOT NULL DEFAULT (datetime('now')),
                    recall_count     INTEGER NOT NULL DEFAULT 0,
                    last_recalled_at TEXT,
                    UNIQUE(user_id, agent, text)
                );
                INSERT INTO memories_new
                    (id, user_id, agent, text, source, created_at,
                     recall_count, last_recalled_at)
                SELECT id, user_id, agent, text, source, created_at,
                       recall_count, last_recalled_at
                FROM memories;
                DROP TABLE memories;
                ALTER TABLE memories_new RENAME TO memories;
                CREATE INDEX IF NOT EXISTS idx_memories_user_agent
                    ON memories(user_id, agent, id DESC);
                INSERT INTO meta(key, value) VALUES('schema_user_scoped', '1');
                COMMIT;
            )sql");
            std::cerr << "[memory] migrated to per-user memory scoping\n";
        }
    }

    // session_summaries had the same shape of bug the memories rebuild above
    // fixes, and was missed: `session` alone is the primary key, so there is
    // one summary row per session name across every account. The insert
    // guarded its UPDATE arm on user_id, which stopped one account overwriting
    // another's — but the cost was that the second account silently got no
    // summary at all. Its conflicting INSERT matched a row it did not own, the
    // UPDATE arm was skipped, and nothing was stored. Not a leak; a quiet loss
    // of context compression for whoever picked the session name second.
    {
        Stmt check(db_, "SELECT value FROM meta WHERE key='schema_summaries_user_scoped'");
        if (!check.step()) {
            exec_or_throw(db_, R"sql(
                BEGIN IMMEDIATE;
                CREATE TABLE session_summaries_new (
                    session    TEXT NOT NULL,
                    user_id    INTEGER NOT NULL DEFAULT 1,
                    agent      TEXT NOT NULL,
                    summary    TEXT NOT NULL,
                    updated_at TEXT NOT NULL DEFAULT (datetime('now')),
                    PRIMARY KEY (user_id, session)
                );
                INSERT INTO session_summaries_new (session, user_id, agent, summary, updated_at)
                SELECT session, user_id, agent, summary, updated_at FROM session_summaries;
                DROP TABLE session_summaries;
                ALTER TABLE session_summaries_new RENAME TO session_summaries;
                INSERT INTO meta(key, value) VALUES('schema_summaries_user_scoped', '1');
                COMMIT;
            )sql");
            std::cerr << "[memory] migrated session summaries to per-user scoping\n";
        }
    }

    // Indexes for the new predicates. The old single-column ones are left in
    // place; SQLite picks whichever is cheaper and dropping them buys nothing.
    exec_or_throw(db_, R"sql(
        CREATE INDEX IF NOT EXISTS idx_turns_user_session
            ON turns(user_id, session, id);
        CREATE INDEX IF NOT EXISTS idx_tool_results_user_session
            ON tool_results(user_id, session);
    )sql");

    // ── 5.0 ───────────────────────────────────────────────────────────────────
    // Which language a memory is written in — written from 5.0 to 7.26 and
    // never read; nothing writes it since 7.27 (the embedder is multilingual).
    // The column stays: dropping it would mean another table rebuild.
    //
    // Added here rather than beside the other add_column_if_missing calls
    // above, and the position is load-bearing: the 4.0 `schema_user_scoped`
    // rebuild between them recreates `memories` from an explicit column list,
    // so a column added before it is silently dropped by it. On a fresh
    // database that turns into "table memories has no column named lang" at
    // the first remember(), which is exactly how this was found.
    add_column_if_missing(db_, "memories", "lang", "TEXT");

    // ── 7.1: provenance (docs/memory-plan.md, phase 3) ───────────────────────
    // After the 4.0 rebuild for the same reason as `lang` above. Existing rows
    // get NULL origin ("not recorded", which is the truth) and tainted 0:
    // nothing before 7.1 tracked it, so there is nothing to mark.
    add_column_if_missing(db_, "memories", "origin", "TEXT");
    add_column_if_missing(db_, "memories", "tainted", "INTEGER NOT NULL DEFAULT 0");

    // ── 7.2: supersession and archiving (memory plan, phases 5 and 6) ────────
    // A memory that something newer made outdated, or an exchange whose facts
    // have been extracted, leaves recall but stays in the table: every one of
    // these is reversible (unsupersede, and archiving is a flag). SET NULL on
    // delete: forgetting the replacement brings back what it replaced, rather
    // than leaving it retired by a memory that no longer exists.
    add_column_if_missing(db_, "memories", "superseded_by",
                          "INTEGER REFERENCES memories(id) ON DELETE SET NULL");
    add_column_if_missing(db_, "memories", "superseded_at", "TEXT");
    add_column_if_missing(db_, "memories", "archived", "INTEGER NOT NULL DEFAULT 0");

    // ── 7.3: citations (memory plan, phase 7) ────────────────────────────────
    // cited_since is when counting began on this database: eviction by
    // citation waits a full window after it, see archive_uncited.
    add_column_if_missing(db_, "memories", "cited_count", "INTEGER NOT NULL DEFAULT 0");
    add_column_if_missing(db_, "memories", "last_cited_at", "TEXT");
    exec_or_throw(db_, "INSERT OR IGNORE INTO meta(key, value) "
                       "VALUES('cited_since', datetime('now'));");

    // ── 7.14: taint across turns ─────────────────────────────────────────────
    // What the run that wrote a turn had read (RunProvenance::describe's
    // sources, comma-joined); a summary keeps the origins of the turns folded
    // into it. history_origins() reads them back so a later run that sees
    // that text in its context is tainted by it too.
    add_column_if_missing(db_, "turns", "origin", "TEXT NOT NULL DEFAULT ''");
    add_column_if_missing(db_, "session_summaries", "origin", "TEXT NOT NULL DEFAULT ''");

    // ── 5.0: connected memories ───────────────────────────────────────────────
    // Links between memories. ON DELETE CASCADE matters more than it looks:
    // memory ids are recycled by SQLite, so a dangling link does not merely
    // waste a join — it can eventually point at an unrelated memory that
    // happened to be given the dead id. (PRAGMA foreign_keys=ON is set in the
    // constructor; without it the cascade is a comment.)
    //
    // No user_id column. Ownership comes from the memories the link joins, and
    // adding a third copy of it here would create a row that can *disagree*
    // with its endpoints about who owns it. Every read joins both endpoints
    // and filters on the owner; link_memories checks both before writing.
    exec_or_throw(db_, R"sql(
        CREATE TABLE IF NOT EXISTS memory_links (
            from_id    INTEGER NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
            to_id      INTEGER NOT NULL REFERENCES memories(id) ON DELETE CASCADE,
            rel_type   TEXT NOT NULL DEFAULT 'related',
            weight     REAL NOT NULL DEFAULT 1.0,
            created_at TEXT NOT NULL DEFAULT (datetime('now')),
            PRIMARY KEY (from_id, to_id, rel_type)
        );
        CREATE INDEX IF NOT EXISTS idx_memory_links_to ON memory_links(to_id);
    )sql");

    // ── 7.27: what the memory lab found did nothing (docs/memory-plan.md) ────
    // The model-judged links ('related', 'elaborates', 'contradicts', …, from
    // the overnight backfill) changed 21 of 648 top-6 slots on yoda's real
    // traffic, none for the better. They go, with the judgments. The host
    // collector's 'preceded_by' links are written by code and stay.
    exec_or_throw(db_, "DROP TABLE IF EXISTS memory_link_judgments;");
    {
        bool done = false;
        { Stmt s(db_, "SELECT 1 FROM meta WHERE key = 'judged_links_removed'"); done = s.step(); }
        if (!done) {
            exec_or_throw(db_, "DELETE FROM memory_links WHERE rel_type != 'preceded_by';");
            const int removed = sqlite3_changes(db_);
            exec_or_throw(db_, "INSERT INTO meta(key, value) "
                               "VALUES('judged_links_removed', datetime('now'));");
            if (removed > 0)
                std::cerr << "[memory] removed " << removed << " model-judged memory links (7.27)\n";
        }
    }

    // FTS5 over the memory text, as an external-content table: the index is
    // derived from `memories` and the triggers keep it there, so there is one
    // copy of the text and no way for the two to drift.
    //
    // Not fatal if it fails. A SQLite built without FTS5 should lose term
    // matching and keep everything else, rather than refuse to open a database
    // that is otherwise fine — recall then behaves exactly as it did in 4.x.
    try {
        // 7.27: re-indexed only when the text changes. Before, every
        // recall_count bump and archive deleted and re-added the row.
        std::string au;
        { Stmt t(db_, "SELECT sql FROM sqlite_master WHERE name = 'memories_fts_au'");
          if (t.step()) au = t.col_text(0); }
        if (!au.empty() && au.find("UPDATE OF text") == std::string::npos)
            exec_or_throw(db_, "DROP TRIGGER memories_fts_au;");
        exec_or_throw(db_, R"sql(
            CREATE VIRTUAL TABLE IF NOT EXISTS memories_fts
                USING fts5(text, content='memories', content_rowid='id');
            CREATE TRIGGER IF NOT EXISTS memories_fts_ai AFTER INSERT ON memories BEGIN
                INSERT INTO memories_fts(rowid, text) VALUES (new.id, new.text);
            END;
            CREATE TRIGGER IF NOT EXISTS memories_fts_ad AFTER DELETE ON memories BEGIN
                INSERT INTO memories_fts(memories_fts, rowid, text)
                    VALUES('delete', old.id, old.text);
            END;
            CREATE TRIGGER IF NOT EXISTS memories_fts_au AFTER UPDATE OF text ON memories BEGIN
                INSERT INTO memories_fts(memories_fts, rowid, text)
                    VALUES('delete', old.id, old.text);
                INSERT INTO memories_fts(rowid, text) VALUES (new.id, new.text);
            END;
        )sql");
        // One-time population for memories that predate the index. Instant at
        // the scale this runs at (hundreds of rows), and guarded by a marker
        // so it is not repeated on every startup.
        Stmt built(db_, "SELECT value FROM meta WHERE key='fts_built'");
        if (!built.step()) {
            exec_or_throw(db_, "INSERT INTO memories_fts(memories_fts) VALUES('rebuild');");
            exec_or_throw(db_,
                "INSERT OR REPLACE INTO meta(key, value) VALUES('fts_built', '1');");
        }
        fts_available_ = true;
    } catch (const std::exception& e) {
        std::cerr << "[memory] full-text index unavailable, term matching is off: "
                  << e.what() << "\n";
        fts_available_ = false;
    }

    migrate_facts();

    // Restore the vec table dimension recorded by a previous run.
    {
        Stmt s(db_, "SELECT value FROM meta WHERE key='embed_dim'");
        if (s.step())
            dim_ = std::stoi(s.col_text(0));
    }

    // Rebuild the vector index here rather than waiting for the next write.
    // ensure_vec_table is otherwise only reached through insert_vector, but a
    // recall can come first — and recall_semantic's query names v.user_id,
    // which a pre-4.0 vec table does not have. That is a failed prepare, not a
    // graceful degradation: the statement throws and takes the agent run with
    // it. Reproduced against a copy of a real 3.x database before shipping.
    if (dim_ != 0) ensure_vec_table(dim_);
}

void MemoryStore::ensure_vec_table(int dim) {
    // The 4.0 vec table adds a user_id partition key. A pre-4.0 table has the
    // right dimension but the wrong shape, so the dimension check alone would
    // keep it forever — hence the separate marker.
    Stmt marker(db_, "SELECT value FROM meta WHERE key='vec_partitioned'");
    const bool partitioned = marker.step();

    if (dim_ == dim && partitioned) return;

    if (dim_ != 0 && dim_ != dim) {
        std::cerr << "[memory] embedding dimension changed " << dim_ << " → " << dim
                  << "; rebuilding vector index (memory texts are preserved)\n";
        exec_or_throw(db_, "DROP TABLE IF EXISTS vec_memories;");
    } else if (!partitioned) {
        std::cerr << "[memory] rebuilding vector index with per-user partitioning "
                     "(memory texts are preserved; vectors refill in the background)\n";
        exec_or_throw(db_, "DROP TABLE IF EXISTS vec_memories;");
    }

    // user_id is a PARTITION KEY, not an ordinary column: vec0 refuses to
    // combine MATCH with an arbitrary WHERE clause, but a partition key it
    // will — and it prunes whole partitions rather than filtering after the
    // fact. That distinction is the whole point here. Post-filtering a shared
    // KNN result, which is what recall_semantic did when there was only one
    // user, silently degrades as users are added: the k*8 candidate pool is
    // drawn from everybody, so a busy account can crowd a quiet one out of
    // its own top-k and recall just quietly gets worse.
    const std::string ddl =
        "CREATE VIRTUAL TABLE IF NOT EXISTS vec_memories USING vec0("
        "  memory_id INTEGER PRIMARY KEY,"
        "  user_id INTEGER PARTITION KEY,"
        "  embedding float[" + std::to_string(dim) + "] distance_metric=cosine"
        ");";
    exec_or_throw(db_, ddl.c_str());
    exec_or_throw(db_,
        "INSERT OR REPLACE INTO meta(key, value) VALUES('vec_partitioned', '1');");

    Stmt s(db_, "INSERT OR REPLACE INTO meta(key, value) VALUES('embed_dim', ?)");
    s.bind_text(1, std::to_string(dim));
    s.step();
    dim_ = dim;
}

// ── embedding helpers ─────────────────────────────────────────────────────────

void MemoryStore::set_embedding_prefixes(std::string query, std::string document) {
    query_prefix_ = std::move(query);
    doc_prefix_   = std::move(document);
}

bool MemoryStore::try_embed(const std::string& text, std::vector<float>& out, bool query) {
    if (!embedder_) return false;
    try {
        out = embedder_->embed((query ? query_prefix_ : doc_prefix_) + text);
        embedder_ok_ = true;
        return !out.empty();
    } catch (const std::exception& e) {
        if (embedder_ok_)
            std::cerr << "[memory] embedding unavailable, falling back to keyword "
                         "search: " << e.what() << "\n";
        embedder_ok_ = false;
        return false;
    }
}

void MemoryStore::insert_vector(int64_t user_id, int64_t memory_id,
                                const std::vector<float>& vec) {
    ensure_vec_table(static_cast<int>(vec.size()));
    // DELETE then INSERT, not INSERT OR REPLACE: a vec0 table with a PARTITION
    // KEY rejects the replace with "UNIQUE constraint failed on v primary key"
    // when the row already exists. The only caller that hits an existing row
    // is consolidation re-vectorising a merged memory, so the symptom was a
    // merged memory silently losing its embedding — recall quietly dropping
    // to keyword for exactly the rows consolidation had just decided were the
    // important ones. Verified against sqlite-vec directly.
    {
        Stmt del(db_, "DELETE FROM vec_memories WHERE memory_id = ?");
        del.bind_int64(1, memory_id);
        del.step();
    }
    Stmt s(db_, "INSERT INTO vec_memories(memory_id, user_id, embedding) "
                "VALUES(?, ?, ?)");
    s.bind_int64(1, memory_id);
    s.bind_int64(2, user_id);
    s.bind_blob(3, vec.data(), vec.size() * sizeof(float));
    s.step();
}

// ── long-term memory ──────────────────────────────────────────────────────────

int64_t MemoryStore::remember(int64_t user_id, const std::string& agent,
                              const std::string& text, const std::string& source,
                              const funes::Provenance& prov,
                              const std::string& created_at) {
    if (agent.empty() || text.empty())
        throw std::runtime_error("remember: agent and text must be non-empty");
    if (user_id <= 0)
        throw std::runtime_error("remember: a valid user_id is required");

    std::vector<float> vec;
    const bool have_vec = try_embed(text, vec);  // network call outside the lock

    std::lock_guard<std::mutex> lock(mu_);

    {
        Stmt s(db_, "INSERT OR IGNORE INTO memories"
                    "(user_id, agent, text, source, origin, tainted, created_at) "
                    "VALUES(?,?,?,?,?,?, COALESCE(NULLIF(?, ''), datetime('now')))");
        s.bind_int64(1, user_id);
        s.bind_text(2, agent);
        s.bind_text(3, text);
        s.bind_text(4, source);
        if (prov.origin.empty()) sqlite3_bind_null(s.p, 5);
        else                     s.bind_text(5, prov.origin);
        s.bind_int64(6, prov.tainted ? 1 : 0);
        s.bind_text(7, created_at);
        s.step();
    }

    int64_t id = sqlite3_last_insert_rowid(db_);
    if (sqlite3_changes(db_) == 0) {
        // Duplicate (user_id, agent, text): fetch this user's existing row.
        int64_t replaced_by = 0;
        bool retired = false;
        {
            Stmt s(db_, "SELECT id, COALESCE(superseded_by, 0), archived "
                        "FROM memories WHERE user_id=? AND agent=? AND text=?");
            s.bind_int64(1, user_id);
            s.bind_text(2, agent);
            s.bind_text(3, text);
            if (s.step()) {
                id = s.col_int64(0);
                replaced_by = s.col_int64(1);
                retired = replaced_by != 0 || s.col_int64(2) != 0;
            }
        }
        // 7.32.2: saying again what was retired brings it back. Before, the
        // retired row's id came back and nothing changed — the person said
        // "Madrid" again and recall went on answering "Lisbon". The same
        // guards as supersede(), read the other way:
        //   - a tainted restatement never revives an untainted row (a page
        //     does not get to bring back what the person's side let go);
        //   - a row another memory replaced comes back only if this
        //     restatement could itself retire that replacement (untainted,
        //     or the replacement tainted; `user` if the replacement is), and
        //     then the replacement is what is retired, by the revived row.
        // The revived row takes the stronger provenance: untainted if this
        // statement is, `user` if this one is.
        if (retired && id > 0) {
            const bool new_user = source == "user";
            const bool revive = [&] {
                Stmt s(db_, R"sql(
                    SELECT 1 FROM memories o
                    WHERE o.id = ?1 AND (o.tainted = 1 OR ?2 = 0)
                      AND NOT EXISTS (
                          SELECT 1 FROM memories r
                          WHERE r.id = o.superseded_by AND r.user_id = o.user_id
                            AND r.superseded_by IS NULL AND r.archived = 0
                            AND NOT ((?2 = 0 OR r.tainted = 1)
                                     AND (r.source <> 'user' OR ?3 = 1)))
                )sql");
                s.bind_int64(1, id);
                s.bind_int64(2, prov.tainted ? 1 : 0);
                s.bind_int64(3, new_user ? 1 : 0);
                return s.step();
            }();
            if (revive) {
                {
                    Stmt s(db_, R"sql(
                        UPDATE memories SET superseded_by = NULL, superseded_at = NULL,
                            archived = 0,
                            origin  = CASE WHEN tainted = 1 AND ?2 = 0 THEN ?3 ELSE origin END,
                            tainted = CASE WHEN ?2 = 0 THEN 0 ELSE tainted END,
                            source  = CASE WHEN ?4 = 1 THEN 'user' ELSE source END
                        WHERE id = ?1
                    )sql");
                    s.bind_int64(1, id);
                    s.bind_int64(2, prov.tainted ? 1 : 0);
                    if (prov.origin.empty()) sqlite3_bind_null(s.p, 3);
                    else                     s.bind_text(3, prov.origin);
                    s.bind_int64(4, new_user ? 1 : 0);
                    s.step();
                }
                if (replaced_by != 0) {
                    Stmt s(db_, "UPDATE memories SET superseded_by = ?1, superseded_at = datetime('now') "
                                "WHERE id = ?2 AND user_id = ?3 AND superseded_by IS NULL");
                    s.bind_int64(1, id);
                    s.bind_int64(2, replaced_by);
                    s.bind_int64(3, user_id);
                    s.step();
                }
                std::cerr << "[memory] #" << id << " stated again: back in recall"
                          << (replaced_by ? ", #" + std::to_string(replaced_by) + " superseded by it" : "")
                          << "\n";
                if (have_vec) {
                    bool has_vec = false;
                    try {
                        Stmt v(db_, "SELECT 1 FROM vec_memories WHERE memory_id = ?");
                        v.bind_int64(1, id);
                        has_vec = v.step();
                    } catch (const std::exception&) {}
                    if (!has_vec) {
                        try { insert_vector(user_id, id, vec); }
                        catch (const std::exception&) {}
                    }
                }
            }
        }
        return id;  // vector already present (or backfill will handle it)
    }

    if (have_vec) {
        try { insert_vector(user_id, id, vec); }
        catch (const std::exception& e) {
            std::cerr << "[memory] vector insert failed for memory " << id
                      << ": " << e.what() << "\n";
        }
    }
    return id;
}

std::vector<MemoryStore::Memory> MemoryStore::recall(int64_t user_id,
                                                     const std::string& agent,
                                                     const std::string& query, int k,
                                                     bool touch) {
    if (query.empty() || k <= 0 || user_id <= 0) return {};

    // 5.0: whatever the flat search finds is the spine of the answer, and the
    // link expansion only ever appends to it — which is what makes "connected
    // memories cannot make recall worse" a property of the code instead of a
    // hope about the weights. Since 7.27 the only links are the host
    // collector's (a failure and the changes before it), and FTS term
    // matching runs only in keyword mode.
    auto widen = [&](std::vector<Memory> direct) {
        expand_links(user_id, agent, direct, k);
        std::stable_sort(direct.begin(), direct.end(),
                         [](const Memory& a, const Memory& b) { return a.score > b.score; });
        if (static_cast<int>(direct.size()) > k) direct.resize(k);
        if (touch) touch_recalled(direct);
        return direct;
    };

    std::vector<float> qvec;
    if (try_embed(query, qvec, /*query=*/true)) {
        std::lock_guard<std::mutex> lock(mu_);
        if (dim_ == static_cast<int>(qvec.size())) {
            auto results = recall_semantic(user_id, agent, qvec, k);
            if (!results.empty()) return widen(std::move(results));
        }
        // No vec table yet, dimension mismatch, or empty index → keyword.
        auto hits = recall_keyword(user_id, agent, query, k);
        fts_fill(user_id, agent, query, hits, k);
        return widen(std::move(hits));
    }

    std::lock_guard<std::mutex> lock(mu_);
    auto hits = recall_keyword(user_id, agent, query, k);
    fts_fill(user_id, agent, query, hits, k);
    return widen(std::move(hits));
}

// Called with mu_ held, from every path that hands memories back to an agent.
// This is what makes "never recalled" mean something to consolidate()'s prune
// step — an auto memory that has been useful at least once is kept.
void MemoryStore::touch_recalled(const std::vector<Memory>& hits) {
    if (hits.empty()) return;
    Stmt s(db_, "UPDATE memories SET recall_count = recall_count + 1, "
                "last_recalled_at = datetime('now') WHERE id = ?");
    for (const auto& m : hits) {
        sqlite3_reset(s.p);
        s.bind_int64(1, m.id);
        s.step();
    }
}

// ── connected memories (5.0) ─────────────────────────────────────────────────

namespace {

// How much of an anchor's score a memory reached through a link inherits. The
// property this number exists to guarantee is in the name: a memory found
// *through* another is evidence about that other one, never a better answer
// than it, so the product of decay and weight must stay below 1. 0.6 leaves a
// strongly-linked memory able to displace a weak direct hit — which is the
// feature — while keeping it under the hit it came from.
constexpr double LINK_DECAY = 0.6;

// Term matches enter below the weakest direct hit, so they can only fill slots
// the flat search left empty. Widening recall is worth doing; silently
// reordering what already worked is not, and this is the difference.
constexpr double FTS_CEILING = 0.9;

// The score FTS hits get when there were no direct hits at all — the "what do
// I know about X" case, where the term index is the only thing that answered.
constexpr double FTS_ALONE = 0.5;

// FTS5 treats a bare query as a term expression, so a user's question mark or
// quote is a syntax error rather than a search. Reduced to quoted terms, which
// is all recall needs: the vector search handles meaning, this handles words.
std::string fts_query(const std::string& raw) {
    std::string out;
    std::string term;
    auto flush = [&] {
        if (term.empty()) return;
        if (!out.empty()) out += " OR ";
        out += '"' + term + '"';
        term.clear();
    };
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c >= 128) term += static_cast<char>(c);
        else flush();
        if (term.size() > 64) flush();
    }
    flush();
    return out;
}

} // namespace

bool MemoryStore::link_memories(int64_t user_id, int64_t from_id, int64_t to_id,
                                const std::string& rel_type, double weight) {
    if (user_id <= 0 || from_id <= 0 || to_id <= 0 || from_id == to_id) return false;
    if (rel_type.empty()) return false;
    if (weight <= 0.0) return false;
    if (weight > 1.0) weight = 1.0;

    std::lock_guard<std::mutex> lock(mu_);

    // Both endpoints, one query, counted rather than fetched: a link whose
    // ends belong to two different accounts is the one thing here that must be
    // impossible, and "missing" and "not yours" have to be the same answer or
    // the return value becomes an existence oracle for other people's ids.
    {
        Stmt s(db_, "SELECT COUNT(*) FROM memories WHERE user_id = ? AND id IN (?, ?)");
        s.bind_int64(1, user_id);
        s.bind_int64(2, from_id);
        s.bind_int64(3, to_id);
        if (!s.step() || s.col_int64(0) != 2) return false;
    }

    // Normalized endpoint order, so (a,b) and (b,a) are one link rather than
    // two rows that both turn up when either end is read.
    const int64_t lo = std::min(from_id, to_id);
    const int64_t hi = std::max(from_id, to_id);

    Stmt s(db_, "INSERT INTO memory_links(from_id, to_id, rel_type, weight) "
                "VALUES(?,?,?,?) "
                "ON CONFLICT(from_id, to_id, rel_type) DO UPDATE SET weight = excluded.weight");
    s.bind_int64(1, lo);
    s.bind_int64(2, hi);
    s.bind_text(3, rel_type);
    s.bind_double(4, weight);
    s.step();
    return true;
}

bool MemoryStore::unlink_memories(int64_t user_id, int64_t from_id, int64_t to_id,
                                  const std::string& rel_type) {
    if (user_id <= 0) return false;
    std::lock_guard<std::mutex> lock(mu_);

    const int64_t lo = std::min(from_id, to_id);
    const int64_t hi = std::max(from_id, to_id);

    // The ownership predicate rides on the statement, like every other
    // destructive operation in this file: "not yours" and "not there" are the
    // same answer, and neither deletes anything.
    Stmt s(db_, R"sql(
        DELETE FROM memory_links
        WHERE from_id = ? AND to_id = ? AND rel_type = ?
          AND from_id IN (SELECT id FROM memories WHERE user_id = ?)
    )sql");
    s.bind_int64(1, lo);
    s.bind_int64(2, hi);
    s.bind_text(3, rel_type);
    s.bind_int64(4, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

std::vector<MemoryStore::Link> MemoryStore::links_of(int64_t user_id, int64_t id) {
    std::vector<Link> out;
    if (user_id <= 0 || id <= 0) return out;
    std::lock_guard<std::mutex> lock(mu_);

    // Either direction, and the joined endpoint must be the caller's too — the
    // stored link cannot span accounts today, but a read that assumes that
    // would be trusting a past invariant instead of checking the present one.
    Stmt s(db_, R"sql(
        SELECT CASE WHEN l.from_id = ?1 THEN l.to_id ELSE l.from_id END AS other_id,
               l.rel_type, l.weight, l.created_at
        FROM memory_links l
        JOIN memories anchor ON anchor.id = ?1 AND anchor.user_id = ?2
        JOIN memories other  ON other.id  = CASE WHEN l.from_id = ?1 THEN l.to_id ELSE l.from_id END
                            AND other.user_id = ?2
        WHERE l.from_id = ?1 OR l.to_id = ?1
        ORDER BY l.weight DESC, other_id
    )sql");
    s.bind_int64(1, id);
    s.bind_int64(2, user_id);
    while (s.step()) {
        Link l;
        l.other_id   = s.col_int64(0);
        l.rel_type   = s.col_text(1);
        l.weight     = s.col_double(2);
        l.created_at = s.col_text(3);
        out.push_back(std::move(l));
    }
    return out;
}

int64_t MemoryStore::count_links(int64_t user_id) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, R"sql(
        SELECT COUNT(*) FROM memory_links l
        JOIN memories m ON m.id = l.from_id
        WHERE m.user_id = ?
    )sql");
    s.bind_int64(1, user_id);
    return s.step() ? s.col_int64(0) : 0;
}

// One hop from what was already found. Appends; never reorders or drops.
void MemoryStore::expand_links(int64_t user_id, const std::string& agent,
                               std::vector<Memory>& hits, int k) {
    if (hits.empty()) return;

    // Snapshot the anchors before appending: expanding the memories we just
    // expanded into is what turns one hop into a walk of the whole graph, and
    // the far end of a chain is not what the query asked about.
    const size_t anchor_count = hits.size();
    std::set<int64_t> present;
    for (const auto& m : hits) present.insert(m.id);

    std::vector<Memory> found;
    for (size_t i = 0; i < anchor_count; ++i) {
        const Memory anchor = hits[i];
        // A memory copied out of a page is evidence of what the page said, not
        // a reason to pull the person's own memories in beside it.
        if (anchor.tainted) continue;

        Stmt s(db_, R"sql(
            SELECT m.id, m.agent, m.text, m.source, m.created_at, m.recall_count,
                   m.user_id, l.weight, m.origin, m.tainted
            FROM memory_links l
            JOIN memories m
              ON m.id = CASE WHEN l.from_id = ?1 THEN l.to_id ELSE l.from_id END
            WHERE (l.from_id = ?1 OR l.to_id = ?1)
              AND m.user_id = ?2
              AND m.superseded_by IS NULL AND m.archived = 0
            ORDER BY l.weight DESC
        )sql");
        s.bind_int64(1, anchor.id);
        s.bind_int64(2, user_id);

        while (s.step()) {
            Memory m;
            m.id           = s.col_int64(0);
            m.agent        = s.col_text(1);
            if (!agent.empty() && m.agent != agent) continue;
            if (present.count(m.id)) continue;
            m.text         = s.col_text(2);
            m.source       = s.col_text(3);
            m.created_at   = s.col_text(4);
            m.recall_count = s.col_int64(5);
            m.user_id      = s.col_int64(6);
            // Inherited, not computed: this memory did not match the query, so
            // it has no similarity of its own to report. What it has is a
            // relationship to something that did.
            m.score        = anchor.score * s.col_double(7) * LINK_DECAY;
            m.origin       = s.col_text(8);
            m.tainted      = s.col_int64(9) != 0;
            present.insert(m.id);
            found.push_back(std::move(m));
        }
        if (static_cast<int>(found.size()) >= k) break;
    }

    for (auto& m : found) hits.push_back(std::move(m));
}

// Term matches, in keyword mode only (7.27): with no embedder, or while a new
// one re-embeds the pool, the LIKE search above matches a whole sentence
// almost never. Appends below everything already found; see FTS_CEILING.
// Under semantic recall it is not run — on yoda it never added anything there.
void MemoryStore::fts_fill(int64_t user_id, const std::string& agent,
                           const std::string& query, std::vector<Memory>& hits, int k) {
    if (!fts_available_) return;
    if (static_cast<int>(hits.size()) >= k) return;

    const std::string expr = fts_query(query);
    if (expr.empty()) return;

    std::set<int64_t> present;
    double floor_score = 0.0;
    for (const auto& m : hits) {
        present.insert(m.id);
        if (floor_score == 0.0 || m.score < floor_score) floor_score = m.score;
    }
    const double base = hits.empty() ? FTS_ALONE : floor_score * FTS_CEILING;

    // memories_fts has no user partition of its own — it indexes text and
    // nothing else — so the scoping predicate lives entirely on this join. It
    // is the only thing standing between one account's search terms and
    // another account's memories.
    std::string sql = R"sql(
        SELECT m.id, m.agent, m.text, m.source, m.created_at, m.recall_count, m.user_id,
               m.origin, m.tainted
        FROM memories_fts f
        JOIN memories m ON m.id = f.rowid
        WHERE memories_fts MATCH ? AND m.user_id = ?
          AND m.superseded_by IS NULL AND m.archived = 0
    )sql";
    if (!agent.empty()) sql += " AND m.agent = ?";
    sql += " ORDER BY bm25(memories_fts) LIMIT ?";

    try {
        Stmt s(db_, sql.c_str());
        int i = 1;
        s.bind_text(i++, expr);
        s.bind_int64(i++, user_id);
        if (!agent.empty()) s.bind_text(i++, agent);
        s.bind_int64(i, k * 4);

        int rank = 0;
        while (s.step() && static_cast<int>(hits.size()) < k) {
            Memory m;
            m.id = s.col_int64(0);
            if (present.count(m.id)) continue;
            m.agent        = s.col_text(1);
            m.text         = s.col_text(2);
            m.source       = s.col_text(3);
            m.created_at   = s.col_text(4);
            m.recall_count = s.col_int64(5);
            m.user_id      = s.col_int64(6);
            m.origin       = s.col_text(7);
            m.tainted      = s.col_int64(8) != 0;
            // Strictly decreasing in bm25 order, and strictly below `base`, so
            // term matches rank among themselves without ever interleaving
            // with the direct hits.
            m.score = base * (1.0 - 0.01 * (++rank));
            hits.push_back(std::move(m));
        }
    } catch (const std::exception& e) {
        // A malformed MATCH expression must not take the recall with it: the
        // caller still has its direct hits, which is the answer it had before
        // term matching existed.
        std::cerr << "[memory] term match skipped: " << e.what() << "\n";
    }
}

// The embedding model's vector of a fixed text, kept in meta: if the embedder
// in use no longer reproduces it, the stored vectors came from another model
// (or quantisation, or document prefix) and are meaningless for its queries.
// Measured on yoda's pool: nomic → Qwen3-Embedding is 768 → 1024 dimensions,
// but a same-dimension swap would have gone unnoticed before this.
namespace {
constexpr const char* kEmbedCanary =
    "Funes embedding canary: the quick brown fox jumps over the lazy dog.";
constexpr double kCanarySame = 0.999;

std::string encode_vector(const std::vector<float>& v) {
    std::ostringstream o;
    o.precision(9);
    for (size_t i = 0; i < v.size(); ++i) o << (i ? "," : "") << v[i];
    return o.str();
}

std::vector<float> decode_vector(const std::string& s) {
    std::vector<float> v;
    std::istringstream in(s);
    std::string part;
    while (std::getline(in, part, ',')) {
        try { v.push_back(std::stof(part)); } catch (...) { return {}; }
    }
    return v;
}

double cosine(const std::vector<float>& a, const std::vector<float>& b) {
    double dot = 0, na = 0, nb = 0;
    for (size_t i = 0; i < a.size(); ++i) { dot += a[i] * b[i]; na += a[i] * a[i]; nb += b[i] * b[i]; }
    return (na > 0 && nb > 0) ? dot / std::sqrt(na * nb) : 0.0;
}
} // namespace

MemoryStore::EmbedSync MemoryStore::sync_embedding_model() {
    std::vector<float> now;
    if (!try_embed(kEmbedCanary, now)) return EmbedSync::Unchecked;   // outside the lock

    std::lock_guard<std::mutex> lock(mu_);
    std::vector<float> before;
    {
        Stmt s(db_, "SELECT value FROM meta WHERE key='embed_canary'");
        if (s.step()) before = decode_vector(s.col_text(0));
    }
    // No canary yet (a database from before 7.26): its vectors can only be
    // judged by their dimension. Same dimension is taken as same model —
    // the upgrade itself changes nothing else.
    const bool same = before.empty()
        ? (dim_ == 0 || dim_ == static_cast<int>(now.size()))
        : (before.size() == now.size() && cosine(before, now) >= kCanarySame);

    if (!same) {
        std::cerr << "[memory] the embedding model changed (" << dim_ << " → " << now.size()
                  << " dimensions); dropping the vector index, the backfill re-embeds "
                     "every memory (texts are untouched)\n";
        exec_or_throw(db_, "DROP TABLE IF EXISTS vec_memories;");
        exec_or_throw(db_, "DELETE FROM meta WHERE key='embed_dim';");
        dim_ = 0;
    }
    Stmt w(db_, "INSERT OR REPLACE INTO meta(key, value) VALUES('embed_canary', ?)");
    w.bind_text(1, encode_vector(now));
    w.step();
    return same ? EmbedSync::Same : EmbedSync::Rebuilt;
}

std::vector<MemoryStore::Memory> MemoryStore::recall_semantic(
    int64_t user_id, const std::string& agent, const std::vector<float>& qvec, int k) {
    // The user_id predicate is a vec0 PARTITION KEY (see ensure_vec_table), so
    // unlike an ordinary column it *can* sit alongside MATCH — the KNN runs
    // inside this user's partition instead of across everybody's and being
    // filtered afterwards. That keeps the candidate pool below a per-user
    // budget rather than a shared one, which is what stops recall quality
    // decaying as accounts are added.
    //
    // The agent filter is still applied after the fact (agent is not a
    // partition key), so the over-fetch stays: it has to survive that filter
    // *and* give source-weighted re-ranking a real pool to work with —
    // stopping at exactly k in raw-similarity order would fetch the pool but
    // never let a lower-similarity/higher-weight memory displace anything.
    const int fetch_k = k * 8;

    Stmt s(db_, R"sql(
        SELECT m.id, m.agent, m.text, m.source, m.created_at, v.distance,
               m.recall_count, m.user_id, m.origin, m.tainted,
               m.superseded_by IS NULL AND m.archived = 0
        FROM vec_memories v
        JOIN memories m ON m.id = v.memory_id
        WHERE v.user_id = ? AND v.embedding MATCH ? AND v.k = ?
        ORDER BY v.distance
    )sql");
    s.bind_int64(1, user_id);
    s.bind_blob(2, qvec.data(), qvec.size() * sizeof(float));
    s.bind_int64(3, fetch_k);

    std::vector<Memory> out;
    while (s.step()) {
        if (!agent.empty() && s.col_text(1) != agent) continue;
        // Belt and braces: the partition key already scoped the KNN, but the
        // join could still surface a row whose vector was written under the
        // wrong partition by an older build. Cross-user leakage is the one
        // failure here that must not be possible.
        if (s.col_int64(7) != user_id) continue;
        // Retired (superseded or archived). Filtered here rather than in the
        // WHERE: vec0 takes its k before any join predicate would apply, and
        // the over-fetch above is what leaves room for this.
        if (s.col_int64(10) == 0) continue;
        Memory m;
        m.id         = s.col_int64(0);
        m.agent      = s.col_text(1);
        m.text       = s.col_text(2);
        m.source     = s.col_text(3);
        m.created_at   = s.col_text(4);
        double similarity = 1.0 - s.col_double(5);  // cosine distance → similarity
        m.recall_count  = s.col_int64(6);
        m.user_id       = s.col_int64(7);
        m.origin        = s.col_text(8);
        m.tainted       = s.col_int64(9) != 0;
        // The similarity, unweighted (7.26). A 1.3 boost for taught
        // memories put long, loosely related notes above the memory that
        // answered: on yoda's pool recall@6 was 0.55 weighted, 0.77 not
        // (tests/memory_eval/memory_lab). Taint is shown, not scored.
        m.score         = similarity;
        out.push_back(std::move(m));
    }

    std::stable_sort(out.begin(), out.end(),
                      [](const Memory& a, const Memory& b) { return a.score > b.score; });
    if (static_cast<int>(out.size()) > k) out.resize(k);
    return out;
}

std::vector<MemoryStore::Memory> MemoryStore::recall_keyword(
    int64_t user_id, const std::string& agent, const std::string& query, int k) {
    std::string sql =
        "SELECT id, agent, text, source, created_at, recall_count, user_id, origin, tainted "
        "FROM memories WHERE user_id = ? AND text LIKE ? ESCAPE '\\' "
        "AND superseded_by IS NULL AND archived = 0";
    if (!agent.empty()) sql += " AND agent = ?";
    sql += " ORDER BY id DESC LIMIT ?";

    Stmt s(db_, sql.c_str());
    int i = 1;
    s.bind_int64(i++, user_id);
    s.bind_text(i++, like_pattern(query));
    if (!agent.empty()) s.bind_text(i++, agent);
    s.bind_int64(i, k);

    std::vector<Memory> out;
    while (s.step()) {
        Memory m;
        m.id           = s.col_int64(0);
        m.agent        = s.col_text(1);
        m.text         = s.col_text(2);
        m.source       = s.col_text(3);
        m.created_at   = s.col_text(4);
        m.recall_count = s.col_int64(5);
        m.user_id      = s.col_int64(6);
        m.origin       = s.col_text(7);
        m.tainted      = s.col_int64(8) != 0;
        // Keyword mode has no similarity to report, but a hit still needs a
        // score: link expansion inherits it (5.0), and a list of zeroes would
        // make every expanded memory rank equal to the memory it came from.
        // One for all, so the order is the newest-first this query produced.
        m.score        = 1.0;
        out.push_back(std::move(m));
    }
    return out;
}

std::vector<MemoryStore::Memory> MemoryStore::list(int64_t user_id,
                                                   const std::string& agent,
                                                   int limit, int offset) {
    std::lock_guard<std::mutex> lock(mu_);

    std::string sql = "SELECT id, agent, text, source, created_at, recall_count, user_id, "
                      "origin, tainted, superseded_by, archived, cited_count "
                      "FROM memories WHERE user_id = ?";
    if (!agent.empty()) sql += " AND agent = ?";
    sql += " ORDER BY id DESC LIMIT ? OFFSET ?";

    Stmt s(db_, sql.c_str());
    int i = 1;
    s.bind_int64(i++, user_id);
    if (!agent.empty()) s.bind_text(i++, agent);
    s.bind_int64(i++, limit);
    s.bind_int64(i, offset);

    std::vector<Memory> out;
    while (s.step()) {
        Memory m;
        m.id           = s.col_int64(0);
        m.agent        = s.col_text(1);
        m.text         = s.col_text(2);
        m.source       = s.col_text(3);
        m.created_at   = s.col_text(4);
        m.recall_count = s.col_int64(5);
        m.user_id      = s.col_int64(6);
        m.origin       = s.col_text(7);
        m.tainted      = s.col_int64(8) != 0;
        m.superseded_by = s.col_int64(9);
        m.archived     = s.col_int64(10) != 0;
        m.cited_count  = s.col_int64(11);
        out.push_back(std::move(m));
    }
    return out;
}

bool MemoryStore::forget(int64_t user_id, int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    // The ownership predicate is on the DELETE itself rather than a SELECT
    // first: a check-then-act would be a race, and this way "not yours" and
    // "not there" are the same zero-rows-changed result the caller reports as
    // 404 — so the endpoint can't be used to probe which ids exist.
    Stmt s(db_, "DELETE FROM memories WHERE id = ? AND user_id = ?");
    s.bind_int64(1, id);
    s.bind_int64(2, user_id);
    s.step();
    const bool deleted = sqlite3_changes(db_) > 0;

    // Only drop the vector once the row it belongs to is confirmed gone —
    // otherwise a delete aimed at someone else's memory would still strip
    // their embedding and silently downgrade them to keyword recall.
    if (deleted && dim_ != 0) {
        Stmt v(db_, "DELETE FROM vec_memories WHERE memory_id = ?");
        v.bind_int64(1, id);
        v.step();
    }
    return deleted;
}

int64_t MemoryStore::count(int64_t user_id, const std::string& agent) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = "SELECT COUNT(*) FROM memories WHERE 1=1";
    if (user_id >= 0)       sql += " AND user_id = ?";
    if (!agent.empty())     sql += " AND agent = ?";
    Stmt s(db_, sql.c_str());
    int i = 1;
    if (user_id >= 0)   s.bind_int64(i++, user_id);
    if (!agent.empty()) s.bind_text(i, agent);
    s.step();
    return s.col_int64(0);
}

std::vector<int64_t> MemoryStore::user_ids_with_memories() {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT DISTINCT user_id FROM memories ORDER BY user_id");
    std::vector<int64_t> out;
    while (s.step()) out.push_back(s.col_int64(0));
    return out;
}

int64_t MemoryStore::count_missing_vectors() {
    if (!embedder_) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    // dim_ == 0 means the vec table has not been sized yet (no vector has ever
    // been written), so every memory is missing one.
    Stmt s(db_, dim_ == 0
        ? "SELECT COUNT(*) FROM memories"
        : "SELECT COUNT(*) FROM memories m "
          "LEFT JOIN vec_memories v ON v.memory_id = m.id "
          "WHERE v.memory_id IS NULL");
    return s.step() ? s.col_int64(0) : 0;
}

size_t MemoryStore::backfill_embeddings(size_t max_items) {
    if (!embedder_) return 0;

    // Collect candidates under the lock, embed outside it. user_id travels
    // with each row so the vector lands in its owner's partition — a backfill
    // that guessed would quietly file everyone's vectors under one user and
    // make recall miss for the rest.
    struct Pending { int64_t id; int64_t user_id; std::string text; };
    std::vector<Pending> missing;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::string sql = (dim_ == 0)
            ? "SELECT id, user_id, text FROM memories ORDER BY id LIMIT ?"
            : "SELECT m.id, m.user_id, m.text FROM memories m "
              "LEFT JOIN vec_memories v ON v.memory_id = m.id "
              "WHERE v.memory_id IS NULL ORDER BY m.id LIMIT ?";
        Stmt s(db_, sql.c_str());
        s.bind_int64(1, static_cast<int64_t>(max_items));
        while (s.step())
            missing.push_back({s.col_int64(0), s.col_int64(1), s.col_text(2)});
    }

    size_t done = 0;
    for (const auto& p : missing) {
        std::vector<float> vec;
        if (!try_embed(p.text, vec)) break;  // endpoint down — stop, retry later
        std::lock_guard<std::mutex> lock(mu_);
        try {
            insert_vector(p.user_id, p.id, vec);
            ++done;
        } catch (const std::exception& e) {
            std::cerr << "[memory] backfill failed for memory " << p.id
                      << ": " << e.what() << "\n";
            break;
        }
    }
    return done;
}

// ── consolidation ─────────────────────────────────────────────────────────────

int MemoryStore::prune_stale(const ConsolidationOptions& opt) {
    if (opt.prune_after_days < 0) return 0;   // pruning disabled

    std::lock_guard<std::mutex> lock(mu_);

    // source='user' is protected: an explicit `remember` call is a decision,
    // not a byproduct, and age says nothing about whether it still matters.
    // Consolidated rows are protected for the same reason — they were merged
    // deliberately, and re-merging then deleting would lose the fact entirely.
    std::string sql =
        "SELECT id FROM memories WHERE source = 'auto' AND recall_count = 0 "
        "AND created_at <= datetime('now', ?)";   // <= so days=0 means "any age"
    if (opt.user_id >= 0)   sql += " AND user_id = ?";
    if (!opt.agent.empty()) sql += " AND agent = ?";

    std::vector<int64_t> ids;
    {
        Stmt s(db_, sql.c_str());
        int i = 1;
        s.bind_text(i++, "-" + std::to_string(opt.prune_after_days) + " days");
        if (opt.user_id >= 0)   s.bind_int64(i++, opt.user_id);
        if (!opt.agent.empty()) s.bind_text(i, opt.agent);
        while (s.step()) ids.push_back(s.col_int64(0));
    }
    if (ids.empty()) return 0;

    Stmt del_mem(db_, "DELETE FROM memories WHERE id = ?");
    for (int64_t id : ids) {
        if (dim_ != 0) {
            Stmt v(db_, "DELETE FROM vec_memories WHERE memory_id = ?");
            v.bind_int64(1, id);
            v.step();
        }
        sqlite3_reset(del_mem.p);
        del_mem.bind_int64(1, id);
        del_mem.step();
    }
    return static_cast<int>(ids.size());
}

MemoryStore::ConsolidationReport MemoryStore::consolidate(
    const MergeFn& merge, const ConsolidationOptions& opt) {
    ConsolidationReport report;

    // Consolidating "every user" means consolidating each user's pool in turn,
    // never one pool spanning accounts: two people stating the same fact are
    // two facts, and handing both to the model would write one person's
    // wording into the other's memory.
    if (opt.user_id < 0) {
        for (int64_t uid : user_ids_with_memories()) {
            ConsolidationOptions per_user = opt;
            per_user.user_id = uid;
            ConsolidationReport r = consolidate(merge, per_user);
            report.clusters_seen += r.clusters_seen;
            report.merged       += r.merged;
            report.pruned       += r.pruned;
            report.kept         += r.kept;
        }
        return report;
    }

    // Step 1 — near-duplicate merge. Needs vectors: in keyword-only mode there
    // is nothing to cluster on, so this is skipped and only the prune runs.
    if (merge && semantic_available() && dim_ != 0) {
        std::vector<int64_t> candidates;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::string sql = "SELECT m.id FROM memories m "
                              "JOIN vec_memories v ON v.memory_id = m.id "
                              "WHERE m.user_id = ? AND m.superseded_by IS NULL "
                              "AND m.archived = 0";
            if (!opt.agent.empty()) sql += " AND m.agent = ?";
            sql += " ORDER BY m.id";
            Stmt s(db_, sql.c_str());
            s.bind_int64(1, opt.user_id);
            if (!opt.agent.empty()) s.bind_text(2, opt.agent);
            while (s.step()) candidates.push_back(s.col_int64(0));
        }

        std::set<int64_t> claimed;
        for (int64_t seed : candidates) {
            if (report.clusters_seen >= static_cast<int>(opt.max_clusters)) break;
            if (claimed.count(seed)) continue;

            // Neighbours of `seed` above the similarity floor, same agent.
            std::vector<Memory> cluster;
            {
                std::lock_guard<std::mutex> lock(mu_);
                std::vector<float> vec;
                {
                    Stmt s(db_, "SELECT embedding FROM vec_memories WHERE memory_id = ?");
                    s.bind_int64(1, seed);
                    if (!s.step()) continue;
                    vec = s.col_floats(0);
                }
                if (vec.empty() || static_cast<int>(vec.size()) != dim_) continue;

                Stmt s(db_, R"sql(
                    SELECT m.id, m.agent, m.text, m.source, m.created_at, v.distance,
                           m.tainted, m.superseded_by IS NULL AND m.archived = 0
                    FROM vec_memories v
                    JOIN memories m ON m.id = v.memory_id
                    WHERE v.user_id = ? AND v.embedding MATCH ? AND v.k = 8
                    ORDER BY v.distance
                )sql");
                s.bind_int64(1, opt.user_id);
                s.bind_blob(2, vec.data(), vec.size() * sizeof(float));

                std::string seed_agent;
                while (s.step()) {
                    Memory m;
                    m.id         = s.col_int64(0);
                    m.agent      = s.col_text(1);
                    m.text       = s.col_text(2);
                    m.source     = s.col_text(3);
                    m.created_at = s.col_text(4);
                    m.score      = 1.0 - s.col_double(5);
                    m.tainted    = s.col_int64(6) != 0;
                    if (m.id == seed) seed_agent = m.agent;
                    // Merging a retired memory into a live one would bring it back.
                    if (s.col_int64(7) == 0) continue;
                    if (claimed.count(m.id)) continue;
                    if (m.score < opt.min_similarity) continue;
                    cluster.push_back(std::move(m));
                }
                // Cross-agent near-duplicates are not duplicates: the same
                // sentence means different things in two agents' histories.
                cluster.erase(std::remove_if(cluster.begin(), cluster.end(),
                                             [&](const Memory& m) { return m.agent != seed_agent; }),
                              cluster.end());
            }

            if (cluster.size() < 2) continue;
            ++report.clusters_seen;
            for (const auto& m : cluster) claimed.insert(m.id);

            std::vector<std::string> texts;
            for (const auto& m : cluster) texts.push_back(m.text);

            std::string merged;
            try {
                merged = merge(texts);
            } catch (const std::exception& e) {
                // A failed merge call must not abort the run: the cluster is
                // untouched and the next run will see it again.
                std::cerr << "[memory] consolidation merge failed: " << e.what() << "\n";
                continue;
            }
            if (merged.empty() || merged.rfind("KEEP ALL", 0) == 0) {
                ++report.kept;
                continue;
            }

            std::vector<float> merged_vec;
            const bool have_vec = try_embed(merged, merged_vec);  // outside the lock

            std::lock_guard<std::mutex> lock(mu_);
            try {
                exec_or_throw(db_, "BEGIN IMMEDIATE");
                int64_t new_id = 0;
                {
                    // A merge inherits taint from any of its parts: rewording a
                    // page's claim alongside the person's own does not make it
                    // theirs.
                    const bool any_tainted = std::any_of(cluster.begin(), cluster.end(),
                        [](const Memory& m) { return m.tainted; });
                    Stmt s(db_, "INSERT OR IGNORE INTO memories"
                                "(user_id, agent, text, source, origin, tainted) "
                                "VALUES(?,?,?,'consolidated','consolidated',?)");
                    s.bind_int64(1, opt.user_id);
                    s.bind_text(2, cluster.front().agent);
                    s.bind_text(3, merged);
                    s.bind_int64(4, any_tainted ? 1 : 0);
                    s.step();
                    new_id = sqlite3_last_insert_rowid(db_);
                    if (sqlite3_changes(db_) == 0) {
                        // The merged sentence already exists verbatim: keep the
                        // existing row and still drop the originals.
                        Stmt e(db_, "SELECT id FROM memories WHERE user_id=? AND agent=? "
                                    "AND text=?");
                        e.bind_int64(1, opt.user_id);
                        e.bind_text(2, cluster.front().agent);
                        e.bind_text(3, merged);
                        if (e.step()) new_id = e.col_int64(0);
                    }
                }
                for (const auto& m : cluster) {
                    if (m.id == new_id) continue;
                    Stmt v(db_, "DELETE FROM vec_memories WHERE memory_id = ?");
                    v.bind_int64(1, m.id);
                    v.step();
                    Stmt d(db_, "DELETE FROM memories WHERE id = ?");
                    d.bind_int64(1, m.id);
                    d.step();
                }
                exec_or_throw(db_, "COMMIT");
                report.merged += static_cast<int>(cluster.size());

                // Outside the transaction on purpose: a missing vector is
                // recoverable (backfill_embeddings picks it up), a half-applied
                // merge is not.
                if (have_vec) {
                    try { insert_vector(opt.user_id, new_id, merged_vec); }
                    catch (const std::exception& e) {
                        std::cerr << "[memory] merged-vector insert failed for " << new_id
                                  << ": " << e.what() << "\n";
                    }
                }
            } catch (const std::exception& e) {
                sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
                std::cerr << "[memory] consolidation cluster rolled back: " << e.what() << "\n";
            }
        }
    }

    // Step 2 — prune. Runs with or without an embedder.
    report.pruned = prune_stale(opt);
    // Step 3 — archive what no reply ever drew on.
    report.archived = archive_uncited(opt);
    return report;
}

// ── tool results ──────────────────────────────────────────────────────────────

int64_t MemoryStore::store_result(int64_t user_id, const std::string& session,
                                  const std::string& agent, const std::string& tool,
                                  const std::string& text) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "INSERT INTO tool_results(user_id, session, agent, tool, text) "
                "VALUES(?,?,?,?,?)");
    s.bind_int64(1, user_id);
    s.bind_text(2, session);
    s.bind_text(3, agent);
    s.bind_text(4, tool);
    s.bind_text(5, text);
    s.step();
    return sqlite3_last_insert_rowid(db_);
}

std::optional<std::string> MemoryStore::get_result(int64_t user_id,
                                                   const std::string& session,
                                                   int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    // Both predicates are isolation boundaries, not optimisations: a result id
    // from another conversation must read as "not found", and so must one from
    // another account. Session alone was enough while there was one user;
    // session ids are client-supplied strings, so two accounts can hold the
    // same one.
    Stmt s(db_, "SELECT text FROM tool_results WHERE id = ? AND session = ? "
                "AND user_id = ?");
    s.bind_int64(1, id);
    s.bind_text(2, session);
    s.bind_int64(3, user_id);
    if (!s.step()) return std::nullopt;
    return s.col_text(0);
}

int MemoryStore::prune_results(int64_t user_id, const std::string& session) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "DELETE FROM tool_results WHERE session = ? AND user_id = ?");
    s.bind_text(1, session);
    s.bind_int64(2, user_id);
    s.step();
    return sqlite3_changes(db_);
}

int MemoryStore::prune_results_older_than(int days) {
    if (days < 0) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    // <= rather than <, so days=0 means "drop them all" — a usable switch, and
    // the second of slack it adds at any other value is meaningless here.
    Stmt s(db_, "DELETE FROM tool_results WHERE created_at <= datetime('now', ?)");
    s.bind_text(1, "-" + std::to_string(days) + " days");
    s.step();
    return sqlite3_changes(db_);
}

// ── conversation history ──────────────────────────────────────────────────────

void MemoryStore::append_turn(int64_t user_id, const std::string& session,
                              const std::string& agent, const std::string& role,
                              const std::string& content, const std::string& origin) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "INSERT INTO turns(user_id, session, agent, role, content, origin) "
                "VALUES(?,?,?,?,?,?)");
    s.bind_int64(1, user_id);
    s.bind_text(2, session);
    s.bind_text(3, agent);
    s.bind_text(4, role);
    s.bind_text(5, content);
    s.bind_text(6, origin);
    s.step();
}

namespace {
void split_origins(const std::string& joined, std::set<std::string>& out) {
    size_t pos = 0;
    while (pos < joined.size()) {
        size_t end = joined.find(',', pos);
        if (end == std::string::npos) end = joined.size();
        if (end > pos) out.insert(joined.substr(pos, end - pos));
        pos = end + 1;
    }
}
} // namespace

std::set<std::string> MemoryStore::history_origins(int64_t user_id, const std::string& session,
                                                   int n, bool with_summary) {
    std::lock_guard<std::mutex> lock(mu_);
    std::set<std::string> out;
    {
        // The same window recent_turns() loads: what the model will see.
        Stmt s(db_, R"sql(
            SELECT origin FROM (
                SELECT origin FROM turns
                WHERE user_id = ? AND session = ? AND role IN ('user','assistant')
                ORDER BY id DESC LIMIT ?
            ) WHERE origin != ''
        )sql");
        s.bind_int64(1, user_id);
        s.bind_text(2, session);
        s.bind_int64(3, n);
        while (s.step()) split_origins(s.col_text(0), out);
    }
    if (with_summary) {
        Stmt s(db_, "SELECT origin FROM session_summaries WHERE session = ? AND user_id = ?");
        s.bind_text(1, session);
        s.bind_int64(2, user_id);
        if (s.step()) split_origins(s.col_text(0), out);
    }
    return out;
}

std::vector<ChatMessage> MemoryStore::recent_turns(int64_t user_id,
                                                   const std::string& session, int n) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, R"sql(
        SELECT role, content FROM (
            SELECT id, role, content FROM turns
            WHERE user_id = ? AND session = ? AND role IN ('user','assistant')
            ORDER BY id DESC LIMIT ?
        ) ORDER BY id ASC
    )sql");
    s.bind_int64(1, user_id);
    s.bind_text(2, session);
    s.bind_int64(3, n);

    std::vector<ChatMessage> out;
    while (s.step()) {
        ChatMessage m;
        m.role    = s.col_text(0);
        m.content = s.col_text(1);
        out.push_back(std::move(m));
    }
    return out;
}

int64_t MemoryStore::turn_count(int64_t user_id, const std::string& session) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT COUNT(*) FROM turns WHERE user_id = ? AND session = ? "
                "AND role IN ('user','assistant')");
    s.bind_int64(1, user_id);
    s.bind_text(2, session);
    s.step();
    return s.col_int64(0);
}

void MemoryStore::prune_turns(int64_t user_id, const std::string& session, int keep) {
    if (keep < 0) keep = 0;
    std::lock_guard<std::mutex> lock(mu_);
    // The pruned turns were folded into the summary first (context_compressor),
    // so what they had read moves there with their text.
    {
        std::set<std::string> folded;
        Stmt q(db_, R"sql(
            SELECT origin FROM turns WHERE user_id = ? AND session = ? AND origin != '' AND id NOT IN (
                SELECT id FROM turns WHERE user_id = ? AND session = ? ORDER BY id DESC LIMIT ?)
        )sql");
        q.bind_int64(1, user_id);
        q.bind_text(2, session);
        q.bind_int64(3, user_id);
        q.bind_text(4, session);
        q.bind_int64(5, keep);
        while (q.step()) split_origins(q.col_text(0), folded);
        if (!folded.empty()) {
            Stmt cur(db_, "SELECT origin FROM session_summaries WHERE session = ? AND user_id = ?");
            cur.bind_text(1, session);
            cur.bind_int64(2, user_id);
            if (cur.step()) split_origins(cur.col_text(0), folded);
            std::string joined;
            for (const auto& o : folded) joined += (joined.empty() ? "" : ",") + o;
            Stmt u(db_, "UPDATE session_summaries SET origin = ? WHERE session = ? AND user_id = ?");
            u.bind_text(1, joined);
            u.bind_text(2, session);
            u.bind_int64(3, user_id);
            u.step();
        }
    }
    Stmt s(db_, R"sql(
        DELETE FROM turns WHERE user_id = ? AND session = ? AND id NOT IN (
            SELECT id FROM turns WHERE user_id = ? AND session = ?
            ORDER BY id DESC LIMIT ?
        )
    )sql");
    s.bind_int64(1, user_id);
    s.bind_text(2, session);
    s.bind_int64(3, user_id);
    s.bind_text(4, session);
    s.bind_int64(5, keep);
    s.step();
}

MemoryStore::PurgeReport MemoryStore::purge_user(int64_t user_id, bool apply) {
    PurgeReport report;
    std::lock_guard<std::mutex> lock(mu_);
    exec_or_throw(db_, "BEGIN IMMEDIATE");
    try {
        auto has_table = [&](const char* name) {
            Stmt s(db_, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
            s.bind_text(1, name);
            return s.step();
        };
        // The guard is here, in the same transaction as the DELETEs, not only
        // in the CLI: a live account's data is never this function's to take.
        bool live = false, retired = false;
        if (has_table("users")) {
            Stmt s(db_, "SELECT 1 FROM users WHERE id = ?");
            s.bind_int64(1, user_id);
            live = s.step();
        }
        if (has_table("retired_user_ids")) {
            Stmt s(db_, "SELECT 1 FROM retired_user_ids WHERE id = ?");
            s.bind_int64(1, user_id);
            retired = s.step();
        }
        // A dry run may count a live account (userdel --purge shows what
        // would go before deleting anything); only the DELETEs need it gone.
        if (apply && (live || !retired || user_id <= 0)) {
            report.refused = live ? "id " + std::to_string(user_id) + " is a live account — delete it first (funes userdel)"
                                  : "id " + std::to_string(user_id) + " is not a deleted account (not in retired_user_ids)";
            exec_or_throw(db_, "ROLLBACK");
            return report;
        }

        // Vectors first, while `memories` still says which are this account's
        // — and by the partition key as well, so an orphan vector (a memory
        // deleted around the index) goes too. Through vec0, one row at a
        // time: its shadow tables pack many rows into one chunk.
        std::set<int64_t> vec_ids;
        if (dim_ != 0 && has_table("vec_memories_rowids")) {
            {
                Stmt s(db_, "SELECT memory_id FROM vec_memories WHERE user_id = ?");
                s.bind_int64(1, user_id);
                while (s.step()) vec_ids.insert(s.col_int64(0));
            }
            {
                Stmt s(db_, "SELECT v.memory_id FROM vec_memories v "
                            "JOIN memories m ON m.id = v.memory_id WHERE m.user_id = ?");
                s.bind_int64(1, user_id);
                while (s.step()) vec_ids.insert(s.col_int64(0));
            }
        }
        report.rows.emplace_back("vec_memories", static_cast<int64_t>(vec_ids.size()));
        {
            // Links have no user_id: they belong to the memories they join
            // and go with them (ON DELETE CASCADE).
            Stmt s(db_, "SELECT COUNT(*) FROM memory_links WHERE from_id IN "
                        "(SELECT id FROM memories WHERE user_id = ?1) OR to_id IN "
                        "(SELECT id FROM memories WHERE user_id = ?1)");
            s.bind_int64(1, user_id);
            report.rows.emplace_back("memory_links", s.step() ? s.col_int64(0) : 0);
        }
        const auto tables = funes::sqlite::tables_with_user_id(db_);
        for (const auto& t : tables) {
            Stmt s(db_, ("SELECT COUNT(*) FROM " + funes::sqlite::quoted(t) +
                         " WHERE user_id = ?").c_str());
            s.bind_int64(1, user_id);
            report.rows.emplace_back(t, s.step() ? s.col_int64(0) : 0);
        }
        if (apply) {
            for (int64_t id : vec_ids) {
                Stmt s(db_, "DELETE FROM vec_memories WHERE memory_id = ?");
                s.bind_int64(1, id);
                s.step();
            }
            // `memories` before the rest: its triggers clear memories_fts and
            // its foreign keys clear memory_links.
            {
                Stmt s(db_, "DELETE FROM memories WHERE user_id = ?");
                s.bind_int64(1, user_id);
                s.step();
            }
            for (const auto& t : tables) {
                if (t == "memories") continue;
                Stmt s(db_, ("DELETE FROM " + funes::sqlite::quoted(t) +
                             " WHERE user_id = ?").c_str());
                s.bind_int64(1, user_id);
                s.step();
            }
        }
        exec_or_throw(db_, apply ? "COMMIT" : "ROLLBACK");
    } catch (...) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    return report;
}

MemoryStore::CronCleanup MemoryStore::cleanup_cron_history(const CronCleanupOptions& opt) {
    CronCleanup report;
    const int64_t user_id = opt.user_id;

    // Collected first, deleted after — delete_session() and forget() each take
    // the mutex themselves, so iterating a live statement while calling them
    // would deadlock. The set is small (one row per firing) so holding it in
    // memory costs nothing.
    struct Target { int64_t user_id; std::string session; int64_t turns; };
    std::vector<Target> sessions;
    std::vector<std::pair<int64_t, int64_t>> memories;   // (user_id, memory id)
    {
        std::lock_guard<std::mutex> lock(mu_);
        {
            std::string sql =
                "SELECT user_id, session, COUNT(*) FROM turns "
                "WHERE session LIKE ?";
            if (user_id >= 0) sql += " AND user_id = ?";
            sql += " GROUP BY user_id, session";
            Stmt s(db_, sql.c_str());
            s.bind_text(1, std::string(CRON_SESSION_PREFIX) + "%");
            if (user_id >= 0) s.bind_int64(2, user_id);
            while (s.step())
                sessions.push_back({s.col_int64(0), s.col_text(1), s.col_int64(2)});
        }
        {
            // source='auto' as well as the preamble: an explicit `remember`
            // made *by* a scheduled job is a fact the job deliberately stored,
            // not the transcript-echo this is here to remove. Only the echo
            // quotes the preamble back, and only auto-memories are echoes.
            std::string sql =
                "SELECT user_id, id FROM memories "
                "WHERE source = 'auto' AND text LIKE ?";
            if (user_id >= 0) sql += " AND user_id = ?";
            Stmt s(db_, sql.c_str());
            s.bind_text(1, std::string("User said: \"") + CRON_TASK_PREAMBLE + "%");
            if (user_id >= 0) s.bind_int64(2, user_id);
            while (s.step()) memories.emplace_back(s.col_int64(0), s.col_int64(1));
        }
    }

    // Sessions are counted either way — a dry run should report what is
    // there, and the caller decides separately whether to act on it.
    for (const auto& t : sessions) {
        report.sessions += 1;
        report.turns    += t.turns;
        if (!opt.dry_run && opt.drop_sessions) delete_session(t.user_id, t.session);
    }
    for (const auto& [uid, id] : memories) {
        report.memories += 1;
        if (!opt.dry_run) forget(uid, id);
    }
    return report;
}

std::vector<MemoryStore::SessionRef>
MemoryStore::sessions_with_prefix(int64_t user_id, const std::string& prefix) {
    std::vector<SessionRef> out;
    if (prefix.empty()) return out;   // never "every session"
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = "SELECT user_id, session, COUNT(*) FROM turns "
                      "WHERE substr(session, 1, ?) = ?";
    if (user_id >= 0) sql += " AND user_id = ?";
    sql += " GROUP BY user_id, session ORDER BY user_id, session";
    Stmt s(db_, sql.c_str());
    s.bind_int64(1, static_cast<int64_t>(prefix.size()));
    s.bind_text(2, prefix);
    if (user_id >= 0) s.bind_int64(3, user_id);
    while (s.step()) out.push_back({s.col_int64(0), s.col_text(1), s.col_int64(2)});
    return out;
}

int64_t MemoryStore::delete_session(int64_t user_id, const std::string& session) {
    if (user_id <= 0 || session.empty()) return 0;
    std::lock_guard<std::mutex> lock(mu_);

    // One transaction: a conversation half-deleted — turns gone, summary left
    // behind — would come back as an empty session carrying the summary of
    // what the user asked to erase.
    exec_or_throw(db_, "BEGIN IMMEDIATE;");
    int64_t removed = 0;
    try {
        // user_id sits on the DELETE itself rather than in a check before it,
        // the same as forget(): a check-then-act is a race, and this way a
        // session name belonging to another account simply matches no rows.
        {
            Stmt s(db_, "DELETE FROM turns WHERE user_id = ? AND session = ?");
            s.bind_int64(1, user_id);
            s.bind_text(2, session);
            s.step();
            removed = sqlite3_changes(db_);
        }
        {
            Stmt s(db_, "DELETE FROM session_summaries WHERE user_id = ? AND session = ?");
            s.bind_int64(1, user_id);
            s.bind_text(2, session);
            s.step();
        }
        {
            Stmt s(db_, "DELETE FROM tool_results WHERE user_id = ? AND session = ?");
            s.bind_int64(1, user_id);
            s.bind_text(2, session);
            s.step();
        }
        exec_or_throw(db_, "COMMIT;");
    } catch (...) {
        exec_or_throw(db_, "ROLLBACK;");
        throw;
    }
    return removed;
}

// ── rolling summary ───────────────────────────────────────────────────────────

std::string MemoryStore::get_summary(int64_t user_id, const std::string& session) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT summary FROM session_summaries WHERE session = ? AND user_id = ?");
    s.bind_text(1, session);
    s.bind_int64(2, user_id);
    return s.step() ? s.col_text(0) : "";
}

void MemoryStore::set_summary(int64_t user_id, const std::string& session,
                              const std::string& agent, const std::string& summary) {
    std::lock_guard<std::mutex> lock(mu_);
    // The conflict target is (user_id, session), the table's primary key since
    // the rebuild in migrate(). Two accounts using the same session id now get
    // a row each, so no guard on the UPDATE arm is needed — before the rebuild
    // the target was `session` alone and the second account silently stored
    // nothing at all.
    Stmt s(db_, R"sql(
        INSERT INTO session_summaries(session, user_id, agent, summary, updated_at)
        VALUES (?, ?, ?, ?, datetime('now'))
        ON CONFLICT(user_id, session) DO UPDATE SET
            summary = excluded.summary, updated_at = excluded.updated_at
    )sql");
    s.bind_text(1, session);
    s.bind_int64(2, user_id);
    s.bind_text(3, agent);
    s.bind_text(4, summary);
    s.step();
}

// ── sessions ───────────────────────────────────────────────────────────────────

std::vector<MemoryStore::SessionSummary> MemoryStore::list_sessions(int64_t user_id,
                                                                    int limit,
                                                                    bool include_cron) {
    std::lock_guard<std::mutex> lock(mu_);

    // The filter goes inside the grouped subquery, not outside it: applied
    // after the LIMIT it would return short pages on a database where the
    // newest sessions are all scheduled runs, which on a busy scheduler is
    // most of them.
    const std::string cron_filter = include_cron
        ? std::string()
        : std::string(" AND session NOT LIKE '") + CRON_SESSION_PREFIX + "%'";

    Stmt s(db_, (std::string(R"sql(
        SELECT g.session, g.last_at, g.cnt,
               (SELECT content FROM turns
                WHERE session = g.session AND user_id = ? AND role = 'user'
                ORDER BY id ASC LIMIT 1) AS preview
        FROM (
            SELECT session, MAX(created_at) AS last_at, MAX(id) AS last_id, COUNT(*) AS cnt
            FROM turns
            WHERE user_id = ? AND role IN ('user', 'assistant'))sql")
        + cron_filter + R"sql(
            GROUP BY session
        ) g
        ORDER BY g.last_at DESC, g.last_id DESC
        LIMIT ?
    )sql").c_str());
    s.bind_int64(1, user_id);
    s.bind_int64(2, user_id);
    s.bind_int64(3, limit);

    constexpr size_t kMaxPreviewBytes = 120;
    std::vector<SessionSummary> out;
    while (s.step()) {
        SessionSummary summary;
        summary.session         = s.col_text(0);
        summary.last_message_at = s.col_text(1);
        summary.turn_count      = s.col_int64(2);
        summary.preview         = s.col_text(3);
        if (summary.preview.size() > kMaxPreviewBytes) {
            funes::truncate_utf8_safe(summary.preview, kMaxPreviewBytes);
            summary.preview += "…";
        }
        out.push_back(std::move(summary));
    }
    return out;
}

// ── cron jobs ──────────────────────────────────────────────────────────────────

namespace {

MemoryStore::CronJob cron_job_from_row(Stmt& s) {
    MemoryStore::CronJob job;
    job.id          = s.col_int64(0);
    job.name        = s.col_text(1);
    job.kind        = s.col_text(2);
    job.agent       = s.col_text(3);
    job.task        = s.col_text(4);
    job.command     = s.col_text(5);
    job.schedule    = s.col_text(6);
    job.running     = s.col_int64(7) != 0;
    job.next_run_at = s.col_int64(8);
    job.last_run_at = s.col_int64(9);
    job.last_status = s.col_text(10);
    job.last_output = s.col_text(11);
    job.user_id     = s.col_int64(12);
    job.script      = s.col_text(13);
    job.script_args = s.col_text(14);
    const std::string req = s.col_text(15);
    for (size_t a = 0; a < req.size();) {
        size_t b = req.find(',', a);
        if (b == std::string::npos) b = req.size();
        if (b > a) job.require_tools.push_back(req.substr(a, b - a));
        a = b + 1;
    }
    job.once    = s.col_int64(16) != 0;
    job.done_at = s.col_int64(17);
    job.once_failures = s.col_int64(18);
    // A blob that is not a list of well-formed keys allows nothing — never "*".
    if (auto a = funes::parse_allow(s.col_text(19))) job.allow = std::move(*a);
    else job.allow.clear();
    return job;
}

// Order matters: cron_job_from_row reads by index. New columns go on the end,
// because an older database gets them from add_column_if_missing and SQLite
// appends there too.
constexpr const char* kCronJobColumns =
    "id, name, kind, agent, task, command, schedule, running, "
    "next_run_at, last_run_at, last_status, last_output, user_id, "
    "script, script_args, require_tools, once, done_at, once_failures, allow";

} // namespace

int64_t MemoryStore::create_cron_job(const CronJob& job) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, R"sql(
        INSERT INTO cron_jobs(name, kind, agent, task, command, script, script_args,
                              schedule, created_at, next_run_at, user_id, require_tools, once, allow)
        VALUES (?,?,?,?,?,?,?,?,strftime('%s','now'),?,?,?,?,?)
    )sql");
    s.bind_text(1, job.name);
    s.bind_text(2, job.kind);
    s.bind_text(3, job.agent);
    s.bind_text(4, job.task);
    s.bind_text(5, job.command);
    s.bind_text(6, job.script);
    s.bind_text(7, job.script_args);
    s.bind_text(8, job.schedule);
    s.bind_int64(9, job.next_run_at);
    s.bind_int64(10, job.user_id);
    std::string req;
    for (const auto& t : job.require_tools) req += (req.empty() ? "" : ",") + t;
    s.bind_text(11, req);
    s.bind_int64(12, job.once ? 1 : 0);
    s.bind_text(13, funes::allow_to_json(job.allow));
    s.step();
    return sqlite3_last_insert_rowid(db_);
}

bool MemoryStore::set_cron_job_allow(int64_t user_id, int64_t id,
                                     const std::vector<std::string>& allow) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = "UPDATE cron_jobs SET allow = ? WHERE id = ?";
    if (user_id >= 0) sql += " AND user_id = ?";
    Stmt s(db_, sql.c_str());
    s.bind_text(1, funes::allow_to_json(allow));
    s.bind_int64(2, id);
    if (user_id >= 0) s.bind_int64(3, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

std::vector<MemoryStore::CronJob> MemoryStore::list_cron_jobs(int64_t user_id) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = std::string("SELECT ") + kCronJobColumns + " FROM cron_jobs";
    if (user_id >= 0) sql += " WHERE user_id = ?";
    sql += " ORDER BY id DESC";
    Stmt s(db_, sql.c_str());
    if (user_id >= 0) s.bind_int64(1, user_id);
    std::vector<CronJob> out;
    while (s.step()) out.push_back(cron_job_from_row(s));
    return out;
}

bool MemoryStore::delete_cron_job(int64_t user_id, int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    // user_id < 0 is the admin path (cancel any job). Otherwise the owner
    // predicate is on the DELETE, so cancelling someone else's scheduled job
    // is indistinguishable from cancelling one that doesn't exist.
    std::string sql = "DELETE FROM cron_jobs WHERE id = ?";
    if (user_id >= 0) sql += " AND user_id = ?";
    Stmt s(db_, sql.c_str());
    s.bind_int64(1, id);
    if (user_id >= 0) s.bind_int64(2, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

bool MemoryStore::reschedule_cron_job(int64_t user_id, int64_t id,
                                      const std::string& schedule, int64_t next_run_at) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = "UPDATE cron_jobs SET schedule = ?, next_run_at = ? WHERE id = ?";
    if (user_id >= 0) sql += " AND user_id = ?";
    Stmt s(db_, sql.c_str());
    s.bind_text(1, schedule);
    s.bind_int64(2, next_run_at);
    s.bind_int64(3, id);
    if (user_id >= 0) s.bind_int64(4, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

std::vector<MemoryStore::CronJob> MemoryStore::due_cron_jobs(int64_t now) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, (std::string("SELECT ") + kCronJobColumns +
                " FROM cron_jobs WHERE running = 0 AND done_at = 0 "
                "AND next_run_at <= ? ORDER BY next_run_at").c_str());
    s.bind_int64(1, now);
    std::vector<CronJob> out;
    while (s.step()) out.push_back(cron_job_from_row(s));
    return out;
}

std::optional<MemoryStore::CronJob> MemoryStore::get_cron_job(int64_t user_id, int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sql = std::string("SELECT ") + kCronJobColumns +
                      " FROM cron_jobs WHERE id = ?";
    if (user_id >= 0) sql += " AND user_id = ?";
    Stmt s(db_, sql.c_str());
    s.bind_int64(1, id);
    if (user_id >= 0) s.bind_int64(2, user_id);
    if (!s.step()) return std::nullopt;
    return cron_job_from_row(s);
}

void MemoryStore::mark_cron_job_running(int64_t id, bool running) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "UPDATE cron_jobs SET running = ? WHERE id = ?");
    s.bind_int64(1, running ? 1 : 0);
    s.bind_int64(2, id);
    s.step();
}

bool MemoryStore::claim_cron_job(int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "UPDATE cron_jobs SET running = 1 WHERE id = ? AND running = 0");
    s.bind_int64(1, id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

int MemoryStore::clear_stale_cron_runs() {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "UPDATE cron_jobs SET running = 0 WHERE running = 1");
    s.step();
    return sqlite3_changes(db_);
}

void MemoryStore::record_cron_job_run(int64_t id, bool ok, const std::string& output_preview,
                                      int64_t next_run_at, bool scheduled) {
    std::lock_guard<std::mutex> lock(mu_);
    // A one-shot is done when it succeeds, or when a scheduled failure is its
    // MAX_ONCE_ATTEMPTS-th (7.32.2); until then it stays due at the next
    // match. The note on the output says which, so list_jobs and the
    // incident evidence carry it.
    Stmt s(db_, R"sql(
        UPDATE cron_jobs SET
            last_run_at = strftime('%s','now'),
            last_status = ?1,
            last_output = ?2 || CASE
                WHEN once = 0 OR ?5 = 1 OR ?6 = 0 THEN ''
                WHEN once_failures + 1 >= ?4 THEN
                    char(10) || '[one-shot job: gave up after ' || ?4 || ' failed attempts]'
                ELSE char(10) || '[one-shot job: attempt ' || (once_failures + 1) || ' of ' || ?4 ||
                     ' failed; it runs again at the next match]' END,
            next_run_at = ?3,
            done_at = CASE
                WHEN once = 1 AND (?5 = 1 OR (?6 = 1 AND once_failures + 1 >= ?4))
                    THEN strftime('%s','now') ELSE done_at END,
            once_failures = CASE WHEN once = 1 AND ?5 = 0 AND ?6 = 1
                                 THEN once_failures + 1 ELSE once_failures END
        WHERE id = ?7
    )sql");
    s.bind_text(1, ok ? "ok" : "error");
    s.bind_text(2, output_preview);
    s.bind_int64(3, next_run_at);
    s.bind_int64(4, MAX_ONCE_ATTEMPTS);
    s.bind_int64(5, ok ? 1 : 0);
    s.bind_int64(6, scheduled ? 1 : 0);
    s.bind_int64(7, id);
    s.step();
}
