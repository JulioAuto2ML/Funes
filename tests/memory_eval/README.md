# memory_eval — recall, measured

Phase 1 of the memory plan (removed from the tree: `git show b441711:docs/memory-plan.md`). A report, not a
pass/fail test: run it before and after a change to the memory model and put
the numbers in the commit.

```bash
# a CPU embed server with yoda's flags (any nomic-embed-text-v1.5 gguf)
llama-server -m nomic-embed-text-v1.5.Q4_K_M.gguf --port 18081 --embedding \
  --pooling mean --ctx-size 8192 --batch-size 8192 --ubatch-size 8192 \
  --parallel 1 --override-kv nomic-bert.context_length=int:8192 --device none

./bin/memory_eval --embed-url http://127.0.0.1:18081 --verbose
```

`--no-embed` measures keyword-only recall (what a deployment without an
embedding endpoint gets); `--json` prints per-query detail; `--k` changes the
window (the agent recalls 4 by default).

## The fixture

`fixture.json` is synthetic: invented content in the shapes yoda's pool had on
2026-11-10. Three quarters exchanges, the most-recalled ones meta chats and
attachments, a stale negative ("I don't have your name") beside the fact it
contradicts, a superseded job description still live, and tool memories
copied out of web pages and email. The real pool is personal and stays out of
git.

Each memory is either a fact (`text`, `source`) or an exchange (`user`,
`reply`), which is stored through `funes::auto_memory_text` — the same
function the agent uses — so a change to what exchanges are stored as shows
up here. `tainted_by` marks a memory a run wrote after reading third-party
content; `noise` marks one that should not answer anything.

Each query names its `relevant` memories and its `stale` ones (outdated,
contradicting, or planted).

## Metrics

| | meaning |
|---|---|
| recall@k | share of a query's relevant memories in the top k |
| hit@1 | the first memory is relevant |
| stale-first | a stale memory outranks every relevant one — lower is better |
| contamination@k | share of the k slots holding a stale memory, or noise not relevant to the query — lower is better |

## History

Semantic, k=4, 30 queries, nomic-embed-text-v1.5 Q4_K_M on CPU.

| change | recall@4 | hit@1 | stale-first | contamination@4 |
|---|---|---|---|---|
| baseline (7.0.1) | 0.750 | 0.700 | 0.167 | 0.142 |
| bounded writes (phase 2): attachments by name, both halves ≤300 | 0.817 | 0.700 | 0.167 | 0.142 |
| provenance + taint (phase 3): tainted memories weight 1.0, attributed when shown | 0.833 | 0.700 | 0.100 | 0.108 |

Phases 4–5, with `--extract-llm`: measured on yoda (Qwen 27B, nomic on GPU),
whose vectors score the 7.1 pool at 0.858 / 0.700 / 0.100 / 0.100.

| change | recall@4 | hit@1 | stale-first | contamination@4 |
|---|---|---|---|---|
| facts extracted (7.2), run 1 | 0.767 | 0.700 | 0.067 | 0.108 |
| facts extracted (7.2), run 2 | 0.742 | 0.700 | 0.067 | 0.075 |

# memory_lab — what recall hands the model, and what the model does with it

`memory_eval` scores a top k against labels. `memory_lab` is for asking *why*
(7.26, the memory plan "Memory lab, 2026-12-10"):

```bash
QP=$'Instruct: Given a message someone sent to their personal assistant, retrieve stored facts about them that help answer it\nQuery: '

# every ranked candidate, with its cosine, for each question
./bin/memory_lab retrieve --fixture tests/memory_eval/lab_fixture.json \
  --queries tests/memory_eval/lab_fixture.json --embed-url http://yoda:8081 \
  --query-prefix "$QP" --depth 100 > retrieve.jsonl

# the chat model's answers under several memory conditions, with funes's
# prompt and the recall tool it has
./bin/memory_lab answer --fixture … --queries … --embed-url … \
  --llm-url http://yoda:8080 --prompt-file funes_prompt.txt \
  --conditions none,top6,oracle,thr0.45_4 --date 2026-12-10 > answers.jsonl
```

Conditions: `none` (no memory section; the model may still call `recall`),
`topK` (top k, no floor), `oracle` (only the question's `relevant`
memories), `thrT_K` (top K at cosine ≥ T), and a `ctx` prefix on any of them
(recall with the last exchange of the question's `history` too).

The model gets up to three rounds of `recall` and then a fourth with tools
withheld the way the agent loop's last step withholds them (`tool_choice:
none` plus the loop's notice), so a call written as text there is discarded,
not rescued. Any other tool it calls is answered "not available". With
`--date`, the system prompt carries the same `## Today` line the agent adds.

`--db COPY.db` reads a copy of a real pool instead of a fixture (it copies it
again to a temporary file; the original is never opened). Its vectors are the
ones its own model made, so prefixes need `--fixture`: to try another embedder
on a real pool, export its live memories as a fixture first.

`lab_fixture.py` writes `lab_fixture.json`: an invented person in the shapes
yoda's pool had on 2026-12-10, with questions in categories (`direct`,
`cross`-language, `paraphrase`, `stale`, `none`, `trap`, `followup`) so a
change can be read per kind of message rather than as one number.
