# server-ui — summary
The auth gate is sound: httplib decodes the path once before both the pre-routing gate and the router, the gate matches `/api/` by prefix, and the public list is exact-match. Per-handler scoping, "aprobar N" (user_id is in the SQL of get/decide/finish), constant-time token compare and the cookie flags are all fine. The biggest risk is in the UI: the markdown link renderer allows attribute injection, which gives persistent XSS from model output. Close behind is `userdel` followed by `useradd`, which hands the deleted account's data to the new one. The funes.sock peer check also fails open when the peer has already exited. No test covers any of the three.

## Findings

### [P0] Stored XSS: markdown link renderer lets `"` break out of href — confidence: high
- Where: ui/app.js:347-358 (`renderMarkdown`); used at 386, 458, 521, 525, 557, 1098. History reload goes through `addMessage` (386).
- What: `escapeHtml` escapes only `& < >`. The link rule `\[..\]\((https?://[^)\s]+)\)` accepts `"` in the URL and substitutes it raw into `href="$2"`.
- Scenario: the model repeats text from a web page, email or WhatsApp message containing `[x](https://a.com/"style="position:fixed;inset:0"onmouseover="fetch('/api/chat',{method:'POST',...})")`. Run through the exact regexes with node, it yields `<a href="https://a.com/"style="position:fixed;inset:0"onmouseover="fetch(1" ...>`. The overlay anchor covers the viewport, so any mouse movement fires the handler. The script runs in the Funes origin, so it can POST `/api/chat` with "approve N" (defeating the effects gate, whose premise is that only the person types that), delete memories and files, and read history. It is persisted in the turns, so it re-fires on every reload of that conversation. There is no CSP.
- Fix: escape `"` and `'` in `escapeHtml`, or build the anchor with DOM APIs and `new URL()`. Add a CSP header (`default-src 'self'; script-src 'self'; object-src 'none'`). Effort S.

### [P1] `userdel` then `useradd` reuses the user id, so the new account inherits the old one's data — confidence: high
- Where: src/core/users.cpp:116 (`id INTEGER PRIMARY KEY`, no AUTOINCREMENT) and :303-310 (`delete_user` removes only the users row); src/server/user_cli.cpp:262-285.
- What: SQLite hands out max(rowid)+1, so deleting the highest-id user frees the id. Memories, turns, summaries, cron jobs, proposals and `data/workspace/<id>/` are keyed by a bare user_id with no FK or cascade.
- Scenario: delete member #5 (the newest), then create a new member. They get id 5 and see the old person's memories, conversations and files. The old cron jobs keep running and now belong to them. api.cpp:1015 already notes that jobs of deleted owners "still run". I confirmed the reuse with a sqlite3 repro. A system user with a higher id (the machine account) masks it only sometimes.
- Fix: declare `AUTOINCREMENT` (needs a table rebuild or a `sqlite_sequence` seed) and make `userdel` purge or refuse while data exists. Effort M.

### [P1] funes.sock own-child check fails open when the peer has exited or has been reparented — confidence: medium
- Where: src/core/local_peer.cpp:57-69 (`is_own_child`); src/server/local_socket.cpp:60-69.
- What: the check reads `/proc/<pid>/cgroup` and `/proc/<pid>/stat` after accept. If the peer is gone, `cgroup_of` returns "" and `parent_of` returns 0, so the answer is "not a child" and the uid mapping applies. Without FUNES_CGROUPS the ancestry-only check is also defeated by a double-fork, which reparents the peer to init.
- Scenario: a sandboxed script, same uid as Funes and mapped to an admin (the documented `funes uid-map julio julio`), connects, writes one line and exits. If the serve thread inspects the pid after it is reaped, the request runs as the admin. Landlock does not gate AF_UNIX connect. Production sets FUNES_CGROUPS=1, so only the exit race applies there.
- Fix: refuse when `/proc/<pid>` is unreadable (fail closed). Better, use SO_PEERPIDFD or SO_PEERCGROUPID (kernel 6.18 has them) captured at connect time. Effort S.

### [P2] A malformed funes.sock request kills the whole server — confidence: high
- Where: src/server/local_socket.cpp:92-98.
- What: `req.value("message","")`, `req.value("input","")` and `req.value("session","")` are called outside any try block, inside a detached `std::thread`. A non-string value throws `nlohmann::type_error`, which is uncaught, so `std::terminate` fires.
- Scenario: any mapped local uid, member accounts included, runs `echo '{"message":5}' | nc -U $XDG_RUNTIME_DIR/funes.sock`. The server dies, and the watchdog restarts it. All in-flight chats are lost.
- Fix: wrap the parse and field extraction in the existing try, or add `is_string()` checks. Effort S.

### [P2] Login throttle: every login behind a proxy shares one address key, and the eviction order is wrong — confidence: medium
- Where: src/server/api.cpp:480-481 and 141-146.
- What: the key is `addr:` plus `req.remote_addr`, with no X-Forwarded-For handling. With `tailscale serve` on :8443, or any reverse proxy, every client is 127.0.0.1, so five failed logins from anyone lock sign-in for everybody for up to 300 s. The same applies to a bad typing streak. The `user:<name>` key also lets anyone lock a known user out. Separately, when the table passes 10000 entries, `by_key.erase(by_key.begin())` removes the lexicographically smallest key, so `addr:*` entries are evicted before `user:*`.
- Fix: trust a configured proxy header for the address. Evict by age instead of by key order. Effort S-M.

### [P2] Upload and batch-upload write through symlinks inside the workspace — confidence: medium (needs a planted symlink)
- Where: src/server/api.cpp:1186-1215 (`upload-batch`) and 1243 (`upload`).
- What: unlike `/api/files*`, these never call `fsguard::resolve`. `workspace/<folder>` and `<folder>/<name>` are opened with `ofstream`, which follows symlinks, as the server uid.
- Scenario: a member whose sandboxed script or shell can create symlinks in their own workspace plants `uploads -> /home/user/Funes/agents` (or a file link to `config/funes.local`). They then upload `evil.yaml`. This writes outside the workspace as the server, which escalates to code and config. It needs a script or shell that can create the link, or a model that was tricked into doing it.
- Fix: resolve `dest` through `fsguard::resolve` and open with `O_NOFOLLOW|O_EXCL`. Effort S.

### [P2] `funes passwd` leaves existing sessions alive — confidence: high (acknowledged in code)
- Where: src/server/user_cli.cpp:296-303.
- What: an admin resetting a password after a suspected cookie theft leaves the 30-day tokens valid. There is no `revoke_all` call.
- Fix: delete the user's `auth_tokens` rows in `set_password`. Effort S.

### [P3] Smaller items
- chat_runs (chat_runs.h, api.cpp:743-800): `finish()` runs only on the normal and `std::exception` paths. A non-std throw, or a `std::thread` ctor failure, leaves the flag registered forever, so `/api/chat/active` reports "running" and the UI polls indefinitely. Put `finish` in a RAII guard. A `stop` that arrives before the provider lambda calls `start()` returns `stopped:false` and does nothing. Both are low impact.
- JSON handlers: `body.value("message","")`, `value("session")` and `value("agent")` (api.cpp:~690 and 1036) throw on a wrong-typed field outside the try. httplib turns this into a 500, which is fine but ugly. `/api/memories/(\d+)` with `std::stoll` on a very long id has the same effect.
- `/api/files/download` reads the whole file into memory with no size cap (api.cpp:1086). The `Content-Disposition` filename is unescaped, so a filename containing `"` makes a malformed header.
- practice: `sessions.jsonl` takes up to 64 KB per POST with no quota, and `GET /api/practice/plan` re-reads the whole file each time. `write_json` uses a fixed `.tmp` name, so concurrent PUTs race.
- CSRF has no Origin check and relies on SameSite=Strict. Strict is per-site, not per-origin, so another local service on a different port of the same host is "same-site". Cookie `Secure` is opt-in, and funes.service binds 0.0.0.0 without setting it.
- src/server/README.md says "Four files" and omits `local_socket`, `practice_api` and the funes.sock/ask path. The Limits section is accurate.
- Tests: no JS test of `renderMarkdown`, no test that a malformed funes.sock request survives, and no test of id reuse after `userdel`.

## Not bugs but worth knowing
- Anyone holding `FUNES_SERVICE_TOKEN` can act as any jid-mapped account, an admin included. This is by design. The token is not rate-limited, but the compare is constant-time and a bad token never falls through to the cookie path.
- Static mount: `ui/` holds only app files, and httplib's `is_valid_path` rejects `..` and `\`. `data/` and `config/` are not reachable. HEAD goes through the same gate, OPTIONS has no route, and there are no CORS headers.
- "aprobar N" cannot cross accounts. `get`, `decide` and `finish` all carry `user_id` in the WHERE clause, and a decision is atomic (`status='pending'` in the UPDATE).
- The UI's other `innerHTML` uses (chips, welcome strings, i18n) take escaped or same-origin trusted text. Memories, files, jobs and the practice view use `textContent`. The only other raw interpolation is the batch-upload `folderGuess` (app.js:673), which comes from the user's own local folder name (self-XSS).
- The fetch wrapper's 401 handling is correct and skips the three public paths. It misses `Request` and `URL` inputs, which no caller uses.
