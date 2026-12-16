// =============================================================================
// src/core/users.cpp — accounts, auth tokens, WhatsApp identity (implementation)
// =============================================================================

#include "users.h"
#include "password.h"
#include "sqlite3.h"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <stdexcept>

// ── small sqlite helpers ──────────────────────────────────────────────────────
// Deliberately a local copy of memory.cpp's helpers rather than a shared
// header: they are 30 lines, and hoisting them into a common utility would
// couple two stores that otherwise share nothing but a file path.

namespace {

struct Stmt {
    sqlite3_stmt* p = nullptr;
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &p, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("sqlite prepare failed: ") +
                                     sqlite3_errmsg(db) + " — SQL: " + sql);
    }
    ~Stmt() { sqlite3_finalize(p); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    void bind_text(int i, const std::string& s) {
        sqlite3_bind_text(p, i, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
    }
    void bind_int64(int i, int64_t v) { sqlite3_bind_int64(p, i, v); }
    bool step() {
        int rc = sqlite3_step(p);
        if (rc == SQLITE_ROW)  return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(std::string("sqlite step failed: rc=") + std::to_string(rc));
    }
    std::string col_text(int i) {
        const unsigned char* t = sqlite3_column_text(p, i);
        return t ? reinterpret_cast<const char*>(t) : "";
    }
    int64_t col_int64(int i) { return sqlite3_column_int64(p, i); }
};

void exec_or_throw(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown sqlite error";
        sqlite3_free(err);
        throw std::runtime_error("sqlite exec failed: " + msg + " — SQL: " + sql);
    }
}

// The columns of `users`, in the order read_user() expects. The password hash
// is deliberately absent: it is only ever selected by the one query that needs
// it (verify_login), so it cannot leak into a User handed to the API.
const char USER_COLUMNS[] =
    "id, username, display_name, role, permissions, created_at, locale";

UserStore::User read_user(Stmt& s) {
    UserStore::User u;
    u.id           = s.col_int64(0);
    u.username     = s.col_text(1);
    u.display_name = s.col_text(2);
    u.role         = s.col_text(3);
    u.permissions  = s.col_text(4);
    u.created_at   = s.col_text(5);
    u.locale       = s.col_text(6);
    if (u.locale.empty()) u.locale = "en";
    return u;
}

// ALTER TABLE ADD COLUMN is not idempotent and SQLite has no IF NOT EXISTS for
// it, so check the current shape first. Same helper as memory.cpp's, kept
// local rather than shared: these are two independent connections to one file
// and neither should have to include the other's header to migrate itself.
void add_column_if_missing(sqlite3* db, const char* table, const char* column,
                           const char* decl) {
    Stmt s(db, ("PRAGMA table_info(" + std::string(table) + ")").c_str());
    while (s.step())
        if (s.col_text(1) == column) return;
    exec_or_throw(db, ("ALTER TABLE " + std::string(table) + " ADD COLUMN " +
                       column + " " + decl + ";").c_str());
}

// Every ordinary table on this file with a user_id column — MemoryStore's,
// proposals, the extraction queue, whatever a later version adds — found by
// asking SQLite rather than listed, so a new per-user table is covered without
// anyone remembering this function. Virtual tables are skipped: vec0 and FTS5
// need modules this connection may not have loaded. Their shadow tables are
// ordinary but carry no user_id column (vec0 keeps the partition key as
// `partition00`), so the vectors are not counted here at all — until 7.32.2
// this comment said they were. MemoryStore::purge_user counts and removes
// them through the vec0 table (sqlite_util.h has the same function for it).
std::vector<std::string> tables_with_user_id(sqlite3* db) {
    std::vector<std::string> names;
    {
        Stmt s(db, "SELECT name FROM sqlite_master WHERE type = 'table' "
                   "AND name NOT LIKE 'sqlite_%' AND sql NOT LIKE 'CREATE VIRTUAL%'");
        while (s.step()) names.push_back(s.col_text(0));
    }
    std::vector<std::string> out;
    for (const auto& n : names) {
        Stmt s(db, "SELECT 1 FROM pragma_table_info(?) WHERE name = 'user_id'");
        s.bind_text(1, n);
        if (s.step()) out.push_back(n);
    }
    return out;
}

std::string quoted(const std::string& name) {
    std::string q = "\"";
    for (char c : name) { q += c; if (c == '"') q += '"'; }
    return q + "\"";
}

// BEGIN IMMEDIATE … COMMIT, rolled back on any throw. Immediate so that the
// id chosen below is still free when it is inserted: `funes useradd` and the
// server (ensure_system_account) are two processes on one file.
struct ImmediateTxn {
    sqlite3* db;
    bool done = false;
    explicit ImmediateTxn(sqlite3* d) : db(d) { exec_or_throw(db, "BEGIN IMMEDIATE"); }
    void commit() { exec_or_throw(db, "COMMIT"); done = true; }
    ~ImmediateTxn() { if (!done) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
};

} // namespace

// ── construction / schema ─────────────────────────────────────────────────────

UserStore::UserStore(const std::string& db_path) {
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        throw std::runtime_error("Cannot open user database '" + db_path + "': " + msg);
    }

    exec_or_throw(db_, "PRAGMA journal_mode=WAL;");
    exec_or_throw(db_, "PRAGMA busy_timeout=5000;");
    exec_or_throw(db_, "PRAGMA foreign_keys=ON;");
    migrate();
}

UserStore::~UserStore() {
    if (db_) sqlite3_close(db_);
}

void UserStore::migrate() {
    // ON DELETE CASCADE on both child tables is what makes delete_user() safe:
    // a token or jid mapping surviving its user would authenticate a request
    // as a row that no longer exists. foreign_keys=ON above is required for
    // this to be enforced — SQLite ignores it otherwise.
    exec_or_throw(db_, R"sql(
        CREATE TABLE IF NOT EXISTS users (
            id            INTEGER PRIMARY KEY,
            username      TEXT NOT NULL UNIQUE COLLATE NOCASE,
            display_name  TEXT NOT NULL DEFAULT '',
            password_hash TEXT NOT NULL,
            role          TEXT NOT NULL DEFAULT 'member',
            permissions   TEXT NOT NULL DEFAULT '{}',
            created_at    TEXT NOT NULL DEFAULT (datetime('now'))
        );
        CREATE TABLE IF NOT EXISTS auth_tokens (
            token      TEXT PRIMARY KEY,
            user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
            created_at TEXT NOT NULL DEFAULT (datetime('now')),
            expires_at TEXT NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_auth_tokens_user ON auth_tokens(user_id);
        CREATE TABLE IF NOT EXISTS jid_users (
            chat_jid TEXT PRIMARY KEY,
            user_id  INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE
        );
        CREATE TABLE IF NOT EXISTS uid_users (
            uid      INTEGER PRIMARY KEY,
            user_id  INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE
        );
    )sql");

    // 5.0: the language this account is addressed in. Defaults to 'en' so an
    // existing install keeps the behaviour it had — everything up to 5.0 was
    // hardcoded English, and a migration that silently switched somebody's
    // assistant into another language would be a worse surprise than the
    // wrong default.
    add_column_if_missing(db_, "users", "locale", "TEXT NOT NULL DEFAULT 'en'");

    // 7.32.1: the ids of deleted accounts, never handed out again. `users.id`
    // is a plain INTEGER PRIMARY KEY, so SQLite gave the next account
    // max(id)+1 — deleting the newest account and creating another handed the
    // newcomer the old one's memories, conversations, files and cron jobs,
    // all keyed by a bare user_id. AUTOINCREMENT would need a rebuild of
    // `users`, and with foreign_keys=ON a careless rebuild cascades away every
    // session and jid mapping; a side table needs nothing rebuilt and is
    // idempotent on an existing database. next_user_id() reads it.
    exec_or_throw(db_, R"sql(
        CREATE TABLE IF NOT EXISTS retired_user_ids (
            id         INTEGER PRIMARY KEY,
            username   TEXT NOT NULL,
            deleted_at TEXT NOT NULL DEFAULT (datetime('now'))
        );
    )sql");
}

int64_t UserStore::next_user_id() {
    int64_t hi = 0;
    auto take = [&](const std::string& sql) {
        Stmt s(db_, sql.c_str());
        if (s.step()) hi = std::max(hi, s.col_int64(0));
    };
    take("SELECT COALESCE(MAX(id), 0) FROM users");
    take("SELECT COALESCE(MAX(id), 0) FROM retired_user_ids");
    // And any id some table still holds data for: an account deleted before
    // retired_user_ids existed left its rows behind with no tombstone. Not
    // while there are no accounts at all — the pre-4.0 migrations give legacy
    // data to user #1 before anyone exists, and the first account must be #1
    // to own it (ensure_system_account's comment).
    bool any_user = false;
    {
        Stmt s(db_, "SELECT EXISTS(SELECT 1 FROM users)");
        any_user = s.step() && s.col_int64(0) != 0;
    }
    if (any_user)
        for (const auto& t : tables_with_user_id(db_))
            take("SELECT COALESCE(MAX(user_id), 0) FROM " + quoted(t));
    return hi + 1;
}

namespace funes {

// "es", "pt-BR" — a language subtag, optionally a region. Deliberately narrow:
// this string is read back out into a model prompt and into an i18n filename,
// so anything that is not obviously a locale is refused rather than escaped.
bool valid_locale(const std::string& s) {
    if (s.size() < 2 || s.size() > 5) return false;
    if (!std::islower(static_cast<unsigned char>(s[0])) ||
        !std::islower(static_cast<unsigned char>(s[1]))) return false;
    if (s.size() == 2) return true;
    if (s.size() != 5 || s[2] != '-') return false;
    return std::isupper(static_cast<unsigned char>(s[3])) &&
           std::isupper(static_cast<unsigned char>(s[4]));
}

// The language a locale names, for a sentence a model reads. Unknown codes
// come back as the code itself: "Reply in pt-BR" is worse English than "Reply
// in Portuguese" but it is still an instruction the model can act on, which
// beats silently dropping the locale of a language nobody listed here.
std::string language_name(const std::string& locale) {
    const std::string lang = locale.substr(0, 2);
    if (lang == "en") return "English";
    if (lang == "es") return "Spanish";
    if (lang == "pt") return "Portuguese";
    if (lang == "fr") return "French";
    if (lang == "de") return "German";
    if (lang == "it") return "Italian";
    if (lang == "ca") return "Catalan";
    if (lang == "nl") return "Dutch";
    if (lang == "gl") return "Galician";
    if (lang == "eu") return "Basque";
    return locale;
}

} // namespace funes

bool UserStore::set_locale(int64_t user_id, const std::string& locale) {
    if (!funes::valid_locale(locale)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "UPDATE users SET locale = ? WHERE id = ? AND role != 'system'");
    s.bind_text(1, locale);
    s.bind_int64(2, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

// ── accounts ──────────────────────────────────────────────────────────────────

int64_t UserStore::create_user(const std::string& username, const std::string& password,
                               const std::string& display_name, const std::string& role) {
    if (username.empty() || password.empty()) return 0;
    if (role != ROLE_ADMIN && role != ROLE_MEMBER) return 0;

    // Hash outside the lock: PBKDF2 is ~200ms by design, and holding the
    // store's mutex for it would serialise every other caller behind a login.
    const std::string hash = funes::hash_password(password);

    std::lock_guard<std::mutex> lock(mu_);
    ImmediateTxn txn(db_);
    {
        Stmt taken(db_, "SELECT 1 FROM users WHERE username = ?");
        taken.bind_text(1, username);
        if (taken.step()) return 0;   // the "username taken" signal the header documents
    }
    const int64_t id = next_user_id();
    Stmt s(db_, "INSERT INTO users(id, username, password_hash, display_name, role) "
                "VALUES(?, ?, ?, ?, ?)");
    s.bind_int64(1, id);
    s.bind_text(2, username);
    s.bind_text(3, hash);
    s.bind_text(4, display_name);
    s.bind_text(5, role);
    s.step();
    txn.commit();
    return id;
}

std::optional<UserStore::User> UserStore::find_by_username(const std::string& username) {
    if (username.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, (std::string("SELECT ") + USER_COLUMNS +
                 " FROM users WHERE username = ? AND role != 'system'").c_str());
    s.bind_text(1, username);
    if (!s.step()) return std::nullopt;
    return read_user(s);
}

std::optional<UserStore::User> UserStore::find_by_id(int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, (std::string("SELECT ") + USER_COLUMNS +
                 " FROM users WHERE id = ? AND role != 'system'").c_str());
    s.bind_int64(1, id);
    if (!s.step()) return std::nullopt;
    return read_user(s);
}

int64_t UserStore::ensure_system_account(const std::string& username) {
    if (username.empty()) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    {
        Stmt s(db_, "SELECT id, role FROM users WHERE username = ?");
        s.bind_text(1, username);
        if (s.step()) return s.col_text(1) == ROLE_SYSTEM ? s.col_int64(0) : 0;
    }
    // Never before a person exists: the pre-4.0 migrations hand legacy
    // memories and workspace files to user #1 (MemoryStore::ADMIN_USER_ID),
    // so #1 has to be somebody, not the machine.
    {
        Stmt s(db_, "SELECT COUNT(*) FROM users WHERE role != 'system'");
        if (!s.step() || s.col_int64(0) == 0) return 0;
    }
    // "!" is not a hash verify_password can accept (no PBKDF2 prefix), and
    // verify_login does not look at system rows anyway: two locks, one door.
    ImmediateTxn txn(db_);
    const int64_t id = next_user_id();
    Stmt s(db_, "INSERT OR IGNORE INTO users(id, username, password_hash, display_name, role) "
                "VALUES(?, ?, '!', ?, 'system')");
    s.bind_int64(1, id);
    s.bind_text(2, username);
    s.bind_text(3, username);
    s.step();
    const bool inserted = sqlite3_changes(db_) > 0;
    txn.commit();
    return inserted ? id : 0;
}

std::optional<UserStore::User> UserStore::verify_login(const std::string& username,
                                                       const std::string& password) {
    if (username.empty() || password.empty()) return std::nullopt;

    std::string hash;
    {
        std::lock_guard<std::mutex> lock(mu_);
        Stmt s(db_, "SELECT password_hash FROM users WHERE username = ? AND role != 'system'");
        s.bind_text(1, username);
        if (!s.step()) return std::nullopt;
        hash = s.col_text(0);
    }
    // Verify outside the lock, for the same reason create_user hashes outside
    // it: a wrong password must not be able to stall every other request.
    if (!funes::verify_password(password, hash)) return std::nullopt;
    return find_by_username(username);
}

bool UserStore::set_password(int64_t user_id, const std::string& password) {
    if (password.empty()) return false;
    const std::string hash = funes::hash_password(password);

    std::lock_guard<std::mutex> lock(mu_);
    ImmediateTxn txn(db_);
    {
        Stmt s(db_, "UPDATE users SET password_hash = ? WHERE id = ? AND role != 'system'");
        s.bind_text(1, hash);
        s.bind_int64(2, user_id);
        s.step();
        if (sqlite3_changes(db_) == 0) return false;
    }
    // 7.32.2: and every session the account had. A password is changed
    // because someone else may have it — or a cookie — and before this the
    // old sessions kept working for their full 30 days.
    {
        Stmt s(db_, "DELETE FROM auth_tokens WHERE user_id = ?");
        s.bind_int64(1, user_id);
        s.step();
    }
    txn.commit();
    return true;
}

bool UserStore::set_permissions(int64_t user_id, const std::string& permissions_json) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "UPDATE users SET permissions = ? WHERE id = ? AND role != 'system'");
    s.bind_text(1, permissions_json);
    s.bind_int64(2, user_id);
    s.step();
    return sqlite3_changes(db_) > 0;
}

bool UserStore::delete_user(int64_t id, std::vector<std::string>* removed_jobs) {
    std::lock_guard<std::mutex> lock(mu_);
    ImmediateTxn txn(db_);
    std::string username;
    {
        Stmt s(db_, "SELECT username FROM users WHERE id = ? AND role != 'system'");
        s.bind_int64(1, id);
        if (!s.step()) return false;
        username = s.col_text(0);
    }
    // auth_tokens, jid_users and uid_users cascade (see migrate()).
    {
        Stmt s(db_, "DELETE FROM users WHERE id = ? AND role != 'system'");
        s.bind_int64(1, id);
        s.step();
    }
    {
        Stmt s(db_, "INSERT OR IGNORE INTO retired_user_ids(id, username) VALUES(?, ?)");
        s.bind_int64(1, id);
        s.bind_text(2, username);
        s.step();
    }
    // The account's scheduled jobs go with it, in the same transaction: until
    // 7.32.1 they kept firing as a deleted owner, with a member's default
    // permissions. cron_jobs is MemoryStore's table; on a database where it
    // does not exist yet there is nothing to stop.
    bool has_cron = false;
    {
        Stmt s(db_, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'cron_jobs'");
        has_cron = s.step();
    }
    if (has_cron) {
        if (removed_jobs) {
            Stmt s(db_, "SELECT id, name FROM cron_jobs WHERE user_id = ? ORDER BY id");
            s.bind_int64(1, id);
            while (s.step())
                removed_jobs->push_back("#" + std::to_string(s.col_int64(0)) + " " + s.col_text(1));
        }
        Stmt s(db_, "DELETE FROM cron_jobs WHERE user_id = ?");
        s.bind_int64(1, id);
        s.step();
    }
    txn.commit();
    return true;
}

std::vector<std::pair<std::string, int64_t>> UserStore::data_left_by(int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::pair<std::string, int64_t>> out;
    for (const auto& t : tables_with_user_id(db_)) {
        Stmt s(db_, ("SELECT COUNT(*) FROM " + quoted(t) + " WHERE user_id = ?").c_str());
        s.bind_int64(1, id);
        if (s.step() && s.col_int64(0) > 0) out.emplace_back(t, s.col_int64(0));
    }
    return out;
}

bool UserStore::is_retired(int64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT 1 FROM retired_user_ids WHERE id = ?");
    s.bind_int64(1, id);
    return s.step();
}

std::vector<UserStore::User> UserStore::list_users() {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, (std::string("SELECT ") + USER_COLUMNS +
                 " FROM users WHERE role != 'system' ORDER BY id").c_str());
    std::vector<User> out;
    while (s.step()) out.push_back(read_user(s));
    return out;
}

int64_t UserStore::count() {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT COUNT(*) FROM users WHERE role != 'system'");
    return s.step() ? s.col_int64(0) : 0;
}

// ── tokens ────────────────────────────────────────────────────────────────────

std::string UserStore::create_token(int64_t user_id, int ttl_days) {
    const std::string token = funes::random_token(32);

    std::lock_guard<std::mutex> lock(mu_);
    // Expiry is computed by SQLite rather than in C++ so it is written in the
    // same clock and format resolve_token() compares against.
    // The row holds the hash, the caller gets the token (see sha256_hex in
    // password.h). A pre-5.0.1 database holds plain tokens in this column;
    // they simply stop resolving, which costs every browser one sign-in and
    // is the right outcome for a credential that was sitting in the clear.
    Stmt s(db_, "INSERT INTO auth_tokens(token, user_id, expires_at) "
                "VALUES(?, ?, datetime('now', ?))");
    s.bind_text(1, funes::sha256_hex(token));
    s.bind_int64(2, user_id);
    s.bind_text(3, std::to_string(ttl_days) + " days");
    s.step();
    if (sqlite3_changes(db_) == 0) return "";
    return token;
}

std::optional<UserStore::User> UserStore::resolve_token(const std::string& token) {
    if (token.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(mu_);
    // The expiry predicate lives in the query, not in a later branch: an
    // expired token must read as "no such token" on the one code path every
    // authenticated request uses, whether or not the purge has ever run.
    // The join is what makes a token whose user was deleted resolve to
    // nothing even if foreign keys were somehow off.
    Stmt s(db_, (std::string("SELECT u.") + "id, u.username, u.display_name, u.role, "
                 "u.permissions, u.created_at, u.locale "
                 "FROM auth_tokens t JOIN users u ON u.id = t.user_id "
                 "WHERE t.token = ? AND t.expires_at > datetime('now')").c_str());
    s.bind_text(1, funes::sha256_hex(token));
    if (!s.step()) return std::nullopt;
    return read_user(s);
}

bool UserStore::revoke_token(const std::string& token) {
    if (token.empty()) return false;
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "DELETE FROM auth_tokens WHERE token = ?");
    s.bind_text(1, funes::sha256_hex(token));
    s.step();
    return sqlite3_changes(db_) > 0;
}

int UserStore::purge_expired_tokens() {
    std::lock_guard<std::mutex> lock(mu_);
    exec_or_throw(db_, "DELETE FROM auth_tokens WHERE expires_at <= datetime('now');");
    return sqlite3_changes(db_);
}

// ── WhatsApp identity ─────────────────────────────────────────────────────────

bool UserStore::map_jid(const std::string& chat_jid, int64_t user_id) {
    if (chat_jid.empty()) return false;
    std::lock_guard<std::mutex> lock(mu_);
    // REPLACE so remapping a number to a different person moves the row
    // instead of failing or leaving two. The foreign key is what refuses a
    // mapping to a user that doesn't exist.
    try {
        Stmt s(db_, "INSERT OR REPLACE INTO jid_users(chat_jid, user_id) VALUES(?, ?)");
        s.bind_text(1, chat_jid);
        s.bind_int64(2, user_id);
        s.step();
        return sqlite3_changes(db_) > 0;
    } catch (const std::exception&) {
        return false;  // FOREIGN KEY constraint failed — unknown user_id
    }
}

std::optional<UserStore::User> UserStore::resolve_jid(const std::string& chat_jid) {
    if (chat_jid.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(mu_);
    // u.locale too (7.32.2): without it read_user filled in "en", and every
    // WhatsApp reply was in English whatever the account's language.
    Stmt s(db_, "SELECT u.id, u.username, u.display_name, u.role, u.permissions, "
                "u.created_at, u.locale FROM jid_users j JOIN users u ON u.id = j.user_id "
                "WHERE j.chat_jid = ? AND u.role != 'system'");
    s.bind_text(1, chat_jid);
    if (!s.step()) return std::nullopt;
    return read_user(s);
}

bool UserStore::unmap_jid(const std::string& chat_jid) {
    if (chat_jid.empty()) return false;
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "DELETE FROM jid_users WHERE chat_jid = ?");
    s.bind_text(1, chat_jid);
    s.step();
    return sqlite3_changes(db_) > 0;
}

std::string UserStore::jid_for_user(int64_t user_id) {
    std::lock_guard<std::mutex> lock(mu_);
    // rowid, not the jid: INSERT OR REPLACE gives a remapped number a new one.
    Stmt s(db_, "SELECT chat_jid FROM jid_users WHERE user_id = ? ORDER BY rowid DESC LIMIT 1");
    s.bind_int64(1, user_id);
    if (!s.step()) return "";
    return s.col_text(0);
}

// ── local identity ────────────────────────────────────────────────────────────

bool UserStore::map_uid(int64_t uid, int64_t user_id) {
    if (uid < 0) return false;
    std::lock_guard<std::mutex> lock(mu_);
    try {
        Stmt s(db_, "INSERT OR REPLACE INTO uid_users(uid, user_id) "
                    "SELECT ?, id FROM users WHERE id = ? AND role != 'system'");
        s.bind_int64(1, uid);
        s.bind_int64(2, user_id);
        s.step();
        return sqlite3_changes(db_) > 0;
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<UserStore::User> UserStore::resolve_uid(int64_t uid) {
    if (uid < 0) return std::nullopt;
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "SELECT u.id, u.username, u.display_name, u.role, u.permissions, "
                "u.created_at, u.locale FROM uid_users m JOIN users u ON u.id = m.user_id "
                "WHERE m.uid = ? AND u.role != 'system'");
    s.bind_int64(1, uid);
    if (!s.step()) return std::nullopt;
    return read_user(s);
}

bool UserStore::unmap_uid(int64_t uid) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "DELETE FROM uid_users WHERE uid = ?");
    s.bind_int64(1, uid);
    s.step();
    return sqlite3_changes(db_) > 0;
}
