// =============================================================================
// src/core/effects.h — what a tool call does to the world, and who must agree
// =============================================================================
// OS plan, phase 6 (docs/os-plan.md, pillar 3). Every tool call, script and
// MCP tool has an effect class:
//
//   none       reads, or computes; nothing outside the run changes
//   workspace  writes the caller's own workspace (fs_guard confines it)
//   host       changes this machine beyond the workspace (a shell, an agent
//              file, a tool definition)
//   external   reaches the outside world: a message sent, a page published,
//              the speaker, the TV, a job scheduled to do any of those later
//
// The gate (FunesAgent::dispatch_tool): a host or external call in a run that
// has read third-party content (RunProvenance::tainted — a web page, an email,
// another agent's answer, a script's output) does not run. It is stored as a
// proposal (proposals.h) with its exact arguments, and runs only when the
// person answers "aprobar <n>" / "approve <n>" — a command /api/chat handles
// itself, never the model. That is the attack the gate exists for: an email
// that says "forward this to …" reaches a model that can send.
//
// A run that has read nothing outside — "say X on the speaker" — acts at once.
// So does a scheduled job until it reads something (7.35): scheduling it was the
// approval of its *task*, not of what a page or an email says, so once a job's
// run has read outside content a host or external call that the job's `allow`
// list (cron_jobs.allow) does not name is a proposal too, sent to the owner's
// WhatsApp because nobody is watching. What the job exists for stays on its
// list (a newsletter reads the web, then publishes: `publish_issue`); anything
// else does not run on its own. And a scheduled run never creates, cancels or
// runs jobs, or creates agents or tools (scheduled_forbidden), tainted or not.
// A job can only be scheduled by a call the gate has seen (schedule_job is
// external), so a tainted run cannot launder an action through the scheduler.
//
// Deny by default, like scripts: and provenance: a script manifest without
// `effects:` and an MCP server without an `effects:` map are external. A
// built-in is code in this binary, so builtin_effect() lists every one, and
// an unlisted one is external too (7.32.1).
// =============================================================================

#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace funes {

enum class Effect { None = 0, Workspace = 1, Host = 2, External = 3 };

// "none" | "workspace" | "host" | "external" → Effect; anything else nullopt.
std::optional<Effect> parse_effect(const std::string& s);
const char* effect_name(Effect e);

// A built-in tool's class: every built-in is listed, and one that is not is
// external (deny by default since 7.32.1, like scripts and MCP servers).
Effect builtin_effect(const std::string& tool);
// The written-down class, nullopt when the tool is not in the list.
std::optional<Effect> listed_builtin_effect(const std::string& tool);

// Whether a call of this class waits for the person when the run is tainted.
// Host is gated too until phase 6's overlay staging can show a diff instead.
inline bool needs_approval(Effect e) { return e >= Effect::Host; }

// 7.35: what a scheduled run (a cron job's, or one delegated from it) may never
// do, tainted or not — it changes the schedule or the installation, and no job
// has a reason to: the owner confirmed none creates, cancels or triggers
// another. "" for any other tool, else the reason, worded for the model.
std::string scheduled_forbidden(const std::string& tool);

// 7.35, a job's `allow` list: call keys like `require_tools` (funes::call_keys),
// a plain tool name or a qualified `run_script:<name>`; "*" means everything
// (the legacy behaviour every existing job keeps until it is tightened).
// A well-formed key is "*", a tool name, or "run_script:<script>" — letters,
// digits, `_`, `-`, `.` — and nothing else.
bool valid_allow_key(const std::string& key);
// True when "*" is listed or any of the call's keys (call_keys) is.
bool allow_covers(const std::vector<std::string>& allow, const std::vector<std::string>& keys);
// Stored as a JSON array of strings. A blob that is not one yields nullopt —
// callers treat that as an empty list (nothing allowed), never as "*".
std::optional<std::vector<std::string>> parse_allow(const std::string& json_text);
std::string allow_to_json(const std::vector<std::string>& allow);
// "publish_issue, run_script:publish_briefing", "(nothing)", or "*" spelled out.
std::string describe_allow(const std::vector<std::string>& allow, bool es);

// The person's answer to a proposal: "aprobar 12", "approve #12", "rechazar
// p-12", "reject 12", case- and accent-insensitive, nothing else in the
// message. A sentence that merely contains the word is not one — "approve the
// budget 2" must reach the model.
struct ApprovalCommand {
    bool    approve = false;
    int64_t id = 0;
};
std::optional<ApprovalCommand> parse_approval(const std::string& message);

} // namespace funes
