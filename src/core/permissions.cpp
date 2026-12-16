// =============================================================================
// src/core/permissions.cpp — per-user agent and tool allowlists
// =============================================================================

#include "permissions.h"
#include "json.hpp"
#include <algorithm>
#include <iostream>
#include <mutex>

using json = nlohmann::json;

namespace funes {
namespace {

// Tools a member should not get simply because nobody wrote a permissions
// blob for them. execute_shell is real code execution with the Funes
// process's own rights; create_agent and create_tool write into the install
// itself, which outlives the conversation that asked for them. host_changes and
// machine_recall read the machine's memory (7.7) — what runs, what was
// installed, when it broke: an admin's view of the box. incidents (7.18) is
// the same view, from the self-healing probes, and fix_incident (7.23) acts
// on it.
const char* const PRIVILEGED[] = {"execute_shell", "create_agent", "create_tool",
                                  "host_changes", "machine_recall", "incidents", "fix_incident"};

} // namespace

bool Permissions::is_privileged_tool(const std::string& tool) {
    for (const char* p : PRIVILEGED)
        if (tool == p) return true;
    return false;
}

Permissions Permissions::unrestricted() {
    Permissions p;
    p.admin_ = true;
    return p;
}

Permissions Permissions::none() {
    Permissions p;
    p.none_ = true;
    return p;
}

std::string Permissions::invalid_reason(const std::string& json_text) {
    if (json_text.empty()) return "";
    json doc;
    try {
        doc = json::parse(json_text);
    } catch (const std::exception& e) {
        return std::string("not JSON (") + e.what() + ")";
    }
    if (!doc.is_object()) return "not a JSON object";
    if (doc.contains("agents")) {
        if (!doc["agents"].is_array()) return "\"agents\" is not an array";
        for (const auto& a : doc["agents"])
            if (!a.is_string()) return "\"agents\" holds something that is not a name";
    }
    if (doc.contains("tools")) {
        if (!doc["tools"].is_object()) return "\"tools\" is not an object";
        for (const auto& [name, allowed] : doc["tools"].items())
            if (!allowed.is_boolean()) return "\"tools\".\"" + name + "\" is not true or false";
    }
    return "";
}

Permissions Permissions::parse(const std::string& json_text, bool is_admin) {
    Permissions p;
    p.admin_ = is_admin;
    if (is_admin || json_text.empty()) return p;

    // 7.32.2: a blob that does not say what it means denies everything. Until
    // then it fell back to member defaults — every agent — so a typo that
    // turned {"agents":["funes"]} into {"agents":"funes"} lifted the
    // restriction it was written to impose. `funes perms` refuses to store
    // such a blob, so this is a hand-edited row; the log line says which.
    const std::string why = invalid_reason(json_text);
    if (!why.empty()) {
        std::cerr << "[permissions] malformed permissions blob (" << why
                  << "); denying everything until it is fixed (funes perms <user> --reset)\n";
        return none();
    }
    const json doc = json::parse(json_text);
    if (doc.contains("agents"))
        for (const auto& a : doc["agents"]) p.agents_.push_back(a.get<std::string>());
    if (doc.contains("tools"))
        for (const auto& [name, allowed] : doc["tools"].items())
            p.tools_[name] = allowed.get<bool>();
    return p;
}

namespace {
std::mutex g_installation_mu;
std::set<std::string> g_installation_agents;
} // namespace

void Permissions::set_installation_agents(std::set<std::string> names) {
    std::lock_guard<std::mutex> lock(g_installation_mu);
    g_installation_agents = std::move(names);
}

bool Permissions::is_installation_agent(const std::string& agent) {
    std::lock_guard<std::mutex> lock(g_installation_mu);
    return g_installation_agents.count(agent) > 0;
}

bool Permissions::allows_agent(const std::string& agent) const {
    if (none_) return false;
    if (admin_) return true;
    if (is_installation_agent(agent)) return false;
    // Empty means unrestricted, not "none" — see the header. Writing
    // `agents: []` and locking someone out of everything would be a
    // surprising way to spell that.
    if (agents_.empty()) return true;
    return std::find(agents_.begin(), agents_.end(), agent) != agents_.end();
}

bool Permissions::allows_tool(const std::string& tool) const {
    if (none_) return false;
    if (admin_) return true;
    auto it = tools_.find(tool);
    if (it != tools_.end()) return it->second;   // explicit entry is final
    return !is_privileged_tool(tool);
}

bool Permissions::allows_privileged(const std::string& key) const {
    if (none_) return false;
    if (admin_) return true;
    auto it = tools_.find(key);
    return it != tools_.end() && it->second;
}

std::vector<std::string> Permissions::filter_tools(
    const std::vector<std::string>& agent_tools,
    const std::vector<std::string>& all_tools) const {
    // An agent with no `tools:` list allows everything registered, so that
    // case has to be expanded before it can be narrowed — otherwise "empty"
    // would keep meaning "everything" after filtering and a member would
    // acquire the privileged tools through any such agent.
    const std::vector<std::string>& source = agent_tools.empty() ? all_tools : agent_tools;

    std::vector<std::string> out;
    out.reserve(source.size());
    for (const auto& t : source)
        if (allows_tool(t)) out.push_back(t);
    return out;
}

} // namespace funes
