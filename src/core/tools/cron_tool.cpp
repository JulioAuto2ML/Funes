// =============================================================================
// src/core/tools/cron_tool.cpp — schedule_job / list_jobs / cancel_job / run_job_now
// =============================================================================

#include "cron_tool.h"
#include "../agent.h"
#include "../cron_runner.h"
#include "../cron_schedule.h"
#include "../effects.h"
#include "../funes_config.h"
#include "../text_utils.h"
#include <algorithm>
#include <cctype>
#include <iostream>
#include <ctime>
#include <sstream>

namespace {

std::string format_epoch(int64_t t) {
    if (t <= 0) return "never";
    std::time_t tt = static_cast<std::time_t>(t);
    struct tm lt;
    localtime_r(&tt, &lt);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &lt);
    return buf;
}

ToolResult schedule_job_handler(MemoryStore& memory,
                                const std::function<AgentConfig(const std::string&)>& find_agent,
                                const json& args, const ToolContext& ctx) {
    if (!args.contains("name") || !args["name"].is_string() || args["name"].get<std::string>().empty())
        return {"Missing 'name' argument", true};
    if (!args.contains("schedule") || !args["schedule"].is_string()
        || args["schedule"].get<std::string>().empty())
        return {"Missing 'schedule' argument", true};
    if (!args.contains("kind") || !args["kind"].is_string())
        return {"Missing 'kind' argument (must be 'agent', 'script' or 'shell')", true};

    const std::string name     = args["name"].get<std::string>();
    const std::string schedule = args["schedule"].get<std::string>();
    const std::string kind     = args["kind"].get<std::string>();
    if (kind != "agent" && kind != "script" && kind != "shell")
        return {"'kind' must be 'agent', 'script' or 'shell', got '" + kind + "'", true};

    funes::cron::CronExpr expr;
    try {
        expr = funes::cron::parse_cron_expr(schedule);
    } catch (const std::exception& e) {
        return {std::string("Bad schedule: ") + e.what(), true};
    }

    MemoryStore::CronJob job;
    job.name     = name;
    job.kind     = kind;
    job.schedule = schedule;
    // The job belongs to whoever scheduled it, and the runner will adopt this
    // identity when it fires (see cron_runner.cpp) — otherwise a scheduled
    // agent's remember() calls would land in nobody's memory pool.
    job.user_id  = ctx.user_id;

    if (kind == "agent") {
        const std::string agent = args.value("agent", "");
        const std::string task  = args.value("task", "");
        if (agent.empty()) return {"kind='agent' requires 'agent'", true};
        if (task.empty())  return {"kind='agent' requires 'task'", true};
        const AgentConfig target = find_agent(agent);
        if (target.name.empty())
            return {"Unknown agent '" + agent + "'", true};
        job.agent = agent;
        job.task  = task;
        // What "done" means for this job: tools the run must call. Checked
        // against the agent now — a contract it can never meet would fail every
        // firing, which is the problem this exists to report, not to cause.
        if (args.contains("require_tools")) {
            const json& req = args["require_tools"];
            if (!req.is_array())
                return {"'require_tools' must be an array of tool names, e.g. [\"notify_user\"]", true};
            for (const auto& t : req) {
                if (!t.is_string() || t.get<std::string>().empty())
                    return {"'require_tools' must be an array of tool names", true};
                const std::string name = t.get<std::string>();
                if (!target.tools.empty() &&
                    std::find(target.tools.begin(), target.tools.end(), name) == target.tools.end())
                    return {"Agent '" + agent + "' does not have the tool '" + name +
                            "', so a job requiring it could never succeed.", true};
                job.require_tools.push_back(name);
            }
        }
        // 7.35: what the job may do once its run has read outside content (the
        // gate in FunesAgent::dispatch_tool). Omitted, it is the job's
        // require_tools — what it exists to do and nothing else, so a reminder
        // that only sends one message may send only that. An empty list is
        // allowed and means nothing; "*" is everything, which the approval text
        // shows whole.
        if (args.contains("allow")) {
            const json& al = args["allow"];
            if (!al.is_array())
                return {"'allow' must be an array of call keys, e.g. [\"notify_user\"] or "
                        "[\"run_script:publish_briefing\"]", true};
            job.allow.clear();
            for (const auto& k : al) {
                if (!k.is_string() || !funes::valid_allow_key(k.get<std::string>()))
                    return {"'allow' entries are tool names, 'run_script:<script>' or '*', "
                            "got " + k.dump(), true};
                if (std::find(job.allow.begin(), job.allow.end(), k.get<std::string>()) == job.allow.end())
                    job.allow.push_back(k.get<std::string>());
            }
        } else {
            job.allow = job.require_tools;
        }
    } else if (kind == "script") {
        const std::string script = args.value("script", "");
        if (script.empty()) return {"kind='script' requires 'script' (a name from list_scripts)", true};
        // Scheduled or not, a script runs only where it was granted. Checked
        // here against the scheduling agent's own grant so the refusal happens
        // while somebody is reading, and re-checked when the job fires
        // (cron_runner.cpp) so revoking the grant also stops the timer.
        if (std::find(ctx.scripts.begin(), ctx.scripts.end(), script) == ctx.scripts.end())
            return {"Script '" + script + "' is not available to this agent, so it cannot "
                    "be scheduled either. Call list_scripts to see what is.", true};
        // Arguments are validated now, against the manifest, rather than at
        // 3am on the first firing: a job whose arguments were never going to
        // work should fail while the person who wrote them is still here.
        const json script_args = args.contains("arguments") && args["arguments"].is_object()
            ? args["arguments"] : json::object();
        job.agent       = ctx.agent;   // whose grant authorized it
        job.script      = script;
        job.script_args = script_args.dump();
    } else {
        const std::string command = args.value("command", "");
        if (command.empty()) return {"kind='shell' requires 'command'", true};
        // A shell job *is* execute_shell, deferred. It has to clear the same
        // two gates: the operator's server-wide switch, and the caller's own
        // permission to run a shell. Without the second, an account that was
        // denied execute_shell (the default for every member — it is
        // privileged in permissions.cpp) could schedule the same command for
        // 03:00 and have it run with the process's privileges anyway. The
        // owner's permission is re-resolved at fire time too (cron_runner.cpp),
        // so revoking it stops a job already on the calendar.
        if (!funes::shell_allowed())
            return {"Shell execution is disabled. Set FUNES_ALLOW_SHELL=1 to enable scheduled "
                    "shell jobs — they then run with the Funes process's own permissions.", true};
        if (!ctx.permissions.allows_tool("execute_shell"))
            return {"This account is not permitted to use execute_shell, so it cannot "
                    "schedule a shell job either. Use kind='script' with one of the scripts "
                    "this agent is granted (list_scripts), or ask an administrator.", true};
        job.command = command;
    }

    if (args.contains("once")) {
        if (!args["once"].is_boolean())
            return {"'once' is true or false", true};
        job.once = args["once"].get<bool>();
    }
    job.next_run_at = static_cast<int64_t>(funes::cron::next_run_after(expr, time(nullptr)));
    int64_t id = memory.create_cron_job(job);

    return {"Scheduled job #" + std::to_string(id) + " '" + name + "' (" + kind +
            "), schedule '" + schedule + "', " + (job.once ? "runs once, at " : "next run ") +
            format_epoch(job.next_run_at)};
}

// One line per job, small enough to stay out of the result store (7.27.1).
// On 2026-12-10 nine jobs came to over 2 KB — one failed newsletter's output
// alone was 1.6 KB — so funes got a preview, paged it with read_result, and
// answered "job #11, 'Recordatorio Relvar 20hs'": the job is #1, "Daily
// Reminder". A list the model reads whole is one it does not fill in. The
// task's head is there because a name like "Daily Reminder" does not say
// what it reminds of; a last run's output only when it did not go well.
std::string job_line_text(const std::string& s, size_t max_bytes) {
    std::string out;
    for (char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    if (out.size() > max_bytes) {
        funes::truncate_utf8_safe(out, max_bytes);
        out += "…";
    }
    return out;
}

ToolResult list_jobs_handler(MemoryStore& memory, const json&, const ToolContext& ctx) {
    auto jobs = memory.list_cron_jobs(ctx.user_id);
    if (jobs.empty()) return {"No scheduled jobs."};

    std::vector<std::string> heads;
    size_t fixed = 0;
    for (const auto& j : jobs) {
        std::ostringstream out;
        out << "#" << j.id << " '" << j.name << "' (" << j.kind;
        if (j.kind == "agent") out << " " << j.agent;
        out << ") '" << j.schedule << "'";
        if (!j.require_tools.empty()) {
            out << ", requires";
            for (const auto& t : j.require_tools) out << " " << t;
        }
        // 7.35: what it may do after reading outside content ("*" = anything).
        if (j.kind == "agent") {
            out << ", allow";
            if (j.allow.empty()) out << " nothing";
            for (const auto& t : j.allow) out << " " << t;
        }
        if (j.kind == "script") out << ", script=" << j.script
                                    << (j.script_args == "{}" ? "" : " " + j.script_args);
        if (j.once) out << (j.done_at ? ", once, done " + format_epoch(j.done_at) : ", once");
        if (j.running) out << ", running now";
        if (!j.done_at) out << "; next " << format_epoch(j.next_run_at);
        out << "; last " << format_epoch(j.last_run_at);
        if (!j.last_status.empty()) {
            out << " (" << j.last_status << ")";
            if (j.last_status != "ok" && !j.last_output.empty())
                out << ": " << job_line_text(j.last_output, 80);
        }
        heads.push_back(out.str());
        fixed += heads.back().size() + 12;   // "; task: " + "…" + newline
    }
    // What is left under the result store's limit goes to the tasks' heads,
    // shared evenly: 150 bytes says what a reminder is about ("…tomar tu
    // Relvar"), 40 still names most. Past that the list is long enough that
    // a stored preview is the honest outcome.
    const size_t budget = 1950;
    const size_t share = fixed >= budget ? 40
                       : std::clamp<size_t>((budget - fixed) / jobs.size(), 40, 150);

    std::string text;
    for (size_t k = 0; k < jobs.size(); ++k) {
        const auto& j = jobs[k];
        text += heads[k];
        const std::string& what = j.kind == "agent" ? j.task : j.command;
        if (!what.empty()) text += "; task: " + job_line_text(what, share);
        text += "\n";
    }
    return {text};
}

// Case-folded, blanks collapsed: "Daily-Research " is "daily-research".
std::string job_name_key(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += static_cast<char>(std::tolower(c));
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// The id and the job's name, both. On 2026-11-14 the operator was told to drop
// a reminder that had only ever been proposal #3, called cancel_job(3), and
// deleted job #3 — the Spanish newsletter. A number can come from anywhere in
// a conversation (a proposal, an issue item, a list position); the name has to
// be read from list_jobs. A mismatch does not say what the job is called, or
// the model would simply call again with that name.
ToolResult cancel_job_handler(MemoryStore& memory, const json& args, const ToolContext& ctx) {
    if (!args.contains("id") || !args["id"].is_number_integer())
        return {"Missing 'id' argument", true};
    if (!args.contains("name") || !args["name"].is_string() || args["name"].get<std::string>().empty())
        return {"Missing 'name': cancel_job takes the job's id and its exact name, both from "
                "list_jobs. Call list_jobs first.", true};
    const int64_t id = args["id"].get<int64_t>();
    const std::string name = args["name"].get<std::string>();
    const auto job = memory.get_cron_job(ctx.user_id, id);
    if (!job) return {"No job with id " + std::to_string(id) + ". Nothing was cancelled.", true};
    if (job_name_key(job->name) != job_name_key(name)) {
        std::cerr << "[cron] cancel_job refused: #" << id << " is not named '" << name.substr(0, 80) << "'\n";
        return {"Job #" + std::to_string(id) + " is not named '" + name + "'. Nothing was cancelled. "
                "Call list_jobs and find the job by its name; a number from a proposal (\"aprobar N\") "
                "or a list is not a job id. If no job has that name, there is nothing to cancel.", true};
    }
    if (!memory.delete_cron_job(ctx.user_id, id))
        return {"No job with id " + std::to_string(id) + ". Nothing was cancelled.", true};
    return {"Cancelled job #" + std::to_string(id) + " '" + job->name + "'"};
}

ToolResult run_job_now_handler(MemoryStore& memory, ToolRegistry& tools,
                               const AgentDefaults& defaults, const std::string& workspace_dir,
                               const std::function<AgentConfig(const std::string&)>& find_agent,
                               const json& args, const ToolContext& ctx) {
    if (!args.contains("id") || !args["id"].is_number_integer())
        return {"Missing 'id' argument", true};
    int64_t id = args["id"].get<int64_t>();

    // Ownership is checked before the job runs, not inside the runner: firing
    // someone else's job would execute their agent (or shell command) on
    // demand, which is a bigger hole than merely reading it.
    if (!memory.get_cron_job(ctx.user_id, id))
        return {"No job with id " + std::to_string(id), true};

    // The job's owner is the caller (checked above), so the caller's own
    // permissions are the right ones to run it under.
    auto [ok, output] = funes::cron::run_cron_job_now(
        memory, tools, defaults, workspace_dir, find_agent,
        [&ctx](int64_t) { return ctx.permissions; }, id);
    return {(ok ? "Job #" + std::to_string(id) + " ran successfully:\n" + output
                : "Job #" + std::to_string(id) + " failed:\n" + output),
            !ok};
}

} // namespace

void register_cron_tool(ToolRegistry& reg, MemoryStore& memory, const AgentDefaults& defaults,
                        const std::string& workspace_dir,
                        std::function<AgentConfig(const std::string&)> find_agent) {
    reg.add({
        "schedule_job",
        "Schedule a recurring job using a standard 5-field cron expression "
        "(minute hour day-of-month month day-of-week — e.g. '0 9 * * *' for 9am daily, "
        "'*/15 * * * *' for every 15 minutes). Three kinds: 'agent' runs a task through a "
        "named agent (for anything needing judgment or generation, like curating a "
        "newsletter); 'script' runs one of the scripts this agent is allowed to run "
        "(see list_scripts) with its declared arguments — prefer it over 'shell' for "
        "deterministic work, it needs no shell access; 'shell' runs a command directly, for "
        "deterministic scripts — requires FUNES_ALLOW_SHELL=1. Returns the job's id.",
        {
            {"type", "object"},
            {"properties", {
                {"name",     {{"type", "string"}, {"description", "A short label for the job"}}},
                {"schedule", {{"type", "string"},
                             {"description", "5-field cron expression, e.g. '0 9 * * *'"}}},
                {"kind",     {{"type", "string"}, {"enum", json::array({"agent", "script", "shell"})},
                             {"description", "'agent', 'script' or 'shell'"}}},
                {"agent",    {{"type", "string"},
                             {"description", "kind='agent': the target agent's name"}}},
                {"task",     {{"type", "string"},
                             {"description", "kind='agent': the task to give it, each run"}}},
                {"script",   {{"type", "string"},
                             {"description", "kind='script': the script's name, as list_scripts gives it"}}},
                {"arguments",{{"type", "object"},
                             {"description", "kind='script': the script's declared parameters, same as run_script"}}},
                {"command",  {{"type", "string"},
                             {"description", "kind='shell': the command to run, each run"}}},
                {"once",     {{"type", "boolean"},
                             {"description", "Run a single time, at the schedule's next match, then never "
                                             "again — for a reminder on a date. Without it, '0 9 23 12 *' "
                                             "repeats every 23 December."}}},
                {"allow",    {{"type", "array"}, {"items", {{"type", "string"}}},
                             {"description", "kind='agent': the calls the job may make AFTER its run has read "
                                             "outside content (a page, an email) — tool names or "
                                             "'run_script:<script>', e.g. [\"publish_issue\"]. Any other action "
                                             "that sends, publishes or changes something then waits for the "
                                             "owner's approval. Defaults to require_tools."}}},
                {"require_tools", {{"type", "array"}, {"items", {{"type", "string"}}},
                             {"description", "kind='agent': tools the run must call for it to count "
                                             "as done, e.g. [\"notify_user\"] for a reminder. A run "
                                             "that answers without them is recorded as failed."}}}
            }},
            {"required", json::array({"name", "schedule", "kind"})}
        },
        [&memory, find_agent](const json& args, const ToolContext& ctx) {
            return schedule_job_handler(memory, find_agent, args, ctx);
        }
    });

    reg.add({
        "list_jobs",
        "List every scheduled job: id, kind, schedule, next run time, and the "
        "status/output of its last run.",
        json(nullptr),
        [&memory](const json& args, const ToolContext& ctx) {
            return list_jobs_handler(memory, args, ctx);
        }
    });

    reg.add({
        "cancel_job",
        "Permanently remove a scheduled job. Takes its id AND its exact name, both read "
        "from list_jobs; a mismatch cancels nothing. A pending proposal is not a job.",
        {
            {"type", "object"},
            {"properties", {
                {"id",   {{"type", "integer"}, {"description", "The job's id, from list_jobs"}}},
                {"name", {{"type", "string"},  {"description", "The job's name, exactly as list_jobs shows it"}}}
            }},
            {"required", json::array({"id", "name"})}
        },
        [&memory](const json& args, const ToolContext& ctx) {
            return cancel_job_handler(memory, args, ctx);
        }
    });

    reg.add({
        "run_job_now",
        "Run a scheduled job immediately, out of band from its schedule, and record the "
        "outcome exactly as a normal firing would (see list_jobs). Useful for testing a "
        "job definition without waiting on its schedule. Blocks until the job finishes.",
        {
            {"type", "object"},
            {"properties", {{"id", {{"type", "integer"}}}}},
            {"required", json::array({"id"})}
        },
        [&reg, &memory, defaults, workspace_dir, find_agent](const json& args, const ToolContext& ctx) {
            return run_job_now_handler(memory, reg, defaults, workspace_dir, find_agent, args, ctx);
        }
    });
}
