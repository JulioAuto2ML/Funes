// =============================================================================
// src/core/users.h — accounts, auth tokens, and WhatsApp identity mapping
// =============================================================================
//
// Phase 1 of docs/dev-plan-users-permissions.md. Three tables in the same
// SQLite file MemoryStore uses:
//
//   users       — id, username, display_name, password_hash, role, permissions
//   auth_tokens — opaque cookie value → user, with an expiry
//   jid_users   — WhatsApp chat_jid → user (the number *is* the credential)
//   uid_users   — local Unix uid → user, for funes.sock (7.8): the kernel
//                 says who connected (SO_PEERCRED), this says which account
//
// Its own class and its own connection rather than more methods on
// MemoryStore: authentication is a different concern from recall, memory.cpp
// is already ~950 lines, and nothing here needs the embedder. Two connections
// to one file is fine — the database is opened WAL with a busy timeout, the
// same as MemoryStore.
//
// No self-registration by design. The admin creates accounts from the CLI
// (`funes useradd`), which keeps the authentication surface to one endpoint.
//
// Thread-safe: one connection guarded by a mutex, matching MemoryStore.
// =============================================================================

#pragma once
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;

namespace funes {
// "es", "pt-BR". Narrow on purpose: the string reaches a model prompt and an
// i18n filename, so anything not obviously a locale is refused, not escaped.
bool valid_locale(const std::string& s);
// "Spanish" for "es". An unlisted code comes back as itself — a slightly
// awkward instruction beats silently dropping the user's language.
std::string language_name(const std::string& locale);
} // namespace funes

class UserStore {
public:
    // Roles. `admin` may manage users and use every agent and tool; `member`
    // is scoped by the per-user permissions blob (phase 4 reads it; phase 1
    // only stores it).
    static constexpr const char* ROLE_ADMIN  = "admin";
    static constexpr const char* ROLE_MEMBER = "member";
    // 7.7: an account no person is. It owns a memory pool (the machine's,
    // core/host/) and nothing else: no password that can verify, invisible to
    // find_by_username/find_by_id/list_users/count, so no login, token, CLI
    // command or jid mapping can ever act as it — and a fresh install with
    // only system accounts still bootstraps its first admin.
    static constexpr const char* ROLE_SYSTEM = "system";

    struct User {
        int64_t     id = 0;
        std::string username;
        std::string display_name;
        std::string role;         // ROLE_ADMIN | ROLE_MEMBER
        std::string permissions;  // JSON blob, "{}" until phase 4
        std::string created_at;   // UTC "YYYY-MM-DD HH:MM:SS"
        // 5.0: the language this account is addressed in ("en", "es",
        // "pt-BR"). Drives the UI string table and the reply-language
        // instruction the agent runtime appends. 'en' for every pre-5.0 row:
        // everything before 5.0 was hardcoded English, and a migration that
        // switched somebody's assistant into another language would be a
        // worse surprise than the wrong default.
        std::string locale = "en";

        bool is_admin() const { return role == ROLE_ADMIN; }
    };

    // Throws std::runtime_error if the database cannot be opened or migrated.
    explicit UserStore(const std::string& db_path);
    ~UserStore();

    UserStore(const UserStore&)            = delete;
    UserStore& operator=(const UserStore&) = delete;

    // False if the locale is not a well-formed language tag, or no such user.
    bool set_locale(int64_t user_id, const std::string& locale);

    // ── accounts ──────────────────────────────────────────────────────────────

    // Returns the new user's id, or 0 if the username is taken, empty, or the
    // role is not one of the two above. The password is hashed before storage;
    // an empty password is refused (there is no passwordless account).
    int64_t create_user(const std::string& username, const std::string& password,
                        const std::string& display_name, const std::string& role);

    std::optional<User> find_by_username(const std::string& username);
    std::optional<User> find_by_id(int64_t id);

    // The id of the system account `username`, created on first call. 0 if
    // that name already belongs to a person — their account is not taken
    // over, and the caller runs without the feature instead — and 0 while no
    // person exists yet, so a system account is never user #1 (the id the
    // pre-4.0 migrations give legacy data). Callers retry.
    int64_t ensure_system_account(const std::string& username);

    // The only place a password is checked. Returns the user on success and
    // nothing on any failure — unknown user and wrong password are
    // deliberately indistinguishable to the caller.
    std::optional<User> verify_login(const std::string& username,
                                     const std::string& password);

    // Also revokes every session the account has (7.32.2).
    bool set_password(int64_t user_id, const std::string& password);

    // Stores the permissions blob verbatim (see permissions.h for the shape).
    // Validated by the caller — this class does not parse it, so a future
    // field needs no change here.
    bool set_permissions(int64_t user_id, const std::string& permissions_json);

    // Also drops the user's tokens and jid/uid mappings, so deleting an
    // account can't leave a live credential pointing at a missing row, and
    // the account's cron jobs (named in `removed_jobs` when given), so they
    // stop firing. The id is retired: no later account is ever given it, so
    // the memories, conversations and files still keyed by it stay unreachable
    // rather than becoming a newcomer's (7.32.1). They are not deleted here;
    // MemoryStore::purge_user does that (`funes userdel --purge`, 7.32.2).
    bool delete_user(int64_t id, std::vector<std::string>* removed_jobs = nullptr);

    // Rows still keyed by `id`, per table — what a deleted account left behind.
    // Ordinary tables only: vectors are not counted (purge_user's report is).
    std::vector<std::pair<std::string, int64_t>> data_left_by(int64_t id);

    // True if `id` belonged to an account userdel removed (retired_user_ids).
    bool is_retired(int64_t id);

    std::vector<User> list_users();

    // 0 means first run — main.cpp uses this to decide whether to bootstrap.
    int64_t count();

    // ── tokens (the web UI's session cookie) ──────────────────────────────────

    // Returns the opaque token to hand back as a cookie. ttl_days <= 0 stores
    // an already-expired token (used by tests).
    std::string create_token(int64_t user_id, int ttl_days = 30);

    // The authentication hot path: called on every /api/* request. Returns
    // nothing for an unknown, expired, or revoked token, or one whose user
    // has since been deleted.
    std::optional<User> resolve_token(const std::string& token);

    bool revoke_token(const std::string& token);

    // Housekeeping only — resolve_token already refuses expired tokens, so
    // this is about keeping the table small, not about correctness.
    int purge_expired_tokens();

    // ── WhatsApp identity ─────────────────────────────────────────────────────
    // The autoresponder authenticates as a service and names the sender's jid;
    // this is what turns that jid into a Funes user. An unmapped jid resolves
    // to nobody, never to a default account.

    bool map_jid(const std::string& chat_jid, int64_t user_id);
    std::optional<User> resolve_jid(const std::string& chat_jid);
    bool unmap_jid(const std::string& chat_jid);
    // The other direction, for notify_user: where to reach this account. The
    // jid mapped last when there are several; "" when none.
    std::string jid_for_user(int64_t user_id);

    // ── local identity (7.8, src/server/local_socket.h) ───────────────────────
    // A connection to funes.sock comes with the peer's uid, vouched for by the
    // kernel. Same shape as a jid, minus the service token: nothing to leak.
    // Unmapped resolves to nobody — the uid Funes itself runs as included.
    bool map_uid(int64_t uid, int64_t user_id);
    std::optional<User> resolve_uid(int64_t uid);
    bool unmap_uid(int64_t uid);

private:
    sqlite3*   db_ = nullptr;
    std::mutex mu_;

    void migrate();
    // max(any account, any retired id, any user_id data is kept under) + 1.
    // Called with mu_ held, inside the inserting transaction.
    int64_t next_user_id();
};
