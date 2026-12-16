// =============================================================================
// src/core/cron_schedule.cpp — cron expression parsing + next-run arithmetic
// =============================================================================

#include "cron_schedule.h"
#include <charconv>
#include <sstream>
#include <optional>
#include <stdexcept>
#include <vector>

namespace funes::cron {

namespace {

// A whole non-negative number, or nothing. 7.32.2: std::stoi read "5abc"
// as 5 and "*/5x" as every five minutes, so a typo became a schedule.
std::optional<int> whole_number(const std::string& s) {
    if (s.empty() || s.size() > 4) return std::nullopt;
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || end != s.data() + s.size()) return std::nullopt;
    return v;
}

// Parses one comma-separated cron field ("*", "*/N", "a", "a-b", "a-b/N")
// into the values it selects, clamped to [lo, hi].
std::set<int> parse_field(const std::string& field, int lo, int hi, const char* field_name) {
    std::set<int> out;
    std::stringstream ss(field);
    std::string part;
    const bool dow = std::string(field_name) == "day-of-week";

    auto fail = [&](const std::string& why) {
        throw std::runtime_error("invalid cron " + std::string(field_name) +
                                 " field '" + field + "': " + why);
    };

    while (std::getline(ss, part, ',')) {
        if (part.empty()) fail("empty term");

        int step = 1;
        auto slash = part.find('/');
        std::string range = part;
        if (slash != std::string::npos) {
            range = part.substr(0, slash);
            const auto n = whole_number(part.substr(slash + 1));
            if (!n) fail("bad step value");
            step = *n;
            if (step <= 0) fail("step must be positive");
        }

        int start = 0, end = 0;
        if (range == "*") {
            start = lo;
            // day-of-week's own upper bound (7) exists only to accept an
            // explicit second-Sunday alias below — "*" itself must span
            // 0-6, not 0-7 (which would insert a spurious extra Sunday).
            end = dow ? 6 : hi;
        } else {
            auto dash = range.find('-');
            std::optional<int> a, b;
            if (dash != std::string::npos) {
                a = whole_number(range.substr(0, dash));
                b = whole_number(range.substr(dash + 1));
            } else {
                a = b = whole_number(range);
            }
            if (!a || !b) fail("not a number");
            start = *a;
            end = *b;
        }

        if (start < lo || start > hi || end < lo || end > hi || start > end)
            fail("value out of range [" + std::to_string(lo) + "," + std::to_string(hi) + "]");

        // Cron's day-of-week allows 7 as a second Sunday, for explicit values
        // only ("*" stops at 6 above). Folded as each value is taken, not at
        // the ends of the range: until 7.32.2 "5-7" became 5-0 (refused),
        // "1-7" was refused and "0-7" meant Sunday alone.
        for (int v = start; v <= end; v += step) out.insert(dow && v == 7 ? 0 : v);
    }

    if (out.empty()) fail("no values selected");
    return out;
}

// Local midnight at the start of the day after `t`'s.
time_t next_local_midnight(time_t t) {
    struct tm lt;
    localtime_r(&t, &lt);
    lt.tm_mday += 1;
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
    lt.tm_isdst = -1;
    return mktime(&lt);
}

} // namespace

CronExpr parse_cron_expr(const std::string& expr) {
    std::istringstream iss(expr);
    std::vector<std::string> fields;
    std::string tok;
    while (iss >> tok) fields.push_back(tok);

    if (fields.size() != 5)
        throw std::runtime_error("cron expression must have exactly 5 fields "
                                 "(minute hour day-of-month month day-of-week), got '" +
                                 expr + "'");

    CronExpr out;
    out.minutes       = parse_field(fields[0], 0, 59, "minute");
    out.hours         = parse_field(fields[1], 0, 23, "hour");
    out.days_of_month = parse_field(fields[2], 1, 31, "day-of-month");
    out.months        = parse_field(fields[3], 1, 12, "month");
    out.days_of_week  = parse_field(fields[4], 0, 7,  "day-of-week");

    out.any_day_of_month = (fields[2] == "*");
    out.any_day_of_week  = (fields[4] == "*");
    return out;
}

time_t next_run_after(const CronExpr& expr, time_t from) {
    // Round up to the next full minute — a match at `from`'s own minute
    // (e.g. re-evaluating right after a run finished) must not fire again
    // for the same minute it already ran in.
    time_t t = from - (from % 60) + 60;

    // Eight years: a leap day scheduled in March is almost two years away,
    // and one after 2096's is eight (2100 is not a leap year). Until 7.32.2
    // the bound was one year of minutes, so `0 0 29 2 *` created after
    // February threw. Days that cannot match are skipped whole and hours
    // likewise, so the walk is a few thousand steps, not millions of minutes.
    const time_t limit = t + static_cast<time_t>(8) * 366 * 24 * 3600;

    while (t <= limit) {
        struct tm lt;
        localtime_r(&t, &lt);

        const bool month_ok  = expr.months.count(lt.tm_mon + 1) > 0;
        const bool hour_ok   = expr.hours.count(lt.tm_hour) > 0;
        const bool minute_ok = expr.minutes.count(lt.tm_min) > 0;

        const bool dom_ok = expr.days_of_month.count(lt.tm_mday) > 0;
        const bool dow_ok = expr.days_of_week.count(lt.tm_wday) > 0;
        // OR when both are restricted, otherwise whichever is restricted
        // (or "*" AND "*", which is trivially true either way).
        const bool day_ok = (expr.any_day_of_month || expr.any_day_of_week)
                                ? (dom_ok && dow_ok)
                                : (dom_ok || dow_ok);

        if (!month_ok || !day_ok) {
            const time_t next = next_local_midnight(t);
            t = next > t ? next : t + 60;
            continue;
        }
        if (!hour_ok) {
            t += static_cast<time_t>(60 - lt.tm_min) * 60;
            continue;
        }
        if (minute_ok) return t;
        t += 60;
    }

    throw std::runtime_error("cron expression never matches within eight years — "
                             "check for an impossible date (e.g. day-of-month 30 in February)");
}

} // namespace funes::cron
