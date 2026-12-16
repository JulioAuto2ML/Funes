// =============================================================================
// src/core/permissions.h — what one account is allowed to do
// =============================================================================
//
// Deliberately not RBAC: two
// roles, plus an optional per-user allowlist of agents and tools, stored as
// JSON in users.permissions.
//
//   {
//     "agents": ["funes", "researcher"],
//     "tools":  {"execute_shell": false, "web_search": true}
//   }
//
// Semantics, which are worth stating because "absent" means different things
// for the two fields:
//
//   agents  — absent or empty means every agent. A non-empty list is an
//             allowlist.
//   tools   — an entry is the final word for that tool. A tool with no entry
//             falls back to whether it is *privileged*: ordinary tools are
//             allowed, privileged ones (shell, agent/tool creation) are not.
//             That makes the plan's "chat + web search + files, no
//             shell/agent-creation" the behaviour of an empty object, so a new
//             member needs no permissions written out at all.
//
// An admin bypasses both. The role is the coarse switch; this is the fine one.
//
// Permissions restrict; they never widen. The result is always intersected
// with the agent's own `tools:` list, so granting a user `execute_shell` does
// not give it to them through an agent that was never given the tool.
// =============================================================================

#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

namespace funes {

class Permissions {
public:
    // Everything allowed — admins, and internal callers with no user context.
    static Permissions unrestricted();

    // Nothing allowed: no agent, no tool, no privileged key. What a cron job
    // whose owner no longer exists runs with (7.32.1) — until then that was
    // parse("{}"), a member's defaults, under a comment that said "none".
    static Permissions none();

    // Parses the users.permissions blob. Empty means no blob: a member's
    // defaults. A malformed one — not JSON, not an object, `agents` not an
    // array of names, `tools` not a map of booleans — is none() and a log
    // line (7.32.2; before, it was the defaults, which allow every agent, so a
    // broken restriction was no restriction). Admins are not parsed.
    static Permissions parse(const std::string& json_text, bool is_admin);

    // Why `json_text` is not a valid blob, or empty if it is (empty text is).
    // What parse() fails closed on, and what `funes perms` refuses to store.
    static std::string invalid_reason(const std::string& json_text);

    // An agent declaring `shared_identity` (one mailbox, one phone number, one
    // subscriber list — the installation's) is an admin's alone: an allowlist
    // listing it does not grant it, and no allowlist does not either. Until
    // 7.15 that was only the wording of the refusal; a member created without
    // an `agents` list could use whatsapp-assistant on the admin's number.
    bool allows_agent(const std::string& agent) const;

    // The loaded agents that declare shared_identity. Set by whoever loads
    // agents (FunesApi::load_agents, again on reload); every allows_agent
    // check reads it, so the roster, /api/chat, delegation and cron all agree.
    static void set_installation_agents(std::set<std::string> names);
    static bool is_installation_agent(const std::string& agent);
    bool allows_tool(const std::string& tool) const;

    // Filters an agent's tool allowlist down to what this user may use.
    // Empty input means "the agent allows everything", which still has to be
    // resolved against `all_tools` before it can be narrowed.
    std::vector<std::string> filter_tools(const std::vector<std::string>& agent_tools,
                                          const std::vector<std::string>& all_tools) const;

    bool is_admin() const { return admin_; }
    // For a capability that is privileged by declaration rather than by
    // name — a script whose manifest says `admin_only: true`: an admin, or an
    // explicit grant of `key` in the permissions blob. No entry is a denial.
    bool allows_privileged(const std::string& key) const;

    // Tools that do something a member should not get by default: real code
    // execution, and writing new agents or tools into the install.
    static bool is_privileged_tool(const std::string& tool);

private:
    bool admin_ = false;
    bool none_  = false;
    std::vector<std::string>    agents_;  // empty = every agent
    std::map<std::string, bool> tools_;   // absent = fall back to privilege
};

} // namespace funes
