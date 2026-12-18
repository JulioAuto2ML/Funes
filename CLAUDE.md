# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

Funes is a self-hosted AI assistant with persistent memory: a single C++17
binary (`funes`) that serves the web UI, chat API, agent runtime, and a
SQLite-backed memory engine. No Python/Node/containers/external DB in the
core runtime; the personal half (`src/julio/`, `publishing/`, some of
`scriptlib/`, the WhatsApp/IMAP MCP servers) brings its own where it needs it.

**One checkout holds everything** (5.2): code, agents, scripts, `config/`
(committed `funes.conf` + gitignored `funes.local`, old copies in
`config/backups/`) and `data/` (gitignored — `memory.db`, `workspace/`,
`newsletter/`, `tv/`, `public/noticias/`, `whatsapp/{store,store-funes}`,
`backups/`). Nothing Funes runs writes to `~/.funes*`, `~/Documents/X_posts`
or `~/whatsapp-bridge` any more; if you find a path pointing there, it is a
bug. `data/` is anchored on the binary (`<bin>/../data`, `FUNES_DATA_DIR` to
move it) — never `git clean -x` this checkout.

As of 4.0 it is multi-user (households and small teams): every `/api/` route
requires authentication, and memories, conversations, stored tool results,
cron jobs and workspace files all belong to one account.

## Build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

Requires `libssl-dev`, `libyaml-cpp-dev`. Everything else (SQLite, sqlite-vec,
httplib, json, MCP client) is vendored under `third-party/`. The binary lands
in `bin/funes` (not `build/`) so it can find `./ui` and `./agents` relative to
the project root — always run it from the repo root.

## Run

```bash
./bin/funes                     # → http://localhost:8484
```

Needs an LLM endpoint reachable via `FUNES_LLM_URL` (OpenAI-compatible or
Anthropic). See `config/funes.conf` for every setting; put secrets in
`config/funes.local` (gitignored) — never in a committed file or an agent
YAML's `env:` block.

On a fresh database every endpoint answers 401 until an admin account exists.
Create one from the web UI's first-run screen, or from the CLI:

```bash
./bin/funes useradd julio --admin
```

Same binary, other subcommands: `userdel` (`--purge` to take the account's
data too, 7.32.2), `user-purge <id>` (the data of an account deleted earlier;
both dry runs unless `--apply`), `userlist`, `passwd`, `perms`,
`locale`, `jid-map`, `jid-unmap`, `uid-map`, `uid-unmap`, the socket client
`ask`, and the maintenance commands `cron-cleanup`,
`cron-schedule` (change a job's schedule and its next run together),
`cron-allow` (read or set what a job may do after reading outside content, 7.35),
`memory-migrate` (queue stored exchange logs for fact extraction, 7.3),
`script-run` and `mcp-probe` (run a script / start an agent's MCP servers in
the sandbox they would get, no model involved), `script-learn` / `mcp-probe
--learn` (the same, watched, printing a proposed `access:` block) and
`machine-probe` (what the machine collector reads, read-only) and
`fetch-stats` (what the fetch gate counted, 7.34).
(`locale` is how an admin sets *another* account's language —
`PUT /api/me/locale` only ever changes the caller's own, so a new account
can't be set up in its owner's language before they first log in without it.) They run
against `FUNES_DB` and exit without starting the server or touching the LLM.
Passwords are always prompted, never taken as arguments.

`funes --version` (or `version`) prints the version and exits; `--help` lists
the subcommands. **An argument that isn't one of the above is refused with exit
2, not run.** Before 5.1 anything unrecognised fell through to "start the
server", so `funes --version` answered a harmless question by opening the
default port and creating a fresh database — the flags
are handled before `load_config()` precisely so a refusal touches nothing.

## Deployment (yoda)

Production is `~/Funes` on yoda, same layout as here: `git pull --ff-only`,
rebuild, then `systemctl --user restart funes` — or, since 7.19, all three as
one watched change: `python3 scripts/funes_guardian.py deploy`, which goes back
to the old commit and binary by itself if Funes stops answering or an incident
opens in the next ten minutes (`funes_guardian.py list` / `undo N`). Since
7.32.2 it first copies `data/memory.db` (SQLite online backup, to
`data/guardian/snap/<N>.memory.db`, the last three kept); an undo never
restores it and says where the copy is. Units (copied from
`scripts/*.service` to `~/.config/systemd/user/`): `funes` (:8485),
`whatsapp-bridge` (:8090, personal number), `whatsapp-bridge-funes` (:8091,
dedicated number), `whatsapp-autoresponder`. `funes` is `Type=notify` with a
watchdog (7.0): a unit file still saying `Type=simple` works, but nothing
restarts a server whose workers are all stuck. The user crontab runs
`publishing/run_images.sh`, `publishing/post_tweet.py` and (Sundays)
`publishing/weekly_carousel.py` against `data/newsletter` — its source is
`scripts/yoda.crontab`; since 2026-11-02 the English issue runs Mon/Wed/Fri and
the Spanish one Tue/Thu/Sat; tailscale funnel serves `data/public/noticias` at
`/noticias/`. (Until 5.2 the units were `funes-v4` / `whatsapp-autoresponder-v4`
and state lived in `~/.funes-v4`, `~/Documents/X_posts`, `~/whatsapp-bridge`;
`scripts/migrate_to_one_checkout.sh` is the one-off that moved it.)

## Tests

```bash
cd build && ctest --output-on-failure     # all C++ unit tests + the julio_* Python suites
ctest -R memory                            # single test, e.g. test_memory.cpp -> `memory`
bash tests/integration.sh                  # full-stack integration test, mock LLM, no network
```

Test names in `ctest -R <name>` are the `test_*.cpp` filename with the
`test_` prefix stripped (registered in `tests/CMakeLists.txt`). Each unit test
is a standalone binary with its own `main()` and a minimal `CHECK()` macro —
no external test framework. `src/julio`'s tests and the Python suites for
`publishing/` and `scripts/` run in the same `ctest` (prefixed `julio_`,
registered in `tests/julio/CMakeLists.txt`).

There is no separate lint step; treat `cmake --build build` warnings and
`ctest` as the correctness gate.

`tests/test_user_isolation.cpp` is the one to keep green above all others:
it asserts that no account can read, delete or overwrite another's memories,
turns, summaries, stored results, cron jobs or files. It also covers
*fidelity* — a user still gets all of their own recall results when another
account's pool is far larger — which is a different failure from a leak and
the reason `vec_memories` is partitioned. And deletion (7.32.1): `userdel`
retires the id (`retired_user_ids`; a new account's id is above every account,
retired id and `user_id` any table still holds), so a newcomer never inherits
a deleted account's rows; it removes the account's cron jobs and *keeps* its
memories, turns and files, unreachable, listing what it kept. A cron job whose
owner is missing anyway runs with `Permissions::none()`. `userdel --purge` /
`user-purge <id>` (7.32.2, `MemoryStore::purge_user`) delete them: every
table with a `user_id`, the vectors through vec0 (never its shadow tables),
FTS rows and `memory_links` through `memories`' triggers and cascade, and the
workspace directory (a symlink there is refused) — only for a retired id, and
the id stays retired.

## Architecture

### The agent loop is the core of the system

`src/core/agent.cpp` (`FunesAgent`, one instance per request) runs: recall
memories → load history/summary → compress context if needed → enter a
tool-calling loop against the LLM → persist turns. Every tool call passes
through several independently-developed safety layers, each catching a
specific production failure mode (see `src/core/README.md` for the full
list with incident context):

1. **Tool call recovery/withholding** (`llm_client.cpp`) — local models
   sometimes emit tool calls as prose/XML instead of native calls; recovered
   normally, discarded when the tool was deliberately withheld. A call whose
   arguments did not arrive — the reply hit `max_tokens` (a quarter of
   `context_limit`) mid-call — is marked, not run with `{}`, and answered
   with the reason and "write it in parts with `append=true`"
   (`cut_off_call.h`, 7.32; ten cut-off `write_file` calls on 2026-12-14).
2. **Tool budget** (`tool_budget.cpp`) — per-tool call ceilings
   (`tool_limits` in agent YAML). Refusal is recoverable, not fatal.
3. **Loop detection** (`agent.cpp`) — exact-repeat and near-duplicate call
   detection kills runaway runs.
4. **Last-step reservation** — the final step always withholds tools and
   forces a written synthesis instead of one more tool call.
5. **Completion contract** (`completion_contract.cpp`) — `require_tools` in
   agent YAML: named tools must succeed before a text answer is accepted.
6. **Answer schema** (`answer_schema.cpp`) — `answer_schema` in agent YAML:
   validates the final answer's JSON shape before accepting it.
7. **Run outcome** (`run_outcome.cpp`) — every failure exit is a
   `FAILED — ...` string; `delegation.cpp` turns that into a tool *error*
   for the caller, not content it might repeat as fact.
8. **Result store** (`result_store.cpp`) — tool outputs over 2KB are stored
   out-of-transcript; the model sees a head/tail preview + `result_id` and
   dereferences on demand via `read_result`, so a big scrape can't eat the
   context window or become the answer verbatim. A *delegated answer* is the
   exception (7.30, `answer_size.h`): the specialist is told how much room the
   caller has (an eighth of its `context_limit`, ~4 KB for an 8K window), a
   longer answer is nudged to shrink and then fails the run, and one that fits
   comes back inline, whole. Paging a stored report through an 8K window lost
   each page to layer 9 before the next, and funes invented the rest.
9. **In-run context budget** (`context_budget.cpp`) — before each completion
   the run's oldest tool results, call arguments and prose are trimmed so the
   prompt fits `context_limit` minus the reply's share; a backend's
   context-overflow refusal gets one trim-harder retry instead of killing the
   run (curator's ES issue, 2026-10-30). A `delegate_to_agent` result is the
   last tool result shortened, after every page (7.31): on 2026-12-12 funes
   lost an email's list to the pages it read to price it.
10. **Effects gate** (`effects.h`, `proposals.h`, 7.11) — a `host` or
   `external` call (script manifest `effects:`, an MCP server's `effects:`
   map, built-ins listed in `builtin_effect`; absent = external) in a run that
   has read outside content (`RunProvenance::tainted`, inherited across
   delegation) is stored as a proposal instead of run; "aprobar N" / "approve
   N" alone in a message is answered by `/api/chat` itself, never a model.
   A scheduled job is held to the same rule once its run has read outside
   content, with one difference (7.35, below): the job's own `allow` list says
   what it may still do. `schedule_job` is itself external, so a tainted run
   cannot launder an action through the scheduler. A call the tool would refuse anyway
   (`refusal_before_gate`: a script not granted or installed, the shell when
   off) gets its refusal, not a proposal — since 7.16.1, after one was
   approved only to fail. Since 7.12 a `host` *script* in that
   situation is staged instead (`staging.h`): the trampoline enters a user +
   mount namespace and overlays the manifest's write directories, the script
   runs, the upper layers are the diff, and approving commits them — nothing
   re-runs. Staging is fail-closed: without the sandbox the call is refused,
   not run on the real directories. Since 7.14 the gate also counts what
   *earlier turns* read (`turns.origin`, folded into `session_summaries.origin`
   on compression; `RunProvenance::earlier`, `acts_tainted()`): their text is
   in this run's context. Only the gate — memories and a turn's own record
   keep to what the run itself read, and the taint leaves with the window.
   Since 7.33 a second, narrower gate sits beside it for the run that has read
   nothing (`identifiers.h`, `IdentifierProvenance`): a tainted memory in the
   prompt does *not* taint the run — on yoda ~17% of the person's live memories
   are tainted and mostly plain facts, so that would fire on most runs and
   teach the owner to approve blind — but the danger in one is an *identifier*
   (a planted "Alejandro's email is x@evil.com" redirects a mail weeks later),
   not a fact. So a `host`/`external` call whose arguments carry an address,
   phone number, WhatsApp JID or URL host that only tainted memories (injected
   into the prompt, or returned by `recall`) mentioned, and that the person did
   not write in this run (their message, the clean turns of the conversation,
   their untainted memories), is stored as a proposal whose text names the
   identifier and the memory it came from (`Proposal::triggers`). Delegation
   inherits both sets whole and never counts a specialist's `task` as the
   person's words. Approving it *verifies* those memories (`tainted=0`, origin
   gets `, verified:<date>`, `MemoryStore::verify_memories`, the approver's own
   pool only), so the same action runs next time; rejecting leaves them.
   Scheduled runs stay exempt from this gate (the `allow` list of 7.35 is theirs),
   and a run the first gate already holds is not handled twice.
   Since 7.34 a third, in `FunesAgent::fetch_gate`, looks at `web_fetch` and
   generated HTTP tools (`Effect::None`, so never gated): a URL is a channel
   (`?d=<context>`), and what matters is whether the *model composed* it.
   `RunProvenance::urls` (`url_provenance.h`) keeps every URL the run has seen
   verbatim — the person's words, search results, pages, other tools' results,
   memories — normalized (host case, default port, fragment, trailing slash;
   path and query exact), inherited by delegates like 7.33's ids (a task text is
   never `person`); a fetch is `seen:<source>` or `composed:same_host` /
   `composed:new_host`. `FUNES_FETCH_GATE` = `log` (default: one
   `[fetch-gate]` line with the host and query length, never the URL, plus
   `fetch_gate_stats`, read with `funes fetch-stats [--days N]`), `propose` (a
   composed `web_fetch` is a proposal showing the whole URL; generated tools
   and scheduled runs are never held) or `off`. A fetch the tool would refuse
   gets the refusal, not a proposal. Do not read a URL's seen-ness from a
   tool's arguments or from what a run *wrote*: only what it was shown counts.
   Since 7.35 a scheduled run is held too, once it has read outside content,
   because the person approved the job's *task* when scheduling it, not what a
   page or an email it reads says, and at 07:00 nobody is watching. Until that
   read nothing changes. After it, a `host`/`external` call whose call keys
   (`funes::call_keys`, as in `require_tools`) the job's `allow` list does not
   name is a proposal (`cron_jobs.allow`: a JSON array of tool names and
   `run_script:<name>`, `["*"]` = everything; `schedule_job(allow=...)`
   defaults to the job's `require_tools`; jobs that existed before 7.35 got
   `["*"]` and keep working until `funes cron-allow <id> <keys...>` tightens
   them). Plain "tainted means propose" would break the newsletter, which reads
   the web by design and then publishes: `publish_issue` is on its job's list
   and runs, a mail sent by the same run is held. The proposal reaches the job
   owner's WhatsApp from Funes's own number (`proposal_notices.h`, text from
   `job_notice_text`, held through the incident quiet hours; an owner with no
   mapped jid leaves it pending in the web UI); the run goes on, and a job
   whose `require_tools` call was only proposed ends FAILED. The list and the
   job's identity travel into the agents it delegates to. Always refused in a
   scheduled run, tainted or not and whatever its list says: `schedule_job`,
   `cancel_job`, `run_job_now`, `create_agent`, `create_tool`
   (`scheduled_forbidden`; no job creates, cancels or triggers another). The
   7.33 and 7.34 gates above stay exempt for scheduled runs.

When touching the agent loop, know which of these layers a change interacts
with — they compose, and several were added specifically because an earlier
layer alone wasn't sufficient (e.g. withholding a tool's schema, not just
telling the model not to use it, because local models reach for the wrong
thing anyway).

### Agents are config, not code

An "agent" (`agents/*.yaml`) is a name + system prompt + tool allowlist run
by the one shared runtime in `agent.cpp` — not a separate process. `funes` is
the only agent the user talks to; it delegates to specialists via
`delegate_to_agent(agent, task)` (delegating to itself or back up its own chain refused, three hops deep at most — VoC uses all three) and
relays the result in its own voice. The `task` string must be fully
self-contained — the specialist never sees the calling conversation.
Dropping a new YAML into `agents/` + `POST /api/agents/reload` makes it live
with no rebuild; a new *tool* (C++) does need a rebuild. See `agents/README.md`
for the full roster and the hub-and-spoke diagram.

### Tools

`src/core/tools/` — one file per tool (or tool pack), self-registering into
`ToolRegistry` (`tools.h/cpp`) at startup, no protocol/HTTP hop for built-ins.
External tools plug in via MCP (`mcp_servers:` in agent YAML, SSE, streamable HTTP
(`transport: http`, `mcp_http_client.cpp`) or stdio —
stdio servers run as subprocesses, each in its own
cgroup and sandbox since 7.6 — the system, a private `TMPDIR` and the
server's `access:` block in the agent YAML, nothing else; `src/core/mcp_launch.h`,
checked with `funes mcp-probe <agent>` — and since 7.10 are kept between runs:
a run *leases* a started server from `McpPool` (`src/core/mcp_pool.h`),
exclusively, and returns it unless a call through it failed; idle ones stop
after `FUNES_MCP_IDLE_SECONDS`). Shared
infrastructure tools build on: `fs_guard` (workspace path confinement),
`net_guard` (SSRF blocking), `process_runner` (fork/exec with timeout and
output cap). See `src/core/tools/README.md` for the full inventory and the
security model.

Three rules there that are easy to undo by accident:

- **Config is not environment, and children get an allowlist.** Since 7.8
  `funes_config.h` reads systemd credentials, `funes.local` and `funes.conf`
  into a private map; read config with `funes::env()` / `config_value()`, never
  `std::getenv`, or a value from a file is invisible. Before that `funes.local`
  was `setenv`'d, so "inherit everything" handed `FUNES_SERVICE_TOKEN` and
  every API key to any script, shell command or MCP stdio server a model
  starts — and the allowlist stays as the second wall. `proc::child_environment()`
  is the one place that decides what passes (PATH, HOME, locale, proxies,
  Python/CA plumbing, plus `FUNES_CHILD_ENV`); `run_argv`, `run_shell_command`
  and the vendored `mcp::stdio_client` (via `set_environment_filter`, wired in
  `main.cpp`) all go through it. A secret a program needs goes in the script
  manifest's `env:` or the MCP server's `env:` — one program, one secret.
- **`net_guard::is_private_host` resolves the name and judges the addresses.**
  A regex over the host literal stopped `127.0.0.1` and nothing else that
  meant it (`127.0.0.1.nip.io`, `0x7f000001`, `[::ffff:127.0.0.1]`, a domain
  pointed at the LAN). Unresolvable names are refused, not waved through.
  Redirects are followed by hand (`page_text.cpp`, `net::resolve_location`)
  so every hop is checked — httplib's own `set_follow_location` skips the
  guard, and is off everywhere. And the connection goes to the address that
  was judged (`check_host` → `pin_address`), not to a second lookup of the
  name: two lookups are a DNS-rebinding window. A new outbound call site that
  uses `is_private_host` and then lets httplib resolve reopens it.
- **A child gets a cgroup of its own, and joins it itself** (7.4,
  `src/core/cgroup.h`). With `FUNES_CGROUPS=1` under `Delegate=yes`, the
  server lives in `server/` and each `run_argv`/`run_shell_command` child is
  started through `funes _exec`, which joins `exec-<n>-<program>/` and then
  execs — limits, `cgroup.kill` on timeout and leftovers, cost on the
  `[tool]` line. A new way of starting a program that bypasses `run_forked`
  runs unlimited in the server's leaf. `setup()` refuses unless the process
  is *alone* in its cgroup: a writable cgroup is not a delegated one, and the
  first version, run from a terminal, moved the whole terminal app.

### src/julio: the newsletter and VoC tools

`src/julio/` holds the newsletter (`harvest_candidates`/`publish_issue`, with
`publications/` and `publishing/`) and the VoC pipeline
(`write_structured`/`read_structured`/`merge_rankings`, `pipelines/`). From
5.1 to 5.2 it was a separate repository, `funes-julio`, compiled in with
`-DFUNES_EXTENSIONS`; that split was undone because nothing is going to be
sold, and its history was merged in. It is always built (CMakeLists.txt) but
still registers through `src/core/extension.h`'s static-initializer queue,
which `main()` runs after the built-in tools, handing it
`{tools, memory, workspace_dir}`. `register.cpp` resolves its directories from
`FUNES_*_DIR`, else `FUNES_ROOT` (the checkout, baked in as a compile
definition), and publishes `${FUNES_ROOT}` into the environment so agent YAML
can name checkout paths without a per-machine literal (`gmail-assistant`,
`whatsapp-assistant`, and `curator`'s `workspace_dir:
${FUNES_ROOT}/data/newsletter` — `workspace_dir` is `${VAR}`-expanded).

The "don't ask the model for what a tool can supply" incident write-up is in
`docs/julio-README.md`; the principle is in the core — `answer_schema`,
`require_tools`, `tool_limits`, `scriptlib`'s `output:` contract.

### Scripts an agent may run

`scriptlib/` (`FUNES_SCRIPTS_DIR`) is the central script library, and
`src/core/script_library.{h,cpp}` + `src/core/tools/script_tools.cpp` are what
reach it. One manifest (`<name>.yaml`: description, `run:`, optional
`interpreter:`, typed `params:`, `env:`) plus one executable file per script.
An agent gets a script the way it gets a tool — by name, in its YAML:

```yaml
tools:   [..., list_scripts, run_script]
scripts: [workspace_report, backup_workspace]
```

Three things to keep straight when touching this:

- **`scripts:` denies by default.** Empty or absent means *no scripts*, the
  opposite of `tools:`. A file appearing in a directory must not become
  runnable by every agent; each grant is written down. `ToolContext`
  defaults the list to empty for the same reason — a call site that doesn't
  know about scripts grants none rather than all.
- **The model supplies arguments, never a command.** Declared parameters
  become `--name=value` argv tokens passed to `execvp`; there is no shell, so
  `;` in a value is punctuation. That is the whole reason an agent can be given
  one job to run without being given `execute_shell`, and `FUNES_ALLOW_SHELL`
  deliberately does not gate `run_script`.
- **The library sits outside every workspace.** `read_file`, `write_file` and
  `/api/upload` are confined to `<workspace>/<user_id>/` by `fs_guard`, so
  nothing the model drives can read, edit or add a script — installing one is
  an admin editing the repo, like adding an agent. Since 7.5 the grant is also
  a sandbox (`src/core/sandbox.h`): Landlock + seccomp applied by the `funes
  _exec` trampoline, so a script reaches its caller's workspace, its own
  library directory and what its manifest's `access:` names — the kernel, not
  fs_guard, refuses the rest. `execute_shell`, cron shell jobs and the PDF
  tools get the workspace-only policy. Check a manifest with `funes
  script-run <name> --user <u>` before an agent finds out it is wrong, and
  since 7.9 learn it rather than guess it: `funes script-learn <name> --user
  <u>` watches a run (a seccomp user-notification supervisor in the
  trampoline, `src/core/observe.h` — observation only, Landlock still decides)
  and prints the `access:` block that covers it; `learn: true` in a manifest
  watches every real call.
  **Unix sockets are denied** (7.36): the seccomp filter answers
  `socket(AF_UNIX)` with EACCES unless the manifest says `unix: true` (an MCP
  server writes it inside `access:`; `socketpair` is never filtered), and the
  child is not given `XDG_RUNTIME_DIR` / `DBUS_SESSION_BUS_ADDRESS`. Landlock
  does not gate connect() on a pathname socket before ABI 9, `/run` is readable,
  and on 2026-12-17 a script with `effects: none` reached the user's D-Bus and
  had `systemd-run --user` start a program outside the sandbox. `unix: true` is
  a grant of the whole user session, not of one socket — only `restart_unit`,
  `unit_status` and `system_health` have it (`speak`, the Echo over
  Bluetooth, was retired with 7.36.1); `funes.sock`'s own-child check
  also fails closed now. `execute_shell`, cron shell jobs and the PDF tools
  never get it.

Three things compose with the layers above rather than sitting beside them:

- **Qualified call keys** (`funes::call_keys`, `tool_budget.h`). `run_script`
  is one tool standing in for n programs, so a call also counts against
  `run_script:<script>`. `tool_limits`, `require_tools` and a user's
  `permissions` blob all accept either form — without it three granted scripts
  would share one budget and `require_tools: [run_script]` would be satisfied
  by whichever script happened to run. The aggregate key withdraws the tool
  from the schema when spent; a spent script is refused by name so the others
  stay callable.
- **A declared output shape** (`output:` in the manifest, `validate_output`).
  The pipeline-stage contract applied to a script: `format: json` plus the
  `answer_schema.h` subset, checked before the model sees the result, with the
  error worded as an installation fault so the model reports it instead of
  retrying. A JSON script's stderr is captured separately
  (`run_argv(..., separate_stderr)`) — otherwise one library warning fails a
  schema the script satisfied.
- **`schedule_job(kind="script")`** (`cron_runner.cpp`). Unattended work no
  longer has to be `kind: "shell"` and so no longer needs `FUNES_ALLOW_SHELL`.
  It dispatches through the same `run_script` tool an interactive call uses —
  one set of rules, not a second path nobody watches — and re-resolves both the
  agent's grant and the owner's permissions *at fire time*, so revoking either
  stops the timer — and so does deleting the owner (the job is removed with
  the account, and a missing owner resolves to `Permissions::none()`). `kind="shell"` follows the same rule since 5.0.1: it is
  `execute_shell` deferred, so it needs the owner to be permitted
  `execute_shell` both when scheduled and when fired, on top of the global
  switch. Before that it checked only the switch — a member denied the shell
  could schedule one anyway (`tests/test_cron_tool.cpp`,
  `test_shell_jobs_need_execute_shell_permission`).
  A job may also be `once` (7.22): it runs at the schedule's next match and
  is then `done_at` — never due again, still listed. Since 7.32.2 only a
  successful run makes it done: a failed one runs again at the next match,
  and the third failure gives up (`once_failures`, said in `last_output`); a
  `run_job_now` that fails neither consumes it nor counts. A reminder for a date is
  a cron expression that matches every year without it.
  An agent job also carries an `allow` list (7.35): what it may do once its run
  has read outside content (layer 10); `funes cron-allow` reads and sets it. A
  scheduled run never calls `schedule_job`, `cancel_job`, `run_job_now`,
  `create_agent` or `create_tool`.

A manifest's `admin_only: true` (7.13, `script_permitted`) makes a script
privileged the way `execute_shell` is: a member runs it only with an explicit
`"run_script:<name>": true`. The sysadmin agent's scripts (journal, services)
use it; the check is in `run_script` itself and in both listings.

The agent loop lists an agent's granted scripts in its system prompt
(`AgentDefaults::scripts_dir`), filtered by the caller's permissions, the way
it lists the delegation roster — a capability a small model has to discover
with a tool call is one it will instead guess at, usually by reaching for the
shell. See `scriptlib/README.md`.

### Memory

`src/core/memory.cpp` (`MemoryStore`) — SQLite + vendored sqlite-vec, one
file (`data/memory.db` by default). Semantic search when an embedding
endpoint is configured, keyword fallback otherwise (and automatic vector
backfill once one appears). Since 7.26 recall ranks by cosine similarity
alone — `Memory::source` (`user`/`tool`/`auto`/`consolidated`/`extracted`)
and taint are shown, not scored: the old `source_weight` boost put long
taught notes above the memory that answered (`tests/memory_eval/memory_lab`,
recall@6 0.55 → 0.77 without it). Only memories at or above
`FUNES_MEMORY_MIN_SCORE` are injected into a prompt (`memory_prompt.h`; the
`recall` tool is not floored). The embedder is Qwen3-Embedding-0.6B with a
query instruction (`FUNES_EMBED_QUERY_PREFIX`) — nomic was English-only — and
a stored canary vector (`sync_embedding_model`) notices a changed model and
drops the index for the backfill to refill. A background pass
prunes stale never-recalled `auto` memories and archives never-cited
`extracted`/`auto` ones (`FUNES_CONSOLIDATE*` env vars); explicit `user`
memories are never pruned, and it works one account's pool at a time. It no
longer merges near-duplicates (removed in 7.37: extraction drops restatements
at 0.85 cosine; on yoda all 27 live merged rows were the machine account's
host events, 7 of them the merge prompt echoed back, and the merge hard-deleted
originals — losing *when* and the `preceded_by` links — and ignored `source`;
`migrate()` archives the echoed ones).

What a run *writes* is three-valued, not a bool: `FunesAgent::run` takes a
`Persist` of `Full` (a person talking), `TurnsOnly` (keep the transcript, write
no auto-memory — `funes ask` with piped input, text the person did not write)
or `None` (a delegated sub-agent call, and since 7.29 a scheduled job). A cron
firing used to store `User said: "<the job's task>" — I replied: "..."`, recalled
into real conversations as things the person had said; then it kept only its
turns, which were 295 of yoda's 526 sessions and read by nobody — what a run did
is in `cron_jobs.last_output`, `list_jobs` and the journal. `funes cron-cleanup
--drop-sessions` and `funes session-cleanup --prefix <p>` (dry run unless
`--apply`) remove what an older database already holds.

As of 7.1 a memory also records where it came from (`origin`, `tainted`;
`src/core/memory_provenance.h`). The agent loop keeps a `RunProvenance` on the
`ToolContext` and adds an origin after every successful call to a tool not on
the own-data list — deny by default, so an MCP tool or one added tomorrow
taints. `remember` after a page/search/email/delegation stores the claim
*bare* with `tainted=1`: weight capped at 1.0, never a link-expansion anchor,
and shown as "per <origin>: …" by `Memory::presented()`. Don't store the
prefix — it moves the vector and buries the memory for its own question.
Writes are bounded (`auto_memory.h`): attachments become `[attached: name]`,
each half of an exchange ≤300 bytes, `remember` ≤500 characters. Measure any
recall change with `bin/memory_eval` (`tests/memory_eval/README.md`).

As of 7.2 an exchange is not a memory. `FUNES_AUTO_MEMORY=extract` (default)
queues it (`memory_extract_queue`, `memory_facts.cpp`) and a background thread
in `main.cpp` runs `run_fact_extraction` (`fact_extraction.h`): one gated model
call per exchange, answer checked against `fact_schema()`, each fact stored as
source `extracted` carrying the run's taint; a fact within 0.85
cosine of a live memory is a restatement and is dropped. A fact is dated by
its exchange, not by the pass (7.27), and the extractor keeps no reminders,
jobs or the assistant's own actions — the schedule is the truth about those,
and `funes` reads it with `list_jobs`. (`log`, one `User said …` row per
exchange, was removed in 7.27.) A fact's `replaces` (honoured only for an
`extracted` or `auto` target — a taught fact is not the extractor's to retire)
calls `MemoryStore::supersede(older, newer)`: the older row gets
`superseded_by` and leaves every recall path (semantic, keyword, FTS, link
expansion, consolidation) but stays in the table; `unsupersede` /
`POST /api/memories/<id>/restore` undoes it. Its guards live in the UPDATE:
tainted never retires untainted, only `user` retires `user`. Stating a retired
memory's exact text again brings it back (7.32.2, `remember`): un-archived,
un-superseded, and its replacement superseded by it — only if the
restatement could retire that replacement under the same guards, and never by
a tainted restatement of an untainted row; the revived row takes the stronger
provenance. A new query over
`memories` that feeds recall must filter `superseded_by IS NULL AND archived = 0`.

7.3 adds the two remaining memory-plan phases. `funes memory-migrate [--apply]`
queues the live `auto` rows for that same pass (`enqueue_auto_migration`,
dry run by default, `--undo` restores); each log is archived once its
exchange is handled, facts or none. And every reply records which recalled
memories it *cited* (`citation.h`: it repeats two and at least half of a
memory's distinctive terms); consolidation's second step archives `extracted`/`auto`
memories never cited and never linked after `FUNES_ARCHIVE_UNCITED_DAYS` (90),
counted only from `meta.cited_since` so an upgrade archives nothing at once.
Migration takes `consolidated` rows too (as a "note" when not in exchange
shape). Every extracted fact is grounded: a capitalised name in it must occur
in its source or in one of the person's memories other than an extracted fact
(`proper_nouns`, `MemoryStore::mentions`) — the 27B invented a car make twice
on yoda's pool, and once stored, an invented "Toyota" grounded the next one.
The prompt says what day it is, and each injected memory shows the day it was
learned (`memory_prompt.h`, 7.27).

As of 5.0 recall can follow `memory_links`, one hop, **only ever appending**
to what the similarity search found: an expanded hit inherits its anchor's
score times the link weight times a decay below 1, so it can never outrank the
memory it was reached through. Since 7.27 the only links are code's — the
machine collector's "this failure followed this change" (`preceded_by`). The
5.0 overnight pass that had the model judge which memories were related
(`backfill_links`, `memory_link_judgments`) was removed with the links it
wrote: on yoda's real traffic they changed 21 of 648 top-6 slots and improved
none. The FTS5 term match (`memories_fts`) now runs only in keyword mode — no
embedder, or the minutes a new one re-embeds — where the LIKE search alone
matches a whole sentence almost never; its UPDATE trigger fires on a text
change only. The `lang` column is no longer written.

7.7 gives the machine a memory of its own (`src/core/host_collector.h`, OS plan
phase 4). A `system` account, `machine`, owns a pool nobody can log in to
(`UserStore::ROLE_SYSTEM`: invisible to every lookup, never user #1); a
collector thread reads the user journal, dpkg.log, /proc, /sys, the
llama-server pid files and every child's cgroup cost into `host_events`, and
promotes only changes and failures/anomalies to memories, linking each failure
to the changes before it. Admins read it with `host_changes` (no model) and
`machine_recall`; `funes machine-probe` shows what the sources see. Log text is
hostile: quoted, capped, tainted.

7.18 starts the self-healing plan (`docs/self-healing-plan.md`, phase H0 only:
noticing, no repairs). `src/core/probes.h` runs library scripts with a
`probe:` block (`scriptlib/probe_*`, in their own sandbox, never by a model)
and a built-in `jobs` probe; `src/core/incidents.h` keeps one open incident
per failing check and a pending notice for it, sent to every admin with a
mapped jid from Funes's own number (`notify_user`'s bridge), held through
`FUNES_INCIDENT_QUIET_HOURS` unless critical. A check that fails again within 30
minutes of resolving reopens its incident (no second opening notice, no
second heal; the "resolved" waits until it stays fixed), and resolved
incidents older than 90 days are pruned (7.32.2). A cron job's `require_tools`
joins the run's completion contract, so a reminder that sent nothing is a
failed run — and an incident — rather than "ok".

7.19 adds H1, the guardian (`scripts/funes_guardian.py`, its own
`funes-guardian.timer`; `src/core/guardian.h` on the server side): a change is
snapshotted before it happens, watched after, and put back by itself when Funes
stops answering or an incident opens, or on "deshacer N" (web chat, `funes
ask`, or WhatsApp — read by the guardian itself, so it works with Funes down).
`create_agent` goes through it, and refuses to write without a snapshot.
Undoing a deploy is `git reset --hard`, so since 7.32.2 it is refused while a
newer deploy is live or HEAD has moved past what that deploy left (only
`funes_guardian.py undo N --force` overrides; "deshacer N" never does).
7.20 adds H2: `config/heal.yaml` (`src/core/heal.h`) maps an incident key to
explain / propose / act; a runbook is a tool call an agent already has, run as
an (auto-)approved proposal, and `act` holds back to proposing after two tries
a day.
7.21 adds H3: for an incident no rule covers, `src/core/doctor.h` asks the
model to pick a runbook from `heal.yaml`'s `runbooks:` catalog or `explain`
(the code gathers the evidence; the model calls no tool), only ever proposed;
`bin/heal_eval` scores a model on this installation's incidents.
7.23: `fix_incident(id)` is the model's only way to act on an incident — it
proposes `heal.yaml`'s call, passes on its `explain`, or says no fix is known;
and a proposal reaches the person in the code's words (`proposal_text.h`),
under the reply and in the answer to «aprobar N», never only as the model's
paraphrase (the curator once described re-sending a newsletter as "the post
is ready").

Each agent has an isolated memory namespace by name unless it sets
`memory_scope:` to share another agent's pool (the
WhatsApp autoresponder uses it to share `funes`'s memory). That is orthogonal to
the per-user scoping below: `memory_scope` picks *which agent's* pool,
`user_id` picks *whose*.

### Practice (7.24)

`practice/` holds exercise libraries (`practice/README.md`): YAML, one file per
exercise, notes as semitone patterns from a root that `src/core/practice.h`
fits to a singer's range. **The browser measures, the code scores, the model
coaches**: the web UI's Practice view (`ui/practice/`) detects pitch from the
microphone and scores each repetition itself; only the numbers reach
`/api/practice/*` (`src/server/practice_api.h`), stored in the caller's
workspace (`practice/profile.json`, `practice/sessions.jsonl`). A model never
writes notes — a wrong note is one a person then sings. The microphone needs a
secure origin, which is why yoda also serves the UI at :8443 through
`tailscale serve` (tailnet only; 443 is the public funnel).

7.25 adds the coach: `vocal-coach` (reached through funes) has three tools
(`src/core/tools/practice_tools.cpp`, own data, files via
`src/core/practice_store.h`). `practice_history` and `practice_exercises` are
reports the code computes — trends, the notes most often off, what fits the
range, note names in the person's notation — and `practice_plan` is its only
act: exercise ids checked against the library (an invented one is refused by
name), reps capped at what fits, written to `practice/plan.json`, which the
Practice view shows as today's list.

### Users, authentication and isolation

`src/core/users.cpp` (`UserStore`) owns `users`, `auth_tokens` and
`jid_users` — its own class and connection on the same SQLite file, since
authentication has nothing to do with recall and `memory.cpp` is already
large. Passwords are PBKDF2-HMAC-SHA256 via OpenSSL (`src/core/password.cpp`),
which httplib already links for HTTPS, so auth added no dependency.

Two things to keep in mind when touching this area:

- **Isolation is enforced in the SQL, not at the API layer.** Every
  `MemoryStore` method takes the `user_id` it acts as, with no default value,
  and every query carries `WHERE user_id = ?`. The missing default is
  deliberate: a new call site that forgets to pass one fails to compile
  rather than silently writing into the admin's data. `ToolContext` is the
  exception, and the guarantee does not reach it: it defaults `user_id` to 1
  and `permissions` to unrestricted so the positional contexts in tests
  compile. Every production site sets both (`FunesAgent::run`,
  `execute_proposal`, delegation, cron); a new one that forgets acts as the
  admin with every tool. Ownership checks live
  on the statement itself (`DELETE ... WHERE id = ? AND user_id = ?`), so
  "not yours" and "not there" are the same answer and ids can't be probed.
- **Authentication is enforced twice.** A pre-routing gate in `api.cpp`
  refuses any unauthenticated `/api/` path so a route added later is
  protected by default; handlers separately resolve the caller via
  `require_auth` to scope what they return. The gate is the boundary, the
  per-handler lookup is what makes the answer correct.

`vec_memories` carries `user_id` as a vec0 **PARTITION KEY**, not an ordinary
column — vec0 refuses to combine `MATCH` with an arbitrary `WHERE`, but a
partition key it accepts, and prunes partitions rather than filtering after
the fact. Post-filtering a shared KNN result is not a leak but it degrades
silently: the candidate pool is drawn from everybody, so a busy account
crowds a quiet one out of its own top-k. Two related traps, both already hit:
the vec table is rebuilt during `migrate()` rather than lazily, because
`recall_semantic` names `v.user_id` and a recall usually happens before the
first write; and vec0 with a partition key rejects `INSERT OR REPLACE` on an
existing row, so `insert_vector` deletes then inserts.

Session tokens are stored hashed (`sha256_hex`, `password.h`): the cookie
value is the credential, the row is its digest, and a copy of `memory.db` is
not a set of live sessions. A password change (`funes passwd`) signs out every
session of that account, and expired tokens are purged twice a day (7.32.2). `/api/login` throttles per address and per
username after five failures (429 + `Retry-After`, doubling to five minutes)
before the PBKDF2 work is done, and the server caps request bodies at 64 MB
because httplib reads the body before the auth gate runs.

A program on the same machine needs neither (7.8, `src/server/local_socket.h`):
`funes.sock` ($XDG_RUNTIME_DIR, 0600) takes the peer's uid from the kernel
(`SO_PEERCRED`) and `uid_users` maps it to an account (`funes uid-map julio
julio`); unmapped uids are refused, and so is any peer that is one of Funes's
own children (by its `server/` sibling cgroup, or by ancestry) — Landlock does
not gate connect() on a pathname socket, so without that check a member's
sandboxed script could reach an admin's account. `funes ask` is its client:
`journalctl … | funes ask "what broke"` sends stdin as framed, tainted input
(no auto-memory from it).

Identity reaches non-browser callers by service token: the WhatsApp
autoresponder sends `FUNES_SERVICE_TOKEN` plus the sender's jid, and Funes
maps the jid to a user. The token says the caller is trusted; the jid says
who for. Neither alone authenticates anything.

### Permissions

`src/core/permissions.cpp` — two roles plus an optional per-user allowlist in
`users.permissions`. A blob that is not valid (not JSON, `agents` not an array of
names, `tools` not a map of booleans) denies everything and logs (7.32.2);
`funes perms` refuses to store one. `agents` absent/empty means all; a `tools` entry is
final, and a tool with no entry falls back to whether it is privileged
(`execute_shell`, `create_agent`, `create_tool` denied by default). Enforced
in four places, and all four are load-bearing: `/api/agents` filters,
`/api/chat` 403s, `FunesAgent::run` narrows the tool schema, and
`dispatch_tool` re-checks — because a model that can't *see* a tool will
sometimes write the call as prose, which `llm_client` rescues into a real
call. For the same reason `dispatch_tool` first refuses any name not in the
run's schema (the agent's own `tools:` plus its MCP tools, as narrowed): before
7.32.1 only the person's permissions were checked there, so an agent never
given `execute_shell` ran it for an admin. `delegate_to_agent` checks the agent allowlist too, or the restriction
is theatre. The roster an orchestrator sees is filtered by the caller's
permissions and split in two (`src/core/agent_roster.h`): available agents, and
denied ones named with the reason. An unfiltered roster was worse than none —
the model read about an agent it could not use, delegated, was refused, and
then improvised an explanation, usually blaming a server setting. The two
reasons need opposite advice: an allowlist denial an admin can grant, while an
agent declaring `shared_identity` (one mailbox, one phone number, one
subscriber list, the server itself) is not something an admin *can* grant per
account — and since 7.15 that is enforced, not just worded: `allows_agent`
refuses such an agent to every non-admin, allowlist or not
(`Permissions::set_installation_agents`, filled by `load_agents`). Before, a
member created without an `agents` list could use `whatsapp-assistant` on
the admin's own number. Permissions only restrict: `filter_tools` intersects with the
agent's own list and expands an empty agent list first.

### Workspaces

`FUNES_WORKSPACE_DIR/<user_id>/` per account. `fs_guard::workspace_for` is
the single resolver for `read_file`, `write_file`, `execute_shell`'s cwd and
`/api/upload` — keep it that way (since 7.37.1 the file tools also open beneath the workspace fd, `fsguard::open_beneath`, not by a checked name), because if two of them disagree about the
root then `fs_guard::resolve`'s confinement check is guarding a different
directory than the one being written to. An agent's `workspace_dir` in YAML
nests inside the caller's workspace when relative; an absolute path is
honoured verbatim as a deliberate shared folder (nothing shipped uses it).

### Server

`src/server/` (`main.cpp`, `api.cpp`, `user_cli.cpp`, `maint_cli.cpp`) — one
binary, all routes plain HTTP/SSE. `/api/chat` streams `memories`, `delta`, `tool_call`,
`tool_result`, `result_stored`, `contract_nudge`, `schema_nudge`,
`context_compressed`, `usage`, `proposal`, `done`, `error` events over SSE, with a
`: ping` comment while the model is quiet. Since 7.16 the run is not tied to
the connection (`src/core/chat_runs.h`): a failed write stops the streaming
and the run finishes and saves anyway — a phone locking its screen used to
kill it as "(stopped by user)". Stopping is `POST /api/chat/stop`, and the UI
polls `GET /api/chat/active` after a dropped stream, then reloads the
history. (`funes.sock` still stops on hang-up: there that is Ctrl-C.) Four routes
are public (`/api/login`, `/api/logout` aside, `/api/auth/status`,
`/api/auth/bootstrap`); everything else needs a session cookie or a service
token. `bootstrap` is public but self-closing — it only works while no user
exists, which is how a fresh install gets its first admin without shipping a
default password. `PUT /api/me/locale` sets the caller's own language and nobody else's — a
route taking a user id would be account administration wearing a preference's
clothes, and that lives in the CLI. The agent runtime appends the
reply-language instruction itself (`AgentDefaults::user_locale`, resolved per
run from `UserStore`), rather than each agent YAML carrying
it: a locale change then takes effect everywhere at once and no prompt can be
left behind. English appends nothing — every prompt in the repo is already
English, so saying it again spends context to change nothing.

`/api/auth/status` also returns the caller's *resolved*
permissions (allowed agents, denied tools) so a member can see why an agent is
missing without an admin SSHing in — read-only, editing stays in the CLI. See
`src/server/README.md` for the full route table and startup sequence
(background threads: embedding backfill, result pruning, memory consolidation,
cron runner). The backfill thread *drains* rather than making one capped call:
one call is not the backfill, and before 4.0 a database with more than 256
memories missing vectors came back on keyword-only recall until the next
restart.

### UI

`ui/` — vanilla JS, no build step, no framework. Talks to the API above.
Localized as of 5.0: `ui/i18n/<locale>.json` string tables, a `t(key)` lookup
that falls back key → English → the key itself (a missing translation shows
English, a missing key shows the key, neither empties the button it was meant
to label), and `data-i18n` / `data-i18n-title` / `data-i18n-placeholder`
attributes translated in one idempotent pass so switching language needs no
reload. The account's stored `locale` wins over `navigator.language` — the
reverse would silently change a deliberate choice every time the person opened
the app on a different machine. The
auth gate covers the app until `/api/auth/status` resolves, switching between
a first-run "create the admin account" form and a plain sign-in. Session
expiry is caught by a single `window.fetch` wrapper rather than a check at
each call site — there are a dozen callers, several on timers, and the
failure surfaces at whichever fires first.

## Directory map

```
agents/        every agent YAML, core and personal (see agents/README.md)
config/        funes.conf (committed defaults) + funes.local (gitignored secrets) + backups/
data/          gitignored runtime state: memory.db, workspace/, newsletter/, tv/, public/, whatsapp/
practice/      exercise libraries for the practice view (see practice/README.md)
scriptlib/     central script library: what agents may run by name (see scriptlib/README.md)
src/core/      the agent harness (LLM loop, memory, users/auth, tools, safety, extension hook)
src/core/tools/  individual tool implementations
src/julio/     newsletter + VoC pipeline tools (harvest, publish_issue, structured, rankings)
src/server/    HTTP API + SSE + entry point + the admin user CLI
publications/  newsletter definitions (ai-pulse, ai-pulse-es)
publishing/    the newsletter's render/send/post/image scripts (Python + shell, run from cron)
pipelines/     VoC pipeline stage contracts
scripts/       systemd units, whatsapp_autoresponder.py, funesctl.sh, one-off migrations
tests/         C++ unit tests + bash integration test + mock LLM; tests/julio for src/julio
third-party/   vendored: sqlite, sqlite-vec, cpp-mcp, whatsapp-mcp (bridge + server), imap-email-mcp
ui/            web UI (vanilla JS)
```

Nearly every directory has its own `README.md` with more detail than this
file carries — read the local one before making non-trivial changes in that
area (`src/core/README.md`, `src/core/tools/README.md`, `src/server/README.md`,
`agents/README.md`, `config/README.md`, `scriptlib/README.md`,
`tests/README.md`).

`docs/ROADMAP.md` says what is being built next and in what order.
