// =============================================================================
// src/core/proposal_text.h — what a proposal does, in the code's words (7.23)
// =============================================================================
// A proposal (proposals.h) used to reach the person only through the model's
// paraphrase. On 2026-11-14 the curator, asked to retry one LinkedIn post,
// proposed publish_issue — re-sending the whole newsletter — and described it
// as "the post is ready"; the person approved it, and only publish_issue's
// already-sent guard stopped a second mailing. So what a call does is written
// here, from the tool and its arguments, and it is what the person reads:
// appended to the reply of the run that made the proposal, and repeated in
// the answer to «aprobar N». The model's own words come before it, never
// instead of it.
// =============================================================================

#pragma once
#include "json.hpp"
#include "proposals.h"
#include <string>
#include <vector>

namespace funes {

// One clause: "enviar el newsletter ai-pulse-es del 2026-11-14 a todos sus
// suscriptores". Tools without a sentence here get their name and a compact,
// credential-masked dump of the arguments — plain, but never a wrong story.
// Since 7.32.1 nothing that decides where the effect lands is shortened: a
// schedule_job shows its kind and its whole task, command or script; a shell
// command and script arguments are whole; in a generic dump the recipient,
// path and URL keys come first and whole, and only free text past 300
// characters is cut, saying how much was left out. Refusing to propose a call
// whose line would be long was the alternative; it would make every long
// email unapprovable, and what was hidden was never the body, it was `to`.
std::string describe_call(const std::string& tool, const nlohmann::json& args, bool es);

// 7.33, for a proposal the identifier gate made: one line per destination that
// only a tainted memory named — "la dirección x@evil.com viene de una memoria
// aprendida de agent:gmail-assistant (#1105), no de lo que escribiste" — with
// the identifier whole, and the note that approving verifies those memories.
// "" for any other proposal.
std::string trigger_lines(const Proposal& p, bool es);

// 7.35: the WhatsApp text for a proposal a scheduled job made (`p.job_id`),
// written by the code and marked as the system's: which job (name and #id),
// what it wants to do (describe_call, whole), and how to answer. Nobody reads
// a job's reply, so this is how its owner learns there is something to decide.
std::string job_notice_text(const Proposal& p, bool es);

// The ids of the memories an approval of `p` verifies (0 for none).
std::vector<int64_t> trigger_memory_ids(const Proposal& p);

// The block appended to a reply for the proposals its run created, "" for
// none: one line per proposal with the agent, describe_call and how to answer.
std::string proposals_footer(const std::vector<Proposal>& made, bool es);

} // namespace funes
