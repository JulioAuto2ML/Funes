# src/core/tools/

Every built-in tool implementation. Each file registers one or more tools into
the shared `ToolRegistry` at startup. Tools are plain C++ functions -- no HTTP
hop, no protocol overhead.

## Tool inventory

### User-facing tools

| Tool | File | What it does |
|---|---|---|
| `web_search` | `web_search.cpp` | Web search through Tavily or Parallel (`FUNES_SEARCH_BACKEND`, Tavily the fallback). Short snippets, exempt from the result store. Social platforms excluded. |
| `web_fetch` | `web_fetch.cpp` | Fetches a URL, converts HTML to readable text (8 KB cap). SSRF-protected. Since 7.34 the URL is classified against what the run has seen (`fetch_gate.h`, `FUNES_FETCH_GATE`): copied from the person, a search result, a page, a tool or a memory is `seen:*`, built by the model is `composed:*` — counted and logged in `log` mode (the default), held as a proposal in `propose` mode. The page text keeps no hrefs, so only URLs written out in a result count as seen. |
| `remember` | `memory_tools.cpp` | Stores a fact in persistent long-term memory. |
| `recall` | `memory_tools.cpp` | Semantic (or keyword) search over stored memories. |
| `host_changes` | `host_tools.cpp` | What changed, failed or ran unusually on the server in a window, from the machine's event ring (7.7). No model call. Admin-only (privileged). |
| `machine_recall` | `host_tools.cpp` | Search the `machine` account's memory: past changes and failures, each linked to the changes before it. Admin-only (privileged). |
| `read_file` | `file_tools.cpp` | Reads text, PDFs (via pdftotext, with image fallback for scans), and images (base64 for vision). Workspace-confined. |
| `write_file` | `file_tools.cpp` | Writes or appends text. Creates parent directories. Workspace-confined. Refuses to replace an existing file unless `overwrite: true`, so "write it again" becomes a question for the user (replace, or the free name the refusal suggests) instead of a silent loss of the previous version. |
| `execute_shell` | `shell_tool.cpp` | Runs a shell command. Opt-in only (`FUNES_ALLOW_SHELL=1`). Timeout, output cap. |
| `list_scripts` | `script_tools.cpp` | Lists the scripts the calling agent is granted, with the arguments each takes. |
| `run_script` | `script_tools.cpp` | Runs one script from the central library by name, with declared parameters passed as argv, and checks its output against the shape the manifest declares. Per-agent allowlist (`scripts:` in agent YAML); no shell, no global switch. |
| `compress_context` | `context_tools.cpp` | Folds old conversation turns into a summary to free context space. |
| `classify_decision` | `classify_decision.cpp` | Reflex/Jev-style typed decision: probability per option from the model already loaded for chat, via `LLMClient::label_probs` — no free-text generation, two option orderings averaged to cancel position bias. |
| `read_result` | `result_tools.cpp` | Reads a windowed portion of a large stored tool result. |
| `list_tools` | `introspection.cpp` | Lists every registered tool with its description. |
| `delegate_to_agent` | `delegation.cpp` | Hands a task to a specialist agent. Self-delegation and cycles (a → b → a) refused; at most three nested delegations (funes → voc-researcher → council-chair → council-panelist uses all three). The answer is limited to what fits the caller's window (`answer_size.h`) and comes back inline. |

### src/julio tools

The newsletter tools (`harvest_candidates`, `publish_issue`) and the pipeline
tools (`write_structured`, `read_structured`, `merge_rankings`) are not in this
directory: they live in `src/julio/` and register into the same `ToolRegistry`
through `src/core/extension.h`'s queue. `docs/julio-README.md` documents them.

### Scheduling tools

| Tool | File | What it does |
|---|---|---|
| `incidents` | `incident_tools.cpp` | Open incidents from the self-healing probes, and those resolved in the last N days (7.18). Admin-only (privileged). |
| `fix_incident` | `incident_tools.cpp` | What `config/heal.yaml` says to do about one incident: its call stored as a proposal in this conversation, or what a person must do, or "no known fix" (7.23). The only way the model acts on an incident. Admin-only (privileged). |
| `notify_user` | `notify_tool.cpp` | A WhatsApp message to the run's own account, from Funes's number (`WHATSAPP_BRIDGE_URL`), to the jid `funes jid-map` gave it. No recipient argument. External. What a scheduled reminder uses (7.17). |
| `practice_exercises`, `practice_history`, `practice_plan` | `practice_tools.cpp` | The singing coach's view of the caller's own practice (reports the code computes) and its one act, today's plan, checked against the library and written to `practice/plan.json` in the workspace (7.25). Own data; the plan is a workspace effect. |
| `schedule_job` | `cron_tool.cpp` | Creates a recurring cron job: an agent task, a library script (`kind="script"` — no shell access needed, grant re-checked at fire time), or a shell command. |
| `list_jobs` | `cron_tool.cpp` | Lists all scheduled jobs with status and last run. |
| `cancel_job` | `cron_tool.cpp` | Deletes a scheduled job. |
| `run_job_now` | `cron_tool.cpp` | Fires a job immediately for testing. |

### Meta-tools

| Tool | File | What it does |
|---|---|---|
| `create_agent` | `agent_builder.cpp` | Writes a YAML agent definition and hot-reloads (`agent-builder`, `agent-doctor`). `overwrite=true` refuses a file with keys it cannot write back — `shared_identity`, `scripts`, `require_tools`, an MCP server as a map… — rather than dropping them (7.32.1). |
| `create_tool` | `tool_builder.cpp` | Scaffolds a C++ HTTP-template tool source file. Requires rebuild. Until it is listed in `effects.cpp` the new tool is `external` to the effects gate (unlisted built-ins are, since 7.32.1). |

## Shared infrastructure (not tools themselves)

| File | Purpose |
|---|---|
| `fs_guard.h/cpp` | Filesystem path confinement plus `workspace_for`, the single resolver for which directory a call operates in (`<root>/<user_id>`, with an agent's own `workspace_dir` nested inside when relative). Catches `..` traversal, symlinks, absolute escapes. Used by read/write_file, shell, and /api/upload -- keep it the only resolver, or the confinement check ends up guarding a different root than the one being written to. Uploads are written with `write_confined` (7.32.1): `openat` + `O_NOFOLLOW` per component and a single-link regular-file check, because the server writes them outside any sandbox and a link the person's shell or a script left in the workspace would otherwise redirect the write. Since 7.37.1 `read_file`, `write_file` and `list_files` do not `resolve()` and reopen by name (a sandboxed child could swap a component for a symlink in between): `open_beneath` opens once, kernel-confined (`openat2` + `RESOLVE_BENEATH`; relative in-workspace links work, absolute link targets do not), and the tool works on the fd (`fstat` regular file, `nlink == 1` before any truncate, `fdopendir` + `fstatat(AT_SYMLINK_NOFOLLOW)`). Without `openat2` (ENOSYS) it walks with `O_NOFOLLOW` and refuses every link; it never falls back to a by-name open. The HTTP file routes (`/api/files`, `/download`, `DELETE`) and `write_structured`/`read_structured` use the same primitives (`list_beneath`, `remove_beneath` with `unlinkat` relative to dirfds, `write_beneath`). `resolve()` remains for the other callers; the PDF tools still get a path (their child is Landlock-confined). |
| `http_tool_runtime.h` | `HttpTemplateTool`, the handler of a generated HTTP tool, is a named type so the fetch gate can ask a registered tool for the URL it would request (`ToolRegistry::handler`, `std::function::target`) without running it. Its host is fixed by the generated file, its URL a template: the gate classifies and counts those calls but never holds them. The body template is not looked at. |
| `net_guard.h/cpp` | SSRF protection. Blocks requests to private/loopback hosts. Used by web_fetch and HTTP template tools. URLs are parsed by hand (≤8 KB, port 1–65535; the old `std::regex` overflowed the stack on a 40 KB URL). |
| `bounded_fetch.h` | Every response is read under a byte cap (`FUNES_FETCH_MAX_BYTES`, 2 MB; 8 KB for HTTP template tools) and one wall-clock deadline across all redirect hops (`FUNES_FETCH_DEADLINE_SECONDS`, 60) — 7.32.1; an endless or dripping body used to fill memory or hold a worker. |
| `process_runner.h/cpp` | Fork/exec engine with timeout, process-group kill, output cap. Used by execute_shell, read_file (PDF), publish_issue, run_script. Optionally passes extra environment (a script manifest's `env:`, so a credential never enters the model's context) and optionally keeps stderr separate — a script whose stdout is a declared JSON contract must not have it corrupted by a library's deprecation warning. |
| `tavily.h/cpp` | Tavily Search API HTTP client and `format_hits`. Used by web_search (and by extensions that need the same call). |
| `parallel_search.h/cpp` | Parallel's search MCP (streamable HTTP) as a web_search backend, reached as a backend rather than an agent MCP server because its tool names clash with the native ones. |
| `search_backends.h/cpp` | Backend order from `FUNES_SEARCH_BACKEND` and the fallback loop. |
| `../answer_schema.h/cpp` | The JSON-Schema subset used for both an agent's `answer_schema:` and a pipeline stage's `schema:` — one validator, so the two fail identically and read identically to a small local model. |
| `../script_library.h/cpp` | The script library: manifest parsing, the `[a-z0-9_-]` name alphabet, and argv construction from declared parameters. Split from `script_tools.cpp` so the allowlist and argument rules are testable without starting a process. |
| `page_text.h/cpp` | URL fetching + HTML-to-text extraction. Manual scan (no regex -- avoids stack overflow on large inline scripts). |
| `pdf_extract.h/cpp` | PDF text extraction via pdftotext, with image rendering fallback for scans. |
| `http_tool_runtime.h/cpp` | Execution engine for generated HTTP-template tools. Resolves `{param}` from arguments (URL and body) and `${ENV_VAR}` from the environment (**header values only** — the URL is echoed back to the model on a parse failure, so a secret resolved into it becomes something the model can print). |

## generated/

Tools scaffolded by `create_tool` land here as `.cpp` source files. They use
`http_tool_runtime.h` and self-register via file-scope static initializers.
These are **not** hot-reloaded -- they require `cmake --build build` and a
restart, keeping a human in the loop.

## Security model

The tool system enforces security at multiple layers:

- **Filesystem**: `fs_guard` confines read/write_file to the calling account's
  own workspace, `<root>/<user_id>/`. Path traversal, symlink escapes, and
  absolute paths are all caught -- including `../<other_user_id>/...`.
  Confinement is not the only way a file is lost, so `write_file` also refuses
  to replace one that already exists: the workspace has no history and no undo,
  and the ordinary sequence "write the report" -> the user changes something ->
  "write it again" destroyed the first version before anyone was asked. The
  refusal is recoverable (like a tool-budget refusal), names a free alternative
  path, and is lifted by `overwrite: true` -- the user's answer relayed back, or
  an unattended job that owns the file. Appending and byte-identical rewrites
  destroy nothing and are never refused.
- **Network**: `net_guard` blocks SSRF to localhost, 10.x, 192.168.x, 169.254.x.
- **Shell**: Disabled by default. When enabled: hard timeout (120s max), output
  cap (16 KB), process-group kill on timeout.
- **Scripts**: the narrow alternative to shell. `run_script` starts only what
  the calling agent's `scripts:` list names *and* the central library
  (`FUNES_SCRIPTS_DIR`) has installed -- an empty list means none, so the grant
  is always explicit. The model names a script and fills in declared
  parameters; those become `--name=value` argv tokens handed to `execvp`, so no
  shell parses them and a value containing `;` is punctuation rather than a
  second command. The library lives outside every workspace, which is what
  makes "installing a script" an admin action: `read_file`, `write_file` and
  `/api/upload` cannot reach it. Same timeout/output-cap/process-group-kill
  machinery as shell; **not** gated by `FUNES_ALLOW_SHELL`, because a reviewed
  program granted by name is a different act from an arbitrary command line —
  including on a schedule (`schedule_job(kind="script")`), where the agent's
  grant and the owner's permissions are re-resolved when the job fires rather
  than trusted from when it was written. Budgets, completion contracts and
  permission entries accept a per-script key (`run_script:<name>`), so the one
  tool does not collapse n programs into one ceiling, one contract slot and
  one grant.
  Since 7.5 it is also a sandbox (`src/core/sandbox.h`): the kernel confines a
  script to its caller's workspace, its library directory and its manifest's
  `access:`, and `execute_shell` to the workspace; since 7.6 an MCP stdio
  server to the system plus its own `access:` block (`mcp_launch.h`). Since 7.36
  none of them can create a unix socket unless the manifest says `unix: true`
  (an MCP server: `access: {unix: true}`): seccomp answers `socket(AF_UNIX)` with
  EACCES and the child's environment has no `XDG_RUNTIME_DIR` /
  `DBUS_SESSION_BUS_ADDRESS` (`child_environment`'s `session_bus`), because
  Landlock does not gate pathname connect() before ABI 9. Still: a script that takes a
  command or fetches code to run gives back most of what the split was for.
- **Delegation**: Self-delegation and cycles refused, depth capped at 3 nested calls, failures detected
  and surfaced as errors (not content). The specialist runs as the delegating
  user, sharing its caller's session and memory pool.
- **Identity**: every handler receives `ToolContext::user_id` and must scope
  its storage calls to it. Tools that touch memories, results or cron jobs
  pass it straight through to `MemoryStore`.
- **Content**: Binary/non-UTF-8 rejected everywhere. Output capped at every
  boundary. Large results stored by reference.
- **Child processes** (`process_runner.cpp`): an allowlisted environment, never
  the server's own — no `FUNES_*`, no key or token from `funes.local` reaches a
  script, a shell command or an MCP stdio server unless the operator names it
  in `FUNES_CHILD_ENV` or the manifest/agent YAML passes it explicitly.
  And only fds 0, 1, 2 (7.32.1): stdin is `/dev/null`, the pipes are
  `O_CLOEXEC`, and the child (and the `funes _exec` trampoline) closes every
  fd above 2 — before, a sandboxed script held every pooled MCP server's stdin.
- **Outbound URLs** (`net_guard.cpp`): the private-host check resolves the name
  and judges every address; redirects are followed by hand so each hop is
  checked; unresolvable names are refused. The connection is pinned to the
  address that was judged (`check_host` + `pin_address`, 7.0), so a DNS answer
  that changes between the check and the connect (rebinding) cannot redirect it.
