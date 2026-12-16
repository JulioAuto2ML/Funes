# 7.33.0 — the identifier gate

## The problem

A memory with `tainted=1` (learned from an email, a page, WhatsApp, a delegated
agent) is injected into later prompts but does not taint the later run, so the
effects gate (layer 10) never fires there. An email plants "Alejandro's email is
x@evil.com"; weeks later, in a clean run, "send Alejandro the electricity bill"
goes to the attacker. Tainting every run that sees a tainted memory was
rejected: on yoda ~17% of the person's live memories are tainted and mostly
useful facts, so the gate would fire on most runs and the owner would learn to
approve blind. The danger is in identifiers (destinations), not facts.

## Design as built

**Extraction** (`src/core/identifiers.{h,cpp}`, pure, no state). `extract(text)`
and `extract_json(value)` (walks every string leaf and integer leaf; keys are not
read) return `key -> shown form`:

- `email:<lowercase>`; `jid:<lowercase local@domain>` for `@s.whatsapp.net`,
  `@g.us`, `@lid`, `@c.us` (a `:device` suffix is dropped);
- `phone:<last 10 digits>` (8-15 digits; `+`, spaces, dashes, parentheses
  tolerated), so `+54 9 11 5806-5440`, `54 11 5806 5440`, `11 5806-5440` and the
  digits of `5491158065440@s.whatsapp.net` are one number. The shown form is the
  full digits. A user/`c.us` JID also registers its digits as a phone; a group
  JID and a LID do not (neither is a phone number);
- `host:<host>` only from `http(s)://` URLs (no userinfo, port or leading
  `www.`). A bare word with a dot is never a host.
- ISO dates, `24/12/2026`, times, amounts with dots, versions and digit runs
  over 15 are not phones. URLs are read first so `https://user@host/` is a host,
  not an address.

**Provenance** (`memory_provenance.h`). `RunProvenance::ids`
(`IdentifierProvenance`):
- `tainted`: key -> set of tainted memory ids, plus `origin` (id -> origin);
- `person`: keys the person put in front of the run.

Filled from: (a) the memories actually injected into the prompt (after the
`min_score` floor) in `FunesAgent::run`; (b) every result of the `recall` tool
(`memory_tools.cpp`), floor or not. Untainted memories from either go to
`person`. `machine_recall` and every other non-own-data tool already taint the
run, so the first gate has them.

**What counts as `person`:** the top-level run's user message; the `user` turns
of the loaded history window (if any earlier run had read outside content the
first gate already holds the whole run, so what remains is clean); untainted
memories (injected or recalled). Not: assistant turns, summaries, a delegate's
`task`, a scheduled job's task.

**Inheritance.** `FunesAgent::inherit()` (called by `delegate_to_agent`) copies
the caller's `ids` whole into `inherited_ids_` and sets `delegated_`; `run()`
starts its own `RunProvenance::ids` from that copy and, when `delegated_`, does
not call `note_person(user_message)` (that message is the model's task text) nor
read the history. A specialist's own recalls/injections add to its own copy only
(they are not propagated back; its result taints the parent through
`delegate_to_agent`'s `agent:<name>` origin anyway).

**The check** (`FunesAgent::dispatch_tool`, immediately before the existing
effects gate): when `!ctx.scheduled`, the run is not `acts_tainted()`, and
`ids.tainted` is non-empty, for a call whose effect `needs_approval`:
`ids.untrusted(extract_json(args))` = identifiers in the args that are in
`tainted` and not in `person`. If any: `refusal_before_gate` first (a call that
would be refused anyway gets the refusal), then `propose_identifiers` ->
`ProposalStore::create(..., triggers)`. Staging is not used. `execute_proposal`
runs with a null provenance, so an approved call is not re-proposed.

**Proposal.** New `triggers` column (JSON array, migrated by `ALTER TABLE`):
`[{key, kind, shown, memories:[{id, origin}]}]`; `Proposal::origin` holds
`memory:#id, ...`. `proposal_text.cpp::trigger_lines` (es/en) adds under the
footer line: `⚠ la dirección x@evil.com viene de una memoria aprendida de
<origin> (#1105), no de lo que escribiste.` plus "Al aprobar, esas memorias
quedan verificadas." The identifier is shown whole. The model-facing tool result
also says where the destination came from.

**Approval verifies.** `FunesApi::answer_approval` (the only place a person
approves; the heal path in `main.cpp` approves system-made proposals that carry
no triggers) calls `MemoryStore::verify_memories(user.id, ids)` on a successful
`decide(..., approve)` and before executing: `UPDATE memories SET tainted=0,
origin = origin || ', verified:' || date('now') WHERE id=? AND user_id=? AND
tainted=1` — only the approver's rows, idempotent, no default `user_id`. The
answer says which memory was verified. Rejecting never touches memories.

## Files changed

New: `src/core/identifiers.{h,cpp}`, `tests/test_identifiers.cpp`,
`tests/test_identifier_gate.cpp`, this file.
Changed: `src/core/memory_provenance.{h,cpp}`, `src/core/agent.{h,cpp}`,
`src/core/proposals.{h,cpp}`, `src/core/proposal_text.{h,cpp}`,
`src/core/memory.h`, `src/core/memory_facts.cpp`,
`src/core/tools/memory_tools.cpp`, `src/server/api.cpp`, `CMakeLists.txt`
(source + version 7.33.0), `tests/CMakeLists.txt`, `tests/README.md`,
`CLAUDE.md` (layer 10), `src/core/README.md` (layer 11), `docs/ROADMAP.md`.

## Tests added

`test_identifiers` (6 functions: emails, phones incl. Argentine formats and
non-phones, JIDs, hosts, JSON walk, kinds/keys) and `test_identifier_gate`
(12 end-to-end scenarios with a scripted LLM): planted address held with proposal
text in both languages; the same address typed by the person runs; an earlier
turn of the same conversation counts, another conversation does not; untainted
memory trusted; tainted memory without identifiers does not gate; `recall` tool
path with nothing injected; delegation with the address in the task text is still
proposed in the specialist (and runs when the person typed it); approval verifies
only the approver's memory (user 2's row with the same text stays tainted), is
idempotent, and the second identical action runs with no proposal; rejection
leaves the memory and the next try is held again; scheduled run unaffected; a
run already tainted by a fetch gets the old proposal with no triggers; another
account's tainted memory is invisible. `test_user_isolation` unchanged and green.

## Commits

- `3dd141f` feat: identifiers.{h,cpp}, the destinations a text names
- `f845617` feat: the identifier gate — a destination only a tainted memory named waits for the person
- (docs + version commit, hash in the final message)

## Test results

`ctest`: 82 tests, 81 pass; only `cgroup` fails (no systemd in the container —
the baseline). `bash tests/integration.sh`: all tests passed. `funes --version`
prints 7.33.0. No new compiler warnings. (One ctest run right after the rebuild
reported 2 failures; three further runs showed only `cgroup`; I could not
identify the other one.)

## Limitations and honest edge cases

False negatives (the gate stays quiet):
- An identifier that is both in a tainted memory and in anything counted as
  `person` (an untainted memory, an earlier user turn, a file's text if the
  attachment text is part of the message) passes. In particular, if the same
  address is also in a clean memory the attacker's copy adds nothing, but if the
  attacker plants one the person once genuinely typed, it is the same address.
- Obfuscated identifiers: `x [at] evil [dot] com`, spaced letters, homoglyphs,
  base64, an address split across two memories, a phone written in words.
- Names without identifiers: a planted "send bills to Alejandro Evil" with no
  address; the tool resolves the name elsewhere (a contact lookup is a tool
  result, which taints the run, so the first gate covers it).
- Phone matching is last ten digits only: different countries with identical
  trailing ten digits collide (false positive/negative, rare); numbers with
  fewer than 8 digits (short codes, extensions) are ignored; a number glued to
  letters (`tel5491...`) is ignored.
- Hosts only from `http(s)` URLs; `ftp://`, bare `evil.com`, `evil.com/path`
  are not hosts. An address only reaches the gate if the tool call carries it as
  text (a tool that takes a contact *name* and looks it up inside is not seen).
- Identifiers in a clean run's *history summary* (compressed turns) are not
  `person`, nor tainted: the summary is neither.
- A tainted memory the run never sees (outside the top-k, not recalled) is not
  tracked; the model cannot be steered by what it never read.
- Scheduled jobs remain exempt (as in layer 10); a job scheduled from a clean
  run is itself checked, because `schedule_job` is external and its args carry
  the task text.
- Specialist recalls/injections do not propagate back to the parent; a parent
  that later acts on a specialist's answer is tainted by `agent:<name>` anyway.

False positives (a proposal the person reads once):
- A destination mentioned only in a tainted memory that the person means
  ("send it to the school" where the school's address came from a parsed email).
  Approving verifies the memory, so it happens once per memory.
- Every string leaf is walked, so an email *body* that merely quotes a tainted
  memory's address or link, or a URL to a host that only a tainted memory
  mentioned, is held too.
- Number-like text (long digit groups, e.g. "10 12 14 16") can read as a phone;
  it only matters when the same digits are also in a tainted memory.
- Verification is per memory: a memory that mentions two addresses verifies both
  when the person approves a call that used one of them.
- Verified memories become `tainted=0`: they now count as the person's own for
  supersession guards (a tainted memory no longer cannot retire it) and for
  `person` — an approval is a trust decision that cannot be undone from the UI
  (the origin note records it; there is no un-verify).

## Not done / noticed (out of scope, left alone)

The rest of "Tanda 2" in `review/00-PRIORIDADES.md` is untouched: scheduled-run
gate exemption, `web_fetch` as an exfiltration channel in tainted runs
(`web_fetch` is `Effect::None`; in a clean run with a tainted memory a URL
carrying data to a host from a tainted memory is not gated by this change either,
since it is not host/external), the unix-socket connect from the sandbox,
`is_own_child` fail-open, finer per-datum taint in fact extraction.
Also not done: an integration.sh scenario (the mock LLM there would need a
seeded tainted memory in the database; the approval path through `/api/chat`
(`answer_approval`) is therefore covered only by unit tests of its parts —
`verify_memories`, `trigger_memory_ids`, the decide/verify/repeat loop — not by an
HTTP test). `describe_call` for `send_message` shows only `recipient`/`message`;
the trigger lines cover the rest.
