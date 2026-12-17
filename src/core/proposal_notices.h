// =============================================================================
// src/core/proposal_notices.h — telling the owner about a job's proposal (7.35)
// =============================================================================
// A scheduled run that has read outside content and then reaches for something
// its job's `allow` list does not name makes a proposal (agent.cpp). Nobody is
// reading that run, so the proposal would sit in the web UI until it expired;
// this sends it, from Funes's own WhatsApp number (the bridge incidents and
// notify_user use), to the job *owner's* mapped jid — never another account's
// and never an admin's by default — in the code's words
// (`proposal_text.h`, job_notice_text), marked as the system's and as coming
// from the job. «aprobar N» / «rechazar N» is then answered by /api/chat, never
// a model, as for any proposal.
//
// Quiet hours work as for incident notices (FUNES_INCIDENT_QUIET_HOURS): a
// notice due in them is held and goes out when they end. A proposal expires
// after a day whether or not it was told. An owner with no mapped jid is
// logged once and the proposal stays pending, visible in the web UI. A send
// that fails is retried a few minutes later.
// =============================================================================

#pragma once
#include "proposals.h"
#include <cstdint>
#include <functional>
#include <string>

namespace funes::proposal_notices {

struct Options {
    // "23-8"; empty = none (probes::in_quiet_hours).
    std::string quiet_hours;
    // Local hour now, 0–23. Injected for tests; unset = no quiet hours.
    std::function<int(int64_t now)> local_hour;
    // The owner's WhatsApp jid; "" when the account has none.
    std::function<std::string(int64_t user_id)> jid_for;
    // The owner's locale ("es", "en", ""); unset = English.
    std::function<std::string(int64_t user_id)> locale_for;
    // Delivers `text` to `jid`; "" on success, otherwise why not.
    std::function<std::string(const std::string& jid, const std::string& text)> send;
};

struct Report {
    int sent = 0;
    int held = 0;        // waiting for quiet hours to end
    int no_whatsapp = 0; // owner has no jid: left pending in the web UI
    int failed = 0;      // the send failed; tried again later
};

constexpr int64_t kRetrySeconds = 5 * 60;

class Sender {
public:
    Sender(ProposalStore& store, Options opt) : store_(store), opt_(std::move(opt)) {}
    Report tick(int64_t now);

private:
    ProposalStore& store_;
    Options        opt_;
    int64_t        next_try_ = 0;
};

} // namespace funes::proposal_notices
