#!/usr/bin/env bash
# =============================================================================
# llm_watchdog.sh — start the model again when nothing is serving :8080.
# =============================================================================
# Funes does not restart the model it runs on (the GPU is the chat's), and the
# probe only tells a person. On 2026-12-05 run_images.sh stopped qwen27b for the
# illustrations, the restart died loading, and the model stayed down four days:
# one WhatsApp message, three newsletters not sent. This is the thing beside
# Funes that puts it back, run once a minute by llm-watchdog.timer.
#
# It acts only when it is sure nobody else is about to:
#   - the model must be down for LLM_WATCHDOG_DOWN_TICKS runs in a row (default
#     3), so a restart in progress or a slow load is not mistaken for a death;
#   - run_images.sh's lock must be free — while it holds the GPU swap, the model
#     being down is the plan, and run_images restores it itself;
#   - the GPU must be empty enough to load into (a model started onto a full
#     GPU dies loading, which is how this started);
#   - not more than LLM_WATCHDOG_MAX_STARTS starts an hour: a model that dies
#     every time is a person's problem, and a loop would hide it;
#   - `touch <state dir>/paused` stops it, for when someone stopped the model
#     on purpose.
# It starts the model that was serving last (recorded while healthy), qwen27b
# if it never saw one.
#
# Environment (defaults suit yoda; the *_CMD ones exist so tests can swap them):
#   LLAMA_CTL  LLAMA_PID_DIR  LLM_PORT  HEALTH_CMD  VRAM_USED_MB_CMD
#   VRAM_FREE_BELOW_MB  LOCK_FILE (shared with run_images.sh)
#   LLM_WATCHDOG_DIR / _DOWN_TICKS / _MAX_STARTS / _DEFAULT_MODEL
# =============================================================================

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STATE_DIR="${LLM_WATCHDOG_DIR:-$(cd "$SCRIPT_DIR/.." && pwd)/data/llm-watchdog}"
LLAMA_CTL="${LLAMA_CTL:-$HOME/launch_llama.sh}"
LLM_PORT="${LLM_PORT:-8080}"
LLAMA_PID_DIR="${LLAMA_PID_DIR:-/tmp/llama_pids}"
HEALTH_CMD="${HEALTH_CMD:-curl -fsS -m 3 -o /dev/null http://127.0.0.1:$LLM_PORT/health}"
LOCK_FILE="${LOCK_FILE:-/tmp/funes_run_images.lock}"
VRAM_USED_MB_CMD="${VRAM_USED_MB_CMD:-}"
VRAM_FREE_BELOW_MB="${VRAM_FREE_BELOW_MB:-2000}"
DOWN_TICKS="${LLM_WATCHDOG_DOWN_TICKS:-3}"
MAX_STARTS="${LLM_WATCHDOG_MAX_STARTS:-3}"
DEFAULT_MODEL="${LLM_WATCHDOG_DEFAULT_MODEL:-qwen27b}"
NOW="${LLM_WATCHDOG_NOW:-$(date +%s)}"

log() { echo "[$(date -Is)] llm-watchdog: $*"; }

mkdir -p "$STATE_DIR"
LAST_MODEL="$STATE_DIR/last_model"
DOWN_COUNT="$STATE_DIR/down_count"
STARTS="$STATE_DIR/starts"

# Same rule as run_images.sh: the managed model whose command line says it is
# serving this port.
serving_model() {
    local f pid name
    for f in "$LLAMA_PID_DIR"/llama_*.pid; do
        [ -e "$f" ] || continue
        pid=$(cat "$f" 2>/dev/null) || continue
        kill -0 "$pid" 2>/dev/null || continue
        tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null | grep -q -- "--port $LLM_PORT " || continue
        name=${f##*/llama_}; echo "${name%.pid}"; return 0
    done
    return 1
}

vram_used_mb() {
    if [ -n "$VRAM_USED_MB_CMD" ]; then $VRAM_USED_MB_CMD; return; fi
    local f
    for f in /sys/class/drm/card*/device/mem_info_vram_used; do
        [ -r "$f" ] && { echo $(( $(cat "$f") / 1048576 )); return; }
    done
    echo 999999     # unknown counts as "not free"
}

if $HEALTH_CMD 2>/dev/null; then
    if m=$(serving_model); then echo "$m" > "$LAST_MODEL"; fi
    rm -f "$DOWN_COUNT"
    exit 0
fi

[ -e "$STATE_DIR/paused" ] && { log "model down, but paused ($STATE_DIR/paused)"; exit 0; }

# fd 9 is run_images.sh's lock. Held means a swap is on and the model being down
# is intended. Nothing started below may inherit it (`9>&-`), or a model started
# here would hold the lock and every later run_images would exit 6.
exec 9>"$LOCK_FILE"
flock -n 9 || { log "model down while run_images holds the GPU; leaving it to that"; exit 0; }

down=$(( $(cat "$DOWN_COUNT" 2>/dev/null || echo 0) + 1 ))
echo "$down" > "$DOWN_COUNT"
if [ "$down" -lt "$DOWN_TICKS" ]; then
    log "model not answering ($down of $DOWN_TICKS checks)"
    exit 0
fi

if [ "$(vram_used_mb)" -ge "$VRAM_FREE_BELOW_MB" ]; then
    log "model down but the GPU is still in use ($(vram_used_mb) MB); not starting onto a full GPU"
    exit 0
fi

recent=$(awk -v cutoff=$(( NOW - 3600 )) '$1 > cutoff' "$STARTS" 2>/dev/null)
if [ -n "$recent" ] && [ "$(echo "$recent" | wc -l)" -ge "$MAX_STARTS" ]; then
    log "started the model $MAX_STARTS times in the last hour and it is still down; leaving it to a person"
    exit 1
fi

model="$(cat "$LAST_MODEL" 2>/dev/null || true)"
model="${model:-$DEFAULT_MODEL}"
log "model down for $down checks; starting $model"
{ echo "$recent"; echo "$NOW"; } | grep . > "$STARTS"
rm -f "$DOWN_COUNT"
"$LLAMA_CTL" start "$model" 9>&-
exit 0
