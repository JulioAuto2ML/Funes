# Memory architecture — diagnosis and plan

Status: phases 1–3 **done** in 7.1.0, 4–5 in 7.2.0, 6–7 built in 7.3.0
(2026-11-10). yoda runs FUNES_AUTO_MEMORY=log; the migration has been run
only on a copy of its pool. Numbers
in the diagnosis are from yoda's `data/memory.db`, read-only, on 2026-11-10.

## Progress

`tests/memory_eval` (semantic, k=4, 30 queries over a synthetic pool shaped
like yoda's):

| after | recall@4 | hit@1 | stale-first | contamination@4 |
|---|---|---|---|---|
| baseline, 7.0.1 | 0.750 | 0.700 | 0.167 | 0.142 |
| phase 2, bounded writes | 0.817 | 0.700 | 0.167 | 0.142 |
| phase 3, provenance + taint | 0.833 | 0.700 | 0.100 | 0.108 |

Phases 4–5 needed a model, so they were measured against yoda (Qwen 27B
IQ4_XS on :8080, nomic on :8081). yoda's vectors score the same 7.1 pool
slightly higher than the laptop's CPU run, so the comparison row is re-run:

| yoda, k=4 | recall@4 | hit@1 | stale-first | contamination@4 |
|---|---|---|---|---|
| 7.1, exchanges logged | 0.858 | 0.700 | 0.100 | 0.100 |
| 7.2, extracted, run 1 | 0.767 | 0.700 | 0.067 | 0.108 |
| 7.2, extracted, run 2 (with retries) | 0.742 | 0.700 | 0.067 | 0.075 |

Read honestly: extraction makes the pool cleaner (stale-first and
contamination down, 22 memories instead of 38) and costs recall@4. The
recall lost is answers that lived only inside an exchange — the assistant's
opinion of a car, its yerba suggestion, the amount it read off an attached
bill. The 27B declines to store those because the prompt forbids storing the
assistant's answers (one of them, "the Spanish edition goes out every
weekday", was wrong). The transcript still holds them. Two runs also
differed — the CV's facts were extracted once and not the second time — so a
single run is not a measurement of a prompt change.

Qwen3-8B (CPU, laptop) was worse than logging on every metric: it extracted
the assistant's recap of its own memory as new facts and used `replaces` to
retire richer memories. Three changes came out of that run and stay:
restatements (≥0.85 cosine to a live memory) are dropped unless the model
claims they replace something; `replaces` may only retire `extracted` or
`auto` memories; `extracted` weighs 1.15, not 1.3.

**Phase 6 on a copy of yoda's pool** (2026-11-10, Qwen 27B, `memory_probe`,
14 real questions read before and after; the output stays on yoda): all 209
exchange logs handled, 3 on retry; 69 facts stored, 6 restatements dropped,
2 memories superseded, 209 logs archived. The stale "no tengo registrado tu
nombre" and the meta exchanges left every top 4 they had been in, and real
facts (a pet, a car, a medication reminder, number-format and tone
preferences) entered them. Two problems the synthetic pool could not show:

- **Merged exchange logs survive as `consolidated`.** 25 rows that
  consolidation made out of exchange logs (some still literally `User said …`)
  are not `auto`, so the migration does not take them, and at weight 1.15
  they now hold most of the top-4 slots the archived logs left. They need the
  same treatment, with a prompt that knows it is reading a merged note.
- **"Things that were done" is read too broadly.** About a third of the 69
  facts are the assistant's own actions — files it saved, agents it edited, a
  newsletter it sent on one date — which crowd questions about the newsletter
  or the setup. Phase 7 will archive the uncited ones after 90 days; a
  narrower prompt (actions that change the person's world: a job scheduled, a
  bill paid) would keep them out in the first place.

**Fixing the two gaps** (7.3, re-probed twice on fresh copies):

- Consolidated rows are migrated too — as an exchange when still in that
  shape, otherwise as a *note* the prompt labels as "stored earlier, in the
  assistant's words". 245 rows queued (34 notes); none of the merged logs
  that held the top 4 is in any top 4 after.
- "Things done" now means things that change the person's world (a reminder
  scheduled, a bill paid, something sent for them), and the assistant's own
  work (files, code, agents, searches, drafts) is excluded: 69 facts → 46 → 44.
  The synthetic eval was unchanged by it (0.742 / 0.700 / 0.067 / 0.075).

Two more problems surfaced and are handled in code, not prompt:

- **An invented fact.** In both re-probes the 27B wrote the person's Ford
  Territory as a *Renault* Territory. Facts are now grounded: every
  capitalised name a fact uses (weekday/month names aside) must appear in its
  source exchange or somewhere in the person's memories, or the fact is
  dropped. On the third probe that dropped the Renault fact and three facts
  where the model had only expanded an abbreviation ("Mun" → "Municipalidad",
  "UK" → "Reino Unido") — a loss in the safe direction.
- **Answer shapes.** `{}` (meaning "nothing") and `[{"facts": …}]` are
  accepted. A model that answers in prose three times leaves the log live —
  one exchange of 245 on the last run.

Runs differ: the same exchange produced the car fact in one probe and nothing
in another. Read any single run as a sample.

"What's my name?" still fails, now for a different reason: the stale
negative is gone (no fact is extracted from it), but the English question
does not reach the Spanish "El usuario se llama Julio." That is a
cross-language recall problem, not a memory-model one.

What changed from the proposal while building it:

- **Attribution is applied when a memory is read, not stored.** Storing
  "per url:host: …" moved the vector enough to bury a web fact for the very
  question it answers (GPT-6 query: found → not in the top 4). The claim is
  stored bare with `origin`/`tainted` beside it, and `Memory::presented()`
  adds the attribution in the agent's memory block, the `recall` tool and
  `GET /api/memories`.
- **Taint is deny-by-default.** Every tool taints except a short list of
  built-ins that return the caller's own data (`memory_provenance.cpp`,
  `kOwnData`) — MCP tools, generated HTTP tools, `run_script`,
  `delegate_to_agent` and `read_result` included. A run's auto-memory is
  marked tainted too (not re-attributed; `I replied:` already says whose
  words they are), so it anchors no link expansion.
- **What 1–3 cannot fix:** "what's my name?" still ranks the stored "I don't
  have your name" exchange first. That is defect 1 and 3 — exchanges stored
  as memories, nothing superseded — which is phases 4 and 5.

## Memory lab, 2026-12-10 (7.26)

Julio's report: recalled memories are often irrelevant to the chat, or confuse
the model. `tests/memory_eval/memory_lab` (new) replays messages against a pool
and prints every ranked candidate with its cosine, and puts questions to the
chat model under different memory conditions. Measured on a scratch copy of
yoda's live pool (79 `funes` memories, 108 real messages, 40 labelled
questions) and on `lab_fixture.json` (new, synthetic, categorised).

What it found:

- **The embedding model is English-only.** nomic-embed-text-v1.5 on a mostly
  Spanish pool: "¿cómo se llama mi esposa?" ranked "medicación llamada Relvar"
  above the wife. Qwen3-Embedding-0.6B (CPU, ~1 GB RAM, ~30 ms a query):

  | yoda's pool, k=6 | recall@6 | hit@1 |
  |---|---|---|
  | 7.25: nomic, source-weighted | 0.547 | 0.440 |
  | nomic, cosine only | 0.773 | 0.560 |
  | Qwen3-Embedding, cosine only | 0.973 | 0.920 |

  Synthetic pool, hit@1 by kind: cross-language 0.25 → 0.88, direct 0.64 →
  0.86, paraphrase 0.25 → 0.50. nomic's own prefixes did not help.
- **Source weights inverted relevance.** At 1.3, long taught notes outranked
  the memory that answered — the wife's name (tainted, 1.0) fell out of the
  top 30. 0.55 → 0.77 by removing them alone.
- **There was no floor.** The top k went into every prompt: one School of
  Rock policy reached 61 of 108 real messages, "Perfecto!" included. With
  nomic no cosine floor separates relevant from not (relevant median 0.67,
  chit-chat up to 0.69); with Qwen3 0.45 keeps ~85% of what a question needs
  and injects ~nothing into chit-chat (0.00 per message), follow-ups (0.17),
  lexical traps (1.0).
- **What the model does with it** (27B, funes's prompt and `recall` tool, 24
  labelled questions): today's top 6 answered 17 right, no injection (recall
  tool only) 15, only the right memories 24, Qwen3 + floor 0.47 (≤4) 24, with
  about one memory shown. Every failure was a false "no lo tengo guardado,
  ¿me lo decís?" — which invites the person to teach it again. Irrelevant
  memories were mostly ignored but leaked into 2 of 15 general answers ("como
  tomás clases en School of Rock, te recomiendo…").
- **Stale state is not a retrieval problem.** The Relvar reminder is live
  (notify_user fires at 20:00), but an August "the cron job was deleted"
  memory made the answer "deleted" under every condition that showed it.
  Every fact the 11-10 migration extracted is dated 2026-11-10, so dates
  cannot order them either, and the prompt does not say what day it is.
  Qwen3 ranks stale-first *more* often than nomic (synthetic 0.50 vs 0.25,
  extract-mode eval 0.233 vs 0.167): it sees that both are about the same
  thing. Fixed by structure, not by the embedder.
- **Links** changed 21 of 648 top-6 slots on real traffic, none for the
  better. **FTS fill** never fires under semantic recall (it only fills empty
  slots). The `lang` column is written and never read.
- The extractor wrote the person's Ford as a "Toyota Territory" (#580); the
  proper-noun check passed it because "Toyota" occurs in another memory.
- 59 of ~320 `recall` calls in one lab run arrived as XML-style text and were
  rescued by `llm_client`. Works, but should not need rescuing.

7.26 does the first three: Qwen3-Embedding with a query instruction
(`FUNES_EMBED_QUERY_PREFIX`), cosine only (`source_weight` removed), a floor
on what is injected (`FUNES_MEMORY_MIN_SCORE=0.45`, k 6 → 4; the `recall`
tool is unaffected). A stored canary vector notices a changed embedding model
and has the backfill re-embed the pool.

The original fixture (`fixture.json`, 75% exchange logs — the pre-7.2 shape)
gets *worse* hit@1 with Qwen3 and no weights (0.767 → 0.600): a stored
"what's my name? — I don't know" is a very good semantic match for "what's my
name?", and the weight used to hold it down. In extract mode, how yoda runs:

| fixture.json, exchanges extracted (27B) | recall@4 | hit@1 | stale-first | contamination@4 |
|---|---|---|---|---|
| nomic, cosine only | 0.742 | 0.667 | 0.167 | 0.217 |
| Qwen3-Embedding, cosine only | 0.775 | 0.733 | 0.233 | 0.133 |

### 7.27: the rest of the list

- **Dates.** A fact is dated by its exchange (`remember(..., created_at)`);
  the facts already stored were re-dated once from the queue (the pass
  finishes one exchange at a time, so a fact belongs to the first exchange
  of its account finished at or after it — on yoda all 61 mapped to exactly
  one). The 11-10 migration's facts now spread from July to December. The
  prompt has a `## Today` line (date only: a line that changed every minute
  would spoil llama.cpp's prompt cache for everything after it), memories
  show the day they were learned, and the framing says the later of two
  disagreeing memories is the one that holds.
- **No system state.** The extractor keeps no reminders, jobs or the
  assistant's own actions; `remember` says the same; `funes` has
  `list_jobs` and is told the schedule, not a memory, says what runs. The
  eleven such memories on yoda were archived (#506, 515, 551, 553, 558–560,
  562, 568, 569, 1117; backup `data/backups/memory-before-7.27-archive-20261210.db`).
  How the person wants jobs handled ("ask before changing the newsletter's
  schedule") is a preference and stays.
- **Grounding.** A name in a fact must appear in its exchange, the memories
  shown with it, or a memory that is not itself extracted. #580 ("Toyota
  Territory"; the car is a Ford) names a make that is in neither its
  exchange nor any other memory, and while it is stored, the old check
  would have let "Toyota" ground the next invention too.
- **Removed.** The model-judged links and their overnight pass (312 links on
  yoda: 21 of 648 top-6 slots changed, none better) and
  `memory_link_judgments`; `lang`, never read; `FUNES_AUTO_MEMORY=log`.
  The machine's `preceded_by` links stay — code writes them. FTS stays as
  keyword mode's term search (without it a recall with no embedder found
  almost nothing: LIKE matches the whole sentence), but no longer fills
  under semantic recall, and its trigger re-indexes on a text change only
  (it rewrote the row on every recall_count bump).
- **Tool calls as text.** The 59 rescued `recall` calls were the lab's own
  doing: its last round sent no tools, so the text was rescued, where the
  agent loop sends `tool_choice: none` and discards it. Production's funes
  never wrote one. On yoda, 60 days held ~70 rescues: the curator asking for
  `publish_issue` after it was refused (budget spent, identical repeat) —
  the refusal is the right answer — and 7 that ran with the tool on offer.
  The lab now ends like the loop, and a rescue logs the tool, whether the
  markup was wrapped, and any prose before it, so the next one says what
  llama.cpp's parser missed.

Measured on the same 25 labelled questions (yoda's pool re-dated, the eleven
state memories left out, funes's new prompt, Qwen3 + floor 0.45, k 4): 21
answered as with 7.26, one fixed — "is the Relvar reminder still on?" no
longer answers "deleted in August" but says it would have to check
`list_jobs` — and three (when the noticiero runs, which days the Spanish
newsletter goes out, how often the TV picture changes) went from right to
"I don't have that", because they had been answered from job memories.
The lab offers no `list_jobs`; in production they are answered from the
schedule itself, which is the point. The Galicia offer is now "August",
its real date, not "November 10". #580's Toyota is still there: a person's
memory, left for the person to correct.

## The question

The 5.0.1 review left one substantive question open: is a memory that is a
conversation log with vector search the product's claim or its weakest part?
The production pool answers it.

## What the pool actually holds

| | count | avg chars | max chars |
|---|---|---|---|
| `auto` — `User said: "…" — I replied: "…"` | **209** (75%) | 499 | 14,492 |
| `consolidated` — merged near-duplicates | 36 | 382 | 1,130 |
| `tool` — the model called `remember` | 31 | 242 | 715 |
| `user` — taught deliberately | 2 | 78 | 87 |

Links: **0**. Link judgments: **0** — the backfill was off until 7.0.

The most-recalled `auto` memories, by `recall_count`:

| recalled | what it is |
|---|---|
| 20 | "what do you remember?" — and the reply listing it |
| 17 | an attached WhatsApp image |
| 15 | "summarise what we've talked about" |
| 15 | an attached Edenor bill (PDF) |
| 15 | "what's my name?" — **"I don't have your name recorded"** |

So the five memories Funes reaches for most are: two conversations *about*
memory, two attachments, and a stale negative that contradicts a fact it does
hold (`user`: "El usuario se llama Julio."). Every one of those recalls put the
stale record into a prompt beside the true one.

## Diagnosis

Six defects, each visible in the numbers above.

1. **Exchanges are stored as memories.** `agent.cpp` writes every person-
   authored turn as `User said … I replied …`. That duplicates `turns` (which
   already keeps the transcript) and turns recall into "find a past
   conversation that looks like this one", which is why questions about memory
   recall other questions about memory. A fact the person stated once is in
   there, but wrapped in the whole exchange and outweighed by everything around it.
2. **Nothing bounds a memory.** The user half is stored whole, so an attached
   PDF becomes a 14.5k-char memory: too long to embed (the 7.0.1 incident), and
   a quarter of a small model's context if it is ever recalled.
3. **Nothing is ever superseded.** "the TV job runs as a script" and "the TV
   job was replaced by two script jobs" are both live `tool` memories. "I don't
   have your name" coexists with the name. Recall returns whichever is closer
   to the query wording, not whichever is true now.
4. **"Recalled" is read as "useful".** Pruning drops `auto` memories that were
   never recalled in 30 days. 175 of 209 have been recalled at least once,
   mostly by recall of their own kind, so the clutter protects itself.
5. **Tool-sourced text is stored verbatim and trusted most.** `remember` from a
   run that read a web page or an email stores what the model chose to copy,
   at `source=tool` weight 1.3, the same as something the person taught. This
   is 5.0.1 item #8, still open; the prompt framing is a mitigation.
6. **There is no measurement.** The 1.3 weight was tuned by hand against one
   query. No change to recall can currently be shown to help.

## Principles

Taken from what already worked in this repo, not new ones:

- **Store facts, keep conversations.** `turns` is the conversation log. A
  memory is a claim about the world, one per row, short enough to embed and to
  read in a prompt.
- **Deterministic first, model only for judgment** (the standing rule).
  Bounding, provenance, supersession bookkeeping and eviction are code. Only
  "what fact, if any, did this exchange establish?" and "does B replace A?" need
  a model, and both are already the shape of `judge_link`: a background,
  schema-checked, recorded, gated call.
- **Additive and reversible.** Nothing is deleted by a migration; superseded
  and archived rows stay in the table with a reason, excluded from recall.
- **Measure before tuning.** An evaluation set comes before any weight changes.

## Proposals

### A. A recall evaluation, first

`tests/memory_eval/`: a fixture database built from a redacted copy of yoda's
pool, plus ~40 questions Julio actually asks ("what's my name", "what car am I
looking at", "when does the Spanish issue go out", "what did we decide about
the TV job") with the memory ids a correct answer needs. A tool reports
precision@4 and *contamination@4*: how often a stale or contradicting memory
is in the top four. Runs offline against the CPU embed server. Every later
phase reports its before/after on this.

### B. Bound what is written (no model)

- Attachments are stored as their reference (`[attached: Edenor_202604.pdf]`),
  never their extracted text — the file is already in the workspace.
- The user half is capped like the reply half already is (300 chars), cut on a
  sentence boundary.
- `remember` refuses text over 500 chars with an error asking for one
  sentence; the tool description already says "one self-contained sentence".

Fixes defect 2 immediately and shrinks defect 1's damage without changing what
is remembered.

### C. Provenance and taint (no model)

New columns: `origin` (`turn:<id>`, `tool:<name>`, `url:<host>`) and `tainted`
(the run had called a tool that returns third-party content — `web_fetch`,
`web_search`, any MCP tool, mail — before this `remember`). The run already
knows this; it is a flag on `ToolContext`.

- A tainted memory is stored as attribution ("per <host>: …"), weighted 1.0,
  not 1.3, and is never the anchor of a link expansion.
- `source=user` stays reserved for the UI's add-memory route and the person's
  own words.

Closes 5.0.1 #8 by design rather than by prompt.

### D. Facts instead of exchanges (model, background)

`FUNES_AUTO_MEMORY=extract` (new default; `log` keeps today's behaviour, `0` stays off):

1. After a `Persist::Full` run, the turn id is queued — nothing on the chat path.
2. A background worker, gated by `busy_gate` like the link backfill, gives the
   model the exchange and the user's top recalled memories, and asks for
   `{"facts": [{"text", "kind", "replaces"}]}`, checked with `answer_schema`.
   `kind` is `about_person | preference | plan | decision | event`; an empty
   list is the common, correct answer. Questions, greetings, and anything that
   is about Funes's own memory produce none.
3. Each fact is stored as `source=extracted`, `origin=turn:<id>`, bounded by B.

The "what's my name? — I don't know" exchange produces no fact, so it stops
existing as a memory. "Me llamo Julio" produces one.

### E. Supersession (model, reuses the link judge)

The link backfill already asks for a `contradicts` verdict. Make it act:
when two memories of one account contradict, the newer one supersedes the
older (`superseded_by`, `superseded_at`); recall excludes superseded rows.
Extraction's `replaces` field does the same at write time when the model
names an existing memory. `user` memories are only superseded by `user`
memories. Every supersession is shown in the UI's memory panel with an undo.

### F. Migrate the existing pool

A resumable background pass over the 209 `auto` rows: run D's extraction on
each, store the facts, set the `auto` row `archived=1`. Archived rows stay out
of recall but remain in the table and the UI. On yoda this is ~209 model calls,
gated — one or two nights.

### G. Eviction that measures use, not recall

Replace "never recalled" with "never *cited*": count a recall only when the
memory's terms appear in the reply (cheap and deterministic), and prune
`extracted` facts that are neither cited nor linked after 90 days. `user`
memories are never pruned, as now.

## Order of work

| Phase | Deliverable | Model calls | Size |
|---|---|---|---|
| 1 | A — evaluation set + baseline numbers | none | ~3 days |
| 2 | B — bounded writes | none | 1 day |
| 3 | C — provenance + taint | none | ~1 week |
| 4 | D — extraction replaces auto-memory | background | ~1 week |
| 5 | E — supersession from `contradicts` | background | ~3 days |
| 6 | F — migrate the 209 | background, one-off | ~2 days + 2 nights |
| 7 | G — cited-not-recalled eviction | none | ~2 days |

Phases 1–3 need no model and could start now. Phase 4 is the change in kind;
5 and 6 depend on it. Until 6 runs, the link backfill (on since 7.0) will
spend most of its calls relating conversation logs to each other — worth
limiting it to non-`auto` memories until then (one `WHERE` clause).

## Tests

House rule: every claim gets a test that fails without the code.

- B: a 14k-char attachment exchange stores under the cap and names the file.
- C: `remember` after `web_fetch` in the same run is tainted, weighted 1.0,
  attributed; without a fetch it is not. `test_user_isolation` gains a case
  for the new columns.
- D: a scripted mock LLM returns `{"facts": []}` for "what's my name?" and one
  fact for "me llamo Julio"; nothing is written on the chat path.
- E: two contradicting memories → only the newer is recalled; undo restores.
- The eval (A) is not a pass/fail test; it is a report checked into the PR.

## Open questions

1. **Do memories stay per agent?** 243 of 278 are `funes`'s; `voc-researcher`
   and `researcher` hold research notes that read like a cache. Should research
   notes leave the memory store for the workspace?
2. **Is the 300-char reply half worth keeping at all** once facts are
   extracted? Proposal D drops it; the transcript is in `turns`.
3. **The person's own corrections.** "No, that's wrong" in chat could feed
   supersession directly. In scope for D, or a later phase?
