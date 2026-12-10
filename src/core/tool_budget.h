#pragma once
// =============================================================================
// src/core/tool_budget.h — per-tool call ceilings
// =============================================================================
// The ceiling to require_tools' floor (core/completion_contract.h): that says
// a tool call *must* happen before an answer is accepted, this says it may not
// happen more than N times in one run.
//
// It exists because a research agent will happily search forever. On
// 2026-07-31 `researcher` issued 20 distinct web_search calls without ever
// synthesizing, twice in one pipeline run, and `newsletter-publisher` did the
// same when it was handed a task with no research in it — half an hour of GPU
// for nothing sent. The loop detector eventually stopped them, but stopping a
// run is not the same as getting an answer out of it.
//
// So going over budget is deliberately *recoverable*: the call is refused with
// an error the model can read, telling it to conclude from what it already
// has. The run continues and usually produces something. Compare the loop
// detector, which kills the run outright — that stays as the backstop.
//
// The refusal alone is only a request, though, and a model is free to ignore
// it: on 2026-07-31 the 9B re-issued the refused web_search seven times in a
// row, each refusal costing a step, until max_steps ended `researcher` with no
// answer and the whole newsletter pipeline collapsed behind it. So the agent
// loop also withholds tools (tool_choice "none") on the completion right after
// a refusal — see force_no_tools in agent.cpp. Being told to conclude and
// having nothing else available are different things; only the second worked.

#include "json.hpp"
#include <map>
#include <string>
#include <vector>

namespace funes {

// tool name → maximum calls per run. Declared in YAML as `tool_limits:`.
// A key may also be a *qualified* call key (see call_keys below), e.g.
// `run_script:backup_workspace`.
using ToolLimits = std::map<std::string, int>;

// The keys one tool call counts against, least specific first.
//
// For nearly every tool that is just its name: one `web_search` call is like
// any other, so the ceiling and the completion contract can both key on
// "web_search". `run_script` is the exception — it is one tool standing in
// for n programs, so keying on the name alone would collapse them: an agent
// granted three scripts would share one budget between them, and
// `require_tools: [run_script]` would accept *any* script having succeeded in
// place of the one the contract meant. Both are the kind of contract that
// looks enforced and isn't.
//
// So a script call also counts against "run_script:<script>", and a budget,
// a contract or a permission entry may name either. Callers apply every key:
// the plain one is the aggregate ceiling, the qualified one is per script.
std::vector<std::string> call_keys(const std::string& tool, const nlohmann::json& args);

// True if this call must be refused. `calls_including_this` counts the call
// being considered, so a limit of 5 permits calls 1-5 and refuses the 6th.
//
// A tool with no entry is unlimited. A limit of 0 forbids the tool outright
// (useful for taking one away from a single run). A negative limit is treated
// as no limit: it is a config typo, and silently disabling a tool is a worse
// failure than ignoring the line.
bool over_budget(const ToolLimits& limits, const std::string& tool,
                 int calls_including_this);

// The ceiling a call is actually held to: the declared limit when there is a
// usable one (>= 0), otherwise `default_ceiling`. A negative return means no
// ceiling at all.
//
// The agent loop passes max_same_tool as the default for a call's plain tool
// name, so an undeclared tool is refused — recoverably — at the same count
// the near-duplicate detector used to kill the run at. On 2026-10-26
// read_result had no entry in either researcher or funes; both paged stored
// search results until the detector fired, and the user got two FAILEDs and
// no answer. A refusal leaves the model a turn to conclude in. Qualified
// script keys get no default (pass -1): one script has no "too many".
int effective_limit(const ToolLimits& limits, const std::string& tool,
                    int default_ceiling);

// What to do with a call identical — same tool, same arguments — to earlier
// ones in this run. `identical_calls` counts this one. The first two run: a
// list_files after a write, or a retried fetch, is a real reason to repeat.
// The third is refused and the fourth also withdraws the tool from the schema,
// because the 9B ignores a refusal it can keep re-issuing (see the 2026-07-31
// note above). This used to kill the run at the third: on 2026-10-26 funes
// searched its memory for a schedule the user had just given it, sent the
// same recall three times, and returned FAILED to a plain question.
// The seventh is a stall, not a retry: three refusals after the withdrawal and
// the model is still issuing it. On 2026-12-10 the curator sent one publish_issue
// call ten times, ninety seconds apiece, and the run only ended when the budget
// did — twenty minutes in which a retry could already have started.
enum class RepeatAction { Run, Refuse, RefuseAndWithdraw, Stop };
RepeatAction repeat_action(int identical_calls);

// The refusal for a repeated call. `earlier` is how many identical calls
// already ran, so the model is pointed at results already in its context.
std::string repeat_message(const std::string& tool, int earlier);

// What the model is told in place of the tool result. Must read as final —
// a model that takes it for a transient error retries and burns its steps.
// `key` is whichever key ran out, so an exhausted script says which script.
std::string budget_message(const std::string& key, int limit);

// Injected as a user turn on any completion where tools are withheld — after a
// refusal, and on the last step. Dropping the schema is necessary but not
// sufficient: on 2026-07-31 `ai-newsletter` was handed a tool-free final turn
// and wrote a <tool_call> blob anyway, twice, because its own transcript was
// full of them and nothing said the situation had changed. Taking the option
// away silently only works on a model that notices.
std::string withheld_notice();

} // namespace funes
