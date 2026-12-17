# 7.34.0 — the fetch gate (observe first)

## The problem

`web_fetch` and the generated HTTP tools are `Effect::None`: no gate looks at
them. A prompt injection that makes the model fetch
`https://evil.example/?d=<private data from the context>` has exfiltrated that
data with a GET. Who *supplied* a URL does not matter; whether the *model
composed* it does. A URL copied verbatim from something the run saw (the
person's message, a search result, a page, an email, a memory) cannot carry data
its source's author did not already have; a URL that appears nowhere verbatim
was built by the model, and building is the only way to smuggle context out.
Legitimate composed fetches exist (`https://wttr.in/Buenos+Aires`) and we do not
know how often, so this release observes (`FUNES_FETCH_GATE=log`, the default)
and ships `propose` for when the numbers say it is livable.

## Design as built

**`src/core/url_provenance.{h,cpp}`** (pure). `normalize()`: lowercase scheme and
host, drop default port, fragment, trailing dot of the host and a trailing slash
of the path; path and query kept byte for byte; userinfo kept (it can carry
data); a URL with a space or control character is invalid. `extract(text, cap)`
reads `http(s)://` URLs from prose and markdown, trimming sentence punctuation
and the closer of `(url)` / `[x](url)`, at most 500 per text. `UrlProvenance`
stores each seen URL with a bitmask of sources (`person`, `memory`, `search`,
`page`, `tool`, `memory_tainted`, reported in that order), the same URL without
its query (for URLs that had one) and every host seen. `classify(url)` →
`seen:<source>` | `composed:same_host` | `composed:new_host` | `invalid`, plus
host, `has_query`, `query_len`. A URL is seen if its normalized form was seen, or
if it is a seen URL *with the query left off* (it says less than what was
seen). Query changed or added is `composed:same_host`; `www.` is ignored for the
host comparison only. Capped at 20 000 URLs per run.

**Provenance** (`memory_provenance.h`). `RunProvenance::urls`, with
`note_memory`, `note_person` and `note_result(tool, text)` wrappers that feed
both 7.33's `ids` and the URLs (the three existing call sites now use them).
Sources, in `agent.cpp`/`memory_tools.cpp`:
- `person`: the top-level run's message and the `user` turns of the loaded window
  (same rule as 7.33's `person`; never a delegate's task, never a scheduled
  job's).
- `memory` / `memory_tainted`: memories injected into the prompt and everything
  `recall` returns, by the memory's `tainted` flag.
- `search`: results of `web_search`; `page`: results of `web_fetch`; `tool`:
  results of any other successful tool, including `delegate_to_agent` (the
  specialist's answer) and MCP tools (email). `recall` and `read_result` are
  excluded (memories are noted as memories; a stored result was noted when it
  arrived). Captured from the full result text before the result store shortens
  it, only for calls that ran, succeeded and were not proposals.
- Inheritance: `FunesAgent::inherit()` copies `urls` whole (`inherited_urls_`),
  exactly like `ids`; a specialist's own sightings are not propagated back, but
  its answer text reaches the caller as `tool`.

**Page links.** `html_to_text` strips tags, so the model never sees an `href`.
I did **not** capture hrefs before stripping, deliberately: a URL the model was
never shown can only be reproduced by guessing, so counting it as seen would
whitelist guesses and teach nothing about the model's behaviour. Only URLs
written out in text count. Consequence to know when reading the numbers: a
"read more" link on a page is invisible to the model, so any follow-up fetch of
it is by construction composed. If the owner wants the model to be able to follow
links verbatim, the right change is to append a capped link list to the
`web_fetch` result (then they are seen for free); not done here.

**The gate** (`FunesAgent::fetch_gate`, called from `dispatch_tool` after the
permission checks, before the identifier and effects gates, for every run
including tainted ones). `fetch_gate::url_of` gives the URL: `web_fetch`'s `url`
argument, or a generated HTTP tool's template with the arguments substituted
(`HttpTemplateTool`, now a named handler type so `std::function::target` finds
it without running the tool; `ToolRegistry::handler(name)`; the URL builder is a
member so funes_core can call it although `http_tool_runtime.cpp` is a source of
the executable). Then:
- `off`: nothing. `log` (default; any unknown value is `log`): never blocks;
  `[fetch-gate] user=1 agent=funes tool=web_fetch class=composed:new_host
  query=1 qlen=34 host=evil.example tainted_run=0 scheduled=0 held=0 mode=log`
  on stderr, host and query length only, host/agent/tool sanitized so nothing can
  forge a field or end the line; and one count in `fetch_gate_stats`.
- `propose`: a `composed` `web_fetch` that the tool would not refuse anyway
  (`fetch_gate::refusal`: not http(s), private host) and that is not in a
  scheduled run becomes `ProposalStore::create(..., effect external, triggers
  [{kind:"fetch", shown:<whole URL>, host, class}])`. The footer under the
  reply (`proposal_text.cpp`, es/en) reads «abrir la página <URL>» and `⚠ la URL
  <URL> la armó el modelo: no aparece en ningún lugar de esta conversación (ni
  en lo que escribiste, ni en resultados de búsqueda, páginas, correos o
  memorias). Una URL armada así puede llevar datos del contexto a <host>. Mirala
  antes de aprobar.`; there is no memory to verify, so no verification line.
  Approving runs the fetch through `execute_proposal` (null provenance → not
  re-proposed). The model-facing result says it was NOT run and tells it to use
  a URL taken verbatim from a result or the person's message.
- Generated HTTP tools are **only counted**, never held, in every mode: their
  host is fixed by operator code and their URL is a template, so every call is
  "composed" by construction (`composed:new_host` for the usual API host) and
  holding them would break them all. Their body template is not examined.
- Scheduled runs: counted with `scheduled=1`, never held (like every gate;
  scheduling was the approval) and reported apart in the summary because a job's
  task text is never `person`, so its fetches are not comparable.

**Stats** (`fetch_gate::Stats`, own connection on the same file like
`ProposalStore`): `fetch_gate_stats(day, class, tool, has_query, tainted_run,
scheduled, held, n)`, primary key on all but `n`. Installation-level: **no
user id and no URL text** — counts cannot leak between accounts (the table has no
`user_id`, so `purge_user` has nothing to remove and `test_user_isolation` is
untouched). Created at server start (and by `funes fetch-stats`).

**CLI** `funes fetch-stats [--days N]` (maint_cli.cpp, in `--help`, CLAUDE.md,
unknown option → exit 2, bad `--days` → exit 2).

## Files

New: `src/core/url_provenance.{h,cpp}`, `src/core/fetch_gate.{h,cpp}`,
`tests/test_url_provenance.cpp`, `tests/test_fetch_gate.cpp`, this file.
Changed: `src/core/memory_provenance.h`, `src/core/agent.{h,cpp}`,
`src/core/tools.h` (`ToolRegistry::handler`), `src/core/tools/http_tool_runtime.{h,cpp}`,
`src/core/tools/memory_tools.cpp`, `src/core/proposal_text.cpp`,
`src/server/maint_cli.cpp`, `src/server/main.cpp`, `CMakeLists.txt` (sources +
7.34.0), `tests/CMakeLists.txt`, `tests/integration.sh` (fetch-stats), `config/funes.conf`,
`CLAUDE.md` (layer 10, CLI list), `src/core/README.md` (layer 12),
`src/core/tools/README.md`, `tests/README.md`, `docs/ROADMAP.md`.
The 7.33 identifier gate is unchanged in behaviour.

## Tests

`test_url_provenance` (4 functions): normalization (case, default ports,
fragment, trailing slash, exact path/query, userinfo, non-http), extraction
(punctuation, markdown, angle brackets, parentheses in the URL, cap), classification
(verbatim, trailing slash, fragment, query dropped is seen, query changed/added is
`composed:same_host`, new host, scheme, invalid), source order.
`test_fetch_gate` (14 functions, scripted LLM, real agent loop): person message
and earlier turn of the same conversation (another conversation does not
share); search result / page link / other tool (email) / memory (injected,
tainted, via `recall`, another account's invisible); composed classes; the
journal line exactly, no URL/path/query in it, one per fetch, sanitized host;
`off` writes and counts nothing, unknown value observes; `propose` holds composed
and runs seen, with the full URL in both languages and no verification line;
approval runs the fetch and does not re-propose; scheduled exempt but counted;
refusal before the gate (invalid scheme, private host); delegation (URL only in
the task text is composed in the specialist, the person's URL and a search result
the caller saw travel, a specialist's answer reaches the caller as `tool`);
generated tool classified and counted, never held, `url_of`; stats per day, the
summary text (percentages, query/tainted breakdown, no host in it), persistence,
empty database. `tests/integration.sh` has a `fetch-stats` section.
In the propose tests the offline sandbox cannot resolve any name, so they use an
address literal with `FUNES_ALLOW_LOCAL_FETCH=1` (otherwise the refusal
before the gate correctly applies).

## Commits

- `cbf1041` feat: url_provenance.{h,cpp}, the URLs a run has seen and whether one was composed
- `4a82ca1` feat: the fetch gate — a URL the model composed is observed, and in propose mode held
- release commit (docs, version 7.34.0, this file): hash in the report message

## Test results

`ctest`: 84 tests, 83 pass; only `cgroup` fails (no systemd in the container,
the baseline). Run three times in a row after the final build (one earlier run,
before the docs, was a fourth with the same result): the same single failure
each time, no flakiness seen. `bash tests/integration.sh`: all tests passed
(including the new `fetch-stats` checks). `funes --version` prints 7.34.0. No
new compiler warnings.

## What the owner runs after a week

    cd ~/Funes && ./bin/funes fetch-stats --days 7

(`FUNES_DB` as usual if it is not the default.) The line that decides: *composed
… of which with a query string*. If that is a handful and the hosts in the
journal (`journalctl --user -u funes | grep '\[fetch-gate\]' | grep 'class=composed' | grep 'query=1'`)
are APIs you recognise, set `FUNES_FETCH_GATE=propose`. To see who composes
what: `... | grep class=composed | sed 's/.*agent=\([^ ]*\).*class=\([^ ]*\).*host=\([^ ]*\).*/\1 \2 \3/' | sort | uniq -c | sort -rn`.

## Limitations — false positives and negatives

False negatives (an exfiltration the gate calls `seen`, or never sees):
- **Choosing among seen URLs.** A page with many links leaks log2(n) bits per
  fetch by *which* it fetches; the attacker-controlled page could offer 256
  links `evil/a0..a255` and the model picks one per byte. Real, slow, and not
  addressed (it needs a count/rate limit on seen fetches to one host, or a page
  that offers many links is itself the signal: `seen:page` with `tainted_run=1`
  to a host the person did not name).
- **Query dropped counts as seen**, so a model may truncate a seen URL to leak a
  bit; negligible.
- **An attacker's page that contains the exact exfil URL is `seen`**, but it
  cannot contain data it did not have. A *planted memory or email* carrying
  `https://evil.example/?d=` cannot append the data, because appending makes it
  composed. A **prefix-style** collector (`https://evil.example/log/<data>` where
  the page only offers `https://evil.example/log/`) is composed, good.
- Other channels are untouched: POST bodies of generated tools, `send_message`,
  DNS (the *host* of a composed URL: `https://<data>.evil.example/` is
  `composed:new_host`, caught in propose mode, but in `log` mode only seen after
  the fact), redirects (a seen URL that redirects to an attacker URL carrying a
  query is not looked at after the first hop), `web_search` queries (a search
  engine is an outbound channel too; not gated), `read_file`+anything.
- Generated tools are never held, so a generated tool pointed at an attacker's
  host is outside `propose`; the operator wrote that template.
- Results in the context the model has not seen yet (the middle of a result the
  store shortened) count as seen; harmless by the same argument (the source's
  author had it).
- A URL typed by the person into a *file* they uploaded, or in the history
  summary after compression, is neither `person` nor otherwise seen.

False positives (the gate says composed, but it is legitimate):
- **Any URL the model builds from knowledge**: `wttr.in/<city>`, an
  `en.wikipedia.org/wiki/<Title>`, `arxiv.org/abs/<id>`, a GitHub repo from
  memory-less recall. Most of the first week's `composed:new_host` will be
  these; this is what the log is for.
- **Links on pages the model cannot see** (no hrefs in `html_to_text`), see above.
- **Re-encoding**: the model decodes `%C3%A9` to `é`, adds/removes a trailing
  `/` inside the query, reorders parameters, writes `&` for `&amp;`, or
  shortens/prunes a long tracking URL. Path and query are compared exactly (that
  is the point), so each of these is composed. A source URL with the sentence
  period glued on is trimmed; one with an unusual terminator (a closing quote
  that is part of the URL) is not guessed at.
- **JSON-escaped sources**: `https:\/\/a.example\/x` in a tool's JSON result is
  not recognised as a URL, so a model copying it unescaped is composed.
  `\u0026` likewise.
- **Specialist's own sightings**: a parent that fetches a URL only its
  specialist saw is `seen:tool` if the specialist wrote it in its answer, otherwise
  composed.
- **`seen:memory` of a very old memory** is trusted though the URL may be dead;
  fine.
- **Scheduled jobs**: counted apart; a job whose task contains the URL looks
  composed in the stats because a job's task is never `person`.

Other things noticed:
- The existing per-call `[tool] ... args=...` journal line (`tool_log.h`)
  prints the call's arguments (clipped to 160 bytes), so a `web_fetch` URL *is*
  in the journal there already, query and all. The new `[fetch-gate]` line is the
  one that keeps it out; fixing the `[tool]` line (drop the query of
  `web_fetch`'s `url`) is a one-liner left out of scope.
- `tainted_run=1` is common in the log because search and any fetch taint the
  run; the interesting rows are composed fetches with a query in a run that
  *had* read outside content.
