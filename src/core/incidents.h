// =============================================================================
// src/core/incidents.h — what is broken right now, and who has been told
// =============================================================================
// Self-healing plan, phase H0 (docs/self-healing-plan.md). Probes (probes.h)
// report checks — "the LinkedIn token has 2 days left", "bridge :8091 does not
// answer" — and this store turns a stream of results into incidents: one open
// incident per failing check, however many times the check runs while it
// fails, closed when it passes again.
//
// Before it, a failure was in a log until a person read the log. On
// 2026-11-12 the LinkedIn token expired and every post failed for a day with
// "ERROR: LinkedIn access token has expired" in post_log.txt; on 2026-11-14
// yoda lost the internet when anakin's uplink went down, and the first sign
// was a failed `git pull` in a Claude session.
//
// Telling someone is a separate, pending step (`pending_notices` /
// `mark_noticed`), not part of `observe`: a notice that could not be sent
// (quiet hours, the bridge being the thing that broke) stays pending and goes
// out on a later tick instead of being lost. An incident that opened and
// closed before anyone was told is told once, as both.
//
// Its own connection on the memory database, like host_events and users:
// nothing here is anyone's memory.
// =============================================================================

#pragma once
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace funes::incidents {

// What one probe check said, once.
struct CheckResult {
    std::string key;        // "<probe>:<check>", e.g. "probe_services:llm"
    bool        ok = true;
    std::string severity;   // "warning" | "critical"
    std::string summary;    // one line, for a person
    std::string evidence;   // what the check saw (log text: hostile, quoted, capped)
};

struct Incident {
    int64_t     id = 0;
    std::string key;
    std::string severity;
    std::string summary;      // the latest failing run's
    std::string evidence;     // likewise
    int64_t     opened_at = 0;
    int64_t     last_seen_at = 0;
    int64_t     resolved_at = 0;   // 0 while open
    int64_t     occurrences = 0;   // failing runs while open
    bool        noticed_open = false;
    bool        noticed_resolved = false;
    // What the healer did or proposes (heal.h), added to the opening notice.
    std::string action;
    // Not stored: set on the copies `due_reminders` returns, so the notice
    // says "still open" instead of announcing it as new.
    bool        reminder = false;
};

// Reopened (7.32.2): the check failed again within kFlapSeconds of its last
// incident's resolution, and that incident is open again — same row, no
// second opening notice, no second healing attempt.
enum class Transition { None, Opened, Resolved, Reopened };

// A check that passes and fails again within this long is flapping, not
// breaking anew (7.32.2: a check oscillating every few minutes was two
// WhatsApps per oscillation and a row each).
constexpr int64_t kFlapSeconds = 30 * 60;

// Resolved incidents older than this are deleted (prune_resolved).
constexpr int64_t kKeepResolvedSeconds = 90LL * 24 * 3600;

// Evidence is capped before it is stored: it is a log excerpt for a person,
// not a log.
constexpr size_t kMaxEvidenceBytes = 600;

class IncidentStore {
public:
    explicit IncidentStore(const std::string& db_path);
    ~IncidentStore();
    IncidentStore(const IncidentStore&) = delete;
    IncidentStore& operator=(const IncidentStore&) = delete;

    // Records one result. A failing check opens an incident only after
    // `fail_after` failures in a row (a flaky check is not an incident), and
    // a passing one resolves it at once. One resolved less than kFlapSeconds
    // ago is reopened instead of a new one opened (7.32.2).
    Transition observe(const CheckResult& r, int fail_after, int64_t now);

    // Deletes incidents resolved before `before`; open ones stay whatever
    // their age. Returns how many went. Until 7.32.2 the table only grew.
    int prune_resolved(int64_t before);

    // Resolves every open incident whose key starts with `prefix` and is not
    // in `seen`: a probe that ran and no longer reports a check (a cron job
    // deleted, a service removed) must not leave its incident open forever.
    int resolve_unreported(const std::string& prefix, const std::vector<std::string>& seen,
                           int64_t now);

    std::vector<Incident> open_incidents();
    // Newest first, open or not, opened at or after `since`.
    std::vector<Incident> recent(int64_t since, int limit = 50);
    std::optional<Incident> get(int64_t id);
    std::optional<Incident> open_for(const std::string& key);
    void set_action(int64_t id, const std::string& action);

    // Incidents with something nobody has been told yet, oldest first. Given
    // `now`, the "resolved" of an incident that has already been reopened is
    // held until it has stayed resolved kFlapSeconds (7.32.2): a flapping
    // check is told open once and resolved once, not once per oscillation.
    std::vector<Incident> pending_notices(int64_t now = 0);
    // After a notice went out. `resolved` also marks the opening as told
    // (one message said both).
    void mark_noticed(int64_t id, bool resolved);

    // Open critical incidents whose people were told, and not told again for
    // `every_seconds` (the last notice or reminder, else the opening). A
    // warning waits for a person to look; a critical one that nobody has
    // answered is said again — the 2026-12-05 model outage was one message
    // followed by four days of silence.
    std::vector<Incident> due_reminders(int64_t now, int64_t every_seconds);
    void mark_reminded(int64_t id, int64_t now);

private:
    sqlite3*   db_ = nullptr;
    std::mutex mu_;
};

} // namespace funes::incidents
