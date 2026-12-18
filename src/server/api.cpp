// =============================================================================
// src/server/api.cpp — Funes HTTP API implementation
// =============================================================================

#include "funes_config.h"
#include "api.h"
#include "practice_api.h"
#include "../core/guardian.h"
#include "../core/llm_maintenance.h"
#include "../core/mcp_pool.h"
#include "../core/base64.h"
#include "../core/password.h"
#include "../core/permissions.h"
#include "../core/proposal_text.h"
#include "../core/staging.h"
#include "../core/text_utils.h"
#include "../core/version.h"
#include "../core/tools/fs_guard.h"
#include "../core/tools/pdf_extract.h"
#include "httplib.h"
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

// ── helpers ───────────────────────────────────────────────────────────────────

namespace {

constexpr size_t MAX_MESSAGE_BYTES      = 16 * 1024;
constexpr size_t MAX_MEMORY_BYTES       = 4 * 1024;
constexpr size_t MAX_UPLOAD_BYTES       = 5 * 1024 * 1024;  // stored on disk in full
constexpr size_t MAX_UPLOAD_PREVIEW     = 32 * 1024;        // embedded in the chat message
constexpr size_t MAX_IMAGE_BASE64_BYTES = 8 * 1024 * 1024;  // ~6 MB raw
constexpr size_t MAX_IMAGES_PER_MESSAGE = 4;
constexpr int    PDF_UPLOAD_TIMEOUT_S   = 15;

constexpr const char* kUiContentSecurityPolicy =
    "default-src 'self'; script-src 'self'; style-src 'self'; "
    "img-src 'self' data: blob:; media-src 'self' blob:; connect-src 'self'; "
    "object-src 'none'; base-uri 'none'; frame-ancestors 'none'; form-action 'self'";

constexpr size_t MAX_BATCH_BYTES        = 50 * 1024 * 1024;  // total per batch request
constexpr size_t MAX_BATCH_FILES        = 100;

std::string sanitize_filename(const std::string& raw) {
    std::string name = fs::path(raw).filename().string();
    if (name.empty() || name[0] == '.')
        return {};
    for (auto& c : name) {
        if (c == ' ') c = '_';
    }
    return name;
}

std::string sanitize_folder(const std::string& raw) {
    std::string name = fs::path(raw).filename().string();
    if (name.empty() || name == "." || name == "..")
        return "uploads";
    for (auto& c : name) {
        if (c == ' ') c = '_';
    }
    if (name[0] == '.') return "uploads";
    return name;
}

bool looks_like_pdf(const std::string& content) {
    return content.rfind("%PDF", 0) == 0;
}

bool valid_session(const std::string& s) {
    static const std::regex re(R"(^[A-Za-z0-9_-]{1,64}$)");
    return std::regex_match(s, re);
}

void json_reply(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    // dump_safe, not dump(): a memory/tool-result string that isn't valid
    // UTF-8 must not be able to take down the whole response.
    res.set_content(funes::dump_safe(body), "application/json");
}

void json_error(httplib::Response& res, int status, const std::string& message) {
    json_reply(res, status, {{"ok", false}, {"error", message}});
}

// Write one SSE event to the sink. Returns false if the client disconnected.
bool sse_write(httplib::DataSink& sink, const std::string& type, const json& data) {
    std::string frame = "event: " + type + "\ndata: " + funes::dump_safe(data) + "\n\n";
    return sink.write(frame.data(), frame.size());
}

// FUNES_SSE_HEARTBEAT_SECONDS (default 15, 1..300): how long a chat stream may
// stay silent before a ": ping" comment is sent to keep it open.
std::chrono::seconds sse_heartbeat_interval() {
    static const std::chrono::seconds s = [] {
        const char* v = funes::config_value("FUNES_SSE_HEARTBEAT_SECONDS");
        int n = 15;
        try { if (v && *v) n = std::stoi(v); } catch (...) {}
        return std::chrono::seconds(std::max(1, std::min(n, 300)));
    }();
    return s;
}

// ── authentication helpers ────────────────────────────────────────────────────

constexpr const char* COOKIE_NAME    = "funes_session";
constexpr int         SESSION_TTL_DAYS = 30;

// Login throttling. PBKDF2 makes each guess cost ~200ms of the server's CPU,
// which slows an attacker down but also makes /api/login the cheapest way to
// pin a core: one client, no credentials, all day. So after a few failures
// from one address (or against one username, so a distributed guess still
// meets a wall) the endpoint answers 429 without touching the hash at all,
// for a delay that doubles per failure up to five minutes. In memory, per
// process: a restart forgets it, which is fine — the point is to make a
// guess expensive per second, not to keep a ledger.
struct LoginThrottle {
    struct Entry {
        int failures = 0;
        std::chrono::steady_clock::time_point locked_until{};
    };
    static constexpr int  kFreeFailures = 5;
    static constexpr int  kMaxDelaySecs = 300;

    std::mutex mu;
    std::map<std::string, Entry> by_key;

    // Seconds the caller must still wait, or 0 if the attempt may proceed.
    int blocked_for(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu);
        auto it = by_key.find(key);
        if (it == by_key.end()) return 0;
        const auto now = std::chrono::steady_clock::now();
        if (it->second.locked_until <= now) return 0;
        return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                   it->second.locked_until - now).count()) + 1;
    }
    void failed(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu);
        Entry& e = by_key[key];
        ++e.failures;
        if (e.failures >= kFreeFailures) {
            const int exp   = std::min(e.failures - kFreeFailures, 8);
            const int delay = std::min(kMaxDelaySecs, 1 << exp);
            e.locked_until  = std::chrono::steady_clock::now() + std::chrono::seconds(delay);
        }
        // Bound the table: a scan across many usernames must not grow it
        // without limit. Dropping the oldest lock is the cheap answer; the
        // per-address key still catches the scanner.
        if (by_key.size() > 10000) by_key.erase(by_key.begin());
    }
    void succeeded(const std::string& key) {
        std::lock_guard<std::mutex> lock(mu);
        by_key.erase(key);
    }
};
LoginThrottle& login_throttle() {
    static LoginThrottle t;
    return t;
}

// Pull one cookie out of a Cookie header. Hand-parsed rather than regexed
// because the header is attacker-controlled and a backtracking regex over it
// is a denial-of-service waiting to happen.
std::string read_cookie(const httplib::Request& req, const std::string& name) {
    if (!req.has_header("Cookie")) return "";
    const std::string header = req.get_header_value("Cookie");

    size_t pos = 0;
    while (pos < header.size()) {
        size_t end = header.find(';', pos);
        if (end == std::string::npos) end = header.size();

        size_t start = header.find_first_not_of(" \t", pos);
        if (start != std::string::npos && start < end) {
            size_t eq = header.find('=', start);
            if (eq != std::string::npos && eq < end) {
                if (header.compare(start, eq - start, name) == 0)
                    return header.substr(eq + 1, end - eq - 1);
            }
        }
        pos = end + 1;
    }
    return "";
}

// Session cookie. HttpOnly so page scripts can't read it; SameSite=Strict so a
// cross-site form post can't ride it. Secure is opt-in via FUNES_COOKIE_SECURE
// because the default deployment is plain HTTP on a LAN — setting it
// unconditionally would make login silently fail there, which is a worse
// failure than the one it prevents on a network the traffic never leaves.
std::string session_cookie(const std::string& token, int max_age_seconds) {
    const char* secure_env = funes::config_value("FUNES_COOKIE_SECURE");
    const bool secure = secure_env && std::string(secure_env) == "1";
    return std::string(COOKIE_NAME) + "=" + token +
           "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
           std::to_string(max_age_seconds) + (secure ? "; Secure" : "");
}

} // namespace

// ── construction / agents ─────────────────────────────────────────────────────

FunesApi::FunesApi(ToolRegistry& tools, MemoryStore& memory, UserStore& users,
                   const AgentDefaults& defaults,
                   const std::string& agents_dir,
                   const std::string& ui_dir,
                   const std::string& default_agent,
                   const std::string& workspace_dir,
                   const std::string& service_token)
    : tools_(tools), memory_(memory), users_(users), defaults_(defaults)
    , agents_dir_(agents_dir), ui_dir_(ui_dir), default_agent_(default_agent)
    , workspace_dir_(workspace_dir), service_token_(service_token)
{
    load_agents();
}

// ── authentication ────────────────────────────────────────────────────────────

bool FunesApi::is_public_path(const std::string& path) {
    // Deliberately an exact-match list, not a prefix test: "/api/auth/" as a
    // prefix would make any future /api/auth/* route public by accident.
    return path == "/api/login"
        || path == "/api/auth/status"
        || path == "/api/auth/bootstrap";
}

std::optional<UserStore::User> FunesApi::authenticate(const httplib::Request& req) {
    // 1. Service token — the WhatsApp autoresponder and anything else that
    //    runs without a browser. The token proves the *caller* is trusted; it
    //    does not by itself say who the request is for, so it must be paired
    //    with a jid that maps to a real user. A service token with no jid
    //    header, or with an unmapped one, authenticates nobody — that is what
    //    keeps an incoming message from an unknown number from being answered
    //    as though it came from the admin.
    if (!service_token_.empty() && req.has_header("X-Funes-Service-Token")) {
        const std::string presented = req.get_header_value("X-Funes-Service-Token");
        if (!funes::constant_time_equals(presented, service_token_)) {
            std::cerr << "[auth] service token mismatch from " << req.remote_addr << "\n";
            return std::nullopt;
        }
        const std::string jid = req.get_header_value("X-Funes-User-Jid");
        if (jid.empty()) {
            std::cerr << "[auth] service token without X-Funes-User-Jid from "
                      << req.remote_addr << "\n";
            return std::nullopt;
        }
        auto user = users_.resolve_jid(jid);
        if (!user)
            std::cerr << "[auth] service token names unmapped jid '" << jid << "'\n";
        return user;
    }

    // 2. Session cookie — the web UI.
    const std::string token = read_cookie(req, COOKIE_NAME);
    if (token.empty()) return std::nullopt;
    return users_.resolve_token(token);
}

std::optional<UserStore::User> FunesApi::require_auth(const httplib::Request& req,
                                                      httplib::Response& res) {
    auto user = authenticate(req);
    if (!user) json_error(res, 401, "Authentication required");
    return user;
}

std::optional<UserStore::User> FunesApi::require_admin(const httplib::Request& req,
                                                       httplib::Response& res) {
    auto user = require_auth(req, res);
    if (!user) return std::nullopt;
    if (!user->is_admin()) {
        std::cerr << "[auth] '" << user->username << "' (member) refused admin route "
                  << req.path << "\n";
        json_error(res, 403, "Administrator access required");
        return std::nullopt;
    }
    return user;
}

// The caller's own permissions, resolved the way the runtime resolves them
// rather than echoed back raw — the JSON blob in users.permissions is not
// self-explanatory (an absent "agents" means every agent, an absent "tools"
// entry means "unless privileged"), and a UI that re-derived those rules
// would eventually disagree with permissions.cpp about what a member can do.
//
// `agents` is intersected with the agents actually loaded, so it says what
// the person can reach, not what someone once typed: an allowlist naming an
// agent that has since been deleted should not show up as available.
// `denied_tools` is likewise the answer for every registered tool, which is
// why it is a deny-list — it is short, and the interesting fact is always
// which ones are missing.
json FunesApi::resolved_permissions(const UserStore::User& user) const {
    const auto perms = funes::Permissions::parse(user.permissions, user.is_admin());

    json agents_allowed = json::array();
    bool agents_restricted = false;
    {
        std::lock_guard<std::mutex> lock(agents_mu_);
        for (const auto& [name, cfg] : agents_) {
            (void)cfg;
            if (perms.allows_agent(name)) agents_allowed.push_back(name);
            else agents_restricted = true;
        }
    }

    json denied = json::array();
    for (const auto& t : tools_.names())
        if (!perms.allows_tool(t)) denied.push_back(t);
    std::sort(denied.begin(), denied.end());

    return {
        {"role",              user.role},
        {"is_admin",          user.is_admin()},
        {"agents_restricted", agents_restricted},
        {"agents",            agents_allowed},
        {"denied_tools",      denied}
    };
}

// `agents_dir_` may name several directories, colon-separated (the repo's own
// agents/ and an extension's, typically). All are loaded into one table; a
// later directory's agent replaces an earlier one of the same name, so a
// deployment can override a shipped agent without editing the repo.
std::vector<std::string> FunesApi::agent_dirs() const {
    std::vector<std::string> dirs;
    size_t pos = 0;
    while (pos <= agents_dir_.size()) {
        size_t end = agents_dir_.find(':', pos);
        if (end == std::string::npos) end = agents_dir_.size();
        const std::string one = agents_dir_.substr(pos, end - pos);
        if (!one.empty()) dirs.push_back(one);
        pos = end + 1;
    }
    return dirs;
}

size_t FunesApi::load_agents() {
    std::map<std::string, AgentConfig> loaded;

    for (const std::string& dir : agent_dirs()) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            const auto path = entry.path();
            if (path.extension() != ".yaml" && path.extension() != ".yml") continue;
            try {
                AgentConfig cfg = AgentConfig::from_file(path.string());
                loaded[cfg.name] = std::move(cfg);
            } catch (const std::exception& e) {
                std::cerr << "[api] skipping invalid agent file " << path << ": "
                          << e.what() << "\n";
            }
        }
        if (ec)
            std::cerr << "[api] cannot read agents dir '" << dir << "': "
                      << ec.message() << "\n";
    }

    std::set<std::string> installation;
    for (const auto& [name, cfg] : loaded)
        if (!cfg.shared_identity.empty()) installation.insert(name);
    funes::Permissions::set_installation_agents(std::move(installation));

    std::lock_guard<std::mutex> lock(agents_mu_);
    agents_ = std::move(loaded);
    return agents_.size();
}

AgentConfig FunesApi::find_agent(const std::string& name) const {
    std::lock_guard<std::mutex> lock(agents_mu_);
    auto it = agents_.find(name.empty() ? default_agent_ : name);
    if (it == agents_.end()) return {};
    return it->second;
}

std::vector<std::string> FunesApi::agent_names() const {
    std::lock_guard<std::mutex> lock(agents_mu_);
    std::vector<std::string> names;
    names.reserve(agents_.size());
    for (const auto& [name, cfg] : agents_) names.push_back(name);
    return names;
}

funes::Roster FunesApi::agent_roster(const std::string& exclude,
                                     const funes::Permissions& perms) const {
    std::vector<funes::RosterEntry> entries;
    {
        std::lock_guard<std::mutex> lock(agents_mu_);
        for (const auto& [name, cfg] : agents_) {  // agents_ is a std::map: sorted by name
            entries.push_back({name, cfg.description, cfg.delegation_notes,
                               cfg.shared_identity});
        }
    }
    // The split itself is a pure function over the table and the caller's
    // permissions — see core/agent_roster.h for why it lives there and not in
    // this class.
    return funes::build_roster(entries, perms, exclude);
}

// ── routes ────────────────────────────────────────────────────────────────────

void FunesApi::mount(httplib::Server& srv) {

    // ── auth gate ─────────────────────────────────────────────────────────────
    // Fail closed for everything under /api/ that isn't explicitly public. The
    // individual handlers authenticate again to learn *who* is calling; this
    // gate exists so that forgetting to do so in a route added later is a
    // 401 rather than a silent hole. Non-/api paths (the static UI) pass
    // through — the login page has to be reachable to log in.
    srv.set_pre_routing_handler([this](const httplib::Request& req,
                                       httplib::Response& res) {
        if (req.path.rfind("/api/", 0) != 0)
            return httplib::Server::HandlerResponse::Unhandled;
        if (is_public_path(req.path))
            return httplib::Server::HandlerResponse::Unhandled;
        if (authenticate(req))
            return httplib::Server::HandlerResponse::Unhandled;

        json_error(res, 401, "Authentication required");
        return httplib::Server::HandlerResponse::Handled;
    });

    // ── auth: bootstrap / login / logout / whoami ─────────────────────────────

    // Public, but self-closing: it only works while no user exists. That is
    // what lets a fresh install create its first admin without shipping a
    // default password, and what stops it being a permanent open door.
    srv.Post("/api/auth/bootstrap", [this](const httplib::Request& req,
                                           httplib::Response& res) {
        if (users_.count() > 0)
            return json_error(res, 409, "Already initialised — ask an admin for an account");

        json body;
        try { body = json::parse(req.body); }
        catch (...) { return json_error(res, 400, "Request body must be JSON"); }

        const std::string username = body.value("username", "");
        const std::string password = body.value("password", "");
        const std::string display  = body.value("display_name", username);

        if (username.empty() || password.empty())
            return json_error(res, 400, "'username' and 'password' are required");
        if (password.size() < 8)
            return json_error(res, 400, "Password must be at least 8 characters");

        int64_t id = users_.create_user(username, password, display, UserStore::ROLE_ADMIN);
        if (id == 0) return json_error(res, 500, "Could not create the admin account");

        std::cerr << "[auth] bootstrapped admin account '" << username << "'\n";

        // Re-check the count rather than trusting the insert: if two bootstrap
        // requests raced, exactly one created a user and the other must not
        // hand out a session for it.
        std::string token = users_.create_token(id, SESSION_TTL_DAYS);
        if (token.empty()) return json_error(res, 500, "Could not start a session");

        res.set_header("Set-Cookie", session_cookie(token, SESSION_TTL_DAYS * 86400));
        json_reply(res, 200, {{"ok", true}, {"user", {{"id", id},
                                                      {"username", username},
                                                      {"display_name", display},
                                                      {"role", UserStore::ROLE_ADMIN}}}});
    });

    srv.Post("/api/login", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        try { body = json::parse(req.body); }
        catch (...) { return json_error(res, 400, "Request body must be JSON"); }

        const std::string username = body.value("username", "");
        const std::string password = body.value("password", "");

        // Checked before the hash is computed — that is the whole point.
        const std::string addr_key = "addr:" + req.remote_addr;
        const std::string user_key = "user:" + username;
        const int wait = std::max(login_throttle().blocked_for(addr_key),
                                  login_throttle().blocked_for(user_key));
        if (wait > 0) {
            std::cerr << "[auth] throttled login for '" << username << "' from "
                      << req.remote_addr << " (" << wait << "s)\n";
            res.set_header("Retry-After", std::to_string(wait));
            return json_error(res, 429, "Too many failed sign-in attempts — try again in " +
                                        std::to_string(wait) + "s");
        }

        auto user = users_.verify_login(username, password);
        if (!user) {
            // One message for both "no such user" and "wrong password", so the
            // endpoint can't be used to enumerate accounts.
            login_throttle().failed(addr_key);
            login_throttle().failed(user_key);
            std::cerr << "[auth] failed login for '" << username << "' from "
                      << req.remote_addr << "\n";
            return json_error(res, 401, "Invalid username or password");
        }
        login_throttle().succeeded(addr_key);
        login_throttle().succeeded(user_key);

        std::string token = users_.create_token(user->id, SESSION_TTL_DAYS);
        if (token.empty()) return json_error(res, 500, "Could not start a session");

        std::cerr << "[auth] login: " << user->username << " from " << req.remote_addr << "\n";
        res.set_header("Set-Cookie", session_cookie(token, SESSION_TTL_DAYS * 86400));
        // Permissions ride along for the same reason /api/auth/status carries
        // them: the UI shows them right after sign-in, and without this it
        // would have to re-fetch status on a page it just authenticated.
        json_reply(res, 200, {{"ok", true},
                              {"user", {{"id", user->id},
                                        {"username", user->username},
                                        {"display_name", user->display_name},
                                        {"role", user->role}}},
                              {"permissions", resolved_permissions(*user)}});
    });

    srv.Post("/api/logout", [this](const httplib::Request& req, httplib::Response& res) {
        // Revoke server-side as well as clearing the cookie: a cookie the
        // client merely forgets is still a valid credential to anyone who
        // captured it.
        const std::string token = read_cookie(req, COOKIE_NAME);
        if (!token.empty()) users_.revoke_token(token);
        res.set_header("Set-Cookie", session_cookie("", 0));
        json_reply(res, 200, {{"ok", true}});
    });

    // What the UI asks before rendering anything: does this install need a
    // first admin, and am I already logged in?
    //
    // It also carries the caller's resolved permissions, because a member who
    // finds an agent missing or a tool refused otherwise has no way to learn
    // why, and an admin had to SSH in and run `funes perms <user>` to inspect
    // anyone. Resolved, not raw: the same view show_permissions() prints, so
    // the UI never has to re-implement the "absent means different things for
    // agents and tools" rule in JavaScript. Read-only — editing stays in the
    // CLI. Only ever the *caller's* own permissions; this route is public, so
    // returning anyone else's would leak the box's roster to an anonymous
    // request.
    srv.Get("/api/auth/status", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = authenticate(req);
        json out = {{"ok", true},
                    {"needs_bootstrap", users_.count() == 0},
                    {"authenticated", user.has_value()}};
        if (user) {
            out["user"] = {{"id", user->id}, {"username", user->username},
                           {"display_name", user->display_name}, {"role", user->role},
                           {"locale", user->locale}};
            out["permissions"] = resolved_permissions(*user);
        }
        json_reply(res, 200, out);
    });

    // The caller's own language, and only ever their own: a route that took a
    // user id would be an admin function wearing a preference's clothes, and
    // the CLI is where account administration lives.
    //
    // PUT rather than POST because it is idempotent and there is exactly one
    // locale per account — the second call with the same value has to be a
    // no-op, which is what the UI does on every load when the browser's
    // language already matches.
    srv.Put("/api/me/locale", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.contains("locale") || !body["locale"].is_string()) {
            json_reply(res, 400, {{"ok", false}, {"error", "locale is required"}});
            return;
        }
        const std::string locale = body["locale"].get<std::string>();
        if (!users_.set_locale(user->id, locale)) {
            json_reply(res, 400, {{"ok", false},
                                  {"error", "not a language tag (expected e.g. \"es\" "
                                            "or \"pt-BR\")"}});
            return;
        }
        json_reply(res, 200, {{"ok", true}, {"locale", locale}});
    });

    // ── status ────────────────────────────────────────────────────────────────
    srv.Get("/api/status", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;
        // The model name is what the UI shows, so everyone gets it. The URL
        // and provider describe the operator's infrastructure — an internal
        // hostname and port a member has no use for and should not be handed.
        json llm = {{"model", defaults_.llm_model.empty() ? "default" : defaults_.llm_model}};
        if (user->is_admin()) {
            llm["url"]      = defaults_.llm_url;
            llm["provider"] = defaults_.llm_provider;
        }
        json_reply(res, 200, {
            {"ok",       true},
            {"name",     "funes"},
            {"version",  funes::version()},
            {"agents",   agent_count()},
            {"memories", memory_.count(user->id)},
            {"semantic_memory", memory_.semantic_available()},
            {"llm", llm}
        });
    });

    // ── agents ────────────────────────────────────────────────────────────────
    srv.Get("/api/agents", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const auto perms = funes::Permissions::parse(user->permissions, user->is_admin());
        json arr = json::array();
        {
            std::lock_guard<std::mutex> lock(agents_mu_);
            for (const auto& [name, cfg] : agents_) {
                if (!perms.allows_agent(name)) continue;
                arr.push_back({
                    {"name",        name},
                    {"description", cfg.description},
                    {"tools",       cfg.tools},
                    {"is_default",  name == default_agent_}
                });
            }
        }
        json_reply(res, 200, {{"ok", true}, {"agents", arr}});
    });

    // Admin-only: the reload replaces the agent map for every session on the
    // box, not just the caller's, so it is not a member's call to make.
    srv.Post("/api/agents/reload", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_admin(req, res);
        if (!user) return;

        size_t n = load_agents();
        // Idle MCP servers were started from the old YAML; an edited one is
        // keyed differently anyway, but its old process would idle on.
        funes::McpPool::instance().clear();
        json_reply(res, 200, {{"ok", true}, {"agents", n}});
    });

    // ── chat (SSE) ────────────────────────────────────────────────────────────
    srv.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        json body;
        try { body = json::parse(req.body); }
        catch (...) { return json_error(res, 400, "Request body must be JSON"); }

        const std::string message = body.value("message", "");
        const std::string session = body.value("session", "");
        const std::string agent_name = body.value("agent", "");

        std::vector<ImageAttachment> images;
        if (body.contains("images")) {
            if (!body["images"].is_array())
                return json_error(res, 400, "'images' must be an array");
            if (body["images"].size() > MAX_IMAGES_PER_MESSAGE)
                return json_error(res, 400, "Too many images (max " +
                                  std::to_string(MAX_IMAGES_PER_MESSAGE) + ")");
            for (const auto& img : body["images"]) {
                const std::string mime = img.value("mime_type", "");
                if (!img.is_object() || mime.rfind("image/", 0) != 0
                    || !img.contains("data") || !img["data"].is_string())
                    return json_error(res, 400,
                        "Each image needs a 'mime_type' starting with image/ and a base64 'data' string");
                std::string data = img["data"].get<std::string>();
                if (data.size() > MAX_IMAGE_BASE64_BYTES)
                    return json_error(res, 400, "Image too large (max ~6 MB)");
                images.push_back({mime, std::move(data)});
            }
        }

        if (message.empty() && images.empty())
            return json_error(res, 400, "'message' or 'images' is required");
        if (message.size() > MAX_MESSAGE_BYTES)
            return json_error(res, 400, "'message' too long (max 16 KB)");
        if (!valid_session(session))
            return json_error(res, 400, "'session' must match [A-Za-z0-9_-]{1,64}");

        // An answer to a proposal (effects.h), or an undo (guardian.h), is not
        // a message for a model: decided and run here, the same from the web
        // UI and from WhatsApp.
        if (images.empty()) {
            if (const auto command_reply = answer_command(*user, message)) {
                const std::string reply = *command_reply;
                const std::string agent = agent_name.empty() ? default_agent_ : agent_name;
                memory_.append_turn(user->id, session, agent, "user", message);
                memory_.append_turn(user->id, session, agent, "assistant", reply);
                res.set_header("Cache-Control", "no-store");
                res.set_chunked_content_provider("text/event-stream",
                    [reply](size_t, httplib::DataSink& sink) {
                        sse_write(sink, "delta", {{"text", reply}});
                        sse_write(sink, "done", {{"text", reply}});
                        sink.done();
                        return true;
                    });
                return;
            }
        }

        // The model is away on purpose (run_images.sh lends the GPU to the
        // image model): say so and when it is back, in the code's words,
        // instead of a connection error. Nothing is stored — the message was
        // not handled, and the person is told to send it again.
        if (const auto away = funes::maintenance::current()) {
            const bool es = user->locale.rfind("es", 0) == 0;
            const int64_t now = std::time(nullptr);
            const std::string reply = funes::maintenance::notice(*away, now, es);
            std::cerr << "[maintenance] " << user->username << ": model away ("
                      << away->reason << "), " << funes::maintenance::minutes_left(*away, now)
                      << " min left — answered without a run\n";
            res.set_header("Cache-Control", "no-store");
            res.set_chunked_content_provider("text/event-stream",
                [reply](size_t, httplib::DataSink& sink) {
                    sse_write(sink, "delta", {{"text", reply}});
                    sse_write(sink, "done", {{"text", reply}});
                    sink.done();
                    return true;
                });
            return;
        }

        AgentConfig cfg = find_agent(agent_name);
        if (cfg.name.empty())
            return json_error(res, 404, "Unknown agent: " + agent_name);

        const auto perms = funes::Permissions::parse(user->permissions, user->is_admin());
        if (!perms.allows_agent(cfg.name)) {
            std::cerr << "[auth] " << user->username << " denied agent '"
                      << cfg.name << "' by permissions\n";
            return json_error(res, 403, "You do not have access to the agent '" +
                              cfg.name + "'");
        }

        // Shared state for the provider lambda (it must be copyable).
        struct ChatJob {
            AgentConfig   cfg;
            std::string   message, session;
            std::vector<ImageAttachment> images;
            FunesApi*     api;
            int64_t       user_id;
            funes::Permissions perms;
        };
        auto job = std::make_shared<ChatJob>(
            ChatJob{std::move(cfg), message, session, std::move(images), this,
                    user->id, perms});

        res.set_header("Cache-Control", "no-store");
        res.set_chunked_content_provider("text/event-stream",
            [job](size_t /*offset*/, httplib::DataSink& sink) {
                // The connection and the run are separate (chat_runs.h): a
                // failed write stops the streaming, not the run, which
                // finishes and saves its answer for /api/history. Only
                // POST /api/chat/stop sets `cancel`.
                auto& runs = job->api->chat_runs_;
                const auto cancel = runs.start(job->user_id, job->session);
                std::mutex sink_mu;
                bool connected = true;
                auto lost = [&] {   // under sink_mu
                    connected = false;
                    std::cerr << "[chat] client went away from " << job->session
                              << "; the run continues and will be saved\n";
                };
                auto write = [&](const std::string& type, const json& data) {
                    std::lock_guard<std::mutex> lock(sink_mu);
                    if (connected && !sse_write(sink, type, data)) lost();
                };

                // A comment line every few seconds while the model is quiet:
                // a stream that says nothing for a minute is one a mobile
                // network or proxy closes as idle. The UI ignores it.
                std::mutex hb_mu;
                std::condition_variable hb_cv;
                bool finished = false;
                std::thread heartbeat([&] {
                    std::unique_lock<std::mutex> lk(hb_mu);
                    while (!hb_cv.wait_for(lk, sse_heartbeat_interval(), [&] { return finished; })) {
                        std::lock_guard<std::mutex> lock(sink_mu);
                        static const std::string ping = ": ping\n\n";
                        if (connected && !sink.write(ping.data(), ping.size())) lost();
                    }
                });

                funes::cancel_flag() = cancel.get();
                try {
                    FunesAgent agent(job->cfg, job->api->tools_, job->api->memory_,
                                     job->api->defaults_);
                    std::string answer = agent.run(job->message, job->session,
                                                   job->user_id, job->perms,
                                                   write, job->images);
                    write("done", {{"text", answer}});
                } catch (const std::exception& e) {
                    write("error", {{"message", e.what()}});
                }
                funes::cancel_flag() = nullptr;
                { std::lock_guard<std::mutex> lk(hb_mu); finished = true; }
                hb_cv.notify_all();
                heartbeat.join();
                runs.finish(job->user_id, job->session, cancel);

                sink.done();
                return true;
            });
    });

    // Stop a conversation's run(s) — the ■ button. Closing the stream no
    // longer does (chat_runs.h). {session} → {ok, stopped}.
    srv.Post("/api/chat/stop", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;
        json body = json::parse(req.body, nullptr, false);
        const std::string session = body.is_object() ? body.value("session", "") : "";
        if (!valid_session(session))
            return json_error(res, 400, "'session' must match [A-Za-z0-9_-]{1,64}");
        const bool stopped = chat_runs_.stop(user->id, session);
        if (stopped) std::cerr << "[chat] " << user->username << " stopped " << session << "\n";
        res.set_content(json{{"ok", true}, {"stopped", stopped}}.dump(), "application/json");
    });

    // Is a run still working in this conversation? The UI asks after its
    // stream dropped, then reads the answer from /api/history.
    srv.Get("/api/chat/active", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;
        const std::string session = req.get_param_value("session");
        if (!valid_session(session))
            return json_error(res, 400, "'session' must match [A-Za-z0-9_-]{1,64}");
        res.set_content(json{{"ok", true}, {"running", chat_runs_.running(user->id, session)}}.dump(),
                        "application/json");
    });

    // ── memories ──────────────────────────────────────────────────────────────
    srv.Get("/api/memories", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string agent = req.get_param_value("agent");
        const std::string q     = req.get_param_value("q");
        int limit  = 50;
        int offset = 0;
        if (req.has_param("limit"))  limit  = std::atoi(req.get_param_value("limit").c_str());
        if (req.has_param("offset")) offset = std::atoi(req.get_param_value("offset").c_str());
        if (limit < 1 || limit > 200) limit = 50;
        if (offset < 0) offset = 0;

        std::vector<MemoryStore::Memory> items = q.empty()
            ? memory_.list(user->id, agent, limit, offset)
            // touch=false: browsing the memory list is not a recall, and
            // counting it would shield memories from consolidation's prune.
            : memory_.recall(user->id, agent, q, limit, /*touch=*/false);

        json arr = json::array();
        for (const auto& m : items) {
            arr.push_back({
                {"id",         m.id},
                {"agent",      m.agent},
                {"text",       m.presented()},
                {"source",     m.source},
                {"origin",     m.origin},
                {"tainted",    m.tainted},
                {"score",      m.score},
                {"created_at", m.created_at},
                // Consolidation prunes on this (never-recalled auto memories),
                // so it's worth being able to see it from outside.
                {"recall_count", m.recall_count},
                // Retired from recall but kept (7.2): what replaced it, and
                // whether its facts were extracted. 0 / false from recall,
                // which never returns a retired memory.
                {"superseded_by", m.superseded_by},
                {"archived",      m.archived}
            });
        }
        json_reply(res, 200, {{"ok", true}, {"memories", arr},
                              {"total", memory_.count(user->id, agent)},
                              {"semantic", memory_.semantic_available()}});
    });

    srv.Post("/api/memories", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        json body;
        try { body = json::parse(req.body); }
        catch (...) { return json_error(res, 400, "Request body must be JSON"); }

        const std::string text = body.value("text", "");
        std::string agent      = body.value("agent", "");
        if (agent.empty()) agent = default_agent_;

        if (text.empty())
            return json_error(res, 400, "'text' is required");
        if (text.size() > MAX_MEMORY_BYTES)
            return json_error(res, 400, "'text' too long (max 4 KB)");
        if (find_agent(agent).name.empty())
            return json_error(res, 404, "Unknown agent: " + agent);

        funes::Provenance prov;
        prov.origin = "ui";
        int64_t id = memory_.remember(user->id, agent, text, "user", prov);
        json_reply(res, 200, {{"ok", true}, {"id", id}});
    });

    srv.Delete(R"(/api/memories/(\d+))", [this](const httplib::Request& req,
                                                httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        int64_t id = std::stoll(req.matches[1].str());
        if (!memory_.forget(user->id, id))
            return json_error(res, 404, "No memory with id " + std::to_string(id));
        json_reply(res, 200, {{"ok", true}});
    });

    // Undo a supersession (memory plan, phase 5): the memory comes back into
    // recall. Not-yours and not-superseded are the same 404, like forget.
    srv.Post(R"(/api/memories/(\d+)/restore)", [this](const httplib::Request& req,
                                                       httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        int64_t id = std::stoll(req.matches[1].str());
        if (!memory_.unsupersede(user->id, id))
            return json_error(res, 404, "No superseded memory with id " + std::to_string(id));
        json_reply(res, 200, {{"ok", true}});
    });

    // ── history (restore a session's chat on page reload) ─────────────────────
    srv.Get("/api/history", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string session = req.get_param_value("session");
        if (!valid_session(session))
            return json_error(res, 400, "'session' must match [A-Za-z0-9_-]{1,64}");
        int limit = 50;
        if (req.has_param("limit")) limit = std::atoi(req.get_param_value("limit").c_str());
        if (limit < 1 || limit > 200) limit = 50;

        json arr = json::array();
        for (const auto& turn : memory_.recent_turns(user->id, session, limit))
            arr.push_back({{"role", turn.role}, {"content", turn.content}});
        json_reply(res, 200, {{"ok", true}, {"turns", arr}});
    });

    // ── sessions (the UI's conversation list) ──────────────────────────────────
    srv.Get("/api/sessions", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        int limit = 50;
        if (req.has_param("limit")) limit = std::atoi(req.get_param_value("limit").c_str());
        if (limit < 1 || limit > 200) limit = 50;

        // Scheduled runs are hidden from the conversation list — they are
        // transcripts nobody held — but they are the only per-run record a
        // failed job leaves, and the per-run epoch in their name makes them
        // unguessable. ?cron=1 is the way back to them. Still the caller's own
        // sessions: this widens what you see of yours, never whose.
        const bool include_cron = req.get_param_value("cron") == "1";

        json arr = json::array();
        for (const auto& s : memory_.list_sessions(user->id, limit, include_cron)) {
            arr.push_back({
                {"session",         s.session},
                {"last_message_at", s.last_message_at},
                {"preview",         s.preview},
                {"turn_count",      s.turn_count}
            });
        }
        json_reply(res, 200, {{"ok", true}, {"sessions", arr}});
    });

    // Deleting a conversation. Scoped to the caller like every other write:
    // the session name comes from the URL and two accounts can hold the same
    // one, so ownership is enforced in the DELETE rather than checked first.
    // Memories are deliberately left alone — see MemoryStore::delete_session.
    srv.Delete(R"(/api/sessions/([A-Za-z0-9_-]{1,64}))",
               [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string session = req.matches[1].str();
        const int64_t removed = memory_.delete_session(user->id, session);
        if (removed == 0) {
            // Same answer for "not yours" and "not there", so the route can't
            // be used to discover which session names another account holds.
            return json_error(res, 404, "No conversation '" + session + "'");
        }
        std::cerr << "[api] " << user->username << " deleted session '" << session
                  << "' (" << removed << " turns)\n";
        json_reply(res, 200, {{"ok", true}, {"session", session}, {"turns_deleted", removed}});
    });

    // ── cron jobs (read-only view for the UI; managed via the operator agent's
    // schedule_job/cancel_job/run_job_now tools — see core/tools/cron_tool.cpp
    // and core/cron_runner.h for what actually runs a due job) ────────────────
    srv.Get("/api/jobs", [this](const httplib::Request& req, httplib::Response& res) {
        // ?all=1 is the whole box, which is another user's data and therefore
        // admin-only. Without it there was no way to see what is scheduled on
        // a shared machine short of SSH — and a job someone else scheduled is
        // exactly the one that surprises you at 08:00.
        const bool all = req.get_param_value("all") == "1";
        auto user = all ? require_admin(req, res) : require_auth(req, res);
        if (!user) return;

        // Resolved once into a map rather than per job: a busy scheduler has
        // many jobs and few owners, and find_by_id is a query each time.
        std::map<int64_t, std::string> owners;
        if (all)
            for (const auto& u : users_.list_users()) owners[u.id] = u.username;

        json arr = json::array();
        for (const auto& j : memory_.list_cron_jobs(all ? -1 : user->id)) {
            json entry = {
                {"id",          j.id},
                {"name",        j.name},
                {"kind",        j.kind},
                {"agent",       j.agent},
                {"task",        j.task},
                {"command",     j.command},
                {"schedule",    j.schedule},
                {"running",     j.running},
                {"next_run_at", j.next_run_at},
                {"last_run_at", j.last_run_at},
                {"last_status", j.last_status},
                {"last_output", j.last_output}
            };
            // Only in the box-wide view. In the caller's own listing the owner
            // is always the caller, so naming them would be noise — and the
            // field's presence is what tells the client which view it got.
            if (all) {
                auto it = owners.find(j.user_id);
                // A job whose owner has been deleted (left by a userdel older
                // than 7.32.1, which now removes them) is refused at fire time
                // and still has to be visible — it is the one to cancel.
                entry["owner"]    = it != owners.end() ? it->second : "(deleted user)";
                entry["owner_id"] = j.user_id;
            }
            arr.push_back(std::move(entry));
        }
        json_reply(res, 200, {{"ok", true}, {"jobs", arr}, {"scope", all ? "all" : "mine"}});
    });

    // ── workspace file listing ─────────────────────────────────────────────────
    srv.Get("/api/files", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string subpath = req.get_param_value("path");
        const fs::path workspace =
            funes::fsguard::workspace_for(workspace_dir_, user->id, "");

        // 7.37.1: opened once beneath the workspace, links never followed.
        std::vector<funes::fsguard::DirItem> items;
        std::string list_err;
        if (!funes::fsguard::list_beneath(workspace, subpath, items, list_err)) {
            if (errno == EXDEV || errno == ELOOP) return json_error(res, 400, "Invalid path");
            return json_error(res, 404, "Not a directory");
        }

        json entries = json::array();
        for (const auto& it : items) {
            json item = {{"name", it.name}};
            if (it.is_dir) {
                item["type"] = "directory";
            } else {
                item["type"] = "file";
                item["size"] = it.size;
                const std::string mime = funes::detect_image_mime_by_ext(it.name);
                if (!mime.empty()) item["mime"] = mime;
            }
            entries.push_back(std::move(item));
        }

        std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
            if (a["type"] != b["type"]) return a["type"] == "directory";
            return a["name"] < b["name"];
        });

        json_reply(res, 200, {
            {"ok", true},
            {"path", subpath.empty() ? std::string(".") : subpath},
            {"files", entries}
        });
    });

    // ── workspace file download ──────────────────────────────────────────────
    srv.Get("/api/files/download", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string subpath = req.get_param_value("path");
        if (subpath.empty())
            return json_error(res, 400, "Missing 'path' parameter");

        const fs::path workspace =
            funes::fsguard::workspace_for(workspace_dir_, user->id, "");
        // 7.37.1: one open beneath the workspace, then everything on the fd.
        std::string open_err;
        const int dl_fd = funes::fsguard::open_beneath(workspace, subpath,
                                                       O_RDONLY | O_NONBLOCK, 0, open_err);
        if (dl_fd < 0) {
            if (errno == EXDEV || errno == ELOOP) return json_error(res, 400, "Invalid path");
            return json_error(res, 404, "Not a file");
        }
        std::string content;
        std::string real_path;
        {
            struct stat st {};
            const bool regular = ::fstat(dl_fd, &st) == 0 && S_ISREG(st.st_mode);
            if (regular) {
                real_path = funes::fsguard::path_of_fd(dl_fd);
                char buf[65536];
                for (;;) {
                    const ssize_t n = ::read(dl_fd, buf, sizeof(buf));
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    content.append(buf, static_cast<size_t>(n));
                }
            }
            ::close(dl_fd);
            if (!regular) return json_error(res, 404, "Not a file");
        }

        const std::string filename = fs::path(real_path.empty() ? subpath : real_path).filename().string();
        res.set_header("Content-Disposition",
            "attachment; filename=\"" + filename + "\"");

        std::string mime = "application/octet-stream";
        const std::string ext_mime = funes::detect_image_mime_by_ext(filename);
        if (!ext_mime.empty()) mime = ext_mime;
        else if (funes::looks_like_text(content)) mime = "text/plain; charset=utf-8";
        else if (looks_like_pdf(content)) mime = "application/pdf";

        res.set_content(content, mime);
    });

    // ── workspace file/folder deletion ────────────────────────────────────────
    srv.Delete("/api/files", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        const std::string subpath = req.get_param_value("path");
        if (subpath.empty())
            return json_error(res, 400, "Missing 'path' parameter");

        const fs::path workspace =
            funes::fsguard::workspace_for(workspace_dir_, user->id, "");
        // 7.37.1: the parent is opened beneath the workspace and the delete
        // is done relative to descriptors, never through a name.
        std::string rm_err;
        if (!funes::fsguard::remove_beneath(workspace, subpath, rm_err)) {
            if (errno == EINVAL) return json_error(res, 400, "Cannot delete the workspace root");
            if (errno == EXDEV || errno == ELOOP) return json_error(res, 400, "Invalid path");
            if (errno == ENOENT || errno == ENOTDIR) return json_error(res, 404, "Not found");
            return json_error(res, 500, "Delete failed: " + rm_err);
        }
        json_reply(res, 200, {{"ok", true}});
    });

    // ── batch upload (save files to a named workspace folder) ─────────────────
    srv.Post("/api/upload-batch", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        // Collect all files from the multipart request.
        const auto file_entries = req.get_file_values("file");
        if (file_entries.empty())
            return json_error(res, 400, "No files in the request");
        if (file_entries.size() > MAX_BATCH_FILES)
            return json_error(res, 400, "Too many files (max " + std::to_string(MAX_BATCH_FILES) + ")");

        // Total size check.
        size_t total = 0;
        for (const auto& f : file_entries) total += f.content.size();
        if (total > MAX_BATCH_BYTES)
            return json_error(res, 400, "Total upload too large (max 50 MB)");

        // Folder name: explicit field, or derived from the first file.
        std::string folder = "uploads";
        if (req.has_file("folder")) {
            folder = sanitize_folder(req.get_file_value("folder").content);
        } else if (!file_entries.empty()) {
            const std::string first = sanitize_filename(file_entries[0].filename);
            if (!first.empty()) {
                const auto dot = first.rfind('.');
                folder = (dot != std::string::npos) ? first.substr(0, dot) : first;
            }
        }

        const fs::path workspace =
            funes::fsguard::workspace_for(workspace_dir_, user->id, "");
        // Written by write_confined, never through a symlink or hard link
        // (7.32.1): the server writes these outside any sandbox, and a link
        // left in the workspace by the person's shell or a script would
        // otherwise carry the write anywhere the server can reach.

        json files_arr = json::array();
        json skipped_arr = json::array();

        for (const auto& f : file_entries) {
            std::string name = sanitize_filename(f.filename);
            if (name.empty()) {
                skipped_arr.push_back({{"filename", f.filename}, {"reason", "invalid filename"}});
                continue;
            }
            if (f.content.size() > MAX_UPLOAD_BYTES) {
                skipped_arr.push_back({{"filename", name}, {"reason", "exceeds 5 MB limit"}});
                continue;
            }

            std::string write_err;
            if (!funes::fsguard::write_confined(workspace, folder, name, f.content, write_err)) {
                skipped_arr.push_back({{"filename", name}, {"reason", "could not write: " + write_err}});
                continue;
            }

            const std::string mime = funes::detect_image_mime(f.content);
            const bool is_image = !mime.empty();
            const bool is_text  = !is_image && (looks_like_pdf(f.content)
                                                || funes::looks_like_text(f.content));

            files_arr.push_back({
                {"filename", name},
                {"size", f.content.size()},
                {"is_text", is_text},
                {"is_image", is_image}
            });
        }

        json_reply(res, 200, {
            {"ok", true},
            {"folder", folder},
            {"files", files_arr},
            {"skipped", skipped_arr}
        });
    });

    // ── upload (attach a file to the chat from the UI) ────────────────────────
    srv.Post("/api/upload", [this](const httplib::Request& req, httplib::Response& res) {
        auto user = require_auth(req, res);
        if (!user) return;

        if (!req.has_file("file"))
            return json_error(res, 400, "Missing 'file' field (multipart/form-data)");

        const auto file = req.get_file_value("file");
        if (file.content.size() > MAX_UPLOAD_BYTES)
            return json_error(res, 400, "File too large (max 5 MB)");

        std::string safe_name = fs::path(file.filename).filename().string();
        if (safe_name.empty() || safe_name == "." || safe_name == "..")
            safe_name = "upload";
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        safe_name = std::to_string(stamp) + "_" + safe_name;

        // The uploader's own workspace, not the shared root — otherwise an
        // attachment would be readable by every account's read_file, and the
        // path handed back would resolve outside the caller's confinement.
        const fs::path workspace =
            funes::fsguard::workspace_for(workspace_dir_, user->id, "");
        fs::path dest = workspace / safe_name;

        // Never through a link (write_confined, 7.32.1; see upload-batch).
        std::string write_err;
        if (!funes::fsguard::write_confined(workspace, "", safe_name, file.content, write_err))
            return json_error(res, 500, "Could not save upload: " + write_err);

        const std::string image_mime = funes::detect_image_mime(file.content);
        if (!image_mime.empty()) {
            return json_reply(res, 200, {
                {"ok", true},
                {"filename", safe_name},
                {"path", dest.string()},
                {"size", file.content.size()},
                {"is_text", false},
                {"is_image", true},
                {"mime_type", image_mime},
                {"data", funes::base64_encode(file.content)},
                {"content", ""},
                {"truncated", false}
            });
        }

        bool is_text = false;
        std::string preview;
        bool truncated = false;

        if (looks_like_pdf(file.content)) {
            funes::pdf::ExtractResult extracted = funes::pdf::extract_text(
                dest, workspace, PDF_UPLOAD_TIMEOUT_S, MAX_UPLOAD_PREVIEW);
            is_text = extracted.ok;
            if (extracted.ok) preview = extracted.text_or_error;
        } else if (funes::looks_like_text(file.content)) {
            is_text = true;
            preview = file.content;
            if (preview.size() > MAX_UPLOAD_PREVIEW) {
                funes::truncate_utf8_safe(preview, MAX_UPLOAD_PREVIEW);
                truncated = true;
            }
        }

        json_reply(res, 200, {
            {"ok", true},
            {"filename", safe_name},
            {"path", dest.string()},
            {"size", file.content.size()},
            {"is_text", is_text},
            {"is_image", false},
            {"content", preview},
            {"truncated", truncated}
        });
    });

    // ── practice view ─────────────────────────────────────────────────────────
    if (!practice_dir_.empty())
        funes::practice_api::mount(srv,
            [this](const httplib::Request& req, httplib::Response& res) {
                return require_auth(req, res);
            }, practice_dir_, workspace_dir_);

    // ── static UI ─────────────────────────────────────────────────────────────
    if (!ui_dir_.empty() && fs::exists(ui_dir_)) {
        srv.set_mount_point("/", ui_dir_);
        // The UI loads only its own files (7.32.1): no inline script, style
        // or handler runs, so an injection the markdown renderer missed is
        // inert. img-src allows data: for attachment thumbnails and the
        // favicon; style-src 'self' still lets app.js set element.style.
        srv.set_file_request_handler([](const httplib::Request&, httplib::Response& res) {
            res.set_header("Content-Security-Policy", kUiContentSecurityPolicy);
            res.set_header("X-Content-Type-Options", "nosniff");
        });
    } else {
        srv.Get("/", [](const httplib::Request&, httplib::Response& res) {
            res.set_content("Funes is running, but the ui/ directory was not found. "
                            "Set FUNES_UI_DIR or run from the project root.",
                            "text/plain");
        });
    }
}

std::string FunesApi::run_local(int64_t user_id, const std::string& agent_name,
                                const std::string& message, const std::string& session,
                                const std::vector<std::string>& input_origins, Persist persist,
                                const EventFn& emit, std::string& error) {
    const auto user = users_.find_by_id(user_id);
    if (!user) { error = "That account no longer exists."; return ""; }
    if (message.empty() || message.size() > 512 * 1024) {
        error = "A message is required, at most 512 KB with its input.";
        return "";
    }
    if (!valid_session(session)) { error = "Session must match [A-Za-z0-9_-]{1,64}."; return ""; }
    AgentConfig cfg = find_agent(agent_name.empty() ? default_agent_ : agent_name);
    if (cfg.name.empty()) { error = "Unknown agent: " + agent_name; return ""; }
    const auto perms = funes::Permissions::parse(user->permissions, user->is_admin());
    if (!perms.allows_agent(cfg.name)) {
        std::cerr << "[auth] " << user->username << " denied agent '" << cfg.name
                  << "' by permissions (funes.sock)\n";
        error = "You do not have access to the agent '" + cfg.name + "'.";
        return "";
    }
    cfg.input_origins = input_origins;
    // `funes ask "aprobar 3"` — but not with piped input: a command that
    // arrives framed with stdin is the stdin's, not the person's.
    if (input_origins.empty()) {
        if (const auto reply = answer_command(*user, message)) {
            if (emit) emit("delta", {{"text", *reply}});
            return *reply;
        }
    }
    if (const auto away = funes::maintenance::current()) {
        const int64_t now = std::time(nullptr);
        const std::string reply =
            funes::maintenance::notice(*away, now, user->locale.rfind("es", 0) == 0);
        std::cerr << "[maintenance] " << user->username << " (funes.sock): model away ("
                  << away->reason << ") — answered without a run\n";
        if (emit) emit("delta", {{"text", reply}});
        return reply;
    }
    FunesAgent agent(cfg, tools_, memory_, defaults_);
    return agent.run(message, session, user->id, perms, emit, {}, persist);
}

std::optional<std::string> FunesApi::answer_command(const UserStore::User& user,
                                                   const std::string& message) {
    if (const auto cmd = funes::parse_approval(message)) return answer_approval(user, *cmd);
    const auto n = funes::guardian::parse_undo(message);
    if (!n) return std::nullopt;
    const bool es = user.locale.rfind("es", 0) == 0;
    // A change to the installation is an admin's to undo, like the change.
    if (user.role != UserStore::ROLE_ADMIN)
        return std::string(es ? "Solo un administrador puede deshacer cambios de la instalación."
                              : "Only an administrator can undo changes to the installation.");
    if (!funes::guardian::enabled())
        return std::string(es ? "El guardián no está configurado en esta instalación: no hay cambios para deshacer."
                              : "The guardian is not configured on this installation: there are no changes to undo.");
    const auto r = funes::guardian::undo(*n, user.username);
    return r.message.empty() ? std::string(es ? "No pude deshacer ese cambio." : "Could not undo that change.")
                             : r.message;
}

std::string FunesApi::answer_approval(const UserStore::User& user, const funes::ApprovalCommand& cmd) {
    const bool es = user.locale.rfind("es", 0) == 0;
    auto say = [es](const std::string& en, const std::string& sp) { return es ? sp : en; };
    const std::string n = "#" + std::to_string(cmd.id);
    funes::ProposalStore* store = defaults_.proposals;
    if (!store) return say("Approvals are not available here.", "Las aprobaciones no están disponibles acá.");

    using D = funes::ProposalStore::Decision;
    const auto p = store->get(user.id, cmd.id);
    const D d = p ? store->decide(user.id, cmd.id, cmd.approve) : D::NotFound;
    std::cerr << "[gate] user " << user.id << ": " << (cmd.approve ? "approve " : "reject ") << n << " → "
              << (d == D::Ok ? "ok" : d == D::NotFound ? "not found" : d == D::Expired ? "expired" : "already decided")
              << "\n";
    if (d == D::NotFound) return say("There is no proposal " + n + ".", "No hay ninguna propuesta " + n + ".");
    if (d == D::Expired)
        return say("Proposal " + n + " is more than a day old and can no longer be approved. Ask again if you still want it.",
                   "La propuesta " + n + " tiene más de un día y ya no se puede aprobar. Pedilo de nuevo si todavía lo querés.");
    if (d == D::AlreadyDecided)
        return say("Proposal " + n + " was already decided (" + p->status + ").",
                   "La propuesta " + n + " ya estaba decidida (" + p->status + ").");
    if (!cmd.approve && !p->stage.empty()) funes::staging::discard(p->stage);
    if (!cmd.approve)
        return say("Dropped " + n + " (" + funes::describe_call(p->tool, p->args, false) + "). Nothing was done.",
                   "Descarté la " + n + " (" + funes::describe_call(p->tool, p->args, true) + "). No se hizo nada.");

    // 7.33: approving a call the identifier gate held is the person vouching
    // for the destination, so the memories it came from stop being tainted.
    // Only theirs (verify_memories carries the user_id), and only on approval:
    // «rechazar» leaves them as they are.
    std::string verified_note;
    if (const auto mem_ids = funes::trigger_memory_ids(*p); !mem_ids.empty()) {
        try {
            if (memory_.verify_memories(user.id, mem_ids) > 0) {
                std::string list;
                for (const int64_t id : mem_ids) list += (list.empty() ? "#" : ", #") + std::to_string(id);
                verified_note = say(" Memory " + list + " is now marked as verified.",
                                    " La memoria " + list + " quedó marcada como verificada.");
            }
        } catch (const std::exception& e) {
            std::cerr << "[gate] verifying memories of " << n << " failed: " << e.what() << "\n";
        }
    }

    ToolResult r;
    const AgentConfig cfg = find_agent(p->agent);
    const auto perms = funes::Permissions::parse(user.permissions, user.is_admin());
    if (cfg.name.empty())
        r = {"the agent '" + p->agent + "' no longer exists", true};
    else if (!perms.allows_agent(cfg.name))
        r = {"you no longer have access to the agent '" + cfg.name + "'", true};
    else {
        try {
            FunesAgent agent(cfg, tools_, memory_, defaults_);
            r = agent.execute_proposal(*p, perms);
        } catch (const std::exception& e) {
            r = {e.what(), true};
        }
    }
    store->finish(user.id, p->id, !r.error && !r.nothing_done, r.text);
    std::string out = r.text;
    funes::truncate_utf8_safe(out, 1500);
    if (out.size() < r.text.size()) out += "…";
    // Said in the code's words (proposal_text.h), and "Done" only when it did
    // something: «aprobar 7» re-sent nothing and was answered "Listo".
    const std::string what = funes::describe_call(p->tool, p->args, es);
    if (r.error) return say(n + " (" + what + ") failed: " + out, "La " + n + " (" + what + ") falló: " + out) + verified_note;
    if (r.nothing_done)
        return say(n + " (" + what + ") ran but changed nothing: " + out,
                   "La " + n + " (" + what + ") corrió pero no se hizo nada: " + out) + verified_note;
    return say("Done — " + n + " (" + what + "): " + out, "Listo — " + n + " (" + what + "): " + out) + verified_note;
}
