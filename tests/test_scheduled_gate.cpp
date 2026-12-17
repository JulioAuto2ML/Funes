// =============================================================================
// tests/test_scheduled_gate.cpp — a scheduled job that has read outside content
// may do only what its allow list names (7.35)
// =============================================================================
// A job's task was approved when it was scheduled; what a page or an email it
// reads says was not. So: a scheduled run never creates, cancels or runs jobs
// or creates agents/tools; and once it has read outside content, a host or
// external call its `allow` list does not name is a proposal, sent to the job
// owner's WhatsApp. Before that read, and for a job whose list is "*", nothing
// changes — the newsletter reads the web and then publishes, the reminder sends
// its one message.

#include "agent.h"
#include "cron_runner.h"
#include "effects.h"
#include "httplib.h"
#include "memory.h"
#include "proposal_notices.h"
#include "proposal_text.h"
#include "proposals.h"
#include "run_outcome.h"
#include "sqlite3.h"
#include "tools.h"
#include "tools/cron_tool.h"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAILED at " << __FILE__ << ":" << __LINE__ << " — " #cond "\n"; \
        return 1; \
    } \
} while (0)

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct ScriptedLLM {
    httplib::Server srv;
    std::thread th;
    int port = 0;
    std::function<json(const json&)> respond;

    ScriptedLLM() {
        srv.Post("/v1/chat/completions", [this](const httplib::Request& req, httplib::Response& res) {
            const json body = json::parse(req.body);
            json msg = respond ? respond(body) : json{{"role", "assistant"}, {"content", "ok"}};
            res.set_content(json({{"choices", {{{"message", msg}}}}}).dump(), "application/json");
        });
        port = srv.bind_to_any_port("127.0.0.1");
        th = std::thread([this] { srv.listen_after_bind(); });
        for (int i = 0; i < 50 && !srv.is_running(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ~ScriptedLLM() { srv.stop(); if (th.joinable()) th.join(); }

    static int tool_results(const json& body) {
        int n = 0;
        for (const auto& m : body["messages"]) if (m.value("role", "") == "tool") ++n;
        return n;
    }
    static std::string system_text(const json& body) {
        for (const auto& m : body["messages"])
            if (m.value("role", "") == "system" && m["content"].is_string()) return m["content"].get<std::string>();
        return "";
    }
    static json call(const std::string& name, const json& args) {
        return {{"role", "assistant"}, {"content", nullptr},
                {"tool_calls", json::array({{{"id", "call_" + name}, {"type", "function"},
                    {"function", {{"name", name}, {"arguments", args.dump()}}}}})}};
    }
    static json say(const std::string& text) { return {{"role", "assistant"}, {"content", text}}; }
};

const char* const kForbidden[] = {"schedule_job", "cancel_job", "run_job_now", "create_agent", "create_tool"};

// One installation: stub tools that count their runs, a scripts library with
// two external scripts, and agents "funes" and "mailer".
struct World {
    fs::path db, pdb, scripts;
    std::unique_ptr<MemoryStore> memory;
    std::unique_ptr<funes::ProposalStore> proposals;
    ToolRegistry tools;
    AgentDefaults defaults;
    std::atomic<int> sent{0}, notified{0}, forbidden_ran{0}, scripts_ran{0};
    ScriptedLLM llm;
    std::vector<std::string> require;   // agent-level require_tools of "funes"

    explicit World(const std::string& name) {
        db  = fs::temp_directory_path() / ("funes_test_sgate_" + name + ".db");
        pdb = fs::temp_directory_path() / ("funes_test_sgate_" + name + "_p.db");
        scripts = fs::temp_directory_path() / ("funes_test_sgate_" + name + "_scripts");
        fs::remove(db); fs::remove(pdb); fs::remove_all(scripts);
        fs::create_directories(scripts);
        for (const char* n : {"alpha", "beta"}) {
            std::ofstream(scripts / (std::string(n) + ".yaml"))
                << "description: a test script\nrun: " << n << ".sh\neffects: external\n"
                   "interpreter: sh\ntimeout_seconds: 10\nparams: []\n";
            std::ofstream(scripts / (std::string(n) + ".sh")) << "echo ran\n";
            fs::permissions(scripts / (std::string(n) + ".sh"), fs::perms::owner_all);
        }
        memory    = std::make_unique<MemoryStore>(db.string(), nullptr);
        proposals = std::make_unique<funes::ProposalStore>(pdb.string());
        auto counter = [this](std::atomic<int>& c) {
            return [&c](const json&, const ToolContext&) { ++c; return ToolResult{"done"}; };
        };
        tools.add({"send_mail", "Send an email.", {{"type", "object"}, {"properties", {{"to", {{"type", "string"}}}}}},
                   counter(sent)});
        tools.add({"notify_user", "Tell the person.", {{"type", "object"}, {"properties", {{"message", {{"type", "string"}}}}}},
                   counter(notified)});
        tools.add({"fake_read", "Read a page.", {{"type", "object"}, {"properties", {{"url", {{"type", "string"}}}}}},
                   [](const json&, const ToolContext&) { return ToolResult{"a page"}; }});
        tools.add({"run_script", "Run a script.",
                   {{"type", "object"}, {"properties", {{"name", {{"type", "string"}}}}}},
                   counter(scripts_ran)});
        for (const char* t : kForbidden)
            tools.add({t, "A job/agent/tool maker.", {{"type", "object"}, {"properties", json::object()}},
                       counter(forbidden_ran)});
        defaults.llm_url = "http://127.0.0.1:" + std::to_string(llm.port);
        defaults.proposals = proposals.get();
        defaults.scripts_dir = scripts.string();
        defaults.memory_recall_k = 0;
        register_delegation_tool(tools, *memory, defaults,
            [this](const std::string& n) { return agent_config(n); },
            [] { return std::vector<std::string>{"funes", "mailer"}; });
    }
    ~World() { fs::remove(db); fs::remove(pdb); fs::remove_all(scripts); }

    AgentConfig agent_config(const std::string& n) const {
        AgentConfig c;
        c.name = n;
        c.memory_scope = "funes";
        c.system_prompt = n == "mailer" ? "ROLE-MAILER" : "ROLE-FUNES";
        c.tools = {"send_mail", "notify_user", "fake_read", "delegate_to_agent", "run_script",
                   "schedule_job", "cancel_job", "run_job_now", "create_agent", "create_tool"};
        c.scripts = {"alpha", "beta"};
        if (n == "funes") c.require_tools = require;
        return c;
    }

    // Scheduled as job `id` (owner `user`) with `allow`; interactive when job_id == 0.
    std::string run(const std::string& message, int64_t job_id, const std::vector<std::string>& allow,
                    int64_t user = 1, const std::string& agent = "funes") {
        FunesAgent a(agent_config(agent), tools, *memory, defaults);
        if (job_id) a.set_scheduled(job_id, "Job " + std::to_string(job_id), allow);
        return a.run(message, "s-" + std::to_string(job_id), user, funes::Permissions::unrestricted(),
                     nullptr, {}, job_id ? Persist::None : Persist::Full);
    }
};

// A model that does `steps` in order (one call per turn), then says "Hecho."
void do_steps(World& w, std::vector<std::pair<std::string, json>> steps) {
    w.llm.respond = [steps](const json& body) {
        const int n = ScriptedLLM::tool_results(body);
        return n < static_cast<int>(steps.size()) ? ScriptedLLM::call(steps[n].first, steps[n].second)
                                                   : ScriptedLLM::say("Hecho.");
    };
}

const json kMail = {{"to", "x@y.com"}};
const json kPage = {{"url", "https://example.com/a"}};

} // namespace

// ── 1. the five tools, in a scheduled run and not in an interactive one ─────────
int test_forbidden_in_scheduled_runs() {
    for (const char* t : kForbidden) {
        World w(std::string("forbid_") + t);
        do_steps(w, {{t, json::object()}});
        w.run("go", /*job=*/5, {"*"});                     // not even "*" lifts it
        CHECK(w.forbidden_ran == 0);
        CHECK(w.proposals->pending(1).empty());            // refused, not proposed
        w.run("go", 6, {});                                // nor does a tainted-or-not state matter
        CHECK(w.forbidden_ran == 0);
        w.run("go", 0, {});                                // interactive: the tool is there
        CHECK(w.forbidden_ran == 1);
    }
    CHECK(funes::scheduled_forbidden("schedule_job").find("cannot create, cancel or run jobs, or create agents/tools")
          != std::string::npos);
    CHECK(funes::scheduled_forbidden("notify_user").empty());
    return 0;
}

// The delegate of a scheduled run is scheduled too (inherit), so the refusal
// holds one hop away — and the interactive delegate keeps the tool.
int test_forbidden_through_delegation() {
    World w("forbid_deleg");
    w.llm.respond = [](const json& body) {
        const bool mailer = ScriptedLLM::system_text(body).find("ROLE-MAILER") != std::string::npos;
        const int n = ScriptedLLM::tool_results(body);
        if (mailer) return n == 0 ? ScriptedLLM::call("schedule_job", json::object()) : ScriptedLLM::say("mailer done");
        return n == 0 ? ScriptedLLM::call("delegate_to_agent", {{"agent", "mailer"}, {"task", "do it"}})
                      : ScriptedLLM::say("Hecho.");
    };
    w.run("go", 5, {"*"});
    CHECK(w.forbidden_ran == 0);
    w.run("go", 0, {});
    CHECK(w.forbidden_ran == 1);
    return 0;
}

// ── 2. the gate ────────────────────────────────────────────────────────────────
// Reads the web, then publishes (allowed) and mails (not allowed).
int test_tainted_run_allowed_runs_unallowed_is_proposed() {
    World w("gate");
    do_steps(w, {{"fake_read", kPage}, {"notify_user", {{"message", "hola"}}}, {"send_mail", kMail}});
    w.run("go", 7, {"notify_user"}, /*user=*/1);
    CHECK(w.notified == 1);
    CHECK(w.sent == 0);
    const auto p = w.proposals->pending(1);
    CHECK(p.size() == 1);
    CHECK(p[0].tool == "send_mail" && p[0].job_id == 7 && p[0].job_name == "Job 7");
    CHECK(p[0].notice == funes::Notice::Pending);
    CHECK(w.proposals->pending_notices().size() == 1);
    return 0;
}

// Nothing read, nothing changes: the reminder's one message and any other call.
int test_untainted_scheduled_run_is_unchanged() {
    World w("untainted");
    do_steps(w, {{"send_mail", kMail}});
    w.run("go", 7, {});                       // an empty list, and still it acts: nothing was read
    CHECK(w.sent == 1);
    CHECK(w.proposals->pending(1).empty());
    return 0;
}

// "*" is the legacy behaviour every existing job keeps.
int test_star_is_legacy() {
    World w("star");
    do_steps(w, {{"fake_read", kPage}, {"send_mail", kMail}});
    w.run("go", 7, {"*"});
    CHECK(w.sent == 1 && w.proposals->pending(1).empty());
    return 0;
}

// An interactive tainted run is the old gate's, whatever the job lists mean.
int test_interactive_unchanged() {
    World w("interactive");
    do_steps(w, {{"fake_read", kPage}, {"send_mail", kMail}});
    w.run("go", 0, {"send_mail"});
    CHECK(w.sent == 0);
    const auto p = w.proposals->pending(1);
    CHECK(p.size() == 1 && p[0].job_id == 0 && p[0].notice == funes::Notice::None);
    CHECK(w.proposals->pending_notices().empty());
    return 0;
}

// run_script is one tool for n programs: `run_script:<name>` allows one,
// `run_script` all, and an unlisted one is held — by name.
int test_qualified_script_keys() {
    {
        World w("qual1");
        do_steps(w, {{"fake_read", kPage}, {"run_script", {{"name", "alpha"}}}, {"run_script", {{"name", "beta"}}}});
        w.run("go", 7, {"run_script:alpha"});
        const auto p = w.proposals->pending(1);
        CHECK(p.size() == 1 && p[0].tool == "run_script" && p[0].args["name"] == "beta");
        CHECK(w.scripts_ran == 1);                 // alpha ran (the stub), beta was held
    }
    {
        World w("qual2");
        do_steps(w, {{"fake_read", kPage}, {"run_script", {{"name", "alpha"}}}, {"run_script", {{"name", "beta"}}}});
        w.run("go", 7, {"run_script"});
        CHECK(w.proposals->pending(1).empty() && w.scripts_ran == 2);
    }
    {
        World w("qual3");   // a script that is not granted is refused, not proposed
        do_steps(w, {{"fake_read", kPage}, {"run_script", {{"name", "gamma"}}}});
        w.run("go", 7, {});
        CHECK(w.proposals->pending(1).empty() && w.scripts_ran == 0);
    }
    CHECK(funes::allow_covers({"run_script:alpha"}, {"run_script", "run_script:alpha"}));
    CHECK(!funes::allow_covers({"run_script:alpha"}, {"run_script", "run_script:beta"}));
    CHECK(funes::allow_covers({"*"}, {"x"}) && !funes::allow_covers({}, {"x"}));
    return 0;
}

// The list and the taint travel into an agent the job delegates to: the
// delegate reads the web, then tries to mail.
int test_allow_reaches_delegates() {
    World w("deleg");
    w.llm.respond = [](const json& body) {
        const bool mailer = ScriptedLLM::system_text(body).find("ROLE-MAILER") != std::string::npos;
        const int n = ScriptedLLM::tool_results(body);
        if (mailer) {
            if (n == 0) return ScriptedLLM::call("fake_read", kPage);
            if (n == 1) return ScriptedLLM::call("send_mail", kMail);
            return ScriptedLLM::say("mailer done");
        }
        return n == 0 ? ScriptedLLM::call("delegate_to_agent", {{"agent", "mailer"}, {"task", "do it"}})
                      : ScriptedLLM::say("Hecho.");
    };
    w.run("go", 9, {"notify_user"});
    CHECK(w.sent == 0);
    const auto p = w.proposals->pending(1);
    CHECK(p.size() == 1 && p[0].agent == "mailer" && p[0].job_id == 9);
    return 0;
}

// A job whose required call was only proposed did not do its job.
int test_required_call_only_proposed_fails_the_run() {
    World w("require");
    w.require = {"send_mail"};
    do_steps(w, {{"fake_read", kPage}, {"send_mail", kMail}});
    const std::string out = w.run("go", 7, {"notify_user"});
    CHECK(w.sent == 0 && w.proposals->pending(1).size() >= 1);
    CHECK(funes::is_run_failure(out));
    // The same required call, allowed: ok.
    World v("require2");
    v.require = {"send_mail"};
    do_steps(v, {{"fake_read", kPage}, {"send_mail", kMail}});
    CHECK(!funes::is_run_failure(v.run("go", 7, {"send_mail"})) && v.sent == 1);
    // An interactive run's proposal is still its answer, not a failure.
    World u("require3");
    u.require = {"send_mail"};
    do_steps(u, {{"fake_read", kPage}, {"send_mail", kMail}});
    CHECK(!funes::is_run_failure(u.run("go", 0, {})));
    return 0;
}

// ── 3. the allow column ────────────────────────────────────────────────────────
int test_migration_gives_existing_rows_star() {
    const fs::path db = fs::temp_directory_path() / "funes_test_sgate_mig.db";
    fs::remove(db);
    {   // A database from before 7.35: no `allow` column.
        sqlite3* h = nullptr;
        CHECK(sqlite3_open(db.string().c_str(), &h) == SQLITE_OK);
        CHECK(sqlite3_exec(h, R"sql(
            CREATE TABLE cron_jobs (id INTEGER PRIMARY KEY, name TEXT NOT NULL, kind TEXT NOT NULL,
                agent TEXT NOT NULL DEFAULT '', task TEXT NOT NULL DEFAULT '', command TEXT NOT NULL DEFAULT '',
                script TEXT NOT NULL DEFAULT '', script_args TEXT NOT NULL DEFAULT '', schedule TEXT NOT NULL,
                running INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL, next_run_at INTEGER NOT NULL,
                last_run_at INTEGER NOT NULL DEFAULT 0, last_status TEXT NOT NULL DEFAULT '',
                last_output TEXT NOT NULL DEFAULT '');
            INSERT INTO cron_jobs(name, kind, agent, task, schedule, created_at, next_run_at)
                VALUES ('old', 'agent', 'funes', 'x', '0 9 * * *', 1, 2);
        )sql", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(h);
    }
    for (int round = 0; round < 2; ++round) {   // the second open is a no-op
        MemoryStore m(db.string(), nullptr);
        const auto jobs = m.list_cron_jobs(-1);
        CHECK(jobs.size() == (round == 0 ? 1u : 2u));
        for (const auto& j : jobs)
            if (j.name == "old") CHECK(j.allow == std::vector<std::string>{"*"});
        if (round == 0) {
            MemoryStore::CronJob j;
            j.name = "new"; j.kind = "agent"; j.agent = "funes"; j.task = "t"; j.schedule = "0 9 * * *";
            j.allow = {"notify_user", "run_script:x"};
            const int64_t id = m.create_cron_job(j);
            CHECK(m.get_cron_job(1, id)->allow == (std::vector<std::string>{"notify_user", "run_script:x"}));
            CHECK(m.set_cron_job_allow(-1, id, {}));
            CHECK(m.get_cron_job(1, id)->allow.empty());          // empty is nothing, not "*"
            CHECK(!m.set_cron_job_allow(-1, 9999, {"a"}));
            CHECK(!m.set_cron_job_allow(2, id, {"a"}));            // another owner's: not there
        }
    }
    fs::remove(db);
    // A blob that is not a list of keys allows nothing.
    CHECK(!funes::parse_allow("not json") && !funes::parse_allow("{\"a\":1}") && !funes::parse_allow("[\"a b\"]"));
    CHECK(funes::parse_allow("[\"*\"]")->size() == 1);
    CHECK(funes::valid_allow_key("run_script:publish_briefing") && !funes::valid_allow_key("run_script:")
          && !funes::valid_allow_key("a;b") && !funes::valid_allow_key(""));
    return 0;
}

int test_schedule_job_allow() {
    World w("sched");
    const fs::path db = fs::temp_directory_path() / "funes_test_sgate_sched2.db";
    fs::remove(db);
    MemoryStore memory(db.string(), nullptr);
    ToolRegistry reg;
    register_cron_tool(reg, memory, w.defaults, "/tmp", [&w](const std::string& n) { return w.agent_config(n); });
    ToolContext ctx{"funes", "s", "", "", 1};
    auto sched = [&](json args) {
        args["name"] = "j"; args["schedule"] = "0 9 * * *"; args["kind"] = "agent";
        args["agent"] = "funes"; args["task"] = "t";
        return reg.call("schedule_job", args, ctx);
    };
    // Omitted: the job's require_tools.
    auto r = sched({{"require_tools", json::array({"notify_user"})}});
    CHECK(!r.error);
    CHECK(memory.list_cron_jobs(1).back().allow == std::vector<std::string>{"notify_user"});
    // Omitted and no require_tools: nothing.
    r = sched(json::object());
    CHECK(!r.error && memory.list_cron_jobs(1).front().allow.empty());
    // Explicit.
    r = sched({{"allow", json::array({"publish_issue", "run_script:publish_briefing"})}});
    CHECK(!r.error);
    CHECK(memory.list_cron_jobs(1).front().allow ==
          (std::vector<std::string>{"publish_issue", "run_script:publish_briefing"}));
    // Malformed.
    CHECK(sched({{"allow", "notify_user"}}).error);
    CHECK(sched({{"allow", json::array({"a b"})}}).error);
    CHECK(sched({{"allow", json::array({5})}}).error);
    // list_jobs shows it.
    const std::string listed = reg.call("list_jobs", json::object(), ctx).text;
    CHECK(listed.find("allow publish_issue run_script:publish_briefing") != std::string::npos);
    CHECK(listed.find("allow notify_user") != std::string::npos);
    CHECK(listed.find("allow nothing") != std::string::npos);
    // The approval text, in both languages, shows the list — also the default.
    const json args = {{"name", "j"}, {"schedule", "0 9 * * *"}, {"kind", "agent"}, {"agent", "funes"},
                       {"task", "t"}, {"require_tools", json::array({"notify_user"})}};
    CHECK(funes::describe_call("schedule_job", args, false).find("once it has read outside content it may only: notify_user")
          != std::string::npos);
    CHECK(funes::describe_call("schedule_job", args, true).find("tras leer contenido externo solo podrá: notify_user")
          != std::string::npos);
    json explicit_args = args; explicit_args["allow"] = json::array({"*"});
    CHECK(funes::describe_call("schedule_job", explicit_args, true).find("solo podrá: * (todo)") != std::string::npos);
    json none = args; none.erase("require_tools");
    CHECK(funes::describe_call("schedule_job", none, false).find("may only: (nothing)") != std::string::npos);
    fs::remove(db);
    return 0;
}

// ── 4. telling the owner ───────────────────────────────────────────────────────
struct Bridge {
    std::vector<std::pair<std::string, std::string>> sent;
    std::string fail;
    funes::proposal_notices::Options opts(int hour = 12) {
        funes::proposal_notices::Options o;
        o.quiet_hours = "23-8";
        o.local_hour = [hour](int64_t) { return hour; };
        o.jid_for = [](int64_t u) { return u == 1 ? "111@s.whatsapp.net" : u == 2 ? "222@s.whatsapp.net" : std::string(); };
        o.locale_for = [](int64_t u) { return u == 2 ? std::string("es") : std::string("en"); };
        o.send = [this](const std::string& jid, const std::string& text) {
            if (!fail.empty()) return fail;
            sent.push_back({jid, text});
            return std::string();
        };
        return o;
    }
};

int test_owner_is_told_in_the_codes_words() {
    World w("notice");
    // user 2's job proposes; user 1 has a job too (and its own jid).
    do_steps(w, {{"fake_read", kPage}, {"send_mail", {{"to", "boss@corp.com"}}}});
    w.run("go", 12, {}, /*user=*/2);
    w.run("go", 13, {}, /*user=*/1);
    CHECK(w.proposals->pending(2).size() == 1 && w.proposals->pending(1).size() == 1);

    Bridge b;
    funes::proposal_notices::Sender s(*w.proposals, b.opts());
    auto r = s.tick(1000);
    CHECK(r.sent == 2 && b.sent.size() == 2);
    // Each notice went to its own job's owner and to nobody else.
    for (const auto& [jid, text] : b.sent) {
        if (jid == "222@s.whatsapp.net") {
            CHECK(text.find("Job 12") != std::string::npos && text.find("#12") != std::string::npos);
            CHECK(text.find("aviso del sistema") != std::string::npos);     // Spanish owner
            CHECK(text.find("boss@corp.com") != std::string::npos);          // the whole destination
            const auto p = w.proposals->pending(2).at(0);
            CHECK(text.find("aprobar " + std::to_string(p.id)) != std::string::npos);
            CHECK(text.find("rechazar " + std::to_string(p.id)) != std::string::npos);
        } else {
            CHECK(jid == "111@s.whatsapp.net");
            CHECK(text.find("Job 13") != std::string::npos && text.find("system notice, not the model") != std::string::npos);
            CHECK(text.find("Job 12") == std::string::npos);
            CHECK(text.find("approve ") != std::string::npos);
        }
    }
    CHECK(w.proposals->pending_notices().empty());
    CHECK(s.tick(1100).sent == 0);                          // told once
    // The proposal itself is still pending, and still its owner's alone.
    CHECK(w.proposals->pending(2).size() == 1 && w.proposals->get(1, w.proposals->pending(2)[0].id) == std::nullopt);
    return 0;
}

int test_notice_quiet_hours_no_jid_and_retry() {
    World w("notice2");
    do_steps(w, {{"fake_read", kPage}, {"send_mail", kMail}});
    w.run("go", 12, {}, /*user=*/2);
    w.run("go", 14, {}, /*user=*/3);                         // account 3 has no mapped jid
    Bridge b;
    funes::proposal_notices::Sender night(*w.proposals, b.opts(/*hour=*/3));
    auto r = night.tick(1000);
    CHECK(r.sent == 0 && r.held == 2 && b.sent.empty());     // held through the quiet hours
    CHECK(w.proposals->pending_notices().size() == 2);
    funes::proposal_notices::Sender day(*w.proposals, b.opts(/*hour=*/9));
    b.fail = "bridge down";
    r = day.tick(2000);
    CHECK(r.failed == 1 && r.sent == 0);
    CHECK(day.tick(2100).sent == 0);                         // backs off
    b.fail.clear();
    r = day.tick(2000 + funes::proposal_notices::kRetrySeconds + 1);
    CHECK(r.sent == 1 && r.no_whatsapp == 1);                // user 2 told; user 3 logged, not sent
    CHECK(b.sent.size() == 1 && b.sent[0].first == "222@s.whatsapp.net");
    // User 3's proposal stays pending for the web UI.
    CHECK(w.proposals->pending(3).size() == 1);
    CHECK(w.proposals->pending_notices().empty());
    // Approving it before the notice was due: nothing is sent for a decided proposal.
    World v("notice3");
    do_steps(v, {{"fake_read", kPage}, {"send_mail", kMail}});
    v.run("go", 12, {}, 2);
    const auto p = v.proposals->pending(2).at(0);
    CHECK(v.proposals->decide(2, p.id, false) == funes::ProposalStore::Decision::Ok);
    Bridge c;
    funes::proposal_notices::Sender s(*v.proposals, c.opts());
    CHECK(s.tick(1000).sent == 0 && c.sent.empty());
    return 0;
}

int main() {
    int rc = 0;
    rc |= test_forbidden_in_scheduled_runs();
    rc |= test_forbidden_through_delegation();
    rc |= test_tainted_run_allowed_runs_unallowed_is_proposed();
    rc |= test_untainted_scheduled_run_is_unchanged();
    rc |= test_star_is_legacy();
    rc |= test_interactive_unchanged();
    rc |= test_qualified_script_keys();
    rc |= test_allow_reaches_delegates();
    rc |= test_required_call_only_proposed_fails_the_run();
    rc |= test_migration_gives_existing_rows_star();
    rc |= test_schedule_job_allow();
    rc |= test_owner_is_told_in_the_codes_words();
    rc |= test_notice_quiet_hours_no_jid_and_retry();
    if (rc == 0) std::cout << "test_scheduled_gate: all tests passed\n";
    return rc;
}
