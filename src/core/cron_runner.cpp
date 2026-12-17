// =============================================================================
// src/core/cron_runner.cpp — cron_runner implementation
// =============================================================================

#include "cron_runner.h"
#include "agent.h"
#include "cron_schedule.h"
#include "funes_config.h"
#include "run_outcome.h"
#include "text_utils.h"
#include "tool_budget.h"
#include "tools/fs_guard.h"
#include "tools/process_runner.h"
#include <filesystem>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <iostream>
#include <thread>
#include <tuple>

namespace funes::cron {

void apply_job_contract(AgentConfig& target, const MemoryStore::CronJob& job) {
    for (const auto& t : job.require_tools)
        if (std::find(target.require_tools.begin(), target.require_tools.end(), t) ==
            target.require_tools.end())
            target.require_tools.push_back(t);
}

namespace {

// Job outputs are read by a human via list_jobs, not fed back into an LLM
// context — bounded generously compared to result_store's kInlineLimit, but
// still bounded, since a runaway script's stdout must not grow the DB row
// without limit.
constexpr size_t kOutputPreviewBytes  = 4000;
constexpr size_t kMaxShellOutputBytes = 16 * 1024;

void bound_preview(std::string& s) {
    if (s.size() > kOutputPreviewBytes) {
        funes::truncate_utf8_safe(s, kOutputPreviewBytes);
        s += "…";
    }
}

// Runs an agent-kind job in-process — the same call delegate_to_agent makes
// (src/core/tools/delegation.cpp), no HTTP hop.
//
// Persist::None since 7.29: a scheduled run stores no conversation and no
// memory. Until then it kept its turns (TurnsOnly) as the per-run record of a
// failed job, but on yoda that was 295 of 526 sessions and nobody read them;
// what a run did is in cron_jobs.last_output (the last run), list_jobs, the
// journal's [tool] lines, and an incident when it failed (probes.h).
//
// The auto-memory was dropped earlier (5.x) for a worse reason than clutter:
// it phrased every exchange as `User said: "<the job's task>" — I replied:
// "..."`, and those were recalled into real conversations as things the
// person had said.
//
// Hyphen, not the colon a "cron:<id>" reads more naturally with: session ids
// reach the HTTP API's /api/history and /api/chat routes (FunesApi::
// valid_session, src/server/api.cpp), whose regex is [A-Za-z0-9_-]{1,64} —
// a colon would make the job's own session unreadable through the API that
// list_jobs points a human at.
std::pair<bool, std::string> run_agent_job(const MemoryStore::CronJob& job,
                                           ToolRegistry& tools, MemoryStore& memory,
                                           const AgentDefaults& defaults,
                                           const FindAgentFn& find_agent,
                                           const FindPermissionsFn& find_permissions) {
    AgentConfig target = find_agent(job.agent);
    if (target.name.empty())
        return {false, "Unknown agent '" + job.agent + "'"};
    apply_job_contract(target, job);

    try {
        FunesAgent sub(target, tools, memory, defaults);
        // Each run gets its own session so tool budgets don't carry over
        // from a previous run of the same job.
        const auto now = std::chrono::system_clock::now();
        const auto epoch = std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count();
        // The prefix is MemoryStore's, not a literal, because list_sessions
        // filters on it — two spellings and the filter quietly stops working.
        const std::string session = std::string(MemoryStore::CRON_SESSION_PREFIX)
                                    + std::to_string(job.id) + "-" + std::to_string(epoch);
        // The agent has no way to know it's running unattended unless we
        // tell it. Without this preamble a cautious prompt ("when in
        // doubt, confirm first") deadlocks because there is nobody to
        // confirm with.
        const std::string task =
            std::string(MemoryStore::CRON_TASK_PREAMBLE) + "\n\n" + job.task;
        // A scheduled run has no request to take an identity from, so it
        // adopts the job's owner (recorded when it was scheduled). Without
        // this the agent's remember() calls would be attributed to whichever
        // user_id happened to be the default, and the person who scheduled
        // the job would never see what it learned.
        // Resolved now rather than remembered from when the job was created,
        // so revoking someone's access also stops their already-scheduled
        // jobs from using it.
        const funes::Permissions perms = find_permissions
            ? find_permissions(job.user_id)
            : funes::Permissions::unrestricted();
        if (!perms.allows_agent(target.name))
            return {false, "FAILED — the job's owner is no longer permitted to use the "
                           "agent '" + target.name + "'"};

        // Scheduling the job was the approval of its task (effects.h): its
        // sends and publishes do not wait for a person who is not there — until
        // the run has read outside content, after which only what the job's
        // `allow` list names runs on its own (7.35). The list travels with the
        // run and into the agents it delegates to.
        sub.set_scheduled(job.id, job.name, job.allow);
        std::string out = sub.run(task, session, job.user_id, perms,
                                  nullptr, {}, Persist::None);
        const bool ok = !funes::is_run_failure(out);
        bound_preview(out);
        return {ok, out};
    } catch (const std::exception& e) {
        return {false, std::string("Agent run failed: ") + e.what()};
    }
}

// Runs a script-kind job: one program from the central library, by name, with
// the arguments the job was scheduled with. No LLM, and — the point of the
// kind existing — no shell: before it, unattended deterministic work had to be
// kind="shell", so a nightly backup script cost the install FUNES_ALLOW_SHELL
// and every agent that could reach a shell job got arbitrary execution with it.
//
// It goes through the run_script tool rather than calling proc::run_argv
// directly, so a scheduled run and an interactive one pass the *same* checks:
// the agent's grant, the caller's permissions, argument validation against the
// manifest, the workspace cwd, the declared output shape. A second code path
// here would be a second set of rules, and the one nobody watches is the one
// that drifts.
//
// Both grants are re-resolved now rather than trusted from scheduling time: an
// agent that loses a script in its YAML, or an account that has it denied,
// stops running it on a timer too.
std::pair<bool, std::string> run_script_job(const MemoryStore::CronJob& job,
                                            ToolRegistry& tools,
                                            const FindAgentFn& find_agent,
                                            const FindPermissionsFn& find_permissions) {
    AgentConfig owner = find_agent(job.agent);
    if (owner.name.empty())
        return {false, "FAILED — the agent '" + job.agent + "' that authorized this "
                       "script no longer exists"};
    if (std::find(owner.scripts.begin(), owner.scripts.end(), job.script) == owner.scripts.end())
        return {false, "FAILED — the agent '" + job.agent + "' is no longer granted the "
                       "script '" + job.script + "'"};

    const funes::Permissions perms = find_permissions
        ? find_permissions(job.user_id)
        : funes::Permissions::unrestricted();
    for (const auto& key : funes::call_keys("run_script", json{{"name", job.script}}))
        if (!perms.allows_tool(key))
            return {false, "FAILED — the job's owner is no longer permitted to use '" +
                           key + "'"};

    json arguments = json::object();
    if (!job.script_args.empty()) {
        arguments = json::parse(job.script_args, nullptr, /*allow_exceptions=*/false);
        if (arguments.is_discarded() || !arguments.is_object())
            return {false, "FAILED — this job's stored arguments are not a JSON object"};
    }

    ToolContext ctx{owner.name, std::string(MemoryStore::CRON_SESSION_PREFIX)
                                 + std::to_string(job.id),
                    owner.workspace_dir, owner.memory_scope, job.user_id, perms,
                    owner.scripts};
    ToolResult r = tools.call("run_script",
                              {{"name", job.script}, {"arguments", arguments}}, ctx);
    std::string out = r.text;
    bound_preview(out);
    return {!r.error, out};
}

// Runs a shell-kind job directly, no LLM involved — for deterministic
// scripts, the same job the crontab lines in publishing/README.md do today.
//
// Two gates, both re-checked at fire time, matching what execute_shell asks of
// an interactive call: the operator's switch, and the owner's own permission.
// The second was missing until 5.0.1 — schedule_job checked only the switch,
// and this function checked only the switch, so a member denied execute_shell
// (the default: it is privileged) could schedule a shell command and have it
// run with the process's privileges. The permission is resolved *now*, not at
// schedule time, so revoking it cancels the timer's effect the same way it
// does for kind="script".
//
// The working directory is the owner's own workspace, not the shared root:
// a shell command is unconfined either way, but a relative path in it should
// at least land where the same account's read_file would find it.
std::pair<bool, std::string> run_shell_job(const MemoryStore::CronJob& job,
                                           const std::string& workspace_dir,
                                           const FindPermissionsFn& find_permissions) {
    if (!funes::shell_allowed())
        return {false, "Shell execution is disabled (set FUNES_ALLOW_SHELL=1 to enable it)"};

    const funes::Permissions perms = find_permissions
        ? find_permissions(job.user_id)
        : funes::Permissions::unrestricted();
    if (!perms.allows_tool("execute_shell"))
        return {false, "FAILED — the job's owner is not permitted to use 'execute_shell', "
                       "so this shell job did not run"};

    const std::filesystem::path cwd =
        funes::fsguard::workspace_for(workspace_dir, job.user_id, "");

    const int timeout = funes::env_int("FUNES_CRON_SHELL_TIMEOUT", 120);
    // execute_shell deferred: the same sandbox as an interactive call.
    funes::proc::Result r = funes::proc::run_shell_command(
        job.command, cwd, timeout, kMaxShellOutputBytes, std::nullopt,
        funes::sandbox::for_workspace(cwd));

    std::string out = r.output;
    if (r.timed_out) out += "\n[timed out after " + std::to_string(timeout) + "s]";
    bound_preview(out);
    return {r.exit_code == 0 && !r.timed_out, out};
}

// Runs `job`, computes its next occurrence, and records both — the shared
// tail end of a poll-triggered firing and an explicit run_job_now call.
std::pair<bool, std::string> execute_and_record(const MemoryStore::CronJob& job,
                                                ToolRegistry& tools, MemoryStore& memory,
                                                const AgentDefaults& defaults,
                                                const std::string& workspace_dir,
                                                const FindAgentFn& find_agent,
                                                const FindPermissionsFn& find_permissions,
                                                bool scheduled) {
    bool ok = false;
    std::string output;
    try {
        if (job.kind == "agent")
            std::tie(ok, output) = run_agent_job(job, tools, memory, defaults,
                                                 find_agent, find_permissions);
        else if (job.kind == "script")
            std::tie(ok, output) = run_script_job(job, tools, find_agent, find_permissions);
        else
            std::tie(ok, output) = run_shell_job(job, workspace_dir, find_permissions);
    } catch (const std::exception& e) {
        ok = false;
        output = std::string("cron job crashed: ") + e.what();
    }

    // The schedule was already validated by schedule_job — this branch only
    // matters if a row was hand-edited in the DB. Push it a day out rather
    // than re-attempting (and re-failing) every poll tick.
    time_t next = time(nullptr) + 24 * 3600;
    try {
        next = funes::cron::next_run_after(funes::cron::parse_cron_expr(job.schedule),
                                           time(nullptr));
    } catch (const std::exception& e) {
        output += "\n[failed to compute next run: " + std::string(e.what()) + "]";
    }

    memory.record_cron_job_run(job.id, ok, output, static_cast<int64_t>(next), scheduled);
    memory.mark_cron_job_running(job.id, false);
    return {ok, output};
}

} // namespace

void start_cron_runner(MemoryStore& memory, ToolRegistry& tools,
                       const AgentDefaults& defaults, const std::string& workspace_dir,
                       FindAgentFn find_agent, FindPermissionsFn find_permissions,
                       int poll_seconds) {
    // Before the first poll, so nothing this process started can be cleared.
    if (int stale = memory.clear_stale_cron_runs(); stale > 0)
        std::cerr << "[cron] cleared " << stale
                  << " job(s) left marked running by a previous process\n";
    std::thread([&memory, &tools, defaults, workspace_dir, find_agent,
                 find_permissions, poll_seconds] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(poll_seconds));
            try {
                for (const auto& job : memory.due_cron_jobs(time(nullptr))) {
                    // Claimed synchronously, on the poll thread, before the
                    // job's own thread even starts — so the next tick (however
                    // soon) never sees it as due twice — and atomically, so a
                    // run_job_now that got there first keeps it.
                    if (!memory.claim_cron_job(job.id)) continue;
                    try {
                        std::thread([&memory, &tools, defaults, workspace_dir, find_agent,
                                     find_permissions, job] {
                            execute_and_record(job, tools, memory, defaults, workspace_dir,
                                               find_agent, find_permissions, /*scheduled=*/true);
                        }).detach();
                    } catch (...) {
                        memory.mark_cron_job_running(job.id, false);   // never started
                        throw;
                    }
                }
            } catch (const std::exception& e) {
                std::cerr << "[funes] cron poll failed: " << e.what() << "\n";
            }
        }
    }).detach();
}

std::pair<bool, std::string> run_cron_job_now(MemoryStore& memory, ToolRegistry& tools,
                                              const AgentDefaults& defaults,
                                              const std::string& workspace_dir,
                                              const FindAgentFn& find_agent,
                                              const FindPermissionsFn& find_permissions,
                                              int64_t job_id) {
    // -1 = any owner. The caller (run_job_now in cron_tool.cpp) has already
    // checked that this job belongs to the user asking for it; the runner
    // itself serves every user and must be able to load any job.
    auto job = memory.get_cron_job(/*user_id=*/-1, job_id);
    if (!job) return {false, "No job with id " + std::to_string(job_id)};

    // Not a second copy beside a running one (7.32.1): it used to set the
    // flag regardless, run in parallel — two newsletter runs, two sends — and
    // clear the flag when either finished.
    if (!memory.claim_cron_job(job_id))
        return {false, "Job #" + std::to_string(job_id) + " is already running; it was not "
                       "started again. Wait for it to finish (list_jobs shows its last run)."};
    // Out of band: a one-shot run here is done only if it succeeds, and a
    // failure does not count against its scheduled attempts (7.32.2).
    return execute_and_record(*job, tools, memory, defaults, workspace_dir,
                              find_agent, find_permissions, /*scheduled=*/false);
}

} // namespace funes::cron
