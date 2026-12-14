# ops-healing — summary

The self-healing layer (probes, incidents, heal, doctor, guardian) is carefully built. The doctor can only propose, `act` is rate-limited per key and per rule, "deshacer" is admin-only on every path, and the watchdog probe really goes through the worker pool. The weakest area is the cron scheduler. A deleted account's jobs keep running with member defaults, and `cron_schedule.cpp` has several verified edge-case bugs (day-of-week 7 ranges, DST double and skipped fires). The guardian's undo is by number with no ordering or age check, so a late `deshacer N` can reset the checkout far back. No P0 found.

## Findings

### [P1] Deleting a user leaves their cron jobs running, with member-default permissions — confidence: high
- Where: src/server/main.cpp:576-584 (`find_permissions_for_cron`), src/core/permissions.cpp:41-44, src/server/user_cli.cpp:257-282, src/core/users.cpp:303
- What: The comment says a deleted owner "resolves to no permissions at all rather than to unrestricted". But `Permissions::parse("{}", false)` is a plain member: all non-shared agents allowed, every non-privileged tool allowed. `userdel` deletes only the user row (auth_tokens and jid_users cascade). `cron_jobs` has no cascade and `userdel` removes no jobs.
- Scenario: Admin runs `funes userdel bob` to revoke access. Bob's "every 10 min, agent=gmail-assistant/funes" job keeps firing as user_id=bob, writing into an orphan memory pool and using any granted tool or script. The CLAUDE.md claim that "revoking either stops the timer" is false for deletion. Shell jobs are still blocked, because `execute_shell` is privileged.
- Fix: Return a deny-all `Permissions` for a missing owner (or have `run_*_job` refuse when `find_by_id` fails), and make `delete_user` also delete or disable the owner's jobs. S.

### [P2] cron day-of-week `7` handling: `5-7` / `1-7` rejected, `0-7` silently means Sunday only — confidence: high (reproduced)
- Where: src/core/cron_schedule.cpp:56-62
- What: After parsing, an `end` of 7 is rewritten to 0 before the `start > end` check. `1-7` and `5-7` fail with "value out of range [0,7]", which is misleading. `0-7` is accepted and selects only Sunday instead of every day.
- Scenario: "0 9 * * 0-7" is created. The job runs only on Sundays and nobody is told.
- Fix: Normalise 7 to 0 after range expansion (expand with 7 allowed, then map the values). S.

### [P2] DST: double fire at fall-back, skipped run at spring-forward — confidence: high (reproduced with TZ=America/New_York)
- Where: src/core/cron_schedule.cpp:100-125 (minute-by-minute `localtime_r` walk)
- What: Fall-back: `30 1 * * *` matches 01:30 EDT and then 01:30 EST an hour later, so the job fires twice. Spring-forward: `30 2 * * *` skips 2026-03-08 and the next run is 03-09. Vixie cron runs jobs in a skipped hour once.
- Scenario: A once-a-day newsletter or reminder fires twice on fall-back day. Impact depends on the host TZ (an Argentine host has no DST).
- Fix: Track the last matched local wall-clock minute (or tm_isdst) to skip the repeated hour, and run skipped-hour jobs at the first valid minute after it. M.

### [P2] `run_job_now` ignores `running`, so a job can execute twice at once — confidence: high
- Where: src/core/cron_runner.cpp:293-306 (`run_cron_job_now`), src/core/tools/cron_tool.cpp (`run_job_now_handler`)
- What: It does not check `job->running` before `mark_cron_job_running(true)`. When a run finishes it calls `mark_cron_job_running(false)`, which clears the flag while the other run is still going. The poller can then start a third copy.
- Scenario: The newsletter job is mid-run (30 min). The operator's `run_job_now` (the heal rule `jobs:2` does this on a failed run) starts a parallel one. Both write the same issue and can double-send. The heal rule only fires after a failure, but a person or model can call it any time.
- Fix: Refuse when `job->running`, and ideally use an atomic `UPDATE ... SET running=1 WHERE running=0` as the claim. S.

### [P2] Guardian `undo N` has no ordering or age guard — confidence: high (by reading)
- Where: scripts/funes_guardian.py:206-224 (`undo`), :412 (WhatsApp poll)
- What: Any transaction not already `undone` can be undone, including `confirmed` ones weeks old. For a deploy that means `git reset --hard <old_head>` plus restoring the old `bin/funes`, wiping every deploy since. A reset also discards any tracked-file edits made since, such as a rewritten `agents/*.yaml`.
- Scenario: Admin sends "deshacer 4" (an old, confirmed deploy) meaning to undo the latest. The checkout and binary go back weeks, with no confirmation prompt.
- Fix: Refuse to undo a `git_head` transaction when a newer deploy transaction is `applied` or `confirmed`, or when HEAD no longer equals the transaction's new commit. Make that an explicit `--force`. S.

### [P2] Deploy interrupted between pull and `applied` leaves the checkout and binary inconsistent, never rolled back — confidence: medium
- Where: scripts/funes_guardian.py:318-345 (`deploy`), :258-263 (abandon)
- What: The transaction stays `open` from `begin` until `applied`. If the process dies after `git pull` (SSH drop, OOM, build timeout 3600 s vs `ABANDON_AFTER` 3600) the state is `open`, then `abandoned` after an hour. `watch` never undoes `open` or `abandoned`. The tree is at the new commit with an old or partial binary.
- Fix: On abandon of a transaction that has `git_head` and `HEAD != git_head`, undo it (or at least alert). Run `deploy` under `systemd-run` so it survives the shell. S/M.

### [P2] Rollback does not roll back `memory.db` — confidence: medium (unverified against concrete migrations)
- Where: scripts/funes_guardian.py:340 (only `bin/funes` is snapshotted); `memory.cpp migrate()` (additive columns, vec-table rebuild)
- What: The new binary migrates the DB on startup. An auto-undo restores the old binary against the migrated DB. Additive `add_column_if_missing` is mostly tolerated, but a vec-table rebuild or a changed embedding-model canary is not reversible.
- Fix: Take `sqlite3 .backup` of `memory.db` into the deploy snapshot when the schema version changed, and say in the undo message that data was not rolled back. M.

### [P2] Doctor model output goes to admins unmarked, and the journal subject is unquoted and untainted — confidence: medium
- Where: src/core/doctor.cpp:57-100, src/server/main.cpp:1032, src/core/host_sources.cpp:21-37 and :113-130
- What: `unit_subject()` takes `USER_UNIT`/`UNIT`/`SYSLOG_IDENTIFIER` raw (no quote, no cap). Those are plain journal fields that any local process can forge, and `MESSAGE_ID` is forgeable the same way. A forged `MSG_UNIT_FAILED`/`MSG_RESTART` entry becomes a `failure` event with `tainted=false`. It is promoted to a memory and fed to the doctor via `host_changes`. The doctor's `steps`/`diagnosis` text, shaped by that content, is sent to the admin's WhatsApp as "Qué hacer: …" with no untrusted-origin marking, and is stored in `incidents.action`. The doctor itself only proposes one of four restart runbooks, and the machine tools do taint a run (not on `kOwnData`), so this is a low-impact social-engineering and unbounded-memory-text path.
- Fix: Run `quote_log_text` on the subject and mark all journal-derived events tainted. Prefix doctor `steps` with a "model-written from log text" label. S.

### [P2] Incident notices can flap-spam and the table never shrinks — confidence: medium
- Where: src/core/incidents.cpp:129-170, :230-252, src/core/probes.cpp:150-185
- What: With `fail_after=1`, a check that alternates fail and pass opens a new incident row each time. Each gets an open notice and a resolved notice (2 WhatsApp messages per flap, outside quiet hours), with no per-key dampening. Rows are never pruned.
- Fix: Reopen a recently resolved incident (< N min) instead of inserting a new row, suppress its notice, and prune resolved incidents after 90 days. S/M.

### [P2] `once` jobs are consumed by failure and by a manual test run — confidence: high
- Where: src/core/memory.cpp:1930-1945 (`done_at = CASE WHEN once=1 ...` regardless of `ok`)
- What: A one-shot reminder that fails (model down, bridge down) is `done` and never retried. Only the jobs probe reports it, and only for a day. A `run_job_now` on a once-job also consumes it.
- Fix: Set `done_at` only on success, with a bounded retry count, or make `run_job_now` not set it. S.

### [P3] Missed-run catch-up is a thundering herd with no staleness cutoff — confidence: medium
- Where: src/core/cron_runner.cpp:268-285, src/core/memory.cpp:1892
- What: After downtime every overdue job (`next_run_at <= now`) starts at once, each on its own thread against a single LLM. A "9am reminder" fires at 5am the next day. A crash loop re-runs an interrupted job each restart (`clear_stale_cron_runs`), which is probably intended.
- Fix: Add a `max_late` cutoff (skip and reschedule if more than X late, except `once`) and a concurrency cap. S/M.

### [P3] Guardian: stale-object saves and non-atomic restore — confidence: medium
- Where: scripts/funes_guardian.py:258-300 (`watch`), :177-195 (`restore`)
- What: `watch()` saves a stale in-memory `t` without re-reading under the lock. A concurrent `undo` (web chat) can be overwritten back to `applied`, then later `confirmed`. `restore()` deletes the target before validating members, so a snapshot with a symlink refuses after the data is already gone. `restart_units` failure is only logged, and undo still reports success.
- Fix: Re-`load` inside the lock before each save, validate members before deleting, and report a failed restart. S.

### [P3] Cron parser leniency and Vixie divergence — confidence: high (reproduced)
- Where: src/core/cron_schedule.cpp:35-50, :95
- What: `std::stoi` accepts trailing junk ("*/5x", "5abc"). `*/2` in day-of-month is not treated as a star for the OR rule. `0 0 29 2 *` errors ("never matches within a year") from March because the scan window is 366 days.
- Fix: Use `from_chars` with a full-consumption check, and lengthen the window to 4 years for leap-day expressions. S.

### [P3] Job left `running=1` if thread spawn or record throws — confidence: low
- Where: src/core/cron_runner.cpp:268-285 (mark before spawn), :243-244
- What: `mark_cron_job_running(true)` happens before `std::thread`. If creation throws, the job stays `running=1` until restart. `record_cron_job_run` throwing (SQLite) skips `mark_cron_job_running(false)`.
- Fix: Wrap in try/catch and clear the flag in all paths. S.

### [P3] Tests missing for risky paths — confidence: medium
- No test found for: DST in `next_run_after`, `run_cron_job_now` concurrency, deleted-owner permissions, the guardian's undo of an old deploy, `poll_whatsapp` replay and first-run swallow (the first message is dropped if the store was empty at first run).

## Verified OK (answers to the brief's questions)
- Fire-time re-checks do happen. Agent jobs check `allows_agent`. Script jobs re-check the agent's `scripts:` grant and `call_keys`. Shell jobs re-check `shell_allowed()` and `execute_shell`. The only gap is the deleted owner (P1).
- "deshacer" over WhatsApp: the guardian acts only when `chat_jid` is in the admin jid set from `jid_users`, `is_from_me=0`, and the message matches the strict regex. A group chat jid never matches. The web and `funes ask` path is admin-only in `FunesApi::answer_command`, answered with no model. The autoresponder drops undo messages, so there is no double undo.
- The doctor never acts: its choice is checked against the runbook list and becomes a proposal only. `act` is limited to 2 per key and `max_per_day` per rule per 24 h. The counters are in memory, so a restart resets them, though incidents persist and `on_open` runs only on the Opened transition.
- Watchdog: `WATCHDOG=1` is sent only if a real HTTP request to `/api/auth/status` through the worker pool answers within 15 s. That is correct for "pool wedged". It still pets while some workers are stuck, as documented. The ping interval is 60 s against `WatchdogSec` 120.
- A build failure or non-ff pull in `deploy`: a failed pull deletes the transaction cleanly, and a failed build undoes and re-raises.

## Not bugs but worth knowing
- `funes.service` says `funes.conf` ships `FUNES_ALLOW_SHELL=1`, but `config/funes.conf` has `0`. The comment is stale.
- A heal `act` that runs a non-`run_job_now` tool blocks the probe thread (and notices) for the script's timeout.
- `restart_units` uses `systemd-run --user --on-active=5` for `funes`, so undo from the web chat answers first, as designed.
- The guardian watch treats "Funes not answering for 2 consecutive minutes" as a failure. A slow cold start (embedding backfill, big DB) of more than about 2 minutes after a deploy could trigger an auto-undo.
- `sd_notify` reads `NOTIFY_SOCKET` with raw `getenv`, which is correct here since it is process environment, not config.
