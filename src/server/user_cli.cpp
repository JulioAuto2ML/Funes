// =============================================================================
// src/server/user_cli.cpp — admin account management (implementation)
// =============================================================================

#include "user_cli.h"
#include "../core/memory.h"
#include "../core/permissions.h"
#include "../core/tools/fs_guard.h"
#include "../core/users.h"
#include "json.hpp"
#include <pwd.h>
#include <cstring>
#include <iostream>
#include <string>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace funes {
namespace {

constexpr size_t MIN_PASSWORD_LENGTH = 8;

// Read a line with terminal echo off, restoring the previous terminal state
// even if the read fails. Falls back to a plain read when stdin is not a
// terminal (a pipe, e.g. in a provisioning script) — there is nothing to
// disable in that case, and refusing would make the command unscriptable.
std::string read_password(const std::string& prompt) {
    std::cout << prompt << std::flush;

    termios old{};
    const bool is_tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
    if (is_tty) {
        termios noecho = old;
        noecho.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &noecho);
    }

    std::string line;
    std::getline(std::cin, line);

    if (is_tty) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        std::cout << "\n";  // the newline the user's Enter didn't echo
    }
    return line;
}

// Prompt twice and require a match, the way passwd(1) does — a typo in a
// password that is never echoed is otherwise only discovered at the next login.
std::string prompt_new_password() {
    std::string first = read_password("New password: ");
    if (first.size() < MIN_PASSWORD_LENGTH) {
        std::cerr << "Password must be at least " << MIN_PASSWORD_LENGTH
                  << " characters.\n";
        return "";
    }
    std::string again = read_password("Retype password: ");
    if (first != again) {
        std::cerr << "Passwords do not match.\n";
        return "";
    }
    return first;
}

void usage() {
    std::cerr <<
        "Usage:\n"
        "  funes useradd <username> [--admin] [--name \"Display Name\"] [--locale xx]\n"
        "  funes userdel <username> [--purge [--apply]]\n"
        "  funes user-purge <id> [--apply]          data of an account deleted earlier\n"
        "  funes userlist\n"
        "  funes passwd  <username>\n"
        "  funes locale  <username> [<locale>]        e.g. es, pt-BR\n"
        "  funes perms   <username> [--show] [--agents a,b|any]\n"
        "                           [--allow tool,...] [--deny tool,...] [--reset]\n"
        "  funes jid-map <chat_jid> <username>\n"
        "  funes jid-unmap <chat_jid>\n"
        "  funes uid-map <uid|login> <username>     who a local connection to funes.sock is\n"
        "  funes uid-unmap <uid|login>\n";
}

std::vector<std::string> split_csv(const std::string& in) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : in) {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else if (!std::isspace(static_cast<unsigned char>(c))) cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// Prints what the account can actually do, resolved through Permissions
// rather than echoing the stored JSON — the defaults are the part people get
// wrong, and they are invisible in the raw blob.
int show_permissions(const UserStore::User& user) {
    const auto perms = funes::Permissions::parse(user.permissions, user.is_admin());
    std::cout << user.username << " (" << user.role << ")\n";
    if (user.is_admin()) {
        std::cout << "  admin — every agent and every tool\n";
        return 0;
    }
    std::cout << "  raw: " << (user.permissions.empty() ? "{}" : user.permissions) << "\n";
    const std::string why = funes::Permissions::invalid_reason(user.permissions);
    if (!why.empty()) {
        std::cout << "  MALFORMED (" << why << ") — denied every agent and tool until fixed "
                     "(funes perms " << user.username << " --reset)\n";
        return 0;
    }
    std::cout << "  agents: ";
    nlohmann::json doc;
    try { doc = nlohmann::json::parse(user.permissions); } catch (...) { doc = nlohmann::json::object(); }
    if (!doc.is_object() || !doc.contains("agents") || !doc["agents"].is_array()
        || doc["agents"].empty()) {
        std::cout << "all\n";
    } else {
        for (size_t i = 0; i < doc["agents"].size(); ++i)
            std::cout << (i ? ", " : "") << doc["agents"][i].get<std::string>();
        std::cout << "\n";
    }
    std::cout << "  privileged tools:\n";
    for (const char* t : {"execute_shell", "create_agent", "create_tool"})
        std::cout << "    " << t << ": " << (perms.allows_tool(t) ? "allowed" : "denied") << "\n";
    if (doc.is_object() && doc.contains("tools") && doc["tools"].is_object()) {
        std::cout << "  explicit tool entries:\n";
        for (const auto& [name, allowed] : doc["tools"].items())
            std::cout << "    " << name << ": "
                      << (allowed.is_boolean() && allowed.get<bool>() ? "allowed" : "denied")
                      << "\n";
    }
    return 0;
}

int cmd_perms(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    auto user = users.find_by_username(args[0]);
    if (!user) {
        std::cerr << "No such user: " << args[0] << "\n";
        return 1;
    }
    if (args.size() == 1) return show_permissions(*user);

    nlohmann::json doc;
    try { doc = nlohmann::json::parse(user->permissions); } catch (...) {}
    if (!doc.is_object()) doc = nlohmann::json::object();

    bool changed = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--show") return show_permissions(*user);
        if (a == "--reset") { doc = nlohmann::json::object(); changed = true; continue; }

        // Recognise the flag before asking for its value, or a typo at the end
        // of the line ("--agentz") is reported as a missing value for an
        // option that does not exist — which reads as though the spelling was
        // fine and sends you looking in the wrong place.
        if (a != "--agents" && a != "--allow" && a != "--deny") {
            std::cerr << "Unknown option: " << a << "\n";
            usage();
            return 2;
        }
        if (i + 1 >= args.size()) { std::cerr << "Missing value for " << a << "\n"; return 2; }
        const std::string value = args[++i];

        if (a == "--agents") {
            // "any" is the way to spell "no restriction" without having to
            // know that an empty list means the same thing.
            if (value == "any") doc.erase("agents");
            else doc["agents"] = split_csv(value);
            changed = true;
        } else {
            const bool allow = (a == "--allow");
            for (const auto& t : split_csv(value)) doc["tools"][t] = allow;
            changed = true;
        }
    }

    // Only now, with every argument accepted, is anything written: a line that
    // is half-valid must leave the stored blob exactly as it was, or a typo in
    // the third flag silently applies the first two.
    if (!changed) return show_permissions(*user);
    // 7.32.2: never store a blob that parse() would read as "deny everything"
    // — e.g. a hand-edited `"agents": "funes"` the flags above kept.
    const std::string why = funes::Permissions::invalid_reason(doc.dump());
    if (!why.empty()) {
        std::cerr << "Refusing to store these permissions: " << why
                  << ". Start over with --reset.\n";
        return 1;
    }
    if (user->is_admin())
        std::cout << "Note: " << user->username
                  << " is an admin, so these entries are stored but not enforced.\n";
    if (!users.set_permissions(user->id, doc.dump())) {
        std::cerr << "Could not update permissions.\n";
        return 1;
    }
    auto updated = users.find_by_username(args[0]);
    return updated ? show_permissions(*updated) : 0;
}

int cmd_useradd(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    const std::string username = args[0];

    std::string role = UserStore::ROLE_MEMBER;
    std::string display = username;
    std::string locale;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--admin") role = UserStore::ROLE_ADMIN;
        else if (args[i] == "--name" && i + 1 < args.size()) display = args[++i];
        else if (args[i] == "--locale" && i + 1 < args.size()) locale = args[++i];
        else { std::cerr << "Unknown option: " << args[i] << "\n"; usage(); return 2; }
    }

    // Checked before the password prompt, not after the account exists: being
    // told the locale was wrong *after* typing a password twice, with an
    // account already created in the default language, is the version of this
    // error that wastes somebody's time.
    if (!locale.empty() && !funes::valid_locale(locale)) {
        std::cerr << "Not a language tag: '" << locale
                  << "' (expected e.g. es, en, pt-BR).\n";
        return 2;
    }

    if (users.find_by_username(username)) {
        std::cerr << "User '" << username << "' already exists.\n";
        return 1;
    }

    const std::string password = prompt_new_password();
    if (password.empty()) return 1;

    int64_t id = users.create_user(username, password, display, role);
    if (id == 0) {
        // The duplicate check above is a nicety for the error message; this is
        // the one that actually holds, since another process could have
        // created the same name in between.
        std::cerr << "Could not create user '" << username << "'.\n";
        return 1;
    }
    if (!locale.empty()) users.set_locale(id, locale);
    std::cout << "Created " << role << " '" << username << "' (id " << id << ")"
              << (locale.empty() ? "" : ", locale " + locale) << ".\n";
    return 0;
}

// An account's language, set by an admin. PUT /api/me/locale deliberately only
// ever changes the caller's own — a route taking a user id would be account
// administration wearing a preference's clothes — so setting up somebody
// else's account, before they have ever logged in, happens here.
int cmd_locale(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    auto user = users.find_by_username(args[0]);
    if (!user) {
        std::cerr << "No such user: " << args[0] << "\n";
        return 1;
    }
    if (args.size() == 1) {
        std::cout << user->username << ": " << user->locale
                  << " (" << funes::language_name(user->locale) << ")\n";
        return 0;
    }
    if (!users.set_locale(user->id, args[1])) {
        std::cerr << "Not a language tag: '" << args[1]
                  << "' (expected e.g. es, en, pt-BR).\n";
        return 2;
    }
    std::cout << user->username << ": " << args[1]
              << " (" << funes::language_name(args[1]) << ")\n";
    return 0;
}

// What a deleted account left, or what a purge takes (7.32.2): rows per table
// (vectors and memory links included, which UserStore cannot see) and the
// workspace directory. Returns false if the purge was refused or failed.
bool report_and_purge(MemoryStore& memory, const std::string& workspace_dir,
                      int64_t id, bool apply, const char* heading) {
    const auto rep = memory.purge_user(id, apply);
    if (!rep.refused.empty()) {
        std::cerr << "Refusing to purge: " << rep.refused << ".\n";
        return false;
    }
    bool any = false;
    for (const auto& [table, n] : rep.rows) {
        if (n == 0) continue;
        if (!any) std::cout << heading << "\n";
        any = true;
        std::cout << "  " << table << ": " << n << "\n";
    }
    if (!any) std::cout << heading << " no rows.\n";
    uint64_t bytes = 0;
    bool exists = false;
    std::string err;
    // The directory only goes once the rows have: a refused or failed purge
    // above returned before this.
    const bool ok = fsguard::purge_account_dir(workspace_dir, id, apply, bytes, exists, err);
    if (!ok) {
        std::cerr << "Workspace directory not " << (apply ? "removed" : "measured")
                  << ": " << err << "\n";
        return false;
    }
    if (exists)
        std::cout << "  workspace " << workspace_dir << "/" << id << "/: "
                  << bytes << " bytes" << (apply ? " (removed)" : "") << "\n";
    return true;
}

int cmd_userdel(UserStore& users, const std::string& db_path,
                const std::string& workspace_dir, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    bool purge = false, apply = false;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--purge") purge = true;
        else if (args[i] == "--apply") apply = true;
        else { usage(); return 2; }
    }
    if (apply && !purge) { usage(); return 2; }
    auto user = users.find_by_username(args[0]);
    if (!user) {
        std::cerr << "No such user: " << args[0] << "\n";
        return 1;
    }
    // Refuse to remove the last admin: an install with no admin cannot create
    // one back through any interface, since bootstrap only opens when there
    // are no users at all.
    if (user->is_admin()) {
        int admins = 0;
        for (const auto& u : users.list_users()) if (u.is_admin()) ++admins;
        if (admins <= 1) {
            std::cerr << "Refusing to delete the only admin account — "
                         "create another admin first.\n";
            return 1;
        }
    }
    MemoryStore memory(db_path, nullptr);
    // --purge without --apply is a dry run of the whole thing: nothing is
    // deleted, the account included.
    if (purge && !apply) {
        report_and_purge(memory, workspace_dir, user->id, false,
                         ("Would delete '" + args[0] + "' (id " + std::to_string(user->id) +
                          ") and purge:").c_str());
        std::cout << "Dry run — nothing was changed. Run again with --apply to do it.\n";
        return 0;
    }
    std::vector<std::string> jobs;
    if (!users.delete_user(user->id, &jobs)) {
        std::cerr << "Could not delete user '" << args[0] << "'.\n";
        return 1;
    }
    std::cout << "Deleted '" << args[0] << "' (id " << user->id
              << ", and its sessions and jid/uid mappings).\n";
    for (const auto& j : jobs) std::cout << "  removed scheduled job " << j << "\n";
    if (purge) {
        // Two transactions: if this one fails the account is still gone and
        // `funes user-purge <id>` finishes the job.
        if (!report_and_purge(memory, workspace_dir, user->id, true, "Purged:")) {
            std::cerr << "The account is deleted; finish with: funes user-purge "
                      << user->id << " --apply\n";
            return 1;
        }
        std::cout << "Id " << user->id << " stays retired.\n";
        return 0;
    }
    // What stays, said out loud (7.32.1). The id is retired — no later account
    // is given it — so these rows are unreachable, not inherited; they are
    // kept rather than deleted because a mistaken userdel should not also be
    // an unrecoverable one.
    report_and_purge(memory, workspace_dir, user->id, false,
                     ("Kept, unreachable (id " + std::to_string(user->id) +
                      " is never reused):").c_str());
    std::cout << "Remove it with: funes user-purge " << user->id << " --apply\n";
    return 0;
}

// The data of an account deleted earlier (7.32.2). Only an id in
// retired_user_ids — never a live account, whatever the flags.
int cmd_user_purge(UserStore& users, const std::string& db_path,
                   const std::string& workspace_dir, const std::vector<std::string>& args) {
    if (args.empty() || args.size() > 2) { usage(); return 2; }
    bool apply = false;
    if (args.size() == 2) {
        if (args[1] != "--apply") { usage(); return 2; }
        apply = true;
    }
    const std::string& a = args[0];
    if (a.empty() || a.size() > 18 || a.find_first_not_of("0123456789") != std::string::npos) {
        std::cerr << "Not an account id: " << a << " (see the ids userdel printed)\n";
        return 2;
    }
    const int64_t id = std::stoll(a);
    if (users.find_by_id(id)) {
        std::cerr << "Refusing: id " << id << " is a live account. "
                     "Use funes userdel <username> --purge.\n";
        return 1;
    }
    // purge_user's dry run counts any id; this command is for retired ones
    // only, so check before showing anything (the apply is refused anyway).
    if (!users.is_retired(id)) {
        std::cerr << "Refusing: id " << id << " is not a deleted account.\n";
        return 1;
    }
    MemoryStore memory(db_path, nullptr);
    if (!report_and_purge(memory, workspace_dir, id, apply,
                          (apply ? "Purged id " + std::to_string(id) + ":"
                                 : "Would purge id " + std::to_string(id) + ":").c_str()))
        return 1;
    if (!apply) std::cout << "Dry run — nothing was changed. Run again with --apply to do it.\n";
    else std::cout << "Id " << id << " stays retired.\n";
    return 0;
}

int cmd_userlist(UserStore& users) {
    auto all = users.list_users();
    if (all.empty()) {
        std::cout << "No users yet. Create the first admin with: funes useradd <name> --admin\n";
        return 0;
    }
    std::cout << "ID  ROLE    USERNAME             DISPLAY NAME\n";
    for (const auto& u : all) {
        std::cout << u.id << "   "
                  << (u.is_admin() ? "admin " : "member") << "  "
                  << u.username;
        for (size_t i = u.username.size(); i < 21; ++i) std::cout << ' ';
        std::cout << u.display_name << "\n";
    }
    return 0;
}

int cmd_passwd(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    auto user = users.find_by_username(args[0]);
    if (!user) {
        std::cerr << "No such user: " << args[0] << "\n";
        return 1;
    }
    const std::string password = prompt_new_password();
    if (password.empty()) return 1;
    if (!users.set_password(user->id, password)) {
        std::cerr << "Could not change the password.\n";
        return 1;
    }
    // Every session the account had is gone with the old password (7.32.2):
    // a reset is as often "someone has it" as "I forgot it", and the CLI
    // cannot tell which.
    std::cout << "Password updated for '" << args[0] << "'; its sessions were signed out.\n";
    return 0;
}

int cmd_jid_map(UserStore& users, const std::vector<std::string>& args) {
    if (args.size() < 2) { usage(); return 2; }
    const std::string& jid = args[0];
    auto user = users.find_by_username(args[1]);
    if (!user) {
        std::cerr << "No such user: " << args[1] << "\n";
        return 1;
    }
    if (!users.map_jid(jid, user->id)) {
        std::cerr << "Could not map '" << jid << "'.\n";
        return 1;
    }
    std::cout << "WhatsApp " << jid << " now acts as '" << args[1] << "'.\n";
    std::cout << "Note: this is identity, not permission — the sender must also be on "
                 "WHATSAPP_WHITELIST for the autoresponder to reply.\n";
    return 0;
}

int cmd_jid_unmap(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    if (!users.unmap_jid(args[0])) {
        std::cerr << "No mapping for '" << args[0] << "'.\n";
        return 1;
    }
    std::cout << "Removed the mapping for " << args[0] << ".\n";
    return 0;
}

// A local login name or a numeric uid; -1 if neither.
int64_t parse_uid(const std::string& s) {
    if (!s.empty() && s.find_first_not_of("0123456789") == std::string::npos)
        return std::stoll(s);
    if (const passwd* pw = getpwnam(s.c_str())) return static_cast<int64_t>(pw->pw_uid);
    return -1;
}

int cmd_uid_map(UserStore& users, const std::vector<std::string>& args) {
    if (args.size() < 2) { usage(); return 2; }
    const int64_t uid = parse_uid(args[0]);
    if (uid < 0) { std::cerr << "No such local user or uid: " << args[0] << "\n"; return 1; }
    auto user = users.find_by_username(args[1]);
    if (!user) { std::cerr << "No such user: " << args[1] << "\n"; return 1; }
    if (!users.map_uid(uid, user->id)) { std::cerr << "Could not map uid " << uid << ".\n"; return 1; }
    std::cout << "Local uid " << uid << " (" << args[0] << ") now acts as '" << args[1]
              << "' on funes.sock (`funes ask`).\n";
    if (user->is_admin())
        std::cout << "Note: that is an admin account — any program running as uid " << uid
                  << " can use it through the socket (Funes's own sandboxed children are refused).\n";
    return 0;
}

int cmd_uid_unmap(UserStore& users, const std::vector<std::string>& args) {
    if (args.empty()) { usage(); return 2; }
    const int64_t uid = parse_uid(args[0]);
    if (uid < 0 || !users.unmap_uid(uid)) {
        std::cerr << "No mapping for '" << args[0] << "'.\n";
        return 1;
    }
    std::cout << "Removed the mapping for uid " << uid << ".\n";
    return 0;
}

const char* const COMMANDS[] = {
    "useradd", "userdel", "user-purge", "userlist", "passwd", "perms", "locale",
    "jid-map", "jid-unmap", "uid-map", "uid-unmap"
};

} // namespace

bool is_user_cli_command(int argc, char** argv) {
    if (argc < 2 || argv[1] == nullptr) return false;
    for (const char* c : COMMANDS)
        if (std::strcmp(argv[1], c) == 0) return true;
    return false;
}

int run_user_cli(int argc, char** argv, const std::string& db_path,
                 const std::string& workspace_dir) {
    if (argc < 2) { usage(); return 2; }
    const std::string cmd = argv[1];
    std::vector<std::string> args(argv + 2, argv + argc);

    try {
        UserStore users(db_path);
        if (cmd == "useradd")   return cmd_useradd(users, args);
        if (cmd == "userdel")   return cmd_userdel(users, db_path, workspace_dir, args);
        if (cmd == "user-purge") return cmd_user_purge(users, db_path, workspace_dir, args);
        if (cmd == "userlist")  return cmd_userlist(users);
        if (cmd == "passwd")    return cmd_passwd(users, args);
        if (cmd == "perms")     return cmd_perms(users, args);
        if (cmd == "locale")    return cmd_locale(users, args);
        if (cmd == "jid-map")   return cmd_jid_map(users, args);
        if (cmd == "jid-unmap") return cmd_jid_unmap(users, args);
        if (cmd == "uid-map")   return cmd_uid_map(users, args);
        if (cmd == "uid-unmap") return cmd_uid_unmap(users, args);
    } catch (const std::exception& e) {
        std::cerr << "funes " << cmd << ": " << e.what() << "\n";
        return 1;
    }
    usage();
    return 2;
}

} // namespace funes
