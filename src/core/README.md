# src/core/

The agent harness -- the deterministic C++ runtime that controls what AI agents
can do, when they must stop, and what counts as success or failure. The model
produces text and tool calls; this code decides whether to execute them.

## Module map

### The agent loop

| File | Purpose |
|---|---|
| `agent.h/cpp` | `FunesAgent` -- the central class. One instance per request. Runs memory recall, context compression, the tool loop, and persistence. |
| `agent_config.h/cpp` | Parses YAML agent definitions into `AgentConfig` structs. |
| `funes_config.h` | Loads layered config (credentials, funes.local, funes.conf) into a private map at startup — not the environment (7.8). Read it with `funes::env()`, never `std::getenv`. |

### Users and authentication

| File | Purpose |
|---|---|
| `users.h/cpp` | `UserStore` -- accounts, session tokens, WhatsApp jid mapping. Its own class and connection on the same SQLite file; authentication has nothing to do with recall. |
| `password.h/cpp` | PBKDF2-HMAC-SHA256 via OpenSSL (already linked for HTTPS). Self-describing stored form, so the cost can be raised without invalidating existing hashes. Malformed hashes fail closed. |

### LLM communication

| File | Purpose |
|---|---|
| `llm_client.h/cpp` | HTTP client for OpenAI-compatible and Anthropic APIs, with streaming. Handles Qwen quirks, tool-call recovery from prose, and tool schema withholding. |

### Memory

| File | Purpose |
|---|---|
| `memory.h/cpp` | `MemoryStore` -- SQLite + sqlite-vec. Long-term memories with semantic search, conversation turns, rolling summaries, tool results, cron jobs. Thread-safe, graceful degradation to keyword search. Every method takes the `user_id` it acts as -- deliberately with no default, so a new call site that forgets one fails to compile rather than writing into the admin's data. |
| `memory.h/cpp` (5.0, 7.27) | `memory_links` between two of one account's memories; recall runs the flat search first and then an **append-only** one-hop link expansion (an expanded hit inherits `anchor.score x weight x 0.6`, so it cannot outrank the memory it was reached through). Since 7.27 only code writes links (the machine collector's `preceded_by`); the model-judged `backfill_links()` pass and its links were removed after `tests/memory_eval/memory_lab` found they improved nothing. `memories_fts` (FTS5) fills keyword-mode recall only. |

### Safety mechanisms

| File | Purpose |
|---|---|
| `sandbox.h/cpp` | Landlock + seccomp for every child, applied by the `funes _exec` trampoline (7.5): the system read-only, the caller's workspace and a private temp dir read-write, a manifest's `access:` on top, signals and abstract unix sockets scoped (ABI 6). Since 7.36 `socket(AF_UNIX)` is EACCES in the seccomp filter unless the policy has `unix_sockets` (`unix: true`): Landlock cannot gate pathname connect() before ABI 9, and a unix socket under `/run` reached the user's systemd and D-Bus — a script ran `systemd-run --user` and left the sandbox (2026-12-17). `socketpair` is not filtered; x86_64/aarch64 only, like the rest of the filter. `local_peer.cpp`'s `is_own_child` (who may use `funes.sock`) is the second wall and fails closed when it cannot read the peer. |
| `completion_contract.h/cpp` | Tools that must succeed before an answer is accepted. Prevents "described the work" from passing as "did the work." |
| `tool_budget.h/cpp` | Per-tool call ceilings. Refuses over-budget calls and withholds tool schemas to force synthesis. Also owns `call_keys`: the keys a call counts against, which for `run_script` include `run_script:<script>` so a budget, a completion contract or a permission entry can name one program rather than the tool that runs all of them. |
| `tool_log.h/cpp` | One stderr line per tool call: `[tool] <agent> (depth N) <call key> args=<shape: key types and lengths, URL hosts, never content (7.34.1)> → ok / error: … / refused: budget spent / refused: permissions`. The loop also logs a tool withdrawn from the schema by its budget and the last-step withholding, so "the tool wasn't available" can be told apart from "it was called and failed". |
| `mcp_result.h` | The text a model sees for an MCP tool result: every content block, not only the first (7.37.3). Several JSON blocks — FastMCP's shape for a returned list — become one JSON array; other text blocks are joined by newlines; a non-text block is named; empty content falls back to `structuredContent`. |
| `answer_size.h/cpp` | How long a delegated answer may be (7.30): an eighth of the caller's `context_limit`, told to the specialist in its task, nudged then failed past it; `delegate_to_agent` results are then inline, never stored. |
| `cut_off_call.h/cpp` | A tool call whose arguments did not arrive (7.32): the reply hit max_tokens mid-call, or they were not a JSON object. The loop answers it with the reason and, for `write_file`, how to write in parts (`append=true`), instead of dispatching `{}`; it is not counted as an identical repeat. |
| `run_outcome.h/cpp` | Structured failure signals (`FAILED -- ...`) detectable by delegation. Prevents raw tool dumps from becoming answers. |
| `answer_schema.h/cpp` | JSON shape validation on final answers. Extraction handles fenced blocks, wrapped JSON, bare objects. |
| `context_compressor.h/cpp` | Folds old conversation turns into a rolling summary when approaching context limits. |
| `context_budget.h/cpp` | Keeps one run's own transcript inside the window: before each completion, trims the oldest images, tool results, call arguments and reply prose (never system, user or the step in progress). Also recognises a backend's context-overflow refusal for the one retry. |
| `result_store.h/cpp` | Stores large tool outputs out-of-transcript with head/tail previews and `read_result` dereference. |

### Tools

| File | Purpose |
|---|---|
| `tools.h/cpp` | `ToolRegistry` -- in-process tool dispatch with OpenAI-format schema generation. |
| `script_library.h/cpp` | The per-agent script allowlist: manifests in the central library (`scriptlib/`), the `[a-z0-9_-]` name alphabet, argv construction from declared parameters, and `validate_output` -- the pipeline-stage shape contract applied to a script's stdout. What an agent gets *instead of* `execute_shell`: a named program with typed arguments and a checked result, rather than a command line. `scripts:` in agent YAML denies by default, the opposite of `tools:`. |
| `tools/` | Individual tool implementations. See [tools/README.md](tools/README.md). |

### Scheduling

| File | Purpose |
|---|---|
| `cron_runner.h/cpp` | Background poll thread that fires due cron jobs: agent tasks, library scripts (`kind="script"`, dispatched through the `run_script` tool so a scheduled run passes exactly the checks an interactive one does, with the grant and the owner's permissions re-resolved at fire time), or shell commands. |
| `cron_schedule.h/cpp` | Pure-function cron expression parser and next-run calculator. |

### Extensions

| File | Purpose |
|---|---|
| `extension.h/cpp` | Registration queue for self-registering tool packs. Static initializers queue; `main()` applies once with `{tools, memory, workspace_dir}`. Used by `src/julio/` (`publication`, `pipeline`, `harvest`, `issue`, `structured`, `rankings`), which was a separate repository from 5.1 to 5.2. |

### Utilities

| File | Purpose |
|---|---|
| `text_utils.h/cpp` | UTF-8 validation, safe truncation, image MIME detection, crash-safe JSON dump. |
| `base64.h/cpp` | Base64 encode/decode for image attachments. |

## How the pieces fit together

A request flows through the system like this:

```
HTTP request
  -> auth gate: valid session cookie or service token, else 401
  -> handler resolves the caller (require_auth) -> user_id
  -> FunesApi creates FunesAgent(config, tools, memory, defaults)
    -> run(message, session, user_id, ...)
      0. ToolContext carries user_id into every tool, including delegation
      1. Recall relevant memories (semantic search, this user's partition)
      2. Load conversation history + rolling summary
      3. Compress context if > 70% of limit
      4. Build prompt: system + memories + summary + history + user message
      5. Enter tool loop:
         LLM completion -> tool call? -> dispatch -> feed result -> repeat
         Before each completion: trim the run's oldest material to fit
         (context_budget); on a context-overflow refusal, trim harder, retry once
         Safety checks at every step:
           - Tool in this run's schema? (agent allowlist + MCP, narrowed by
             permissions; a rescued prose call to any other tool is refused)
           - Caller permitted? (per call key)
           - Over budget? (tool_limits)
           - Same call 3x? (refused; 4x withdraws the tool)
           - Same tool too many times? (default ceiling, refused like tool_limits)
           - Trying to finish early? (completion contract)
           - Answer wrong shape? (answer_schema)
           - Last step? (reserve for synthesis)
      6. Persist turns + auto-memory
      7. Report context usage
```

## Safety mechanism layering

Each layer catches a specific failure mode, developed incrementally from
production incidents (all documented in comments with dates):

1. **Tool call recovery + withholding** (llm_client) -- local models sometimes
   write tool calls as JSON/XML in prose. Recovered on normal turns, discarded
   when tools are withheld, preventing loophole abuse.

2. **Tool budget** (tool_budget) -- per-tool ceiling. Refusal is recoverable;
   the model is told to conclude from what it has. After refusal, schemas are
   withheld on the next turn.

3. **Loop detection** (agent.cpp) -- exact-signature (3rd identical call
   refused, 4th also withdraws the tool; since 2026-10-26, was a kill) and
   near-duplicate (same tool name more than max(max_steps, 6) times). Since
   2026-10-26 the near-duplicate count is a default `tool_limits` ceiling for
   any tool without one: refused and withdrawn, not killed. It kills only when
   a declared limit is set above it.

4. **Last-step reservation** (agent.cpp) -- final step always withholds tools
   and sends a "synthesize now" notice.

5. **Completion contract** (completion_contract) -- required tools must succeed.
   Early answers get nudged; exhausted budget produces `FAILED --`.

6. **Answer schema** (answer_schema) -- JSON shape validation on final answer.
   Shares nudge budget with completion contract. A rejection on the last step
   adds one more synthesis-only step, so the nudge can be answered (tools stay
   withheld; the nudge budget caps the extension).

7. **Run outcome** (run_outcome) -- every failure exit carries `FAILED --`
   prefix. `delegation.cpp` turns this into a tool error instead of content.

8. **Result store** (result_store) -- large outputs stored by reference, not
   inline. Prevents a 50KB web scrape from becoming the answer.

9. **Context compression** (context_compressor) -- automatic and manual, keeps
   conversations alive indefinitely within fixed context windows.

10. **In-run context budget** (context_budget) -- compression runs once, before
    the loop; nothing bounded what a run piles up while it runs. On 2026-10-30
    curator's ES issue died at step ~26 with llama.cpp's "request (32849
    tokens) exceeds the available context size (32768 tokens)". Before every
    completion the prompt is held to `context_limit - context_limit/4` (the
    reply's max_tokens comes out of the same window) by shortening, oldest
    first: images, tool results, old calls' arguments (kept as a JSON stub so
    the call→result pairing stays valid), assistant prose. System and user
    messages and the step in progress are never touched. The chars/4 estimate
    is scaled by the ratio the server's reported `prompt_tokens` reveals; if
    the server still refuses, the ratio is taken from the refusal, the trim
    re-run and the call retried once. Logged as `context trimmed` and emitted
    as `context_trimmed`.


11. **Identifier gate** (identifiers, memory_provenance, agent.cpp `dispatch_tool`,
    7.33) -- the effects gate (`effects.h`) needs a run that read outside content,
    and a tainted *memory* in the prompt does not make one (about 17% of
    yoda's live memories are tainted, mostly facts). What a planted memory can
    do is change where something goes, so `RunProvenance::ids` tracks
    identifiers (`identifiers.h`: emails, phone numbers by their last ten
    digits, WhatsApp JIDs, URL hosts): `tainted` maps each to the tainted
    memories that mention it (injected, or returned by `recall`), `person` holds
    those the person wrote (message, clean history turns, untainted memories).
    A host/external call carrying an identifier in the first and not the second
    is stored as a proposal with its `triggers` (`proposals.h`); the text says
    which address came from which memory (`proposal_text.h`). A delegate
    inherits both sets and its task text is never `person`. Approving marks the
    memories verified (`MemoryStore::verify_memories`). Not applied to scheduled
    runs, nor to a run `acts_tainted()` -- that is layer 10 of CLAUDE.md's list
    already.
12. **Fetch gate** (fetch_gate, url_provenance, memory_provenance, agent.cpp
    `fetch_gate`, 7.34) -- `web_fetch` and generated HTTP tools are
    `Effect::None`, and a URL is a channel (`?d=<context>`). The question is not
    who supplied a URL but whether the model composed it: `RunProvenance::urls`
    holds every URL the run has seen verbatim by source (person, memory,
    memory_tainted, search, page, tool), normalized (`url_provenance.h`); a
    delegate inherits them, its task text is not `person`. A fetch is
    `seen:<source>` or `composed:same_host` / `composed:new_host`.
    `FUNES_FETCH_GATE=log` (default) counts it (`fetch_gate_stats`, `funes
    fetch-stats`) and journals host and query length; `propose` holds a
    composed `web_fetch` as a proposal showing the whole URL; `off` is 7.33.
    Scheduled runs are never held. Runs before the effects gate, whether or not
    the run is tainted.
13. **Scheduled-run gate** (effects.h `scheduled_forbidden` / `allow_covers`,
    agent.cpp `dispatch_tool` + `propose`, cron_runner.cpp, proposal_notices,
    7.35) -- a scheduled run (`ToolContext::scheduled`, inherited by delegates
    together with `job_id`, `job_name`, `job_allow`) never calls `schedule_job`,
    `cancel_job`, `run_job_now`, `create_agent` or `create_tool` (a refusal, not
    a proposal). Once it is `acts_tainted()`, a `host`/`external` call whose call
    keys the job's `cron_jobs.allow` list does not cover (`["*"]` covers all)
    is `propose()`d with the job's id and name; `proposal_notices::Sender`
    (a thread in main.cpp, every 30 s) sends it to the owner's mapped jid from
    Funes's own number, `job_notice_text`, held through
    `FUNES_INCIDENT_QUIET_HOURS`, retried every 5 minutes on a failed send, "no
    jid" logged and left pending. A scheduled run's proposal does not satisfy
    `require_tools` (`record_call`), so the job is FAILED, not ok. Before the
    first outside read, and for the 7.33/7.34 gates, scheduled runs are
    unchanged. `funes cron-allow <id> [keys|--all|--none]` edits the list.

## Per-user isolation (4.0)

Isolation is a property of the SQL, not of the handlers: every query carries
`WHERE user_id = ?`, and ownership checks sit on the statement itself
(`DELETE ... WHERE id = ? AND user_id = ?`) rather than being a lookup
followed by a branch. That makes "not yours" and "not there" the same answer,
so ids cannot be probed, and removes the check-then-act race.

Three things in `memory.cpp` are easy to get wrong and are worth reading
before changing anything there:

- `vec_memories` declares `user_id` as a vec0 **PARTITION KEY**. vec0 refuses
  to combine `MATCH` with an arbitrary `WHERE`, but accepts a partition key
  and prunes partitions rather than post-filtering. Post-filtering is not a
  leak, but the shared candidate pool means a busy account crowds a quiet one
  out of its own top-k.
- The vec table is rebuilt inside `migrate()`, not lazily on the next write.
  `recall_semantic` names `v.user_id`, and a recall normally happens before
  any write -- a pre-4.0 table makes that a failed prepare, which throws and
  takes the agent run with it.
- `insert_vector` deletes then inserts. vec0 with a partition key rejects
  `INSERT OR REPLACE` on an existing row (a row being re-vectorised).

Background work that has no request to take an identity from carries its own:
cron jobs record their owner and the runner adopts it; consolidation (prune and archive, no
model; the near-duplicate merge was removed in 7.37 -- fact extraction already
drops restatements at 0.85 cosine, and the merge hard-deleted originals, ignored
`source` and stored an unvalidated reply, sometimes its own prompt) iterates
one user's pool at a time.

## What a run leaves behind (`Persist`)

`FunesAgent::run` takes a three-valued `Persist` (agent.h) rather than a bool,
because the two things it used to gate together are wanted separately:

| Mode | Session turns | Auto-memory | Used by |
|---|---|---|---|
| `Full` | yes | yes | a person talking -- `/api/chat` |
| `TurnsOnly` | yes | **no** | `funes ask` with piped input -- `local_socket.cpp` (scheduled runs until 7.29) |
| `None` | no | no | delegated sub-agent calls -- `delegation.cpp`; scheduled runs -- `cron_runner.cpp` (7.29) |

The middle one is why the split exists. A cron firing used to persist exactly
like a conversation, which meant it also wrote an auto-memory phrased
`User said: "<the job's task>" -- I replied: "..."`. The scheduler is not the
user: one of those on the deployment recorded the job-runner preamble verbatim,
as if the person had typed `[You are running as a scheduled job...]`.

They were not merely clutter -- they were *recalled*. Two of them carried
`recall_count` of 13 and 15, i.e. they had been injected into that many real
conversations, presenting the scheduler talking to itself as something the
person had said.

They also did not accumulate one per firing, which is why this took so long to
notice. `remember()` inserts under `UNIQUE(user_id, agent, text)`, so a job
whose reply is word-for-word last week's dedupes away silently; the count grows
only when the model words itself differently. Irregular and bounded, easy to
mistake for nothing happening.

The turns are kept, though, and deliberately: `cron_jobs.last_output` is a
4000-byte preview of the **last** run only, which is no help the morning after
a failure two runs ago. They are hidden from the conversation list instead --
`MemoryStore::list_sessions` filters `cron-%` unless asked. `funes cron-cleanup`
removes the auto-memories an older database already holds (and, only if asked,
the old transcripts); it goes through `forget()`/`delete_session()` rather than
SQL, because a raw `DELETE` from `memories` leaves the vec0 index holding a
vector whose row is gone and nothing ever notices.

`MemoryStore::CRON_SESSION_PREFIX` and `CRON_TASK_PREAMBLE` live next to each
other for the same reason: `cron_runner.cpp` writes both and `memory.cpp`
matches on both, and two spellings would make the filter and the cleanup
silently stop finding anything.
