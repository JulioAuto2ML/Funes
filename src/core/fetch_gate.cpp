// src/core/fetch_gate.cpp — see fetch_gate.h
#include "fetch_gate.h"
#include "funes_config.h"
#include "tools.h"
#include "tools/http_tool_runtime.h"
#include "tools/net_guard.h"
#include "sqlite3.h"
#include <algorithm>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace funes::fetch_gate {

Mode parse_mode(const std::string& value) {
    std::string v;
    for (const char c : value)
        if (!std::isspace(static_cast<unsigned char>(c))) v += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "off") return Mode::Off;
    if (v == "propose") return Mode::Propose;
    return Mode::Log;
}

Mode mode() { return parse_mode(funes::env("FUNES_FETCH_GATE", "log")); }

const char* mode_name(Mode m) {
    switch (m) {
        case Mode::Off:     return "off";
        case Mode::Log:     return "log";
        case Mode::Propose: return "propose";
    }
    return "log";
}

std::optional<std::string> url_of(const ToolRegistry& tools, const std::string& tool,
                                  const nlohmann::json& args) {
    if (tool == "web_fetch") {
        if (!args.is_object() || !args.contains("url") || !args["url"].is_string()) return std::nullopt;
        return args["url"].get<std::string>();
    }
    if (const ToolHandler* h = tools.handler(tool))
        if (const auto* t = h->target<funes::tools::HttpTemplateTool>())
            return t->url(args.is_object() ? args : nlohmann::json::object());
    return std::nullopt;
}

std::string refusal(const std::string& url) {
    funes::net::ParsedUrl parsed;
    if (!funes::net::parse_http_url(url, parsed))
        return "Invalid URL (only http:// and https:// are supported): " + url;
    const funes::net::HostCheck checked = funes::net::check_host(parsed.host);
    if (checked.is_private && !funes::net::local_fetch_allowed())
        return "Refusing to fetch private/loopback host '" + parsed.host +
               "' (set FUNES_ALLOW_LOCAL_FETCH=1 to allow)";
    return "";
}

namespace {

// A host from the URL, fit for a log line: nothing that could end the line or
// forge a field.
std::string safe_host(const std::string& host) {
    std::string out;
    for (const char c : host) {
        if (out.size() >= 100) break;
        const unsigned char u = static_cast<unsigned char>(c);
        out += (std::isalnum(u) || c == '.' || c == '-' || c == '_' || c == '[' || c == ']' || c == ':') ? c : '?';
    }
    return out.empty() ? "?" : out;
}

std::string safe_word(const std::string& s) {
    std::string out;
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        out += (std::isalnum(u) || c == '.' || c == '-' || c == '_' || c == ':') ? c : '?';
        if (out.size() >= 60) break;
    }
    return out.empty() ? "?" : out;
}

} // namespace

std::string journal_line(const Event& e, Mode m) {
    std::ostringstream o;
    o << "[fetch-gate] user=" << e.user_id << " agent=" << safe_word(e.agent) << " tool=" << safe_word(e.tool)
      << " class=" << e.cls.label() << " query=" << (e.cls.has_query ? 1 : 0) << " qlen=" << e.cls.query_len
      << " host=" << safe_host(e.cls.host) << " tainted_run=" << (e.tainted_run ? 1 : 0)
      << " scheduled=" << (e.scheduled ? 1 : 0) << " held=" << (e.held ? 1 : 0) << " mode=" << mode_name(m);
    return o.str();
}

// ── stats ─────────────────────────────────────────────────────────────────────

namespace {

struct Stmt {
    sqlite3_stmt* p = nullptr;
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &p, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("sqlite prepare failed: ") + sqlite3_errmsg(db));
    }
    ~Stmt() { sqlite3_finalize(p); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    void bind_text(int i, const std::string& s) {
        sqlite3_bind_text(p, i, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
    }
    void bind_int64(int i, int64_t v) { sqlite3_bind_int64(p, i, v); }
    bool step() {
        const int rc = sqlite3_step(p);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error("sqlite step failed: rc=" + std::to_string(rc));
    }
    std::string col_text(int i) {
        const unsigned char* t = sqlite3_column_text(p, i);
        return t ? reinterpret_cast<const char*>(t) : "";
    }
    int64_t col_int64(int i) { return sqlite3_column_int64(p, i); }
};

std::string day_of(int64_t t) {
    const time_t tt = static_cast<time_t>(t);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

} // namespace

Stats::Stats(const std::string& db_path) {
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        const std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        throw std::runtime_error("Cannot open fetch-gate database '" + db_path + "': " + msg);
    }
    char* err = nullptr;
    const char* sql = R"sql(
        PRAGMA journal_mode=WAL;
        PRAGMA busy_timeout=5000;
        CREATE TABLE IF NOT EXISTS fetch_gate_stats (
            day         TEXT NOT NULL,
            class       TEXT NOT NULL,
            tool        TEXT NOT NULL,
            has_query   INTEGER NOT NULL,
            tainted_run INTEGER NOT NULL,
            scheduled   INTEGER NOT NULL,
            held        INTEGER NOT NULL,
            n           INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (day, class, tool, has_query, tainted_run, scheduled, held)
        );
    )sql";
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err ? err : "unknown sqlite error";
        sqlite3_free(err);
        sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error("fetch-gate schema failed: " + msg);
    }
}

Stats::~Stats() {
    if (db_) sqlite3_close(db_);
}

int64_t Stats::now() const { return now_override_ ? now_override_ : static_cast<int64_t>(std::time(nullptr)); }

void Stats::record(const Event& e) {
    std::lock_guard<std::mutex> lock(mu_);
    Stmt s(db_, "INSERT INTO fetch_gate_stats (day, class, tool, has_query, tainted_run, scheduled, held, n) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, 1) "
                "ON CONFLICT(day, class, tool, has_query, tainted_run, scheduled, held) DO UPDATE SET n = n + 1");
    s.bind_text(1, day_of(now()));
    s.bind_text(2, e.cls.label());
    s.bind_text(3, e.tool);
    s.bind_int64(4, e.cls.has_query ? 1 : 0);
    s.bind_int64(5, e.tainted_run ? 1 : 0);
    s.bind_int64(6, e.scheduled ? 1 : 0);
    s.bind_int64(7, e.held ? 1 : 0);
    s.step();
}

std::vector<Stats::Row> Stats::rows(int days) {
    std::lock_guard<std::mutex> lock(mu_);
    if (days < 1) days = 1;
    const std::string since = day_of(now() - static_cast<int64_t>(days - 1) * 86400);
    Stmt s(db_, "SELECT day, class, tool, has_query, tainted_run, scheduled, held, n FROM fetch_gate_stats "
                "WHERE day >= ? ORDER BY day, class, tool");
    s.bind_text(1, since);
    std::vector<Row> out;
    while (s.step()) {
        Row r;
        r.day = s.col_text(0); r.cls = s.col_text(1); r.tool = s.col_text(2);
        r.has_query = s.col_int64(3) != 0; r.tainted_run = s.col_int64(4) != 0;
        r.scheduled = s.col_int64(5) != 0; r.held = s.col_int64(6) != 0;
        r.n = s.col_int64(7);
        out.push_back(std::move(r));
    }
    return out;
}

std::string Stats::summary(int days, Mode m) { return format_summary(rows(days), days, m); }

std::string format_summary(const std::vector<Stats::Row>& rows, int days, Mode m) {
    struct Agg { int64_t n = 0, query = 0, tainted = 0, held = 0; };
    std::map<std::string, Agg> by_class;
    Agg all, composed, composed_query, composed_tainted, scheduled;
    std::map<std::string, int64_t> by_tool;
    for (const auto& r : rows) {
        if (r.scheduled) { scheduled.n += r.n; continue; }   // reported apart: their task text is not `person`
        auto& a = by_class[r.cls];
        a.n += r.n;
        if (r.has_query) a.query += r.n;
        if (r.tainted_run) a.tainted += r.n;
        if (r.held) a.held += r.n;
        all.n += r.n;
        by_tool[r.tool] += r.n;
        if (r.cls.rfind("composed", 0) == 0) {
            composed.n += r.n;
            if (r.has_query) composed_query.n += r.n;
            if (r.tainted_run) composed_tainted.n += r.n;
        }
    }
    std::ostringstream o;
    o << "fetch gate — last " << days << " day" << (days == 1 ? "" : "s") << " (FUNES_FETCH_GATE=" << mode_name(m)
      << " now; counts include every mode it was in)\n";
    if (all.n == 0 && scheduled.n == 0) {
        o << "no fetches recorded.\n";
        return o.str();
    }
    o << std::left << std::setw(24) << "class" << std::right << std::setw(8) << "fetches" << std::setw(12)
      << "with_query" << std::setw(14) << "tainted_run" << std::setw(8) << "held" << "\n";
    for (const auto& [cls, a] : by_class)
        o << std::left << std::setw(24) << cls << std::right << std::setw(8) << a.n << std::setw(12) << a.query
          << std::setw(14) << a.tainted << std::setw(8) << a.held << "\n";
    o << "\ninteractive fetches: " << all.n << "\n";
    if (all.n) {
        const auto pct = [&](int64_t x) { return static_cast<int>((x * 1000 + all.n / 2) / all.n) / 10.0; };
        o << "composed (model-built URL): " << composed.n << " (" << std::fixed << std::setprecision(1) << pct(composed.n)
          << "%)\n"
          << "  of which with a query string: " << composed_query.n << "  <- the ones that could carry data out\n"
          << "  of which in a run that had read outside content: " << composed_tainted.n << "\n";
    }
    if (scheduled.n) o << "scheduled-run fetches (not gated, not comparable): " << scheduled.n << "\n";
    o << "by tool:";
    for (const auto& [t, n] : by_tool) o << " " << t << "=" << n;
    o << "\n";
    return o.str();
}

} // namespace funes::fetch_gate
