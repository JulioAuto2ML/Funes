# memory-auth — summary
Per-user scoping inside MemoryStore is solid: every recall path (semantic, keyword, FTS, link expansion, nearest_live, consolidation) carries user_id, retired rows are filtered everywhere that feeds recall, and the supersede/unsupersede guards really are in the UPDATE. No model- or request-supplied user_id reaches a query; tools use ctx.user_id. The weak points are lifecycle ones: deleting an account leaves its data behind and the id can be reused (P1); re-teaching a fact that was ever retired is silently dropped (P1); consolidation can overwrite untainted/user facts with tainted merges; and a few auth hardening gaps. `user_isolation`, `users`, `memory*`, `permissions` tests pass; none of the findings below are covered by a test.

## Findings

### [P1] Deleting a user leaves all their data, and the id can be reused by the next account — confidence: high
- Where: src/core/users.cpp:110-114 (`id INTEGER PRIMARY KEY`, no AUTOINCREMENT), :303 `delete_user`; src/server/user_cli.cpp:276-282; src/server/main.cpp:577-583.
- What: `delete_user` removes only the users row (tokens/jid/uid cascade). memories, vec_memories, turns, session_summaries, tool_results, cron_jobs, memory_extract_queue and `workspace/<id>/` stay. SQLite reuses the highest rowid after it is deleted (verified with a scratch sqlite script).
- Scenario: admin runs `funes userdel bob` (bob is the newest account, id 5), then `useradd carol` -> carol gets id 5 and immediately owns bob's memories, history, workspace files and cron jobs (which keep firing, now with carol's permissions). Even without reuse, bob's jobs keep running as a "no permissions" owner: main.cpp:581 `parse("{}", false)` is member defaults, not "none" as its comment says, so agent jobs and non-privileged tools still run.
- Fix: make users AUTOINCREMENT (needs a table rebuild) or never reuse ids, and have userdel purge or archive the account's rows and jobs (or refuse while jobs exist). Effort M.

### [P1] Re-stating a fact that was ever superseded/archived is a silent no-op — confidence: high
- Where: src/core/memory.cpp:508-535 (`INSERT OR IGNORE`, then returns the existing row's id); callers src/core/fact_extraction.cpp:~270 and src/core/tools/memory_tools.cpp:46.
- What: UNIQUE(user_id,agent,text) means a duplicate text returns the old row, even when that row is `superseded_by` or `archived`. It stays retired, keeps its old `created_at`, and the call reports success ("Remembered", `stored++`).
- Scenario: "lives in Madrid" (A) is superseded by "lives in Lisbon" (B); the person moves back and says so. The extractor emits A's text, `remember` returns A's id, `supersede(B, A)` fails because A is superseded, and recall keeps answering Lisbon. A user's explicit "remember X" after an archive of the same text is lost the same way.
- Fix: on duplicate, if the row is retired, clear `superseded_by/archived` and refresh `created_at` (and upgrade source/taint when the new write is more trusted). Effort S.

### [P2] Consolidation merges can destroy untainted or user-taught facts and launder them as tainted — confidence: medium
- Where: src/core/memory.cpp:1253-1385 (cluster selection ignores `source`; delete of all originals at ~1366; `any_tainted` at 1342).
- What: any near-duplicates (>= min_similarity) are merged by the model, the originals are deleted, and the result is `consolidated`. A `user`/`tool` fact loses its "only user retires user" protection; if any member is tainted the whole merge is tainted and a tainted page claim has rewritten the person's fact text.
- Scenario: a page-derived tainted memory phrased like the user's own "my bank is X" clusters with it. The overnight merge deletes the user's row and stores an LLM blend of both. Also: merged text equal to an existing retired row (`INSERT OR IGNORE`, 1344) reuses that retired id and drops the originals, so the fact vanishes from recall.
- Fix: exclude `user`-source memories and mixed tainted/untainted clusters from merging; refuse `new_id` that is retired. Effort S-M.

### [P2] Consolidation races with forget/supersede during the model call — confidence: medium
- Where: src/core/memory.cpp:1319 (`merge(texts)` outside the lock), then delete by bare id at ~1366-1372.
- Scenario: user forgets memory #7 (cluster member) while the merge call runs (seconds to minutes); the merge text still contains #7's content and is inserted as a new `consolidated` row, resurrecting a forgotten fact. Members superseded/archived in the interval are deleted anyway.
- Fix: inside the transaction re-check every cluster id still exists, is live and unchanged; abort if not. Effort S.

### [P2] Tainted memories recalled into a run do not taint the run (delayed injection bypasses the effects gate) — confidence: medium
- Where: src/core/memory_provenance.cpp (`kOwnData` contains `recall`); memory_tools.cpp:56-72; src/core/agent.cpp (only :719 touches taint; the injected memory block adds no origin).
- What: a memory stored tainted shows as "per url:x: …" but the run reading it is untainted, so `host`/`external` calls proceed without approval. CLAUDE.md says memories "keep to what the run itself read", so this is by design, but it leaves a two-step path: page -> tainted memory -> next untainted run acts on it (the prompt only says memories are not instructions). Also `remember` after `recall` of a tainted memory stores it untainted.
- Fix: add `m.tainted` memories' origins to `RunProvenance::earlier` when injected or returned by `recall`, at least for effectful tools. Effort M.

### [P2] set_password does not revoke existing sessions; expired tokens are never purged — confidence: high
- Where: src/core/users.cpp:~285 `set_password`; src/server/user_cli.cpp:310; `purge_expired_tokens` (users.cpp) has no caller (grep).
- Scenario: admin resets a compromised password with `funes passwd`; the attacker's 30-day cookie keeps working. `auth_tokens` grows by one row per login forever.
- Fix: `DELETE FROM auth_tokens WHERE user_id=?` in set_password; call purge from the maintenance thread. Effort S.

### [P2] Malformed permissions blob fails open — confidence: high
- Where: src/core/permissions.cpp:44-70.
- What: invalid JSON, non-object, `"agents"` as a string, or `"agents":[5]` all yield an empty allowlist, which means "all agents". An admin who typos a restriction gives the member more access, not less. Tool restrictions are likewise dropped silently.
- Fix: parse errors (and invalid types) should reject at `perms` write time and, at read time, deny agents (fail closed). Effort S.

### [P2] Login: username enumeration by timing, account lockout DoS, and throttle eviction by key order — confidence: medium
- Where: src/core/users.cpp:~228-243 (`verify_login` returns before PBKDF2 when the user is unknown); src/server/api.cpp:127-160, 482.
- What: (a) unknown user answers in microseconds, a known one after ~200 ms, contradicting the "no enumeration" comment. (b) The per-username key lets anyone lock a real user out: after 5 bad guesses against "julio" the correct password gets 429 for up to 5 min, renewable with one request per window. (c) `by_key.erase(by_key.begin())` removes the alphabetically first key, not the oldest: `addr:` keys always go first, then `user:` names in order, so flooding with names that sort after the target can evict its lock (needs many source addresses to avoid the addr lock).
- Fix: run a dummy PBKDF2 for unknown users; evict by age (or LRU list); don't let a username key block a correct password from an address that has no failures (or only throttle the hash work). Effort S-M.

### [P2] WhatsApp-resolved users always get locale "en" — confidence: high
- Where: src/core/users.cpp:400-410 (`resolve_jid` selects 6 columns, omits `u.locale`); `read_user` reads column 6 (NULL -> "" -> "en"); caller src/server/api.cpp:256.
- Scenario: a Spanish-locale account chatting over WhatsApp is addressed in English; commit ff2eb08 fixed the session lookup but not this path.
- Fix: add `u.locale` to the SELECT (or use USER_COLUMNS). Effort S.

### [P3] Semantic recall over-fetch starves as retired rows accumulate — confidence: medium
- Where: src/core/memory.cpp:947-990 (`fetch_k = k*8`, retired filtered after the KNN), also nearest_live k=16 (memory_facts.cpp).
- What: archive-after-extraction, 90-day uncited archive and supersession keep retired vectors in `vec_memories`; the retired neighbours of a query can fill the 8k window and push live ones out. Fine at 650 rows, a quiet fidelity loss later.
- Fix: delete the vectors of archived/superseded rows (re-add on unarchive), or widen/loop the fetch. Effort M.

### [P3] Small items
- `embedder_ok_` is a plain bool written/read from the HTTP, backfill, consolidation and extraction threads without the lock (memory.cpp:~493, memory.h:580): data race, benign in practice. Make it `std::atomic<bool>`.
- `remember()` with a different embedding dimension (embedder swapped) makes `ensure_vec_table` DROP the whole vector index from a single write (memory.cpp:470, 288-296), outside `sync_embedding_model`. Backfill refills it, but recall drops to keyword meanwhile.
- `backfill_embeddings` can insert a vector for a memory forgotten after the candidate scan (orphan row). A later memory that reuses that id is then seen as "has vector" by `count_missing_vectors`/backfill and never embedded.
- `mentions()` (grounding) counts `tool` and tainted memories, so a tainted `remember` can ground an invented name (memory_facts.cpp:~330).
- `/api/auth/bootstrap` checks `count()==0` then `create_user` without a transaction; two concurrent first-run requests can both create admins.
- practice sessions.jsonl is append-only and re-read whole on every history call (practice_store.cpp); unbounded growth.
- Tests missing for: userdel data/ID reuse, retired-duplicate remember, merge-vs-forget race, malformed permissions JSON, set_password token revocation, login throttle eviction.

## Not bugs but worth knowing
- One MemoryStore connection is serialized by `mu_` (all public methods lock; `widen`/`expand_links` run under the lock); UserStore has its own connection and mutex. WAL + busy_timeout covers other connections. I found no lock-order or deadlock issue.
- supersede guards (`tainted never retires untainted`, `only user retires user`, same-user on both rows, newer must be live) are in the single UPDATE statement; `unsupersede`, `archive`, `mark_cited`, `forget` all carry `user_id`.
- Token handling is sound: 32 random bytes, stored as SHA-256, expiry in the lookup query, `constant_time_equals` for the service token, cookie HttpOnly + SameSite=Strict (Secure only with FUNES_COOKIE_SECURE=1).
- Migrations are guarded by meta markers and `add_column_if_missing`, and the 4.0 rebuild runs in one transaction; column additions that must follow it are placed after it. They looked safe to re-run on an existing yoda DB (not run against a copy).
- shared_identity: refused in `allows_agent` for non-admins and in the roster; enforcement points (/api/agents, /api/chat x2, delegation, cron fire time, agent.cpp schema filter and dispatch) all call the same `Permissions`.
