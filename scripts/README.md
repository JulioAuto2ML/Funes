# scripts/

Operational scripts and systemd service files for running Funes and its
companion services.


Everything these units read and write is inside the `~/Funes` checkout:
configuration in `config/`, state in `data/`. Until 5.2 the units were
`funes-v4.service` / `whatsapp-autoresponder-v4.service` and state lived in
`~/.funes-v4`, `~/Documents/X_posts` and `~/whatsapp-bridge`;
`migrate_to_one_checkout.sh` is the one-off that moved it.

## Scripts

| Script | Purpose |
|---|---|
| `funes_guardian.py` | Self-healing H1: snapshots a change before it happens, watches it, puts it back when Funes stops answering or an incident opens, or on "deshacer N". `deploy` = pull, build, restart, watched (undo = `git reset` to the old commit + the old binary). `list` shows the changes. |
| `funesctl.sh` | Thin wrapper around `systemctl --user start/stop/restart/status funes.service`. |
| `funes_bench.py` | Tool-calling benchmark: drives `/api/chat` through a fixed suite of prompts and scores whether the currently-connected model calls the right tools (and avoids the wrong ones). Run after swapping `FUNES_LLM_MODEL` to check the new model still works with Funes' agents before trusting it. `--list` for cases, `--compare` to diff saved runs across models. |
| `whatsapp_autoresponder.py` | Polls the WhatsApp bridge for incoming messages, asks the `whatsapp-autoresponder` agent for a reply, sends it back. |
| `whatsapp_whitelist.py` | CLI tool for managing the autoresponder contact whitelist (`list/add/remove`). |

## WhatsApp autoresponder

A standalone Python service (stdlib only, no external dependencies) that runs
as a systemd user service. The safety model is that the LLM never chooses a
recipient:

1. **Polls** the WhatsApp bridge's SQLite database for new messages from
   whitelisted chats.
2. **Asks Funes** via `/api/chat` with the `whatsapp-autoresponder` agent,
   authenticating with `FUNES_SERVICE_TOKEN` plus the sender's jid. That agent
   has no send capability -- only `recall`, `remember`, `read_file`.
3. **Sends** the reply back via the bridge's REST API, hardcoded to the exact
   chat the incoming message came from.

Since 4.0 the number must also be mapped to a Funes account
(`funes jid-map <jid> <username>`) or the API refuses the call. Whitelisting
decides *whether* to reply; the mapping decides *whose* memories and files the
reply is drawn from. Both are required.

Features:
- Per-chat sessions with generation rotation via `/new` command (handled in
  Python, never forwarded to the LLM)
- Document/image attachment handling: downloads, copies into the sending
  contact's own Funes workspace (`<workspace>/<user_id>/whatsapp-uploads/`,
  the account resolved by asking Funes rather than guessed locally), passes
  `[Document received: <path>]` markers to the agent
- Expired upload cleanup (default 30 days), sweeping every account's upload
  folder rather than one shared directory
- State persistence in `data/whatsapp/whatsapp_autoresponder_state.json`,
  or `WHATSAPP_STATE_PATH` if set. Two pollers on one bridge store must not
  share a watermark — the symptom is not an error, it is one poller silently
  skipping messages the other consumed
- First-run state seeds from the bridge DB's max timestamp (no backlog replay)

## Service files

| File | Purpose |
|---|---|
| `funes.service` | Funes on yoda (:8485), from `~/Funes` |
| `whatsapp-autoresponder.service` | the autoresponder script against funes on :8485. Needs `FUNES_SERVICE_TOKEN`, `WHATSAPP_WHITELIST` and `FUNES_API_URL` in `config/funes.local`, plus a `funes jid-map` per sender |
| `whatsapp-bridge.service` | the personal WhatsApp bridge (port 8090), binary in `third-party/whatsapp-mcp/whatsapp-bridge/`, session in `data/whatsapp/store` |
| `whatsapp-bridge-funes.service` | the dedicated Funes WhatsApp bridge (port 8091), same binary, session in `data/whatsapp/store-funes` |
| `llm_watchdog.sh` | Starts the model that was serving when :8080 has been down three checks in a row — not while `run_images.sh` holds the GPU swap, not onto a full GPU, at most 3 times an hour, paused by `data/llm-watchdog/paused`. |
| `llm-watchdog.service` + `.timer` | `llm_watchdog.sh` every minute, outside the funes unit (Funes must not restart the model it runs on) |
| `funes-guardian.service` + `.timer` | `funes_guardian.py watch` every minute, outside the funes unit (it has to work when funes does not) |
| `yoda.crontab` | the whole of yoda's crontab (newsletter images, LinkedIn posts, Sunday carousels); install with `crontab scripts/yoda.crontab` |
| `deploy_alternating_editions.sh` | one-off (2026-11-02): pull, build, put the issue cron jobs on alternate days, install `yoda.crontab`, restart |
| `migrate_to_one_checkout.sh` | one-off (5.2): moved yoda's state from `~/.funes-v4`, `~/Documents/X_posts`, `~/whatsapp-bridge` and `~/funes-julio` into the checkout |

Two WhatsApp numbers, two bridge instances: the personal number is used by
`whatsapp-assistant` (interactive, delegated from funes), and the dedicated
number is used by the autoresponder (automated, polled by this script).

### Authenticating the poller against 4.0

4.0 answers 401 to an unauthenticated `/api/chat`, so the script needs a
`FUNES_SERVICE_TOKEN` — and the token alone is not enough. It says the caller
is trusted; it does not say who the message is *for*. The script sends the
sender's `chat_jid` alongside it, and Funes maps that jid to an account:

```bash
cd ~/Funes && ./bin/funes jid-map '<chat_jid>' <username>
```

An unmapped jid resolves to nobody, never to a default account — so adding a
number to `WHATSAPP_WHITELIST` without mapping it gets a refusal, not somebody
else's memories. `funes jid-unmap` reverses it. Neither the token nor the jid
authenticates anything on its own.

Two paths have to be overridden for a second install, and both fail in ways
that do not look like configuration:

- **`WHATSAPP_STATE_PATH`** — the read-watermark. Shared between two pollers,
  one silently skips messages the other consumed. No error is logged.
- **`WHATSAPP_DB_PATH`** — the autoresponder reads the *dedicated* bridge
  (`store-funes`, :8091), not the personal one, and `funes.conf` gives that
  path relative to the repo root. A second clone has no `store-funes`, so the
  poller crash-loops on "unable to open database file" until it is set to an
  absolute path. Both bridges still run out of the original clone; moving
  their stores somewhere install-independent is the outstanding fix.
