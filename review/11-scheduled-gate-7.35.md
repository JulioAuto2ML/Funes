# 11 — The scheduled-run gate (7.35.0)

## Why

Every gate so far exempted scheduled runs: "scheduling was the approval". But
the person approved the job's *task*, not what the content it reads says. A job
that reads mail or the web can be told by that content to schedule new jobs
(persistence), run shell, send messages, with nobody watching at 07:00. The
naive fix (tainted run ⇒ propose) breaks the newsletter, which reads the web by
design and then publishes. So each job carries a list of what it legitimately
needs after reading, and everything else is held.

What each production job needs (yoda, 2026-12-17):

| job | agent | after reading outside content it needs |
|-----|-------|-----------------------------------------|
| #1, #7, #8, #9 | funes | `notify_user` (fixed-text reminders; they read nothing outside) |
| #2, #3 | curator | `publish_issue` (`harvest_candidates` is `workspace`, `read_result` is own data) |
| #6 | noticiero | `run_script:publish_briefing` (`news_headlines` is `effects: none`) |
| #4, #5 | kind=script | no model, the list is not consulted |

## Design as built

1. **Never in a scheduled run** (`effects.h` `scheduled_forbidden`, checked first
   in `FunesAgent::dispatch_tool`): `schedule_job`, `cancel_job`, `run_job_now`,
   `create_agent`, `create_tool`. A recoverable error ("a scheduled job cannot
   create, cancel or run jobs, or create agents/tools"), not a proposal, whatever
   the job's list says and tainted or not. A delegated run of a scheduled job is
   scheduled too: `inherit()` already copied `scheduled`, now it also copies the
   job's id, name and list. Verified by test (a mailer delegate calling
   `schedule_job` is refused; the same delegation interactively works).
2. **`cron_jobs.allow`** (TEXT, JSON array of call keys: plain tool names and
   `run_script:<name>`, `["*"]` = everything). Added with
   `add_column_if_missing(... DEFAULT '["*"]')`, so SQLite gives the default to
   existing rows and a second open is a no-op. A stored blob that is not a list
   of well-formed keys is read as *empty* (nothing allowed), never as `*`.
   `MemoryStore::CronJob::allow` defaults to `{"*"}` (callers that do not say keep
   legacy behaviour); `set_cron_job_allow` for the CLI. `schedule_job` takes
   `allow` (validated); omitted for an agent job it defaults to `require_tools`
   (possibly empty = nothing effectful after reading). `list_jobs` shows
   `allow …` for agent jobs. The approval text (`describe_call("schedule_job")`,
   Spanish and English) says "once it has read outside content it may only: …" /
   "tras leer contenido externo solo podrá: …", from `allow` or else
   `require_tools`.
3. **The gate** (`dispatch_tool`, after the 7.33 branch, before the tool runs):
   `ctx.scheduled && ctx.job_allow_set && provenance->acts_tainted()`, a
   `needs_approval` effect and `!allow_covers(job_allow, call_keys(name,args))`
   → `refusal_before_gate` first (a call the tool would refuse gets its refusal),
   else `propose()`. Before the first outside read nothing changes. A scheduled
   run with no job (a test calling `set_scheduled()` bare) has no list and is as
   exempt as before. The list is threaded `cron_runner` → `FunesAgent::
   set_scheduled(job.id, job.name, job.allow)` → `ToolContext::job_*` → delegates
   via `inherit()`. The 7.33 identifier gate and 7.34 fetch gate are untouched
   (still exempt for scheduled runs). `propose()` for a scheduled run records the
   job on the proposal and tells the model it was *not run* and that the system
   notifies the owner (the usual text promised "under your reply", which nobody
   reads here).
4. **Telling the owner** (`proposal_notices.{h,cpp}`, new). `proposals` gained
   `job_id`, `job_name`, `notice` (0 none / 1 pending / 2 sent / 3 no WhatsApp),
   all via `ALTER … ADD COLUMN` when missing. A thread in `main.cpp` runs
   `Sender::tick` every 30 s: for each pending notice (job proposals still
   pending and not expired) it sends `job_notice_text` (`proposal_text.cpp`:
   "🔔 Funes (aviso del sistema, no del modelo): el job «name» (#id) leyó
   contenido externo y después intentó algo que no tiene permitido hacer solo.
   Propuesta #N: <describe_call, whole>. Respondé «aprobar N» … «rechazar N» …",
   English for English accounts) to **the owner's** jid (`jid_for_user(p.user_id)`,
   never an admin's) through `send_via_whatsapp_bridge` (Funes's own number).
   Quiet hours (`FUNES_INCIDENT_QUIET_HOURS`, `probes::in_quiet_hours`): held,
   sent when they end (unlike incidents, no severity bypasses them). No mapped
   jid: logged, marked 3, the proposal stays pending in the web UI. A failed send
   is retried 5 minutes later. "aprobar N" is answered by `/api/chat` as for any
   proposal (the WhatsApp autoresponder already forwards it).
5. **`require_tools`**: 7.32.1's "a proposal does not satisfy `require_tools`" did
   *not* hold in the loop (`record_call(..., result.error)`; a proposal's
   `error` is false, so it counted as success). Fixed for scheduled runs only
   (`result.error || (ctx.scheduled && result.proposal_id)`): the contract is
   unmet, the model is nudged, and the run ends `FAILED — …`, so the job is
   recorded as an error and the jobs probe opens an incident. An interactive
   run's proposal is still its answer and is deliberately unchanged.
6. **CLI** `funes cron-allow <job-id> [<key>... | --all | --none]` (`maint_cli.cpp`):
   no keys prints the list; keys replace it; `--all` = `["*"]`; `--none` = `[]`
   (an addition: the only way to say "nothing"). Refuses unknown ids, non-numeric
   ids, malformed keys, mixtures, and unknown options (exit 2). Any user's job
   (admin path), safe while the server runs. In `--help`, in the command list, in
   CLAUDE.md.

## Files

New: `src/core/proposal_notices.{h,cpp}`, `tests/test_scheduled_gate.cpp`,
this file. Changed: `src/core/{effects.h,effects.cpp,agent.h,agent.cpp,tools.h,
memory.h,memory.cpp,cron_runner.cpp,proposals.h,proposals.cpp,proposal_text.h,
proposal_text.cpp}`, `src/core/tools/cron_tool.cpp`, `src/server/{main.cpp,
maint_cli.cpp}`, `CMakeLists.txt` (source, version 7.35.0), `tests/{CMakeLists.txt,
README.md,integration.sh}`, `CLAUDE.md`, `src/core/README.md`, `docs/ROADMAP.md`.

## Tests

`test_scheduled_gate` (13 cases): each forbidden tool refused scheduled (even
with `*`, not proposed) and working interactively; the same through delegation;
tainted run: allowed key runs, unallowed external call proposed with job id/name
and a pending notice; untainted scheduled run unchanged (even with an empty
list); `["*"]` legacy; interactive tainted run unchanged (no job on its proposal,
no notice); qualified `run_script:alpha` vs `beta`, bare `run_script`, ungranted
script refused not proposed; the list reaching a delegate; a required call that
was only proposed ends FAILED (and the allowed one and the interactive one do
not); migration of a pre-7.35 table gives `["*"]`, idempotent, empty is empty,
owner predicate; `schedule_job` default / explicit / malformed, `list_jobs`,
approval text es/en; notices go to the owner's own jid only, text content,
told once, held in quiet hours, no-jid left pending, failure backs off and
retries, a decided proposal is not announced. `test_user_isolation` stays green.
`tests/integration.sh` gained ten `cron-allow` checks.

## Limitations

- **Hosts scripts are proposed, not staged** in a scheduled run (staging needs a
  person to read the diff); they would be held unrun.
- A model that keeps re-trying a held required call within the nudge budget can
  make a few near-identical proposals (an identical repeat is refused by the loop
  guard); each one is notified. Bounded by `require_tools.size() + 2` nudges.
- An unlisted call is held only after the first outside read; a single-step
  attack that needs no read (the job's own task text) is not what this defends.
  The first outside read is any non-own-data tool, including a `run_script` or a
  delegate, so e.g. a reminder job that delegates then sends must list the send.
- Proposals expire after 24 h; a notice held through quiet hours after that is
  never sent. `["*"]` jobs (every job on first deploy) are not protected until
  tightened.
- A bare `run_script` in a list allows every script; prefer `run_script:<name>`.

## After deploying: tighten production (yoda)

Deploy as usual (`python3 scripts/funes_guardian.py deploy`). The column is added
on first start with `["*"]` on every row, so nothing changes until:

```
cd ~/Funes
for id in 1 7 8 9; do ./bin/funes cron-allow $id notify_user; done   # fixed-text reminders (#9 is done; harmless)
for id in 2 3;     do ./bin/funes cron-allow $id publish_issue; done   # curator newsletters
./bin/funes cron-allow 6 run_script:publish_briefing                   # noticiero
```

Then check with `for id in 1 2 3 4 5 6 7 8 9; do ./bin/funes cron-allow $id; done`
(#4 and #5 are `kind=script`, no model: their list is not consulted, leave `*`).
Keys verified against `agents/curator.yaml` (`tools: [harvest_candidates,
read_result, publish_issue]`; only `publish_issue` is external),
`agents/noticiero.yaml` (`scripts: [news_headlines, publish_briefing]`;
`news_headlines` is `effects: none`, `publish_briefing` is `effects: external`)
and the reminder jobs (`require_tools: notify_user`). `read_result`,
`harvest_candidates` (workspace) and `news_headlines` need no key. To undo a
mistake: `./bin/funes cron-allow <id> --all`.
