// src/core/proposal_notices.cpp — see proposal_notices.h
#include "proposal_notices.h"
#include "probes.h"
#include "proposal_text.h"
#include <iostream>

namespace funes::proposal_notices {

namespace {
// The log names the job and the jid's last digits, never the proposal's text.
std::string jid_tail(const std::string& jid) {
    const std::string id = jid.substr(0, jid.find('@'));
    return "…" + (id.size() > 4 ? id.substr(id.size() - 4) : id);
}
} // namespace

Report Sender::tick(int64_t now) {
    Report r;
    if (now < next_try_) return r;
    const bool quiet = opt_.local_hour && probes::in_quiet_hours(opt_.quiet_hours, opt_.local_hour(now));
    for (const auto& p : store_.pending_notices()) {
        if (quiet) { ++r.held; continue; }
        const std::string jid = opt_.jid_for ? opt_.jid_for(p.user_id) : "";
        if (jid.empty()) {
            std::cerr << "[gate] proposal #" << p.id << " of job #" << p.job_id << " (user " << p.user_id
                      << "): no WhatsApp number mapped (funes jid-map), so the owner was not told; "
                         "it stays pending in the web UI\n";
            store_.mark_noticed(p.id, Notice::NoWhatsApp);
            ++r.no_whatsapp;
            continue;
        }
        const std::string loc = opt_.locale_for ? opt_.locale_for(p.user_id) : "";
        const std::string err = opt_.send ? opt_.send(jid, job_notice_text(p, loc.rfind("es", 0) == 0))
                                          : "no WhatsApp bridge configured";
        std::cerr << "[gate] proposal #" << p.id << " of job #" << p.job_id << " → user " << p.user_id
                  << " " << jid_tail(jid) << ": " << (err.empty() ? "sent" : "FAILED (" + err + ")") << "\n";
        if (!err.empty()) {
            ++r.failed;
            next_try_ = now + kRetrySeconds;
            return r;   // the bridge is the likely culprit: try them all again later
        }
        store_.mark_noticed(p.id, Notice::Sent);
        ++r.sent;
    }
    return r;
}

} // namespace funes::proposal_notices
