# personal-pipelines — summary

Scope: src/julio, publications, publishing, pipelines, scriptlib, agents, practice. No secrets are committed (regex sweep of tracked files found only password prompts and test fixtures) and no live code points at `~/.funes*`, `~/Documents/X_posts` or `~/whatsapp-bridge`. Script manifests are mostly honest. I found no manifest whose `effects:` understates what its script does, and no script that interpolates parameters into a shell. The risks sit in failure handling. The newsletter send has no partial-failure story, `create_agent overwrite` can silently strip safety keys from shipped agents, and a few model-settable knobs on `publish_issue` and `harvest_candidates` weaken invariants the docs say the tool owns. The julio_* ctest suites pass, including `julio_publishing`.

## Findings

### [P1] A mid-list SMTP failure leaves a partial send that the system reports as "Nothing was sent" and then re-sends in full — confidence: high
- Where: publishing/send_newsletter.py:100-130 (`send_newsletter`, no per-recipient handling); publishing/publish_issue.py:535-545 (`SEND FAILED ... NOT sent`, `status` stays "blocked"); src/julio/issue.cpp:1128 (`"Nothing was sent.\n"`); src/julio/issue.cpp:~1000 (the already-sent guard only trusts `status=="sent"`).
- What: `server.sendmail()` is called bare in a loop. Any exception (`SMTPRecipientsRefused` for one bad address, a dropped connection, Gmail rate limiting) escapes, so the process exits non-zero after some subscribers already got the mail. publish_issue.py then records `status: blocked`, prints "The newsletter was NOT sent", and the C++ tool tells the model "Nothing was sent."
- Scenario: `subscribers.txt` has one mistyped address at line 40. Run 1 mails subscribers 1-39 and dies. The curator is told nothing was sent and retries (`publish_issue` budget is 10), because the "already sent" guard sees `blocked`. Subscribers 1-39 get a duplicate each time, and every attempt dies at line 40, so the issue never completes. The LinkedIn slots refuse to post because the status is not "sent".
- Fix: Catch per-recipient `SMTPRecipientsRefused` and `SMTPException`, log and continue, and reconnect on `SMTPServerDisconnected`. Append sent addresses to a per-issue ledger (`runs/<pub>/<date>.sent`) that retries skip. Return a distinct "partial" status. Add a test: the current suite mocks only the happy path (tests/test_send_newsletter.py:95-117). Effort M.

### [P1] `create_agent overwrite=true` (agent-doctor's whole job) rewrites a shipped agent with only 11 keys, dropping its safety configuration — confidence: high
- Where: src/core/tools/agent_builder.cpp:26-58 (`emit_agent_yaml` writes only name, description, model, tool_choice, tools, workspace_dir, delegation_notes, mcp_servers as URL strings, max_steps, context_limit, system_prompt); agents/agent-doctor.yaml:34-40 (tells the model to overwrite).
- What: agent-doctor reads e.g. `curator.yaml` and then overwrites it. Lost: `scripts:`, `shared_identity:`, `require_tools:`, `tool_limits:`, `memory_scope:`, `answer_schema:`, and every `mcp_servers` object entry (stdio command, `effects:`, `access:`, `env:`). There is no guard against overwriting a hand-written agent. The prompt says "pass every field", but the tool has no parameter for most of them. The guardian snapshot makes it undoable, but the damage is silent.
- Scenario: An admin asks agent-doctor to tighten `whatsapp-assistant`. The rewritten file has no `shared_identity`, so `allows_agent` (7.15) no longer refuses it to members, and they can send from the admin's number. For `curator`, `require_tools` and `tool_limits` vanish, and for `gmail-assistant` the sandbox `access:` block goes.
- Fix: Make `overwrite` refuse any existing file that has keys the emitter cannot round-trip. Alternatively, patch the YAML node in place, changing only the keys passed. Effort M.

### [P2] `publish_issue` lets the model lower the publication's item floor — confidence: high
- Where: src/julio/issue.cpp:987 (`json_int(args, "min_items", pub.min_count)`), schema at :1179 (documented "you should not normally set this").
- What: The publication's `min_count` floor is a safety property, but the model can override it to 1. The pipeline's own principle ("don't ask the model for what a tool can supply") is violated. `harvest_candidates` has the same pattern: `max_age_days`, `dedup_against_last_issues` (settable to 0 to re-run recent stories), `per_query`, `max_per_source` and `date` are all model-supplied (harvest.cpp:~600-615).
- Scenario: On a thin day the curator passes `min_items: 1`, and a one-story newsletter goes to all subscribers. Or it passes `dedup_against_last_issues: 0` and a story from yesterday goes out again.
- Fix: Take these from the publication config only, or accept a model value only if it is >= the configured one. Effort S.

### [P2] No lock or idempotency across concurrent publisher/poster runs — confidence: medium
- Where: src/julio/issue.cpp:~965-985 (sent-check, then a 300 s python run, with the record written only at the end); publishing/post_tweet.py:487-520 (read `posted`, then network, then write); scriptlib/retry_post.py:67 (runs `post_tweet.py` while cron may run the same slot).
- What: The "already sent" and "already posted" checks are check-then-act on files. Nothing serialises a manual or cron `publish_issue` with another, or `retry_post` with the hourly cron slot.
- Scenario: The curator job is slow, and an operator also asks funes to "publish today's issue". Both pass the sent-check and both mail all subscribers. Likewise an approved `retry_post ai-pulse-es/5` fired within the cron minute double-posts to LinkedIn. `run_images.sh` is the only place with a flock.
- Fix: `flock` on `runs/<pub>/<date>.lock` in the tool and in post_tweet.py. Effort S-M.

### [P2] `write_blocked_record` / issue and run-record writes are non-atomic; `.env` rewrite can lose all credentials — confidence: medium
- Where: publishing/linkedin_token.py:100-109 (`save_env_values` opens `.env` with "w" in place); src/julio/issue.cpp (plain `ofstream` for the issue and blocked record); publish_issue.py:`write_run_record`.
- What: `.env` holds `LI_CLIENT_SECRET`, `GMAIL_APP_PASSWORD` and the token. A crash or full disk between truncate and write empties it. The comment explains the in-place write is deliberate (bind mount), but a copy-to-sibling plus an in-place write after fsync would avoid the loss. The new file's mode is also left to umask.
- Fix: Write a backup `.env.bak` (0600) first, or truncate-and-write only after the new content is built and flushed. Effort S.

### [P2] whatsapp-assistant's sandbox reads every user's workspace although the agent cannot use `send_file` — confidence: medium
- Where: agents/whatsapp-assistant.yaml:44-49 (`read: [... "${FUNES_WORKSPACE_DIR}"]`; the `tools:` list omits `send_file`).
- What: The grant exists so `send_file` can attach a user's file, but that tool is not in the agent's allowlist. The MCP process, which handles all WhatsApp message content (hostile text), can read all accounts' workspaces. This is a defence-in-depth gap, not a direct leak, since the schema withholds the tool.
- Fix: Drop the workspace read grant (or add `send_file` deliberately with a per-user path). Effort S.

### [P3] `publishing/run_publication.sh` is dead and cannot work — confidence: high
- Where: publishing/run_publication.sh:46-52; publishing/README.md:19,113,138.
- What: It POSTs `/api/chat` with no cookie or service token, and every `/api/` route answers 401 since 4.0. Even if authenticated, the curator's `publish_issue` is `External`, so after `harvest_candidates` taints the run it would come back as a proposal, not a send. The crontab comment already says issues are Funes cron jobs. The README still presents this script as "the cron entry".
- Fix: Delete it, or mark it legacy in the README. Effort S.

### [P3] Docs/code mismatch on the effects default — confidence: high
- Where: CLAUDE.md ("absent = external"); src/core/effects.cpp:44 (`return it == kEffects.end() ? Effect::None : ...`).
- What: Scripts and MCP tools fail closed to `external`. Built-in tools not in `builtin_effect` default to `None`, so a new built-in with side effects is ungated until someone lists it. Today every side-effecting built-in is listed (checked against all registered tool names), but the two defaults differ.
- Fix: Default unlisted built-ins to `External` with an explicit `none` allowlist, or fix the doc. Effort S.

### [P3] Smaller items
- publishing/post_tweet.py:178 `int(creds.get("LI_TOKEN_EXPIRY", 0))` raises an uncaught ValueError on a malformed value, so the cron slot dies with a traceback instead of the "REFUSED" path.
- scriptlib/backup_workspace.sh:35: if `tar` fails after creating the file (`2>/dev/null`, `set -e`), the partial archive stays and the next call with the same name is refused ("refusing to overwrite"). Write to `.partial` and `mv` on success.
- agents/whatsapp-assistant.yaml:29 hard-codes `/home/julio/.local/bin/uv` (the comment claims the same path on every host); use `${HOME}`.
- linkedin_token.py serves with a single-threaded `HTTPServer` on a public funnel path, so one stalled connection blocks the renewal callback. Use `ThreadingHTTPServer` and a socket timeout.
- publish_issue.py's already-sent safety lives only in the C++ tool; running `publish_issue.py --send` by hand re-sends without checking `runs/*.json` (it overwrites the "sent" record). Add the same guard in the script.

## Not bugs but worth knowing
- publishing/post_tweet.py is well built: uncertain-post state, post-before-comment record, withdrawn items and corrupt-record refusal are all handled. The carousel has the same shape.
- Scripts take `--name=value` argv with an alphabet check or manifest `choices:`, and `journal.py`, `unit_status.py`, `disk_usage.py` and `tv_art.py` guard against option-injection and path escape. The `learn: true` manifests (`speak`, `publish_briefing`) run their real calls under observation by design.
- `curator` uses an absolute `workspace_dir` (shared newsletter dir), which CLAUDE.md says "nothing shipped uses". It is protected by `shared_identity` (admins only), so this is fine, but the doc is stale.
- `run_images.sh` correctly arms the restore trap before stopping the model, and `archive_newsletter.py` verifies the tar before deleting; both look solid.
- `probe_newsletter` is allowed to read `.env` (secrets) but prints only the token expiry; keep it that way.
