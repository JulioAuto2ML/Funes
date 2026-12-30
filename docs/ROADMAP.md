# Roadmap — what is pending

The one planning document. It lists only what is **not done**; what shipped is
in `git log`, `CLAUDE.md` and the per-directory READMEs. When an item ships,
delete it here.

Checked against the code of 7.38.0 on 2026-12-30. Items marked **[yoda]** depend
on production state that the repository does not show: check there first, they
may already be done.

The plans this file replaced (OS, memory, self-healing, generalization,
knowledge offload, TV) are in history, with their measurements and "what was
built" tables:

```bash
git show b441711:docs/os-plan.md      # or memory-plan, self-healing-plan, generalization-plan, knowledge-offload-plan, tv-ideas, ROADMAP
```

## 1. Next: decisions with a date or data waiting

| What | When / how | Done when |
|---|---|---|
| **LinkedIn picture test** (4–16 January) | From 2027-01-18: export, `publishing/linkedin_report.py`, line "text only". Thresholds fixed before any data: ratio ≥ 1.3 and p < 0.05 → drop the images; ≤ 0.77 and p < 0.05 → keep them; anything else → two more weeks, or choose by cost. | The images stay or go. |
| **Policy cap** (`selection.topics`, two per issue) | Starts by itself on 2027-01-18. | A week of issues respects it without going short. |
| **Fetch gate: `log` or `propose`** (7.34) **[yoda]** | `funes fetch-stats --days 14`. It was meant to be decided after a week of numbers; it shipped 2026-12-17. | `FUNES_FETCH_GATE` is chosen, with the number that justified it. |
| **Tighten old jobs' `allow` lists** (7.35) **[yoda]** | Every job from before 7.35 has `["*"]`, so the scheduled-run gate does not protect it. `funes cron-allow <id> <keys...>`, one job at a time, newsletter last. | No job that reads outside content has `["*"]`. |

## 2. Reliability and operations

| What | Why | Size |
|---|---|---|
| **Jobs probe: two distinct failed runs** | `fail_after: 2` counts probe rounds two minutes apart, and both see the same last run, so one bad run of a frequent job opens an incident. Fix written, never merged: `a89012e` (`claude/zealous-wright-iuwqqu`). | S |
| **Interrupted deploy** | If `funes_guardian.py deploy` dies between the pull and `applied`, the change becomes `abandoned` and is not undone: new tree, old or partial binary, no notice. | S |
| **Missed-run catch-up** | After downtime every overdue job starts at once against one LLM, however late. Needs a "too late" cutoff and a concurrency cap. | S–M |
| **Concurrency ceiling** | One HTTP worker thread per chat for the whole run. Not seen to bite; do it when it does. | M |
| **Self-healing H4** | Rules for raising a runbook to `act`, from its `heal_eval` score and approved runs that held. Today levels are raised by hand. | days |
| **Undo for runbooks that write** | `heal.yaml` accepts only `undo: none`, so nothing that writes files (`prune_backups`) can be proposed. Wire the guardian's snapshot in. | days |
| **Self-healing H5** | The model writes the fix (YAML, or a patch on a branch with `ctest`), always as a proposal. Not before H4 has numbers. | open |
| **Machine memory, second half** | A daily digest ("3 deploys, X failed all day"), and the system journal (OOM kills, system units), which needs julio in `systemd-journal`. Tune first what is promoted **[yoda]**. | ~1 week |
| **`publish_briefing` ports** **[yoda]** | Still `learn: true`: read `data/learn/`, write its `connect:` list, drop the flag. | hours |

## 3. Security and correctness left from the December review

Low severity. Each was re-read in today's code and is still there.

| What | Where | Size |
|---|---|---|
| Unknown username answers without the PBKDF2 work, so logins can be enumerated by timing | `users.cpp`, `verify_login` | S |
| Behind `tailscale serve` every client is 127.0.0.1: five bad logins lock everyone out. The throttle also evicts by key order, not age | `api.cpp`, login throttle | S–M |
| The WhatsApp MCP server can read every account's workspace, for a `send_file` the agent is not given | `agents/whatsapp-assistant.yaml`, `access.read` | S |
| Text quoted anywhere in a reply can be recovered as a tool call | `llm_client.cpp`, `extract_xml_blocks` | S |
| In an interactive or delegated run a call that was only *proposed* satisfies `require_tools` (fixed for scheduled runs only) | `agent.cpp`, `record_call` | S |
| Journal unit names are forgeable, unquoted and uncapped, and reach the doctor; its answer goes to WhatsApp without saying it was written from log text | `host_sources.cpp`, `doctor.cpp` | S |
| With cgroups off, processes a call leaves behind survive it (yoda has them on) | `process_runner.cpp` | S |
| Script numbers are cut to six digits (`1234567.89` → `1.23457e+06`) | `script_library.cpp`, `json_scalar` | S |
| `pdftotext` warnings are mixed into the extracted text | `pdf_extract.cpp` | S |
| Retired memories keep their vectors and can crowd live ones out of recall as the pool grows | `memory.cpp`, `recall_semantic` | M |
| `unshare`/`setns` allowed in the sandbox; NAT64 and 6to4 addresses not judged private | `sandbox.cpp`, `net_guard.cpp` | S |
| `run_publication.sh` cannot work (no authentication since 4.0) and its README calls it the cron entry: delete | `publishing/` | S |

Known limits, accepted: the identifier gate misses obfuscated addresses, and
the fetch gate does not count *which* seen link is chosen
(`review/09-…`, `review/10-…`).

## 4. Product

| What | State |
|---|---|
| **Approve / reject buttons** in the web UI | The `proposal` event exists and nothing draws it; "aprobar N" is typed. Small, and useful every day. |
| **LinkedIn image style test** | Vary the prompt that generates the images. Only if section 1's test keeps them. It measures the readers and LinkedIn's filter together. |
| **Grounding for `content-writer`** | Check article claims against the pages actually fetched, as `publish_issue` does. Needs a cache of what was fetched. |
| **Singing practice**: camera, progress view | Phases 3–4; phases 1–2 shipped in 7.24–7.25. |
| **Agent playbooks** | Per-agent dead ends and what worked, read whole at the start of a run instead of recalled by similarity. Idea only (`origin/claude/funes-v7-paper-review-vrubfk`). |
| **Memory: two open questions** | Should research notes leave the memory store for the workspace? Should "no, that's wrong" in a chat supersede a memory directly? |

**TV**, in suggested order; none scheduled. Rules for all: stills only, GPU work
only inside `run_images.sh`'s window, and anything personal is opt-in because
the TV is the household's.

1. Mats and slideshow in `tv_art`.
2. Special dates (Christmas, Halloween, national holidays, birthdays, match
   days). To settle: where the dates live, how many days around each, whether
   the placard names a person. A manual request always wins.
3. ComfyUI "picture of the day" from the top story.
4. Smaller: four times of day of one scene, almanac or morning poster, guest
   mode with the WiFi QR, own projects on the wall, more museums, brightness and
   colour temperature, motion by DLNA (speculative).

## 5. New idea: Funes operates the person's desktop, without looking at pixels

Source: julio's conversation with Grok, 2026-12-30. Nothing built. **Verdict:
the split is right, the proposed contract is not safe yet, and the value is
unproven. Do the spike below; build nothing else until it answers.**

**The idea.** Computer use by screenshots is slow, costly and fragile. Desktops
already publish their UI as a structured tree for screen readers (AT-SPI on
Linux). Funes stays on the server (model, memory, policy); a small **client** on
the person's machine, with no model, runs six tools: `ui_snapshot`, `ui_find`,
`ui_action`, `ui_type`, `ui_hotkey`, `ui_window`. Elements have short-lived ids,
errors a closed list of codes, and screenshots are the last resort.

### Pros

- Text instead of images: fewer tokens, no guessed coordinates, and nothing on
  screen leaves the house. It suits a local model.
- Same principle as the rest of Funes: the model proposes, code executes.
- The server barely changes. Funes already speaks MCP over HTTP with per-tool
  `effects:`, so a client can be **an MCP server on the laptop** for the trial.
- Reaches applications with no API, and is the base for voice control later.
- If the client is off, only these tools are lost.

### Cons

- **It fights the effects gate.** Reading a window that shows a page or an email
  is outside content, so every click after the first snapshot becomes "aprobar
  N". Safe and unusable. Marking `ui_snapshot` as own data makes it usable and
  opens the door to injected instructions. This is the central problem and the
  proposal does not address it.
- **A click has no effect class.** "Cancel" and "Send" are the same `ui_action`.
  The proposed `ui_type: workspace` is wrong: `workspace` is never gated, and
  typing in a terminal is an unrestricted shell. All acting tools must be
  `external`. Staging cannot help: there is no overlay for a click.
- **It could approve itself**: the browser with Funes's own UI is on that desktop.
- **The sandbox adds little.** Whoever holds the session bus holds the session,
  which is why 7.36 denies unix sockets. The limit has to be the client's own code.
- **Uneven coverage**, to be measured: GTK and Qt usually expose a good tree;
  Chromium and Electron may need accessibility switched on; Wayland restricts
  synthetic keys and window control. Windows, macOS and phones are other clients.
- **Many steps on a slow model.** Each action is a snapshot plus a completion on
  one GPU with a 16K window. "Faster than vision" is not "fast".
- **A second program to maintain**: install, pairing, updates, versions.
- **Competes with better routes.** Mail, files, calendar and services are better
  through MCP, D-Bus or a script, and web pages through the browser's DOM. What
  is left for AT-SPI may be small.

### What the contract must change

| Proposed | Problem | Instead |
|---|---|---|
| Approve each effect through the gate | Unusable, see above | One approval per **task**: these applications, these minutes, shown on the desktop, with a stop key. Sending, deleting and paying still ask one by one |
| Approve in the web UI | Same desktop | Approve from WhatsApp or another device; the client refuses Funes's UI, terminals, password managers and system dialogs |
| `SO_PEERCRED` or a session token | `SO_PEERCRED` works only within one machine | A token per device, paired once, revocable, tied to one account; the client dials out over the tailnet |
| `retryable: true` on `STALE_ID` | The same call can never succeed | `next: resnapshot \| retry \| ask \| stop` |
| Retry after `TIMEOUT` | The click may have happened: that is how a LinkedIn post went out twice (7.23.1) | `UNCERTAIN` for any action without proof; look again, never repeat blindly |
| Snapshot of 40–80 elements | Over 2 KB goes to the result store and the model sees a preview | Keep it under 2 KB, or exempt it like `harvest_candidates` |
| Snapshot after every action | The third identical call in a run is refused | Return the changed elements with each action's result |
| Client tools in the agent's YAML | An agent's MCP server is shared by all accounts | Route by account; until then `shared_identity`, admin only |

### Order of work

| Step | What | Size |
|---|---|---|
| 0 | **Write down five real tasks** that mail, files, scripts or a web API cannot already do. Fewer than three: stop here. | an hour |
| 1 | **Spike, not product**: a small MCP server over AT-SPI on one Linux desktop, disposable session, no real accounts. Measure for each task: is the tree usable, tokens, seconds, success in 10 tries. Same tasks through the browser's DOM where they are web. | days |
| 2 | **Decision.** Proposed bar, to fix before measuring: at least 3 of 5 tasks succeed 8 times in 10, in under a minute each. Below it, close the idea and keep the numbers. | — |
| 3 | Client with what needs no UI control: notification, open a file or URL, clipboard on request, active window. Pairing and routing by account are built and proven here. | ~1–2 weeks |
| 4 | Read-only UI (`ui_snapshot`, `ui_find`): "what does this error say?" | ~1 week |
| 5 | Acting tools, with the per-task approval and an application allowlist, empty by default. | 2–3 weeks |
| 6 | Voice, only after 5 works typed. | open |

Sizes are guesses until step 1. To answer first: which desktop and session
(GNOME or KDE, X11 or Wayland) does the client target?

## 6. Research: knowledge offloading

The branch `feat/knowledge-offload-e0` holds the plan, notebook, results and two
paper drafts. It left `main` at 7.23.1 (82 commits behind on 2026-12-30): merge
it, or leave it as the archive, but decide before writing more on it.

Done there: E0, E1 (size curve), GSM8K control, H5/H8, E5 (the lookup LoRA).

| Pending | Note |
|---|---|
| Finish and publish paper 1 (inference) | Markers left are indexed in its Appendix B.5: second labeller for 200 answers, VRAM capture, build versions, what gets released. |
| Finish paper 2 (changing the model) | A second training seed; E1b and E6 are the author's decision. |
| `web` cells (27B, 2B, 4B) and the write-back control | Blocked on a search budget (~2,100 searches for the 27B cell). The alternative is to report them as partial. |
| E2 conflicts, E3 when to look up, E4 store shape | Not run. E4 is the one that could change Funes: a typed fact table beside `memories`. |
| **E7: can Funes run on a smaller model?** | The original question, and still unanswered: the skill suite does not exist. |

## 7. Deferred until something asks for it

- **Per-user publications.** First decide who owns a publication. Do not move
  `data/newsletter` into a workspace: `.env` and `subscribers.txt` would become
  readable by that account's agents, and two accounts could mail one list twice.
- **Per-user Gmail / WhatsApp credentials.** Until then those agents stay admin-only.
- **Generic channel adapter**, when a second chat channel exists.
- **`mcp-builder`**, or `tool-builder` recommending MCP before C++.
- **Voice** (STT + TTS). Deprioritised 2026-11-10; see also section 5, step 6.
- **DST in the scheduler.** Double or skipped runs on change days; no effect in a
  time zone without DST.
