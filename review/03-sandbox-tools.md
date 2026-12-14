# sandbox-tools — summary
Overall the sandbox/exec layer is carefully built (allowlisted child env, per-hop SSRF checks with address pinning, `--name=value` argv, fail-closed trampoline). Biggest risks are places where the "kernel enforces the grant" story has gaps: Landlock does not gate pathname-socket `connect()` (so the user systemd/dbus sockets are reachable from every sandboxed child), every long-lived pipe/fd in the server leaks into children (non-CLOEXEC pipes, incl. pooled MCP servers' stdin), the server's own unsandboxed file writers (`/api/upload*`) follow symlinks a sandboxed script can plant, and `web_fetch` has no response-size or total-time bound.

**The failing `sandbox` test (test_sandbox.cpp:120) is environmental, not a product bug.** The container runs as root (uid 0). I reproduced with a 20-line C Landlock program (scratchpad `sandbox-tools/ll.c`): after `landlock_restrict_self`, reading `/proc/<unsandboxed sibling>/environ` succeeds as root and fails with EACCES as uid 65534 (control without Landlock: succeeds). Landlock ABI 7 is present and `child_environment()`/trampoline behave correctly (`sandbox.cpp` applies ruleset+seccomp; all other sandbox checks pass). Root/CAP_SYS_PTRACE evidently bypasses Landlock's ptrace-scope rule for this /proc read. Matters only if Funes is ever run as root. Fix: have the test skip that assertion when `geteuid()==0` (S).

## Findings

### [P1] Sandboxed children can connect() to any pathname unix socket (user systemd/dbus = full escape) — confidence: high (mechanism verified), medium (yoda exploit)
- Where: src/core/sandbox.cpp (whole policy; ABI<9 has no `RESOLVE_UNIX`), `base()` grants `/run`; src/core/tools/process_runner.cpp:269 passes `XDG_*` (so `$XDG_RUNTIME_DIR` points straight at `/run/user/UID/{bus,systemd/private,gnupg,...}`).
- What: I verified with `ll3.c`: a process whose Landlock ruleset grants no filesystem access at all still `connect()`s to a unix socket in a directory it cannot read. Seccomp denylist does not touch `connect`/`socket`.
- Scenario: member with `execute_shell`, or any granted script/MCP server, runs `systemd-run --user …` / `busctl --user` over `/run/user/UID/…`; the transient unit runs outside the sandbox/cgroup as the Funes user. Also `gpg-agent`/`ssh-agent` sockets. (CLAUDE.md only discusses `funes.sock`, which is guarded by the peer check.) Related: with no `connect:` list, localhost TCP (whatsapp-bridge :8090, unauthenticated send API) is also open — documented, but undermines "kernel refuses the rest".
- Fix: don't hand `XDG_RUNTIME_DIR` to children; run children in a user+net/mount namespace that hides `/run/user` (the staging trampoline already unshares), or require ABI>=9 `LANDLOCK_ACCESS_FS_RESOLVE_UNIX` and handle it; document the limit in sandbox.h. M.

### [P1] web_fetch / generated HTTP tools: unbounded body size and no total deadline — confidence: high
- Where: src/core/tools/page_text.cpp:201-213, http_tool_runtime.cpp:109-113; httplib client reads with `size_t::max` limit (third-party/cpp-mcp/common/httplib.h:8151); only per-read timeouts (20 s) are set.
- What: `res->body` is accumulated whole before the 8 KB truncation; a server that streams forever (or drips a byte every <20 s) is never cut off.
- Scenario: prompt-injected search result points `web_fetch` at an attacker host serving an endless body -> server RSS grows until the OOM killer takes funes (cgroup `server/` has no memory cap), or a worker thread is pinned forever.
- Fix: use `ContentReceiver` with a byte cap (e.g. 2 MB) that returns false to abort, plus an overall wall-clock deadline. S.

### [P1] `/api/upload-batch` (and `/api/upload`) write through symlinks planted by sandboxed code — confidence: high (code), not executed
- Where: src/server/api.cpp:1168-1230 (`dest_dir = workspace / folder`, `std::ofstream(dest, trunc)`), 1251-1277; contrast fs_guard::resolve which does canonicalise.
- What: the server (unsandboxed) never resolves/checks symlinks under the workspace. A sandboxed shell/script has write access to the workspace and can `ln -s /home/<svc>/Funes/scripts x`.
- Scenario: member with `execute_shell` makes `x -> <dir>`, then uploads folder `x`, filename `run_images.sh` (or `.ssh/authorized_keys` via link): arbitrary-file overwrite as the server user, i.e. escape from the "workspace-only" sandbox with attacker-chosen content.
- Fix: route uploads through `fsguard::resolve` + open with `O_NOFOLLOW`/`openat2(RESOLVE_BENEATH|NO_SYMLINKS)`. S-M.

### [P2] All server fds that are not CLOEXEC leak into every child, including other users' / MCP pipes — confidence: high (code), race window unverified at runtime
- Where: src/core/tools/process_runner.cpp:160-172 (`pipe()` without `O_CLOEXEC`; fork child closes only its own ends; trampoline never `close_range`s); third-party/cpp-mcp/src/mcp_stdio_client.cpp:351-356 (same, and these pipes live for the whole pool lifetime).
- What: pooled MCP servers' stdin-write/stdout-read fds stay open in the server and are inherited by every later `run_argv`/shell/MCP child (Landlock does not restrict already-open fds). Concurrent `run_forked` calls also inherit each other's output pipes during the pipe()->close window.
- Scenario: a sandboxed script (any account) enumerates `/proc/self/fd`, finds the pipe to the WhatsApp/IMAP MCP server's stdin and writes JSON-RPC `tools/call` (send message) — bypassing `shared_identity`/admin gating; or injects text into another user's concurrent tool output.
- Fix: `pipe2(O_CLOEXEC)` in both places (dup2 clears it for 0/1/2) and `close_range(3, ~0, 0)` in the trampoline before exec. S.

### [P2] TOCTOU between `fsguard::resolve` and open in read_file / write_file / list_files — confidence: medium
- Where: src/core/tools/fs_guard.cpp:35-54, file_tools.cpp:75-84,196-205.
- What: path is canonicalised, then reopened by name by the unsandboxed server; the workspace is concurrently writable by sandboxed children.
- Scenario: a background process from a prior script loops `rename(symlink -> /…/config/funes.local)` over a file the model then `read_file`s: contents of a file Landlock denied the script land in the model context / `write_file` clobbers outside. Needs a long-lived writer in the workspace (cgroups off, or `nohup`-style leftovers surviving only without cgroup kill).
- Fix: open once with `openat2(RESOLVE_BENEATH|RESOLVE_NO_MAGICLINKS)` relative to a workspace dirfd and operate on the fd. M.

### [P2] `net::parse_http_url` uses std::regex on model-chosen URLs: stack overflow crashes the server — confidence: high
- Where: src/core/tools/net_guard.cpp:18-27 (same hazard page_text.cpp's own comment warns about).
- Scenario: reproduced standalone (scratchpad `re.cpp`): `regex_match` on a URL with ~30-40 KB path SIGSEGVs at -O2 with an 8 MB stack. A `web_fetch` argument (or generated-tool arg) that long kills the whole funes process. Also `std::stoi` on `:99999999999` throws (caught upstream, only a bad message).
- Fix: hand-parse (scheme/authority/path), cap URL at ~8 KB, validate port 1-65535. S.

### [P2] Processes survive their call when cgroups are off (dev checkouts, any host without Delegate=yes) — confidence: high
- Where: process_runner.cpp:200-230 (normal exit path never kills the process group; timeout path does), mcp_stdio_client.cpp:607-623 (SIGTERM/SIGKILL only the direct child, so `npx`/`uv run` grandchildren outlive stop()).
- Scenario: `execute_shell "sleep 3600 &"` or a pooled-MCP discard leaves orphans; they also defeat `is_own_child` (local_peer.cpp:72-86): an orphan reparented to init is no longer a descendant, and with no `server/` cgroup it can connect to `funes.sock` and be mapped to the admin by uid. With `FUNES_CGROUPS=1` (yoda unit) both are covered.
- Fix: `kill(-pid, SIGKILL)` after every `waitpid` success; refuse the local socket (or log loudly) when cgroups are off and any `uid_users` mapping exists. S.

### [P3] run_script number params are rounded silently — confidence: high
- Where: script_library.cpp `json_scalar` (`oss << double` = 6 significant digits); also unsigned > LLONG_MAX goes through `get<long long>()`.
- Scenario: `{"amount": 1234567.89}` reaches the script as `--amount=1.23457e+06`, contradicting the "refuse, don't alter" comment on `clean_value`. Fix: `max_digits10`/`nlohmann dump()`. S.

### [P3] pdftotext stderr merged into extracted text; child stdin not redirected — confidence: high
- Where: pdf_extract.cpp:38-41 (`separate_stderr=false`); process_runner.cpp fork child never opens fd 0 on /dev/null (blocks to timeout under a terminal).
- Fix: pass `separate_stderr=true`; `dup2(open("/dev/null"),0)` in child (the open must be done pre-fork). S.

### [P3] Hardening gaps (low) — confidence: medium
- Seccomp denylist does not block `unshare`/`clone(CLONE_NEWUSER)`/`setns`; unprivileged user namespaces widen kernel attack surface for sandboxed code (sandbox.cpp:~108).
- `is_private_v6` misses NAT64 `64:ff9b::/96` and 6to4 `2002::/16` embeddings; `is_private_v4` misses 192.0.0.0/24, 198.18/15, multicast/240+ (net_guard.cpp:30-52).
- MCP tool results: only `content[0].text` is returned (agent.cpp:259-264); extra content blocks are silently dropped.
- Tests: no test for symlink-swap/TOCTOU, fd inheritance into children, unix-socket connect from sandbox, or oversize HTTP bodies; the `sandbox` test should skip the environ check as root.

## Not bugs but worth knowing
- `getenv` audit is clean: only `CREDENTIALS_DIRECTORY`, `NOTIFY_SOCKET/WATCHDOG_*`, `XDG_RUNTIME_DIR`, `HOME` (observe log path) and the `FUNES_CHILD_ENV` double-check read the real environment; every exec path goes through `child_environment()` (verified run_forked, mcp_launch via the vendored filter, staging diff via run_argv).
- SSRF: single resolve + `set_hostname_addr_map` pin, redirects followed by hand per hop, mapped/compat IPv6 and decimal/hex literals handled (getaddrinfo normalises them). The only call sites that take a model URL are page_text and http_tool_runtime; others use fixed hosts or operator config (mcp_http_client, notify bridge).
- run_script argv construction is sound: unknown params rejected, control chars/NUL refused, `--name=value` single token, script name checked against grant then `safe_script_name`, `run:` must be a bare filename.
- MCP pool: leases are exclusive, correlation is by JSON-RPC id, call exceptions set `discard`, dead idle servers are skipped. Servers are shared across users by design (key has no user), so a stateful stdio server would share state between accounts; the mcp_pool.h comment that leased servers are stopped after `clear()` is not what `release()` does (they return to the pool under the old key until idle-reaped).
- Staging is fail-closed as claimed (refuses without sandbox/trampoline; `enter` errors return 126). Note it only overlays `access.write` roots; the caller's workspace is written for real by a staged script.
