#!/usr/bin/env bash
# =============================================================================
# run_images.sh — make the day's LinkedIn illustrations, from cron.
# =============================================================================
# One GPU holds both Funes' model and the image model, and not at once. So the
# images are made in a window: take the GPU from the LLM, start ComfyUI, render,
# stop ComfyUI, give the GPU back. Funes cannot do this itself — it would be
# stopping the model it is running on — so this is a cron job beside it.
#
# The one property that matters: **the model always comes back.** The restore is
# in an EXIT trap that is armed before anything is stopped, so a failed render,
# a ComfyUI that never starts, or a kill signal all end with the LLM restarted.
#
# It does nothing — and never touches the GPU — when there is nothing to do:
# the day's issue was not sent, it has no image prompts, or every image exists.
# That makes it safe to run twice and safe to run on a day the newsletter failed.
#
# Usage:   run_images.sh [publication-id]          # default: ai-pulse
#
# Exit codes:
#   0  done (or nothing to do) — individual images may still have failed; the
#      log says which, and post_tweet.py posts those items text-only
#   1  generation, or ComfyUI, failed
#   2  the issue was never sent (or no run record) — nothing done
#   4  the GPU memory never freed after stopping the model
#   5  the model did not come back healthy — look at this first
#   6  another run is in progress
#
# Environment (defaults suit yoda; the *_CMD ones exist so tests can swap them):
#   FUNES_PUBLISH_DIR  default <checkout>/data/newsletter
#   LLAMA_CTL          default ~/launch_llama.sh        LLM_MODEL  default: whatever serves :8080, else qwen9b
#   COMFY_DIR / COMFY_PYTHON / COMFY_PORT / COMFY_ARGS
#   VRAM_WAIT_S / RESTORE_VRAM_WAIT_S   how long to wait for the GPU to empty before
#                      rendering / before giving the model back (default 120 / 300)
#   KILL_AFTER_S       seconds after `stop` before a model still holding the GPU is
#                      killed with SIGKILL (default 30)
#   RESTORE_ATTEMPTS   times the model is started before giving up (default 3)
#   WAIT_SENT_S        how long to wait for the run record (default 3600)
#   GENERATE_TIMEOUT_S hard ceiling on rendering (default 2400)
#   LLM_MAINTENANCE_FILE  default <checkout>/data/llm_maintenance.json — while the
#                      model is away it says until when, and Funes answers people
#                      "back in N minutes" instead of failing (src/core/llm_maintenance.h)
#   IMAGE_SECONDS / SWAP_OVERHEAD_S  the estimate written there: per image, and for
#                      the stop + ComfyUI start + model restart (default 110 / 180,
#                      from yoda's December runs: 9 images ≈ 19 minutes)
#
# Crontab (yoda) — after the newsletter run, before the first LinkedIn slot:
#   0 11 * * * /home/julio/Funes/publishing/run_images.sh ai-pulse \
#                >> ~/Funes/data/newsletter/images_log.txt 2>&1
# =============================================================================

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PUBLICATION="${1:-ai-pulse}"
PUBLISH_DIR="${FUNES_PUBLISH_DIR:-$(cd "$(dirname "$0")/.." && pwd)/data/newsletter}"
DAY="${RUN_DATE:-$(date +%F)}"
RECORD="$PUBLISH_DIR/runs/$PUBLICATION/$DAY.json"

LLAMA_CTL="${LLAMA_CTL:-$HOME/launch_llama.sh}"
LLM_PORT="${LLM_PORT:-8080}"
LLAMA_PID_DIR="${LLAMA_PID_DIR:-/tmp/llama_pids}"

# Whichever managed model is serving Funes's port right now is the one to stop
# and bring back. On 2026-10-18 Funes had been moved to qwen27b the evening
# before; a fixed qwen9b stopped nothing (its pid file was stale), the VRAM
# never freed, and no images were made.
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
# LLM_MODEL is settled after the wait for the issue (below), not here: the run
# starts at 09:30 and can wait an hour, and the model may change meanwhile.
LLM_HEALTH_URL="${LLM_HEALTH_URL:-http://127.0.0.1:$LLM_PORT/health}"
HEALTH_CMD="${HEALTH_CMD:-curl -fsS -m 3 -o /dev/null $LLM_HEALTH_URL}"

COMFY_DIR="${COMFY_DIR:-$HOME/ComfyUI-Installs/ComfyUI/ComfyUI}"
COMFY_PYTHON="${COMFY_PYTHON:-$HOME/torch72-test/bin/python}"
COMFY_PORT="${COMFY_PORT:-8189}"
COMFY_ARGS="${COMFY_ARGS:---vram-headroom 2 --cpu-vae}"
COMFY_CMD="${COMFY_CMD:-cd $COMFY_DIR && exec $COMFY_PYTHON main.py --listen 127.0.0.1 --port $COMFY_PORT $COMFY_ARGS}"
COMFY_LOG="${COMFY_LOG:-$PUBLISH_DIR/comfy_images.log}"

GENERATE_CMD="${GENERATE_CMD:-python3 $SCRIPT_DIR/generate_images.py $DAY --dir $PUBLISH_DIR --publication $PUBLICATION --server http://127.0.0.1:$COMFY_PORT}"
GENERATE_TIMEOUT_S="${GENERATE_TIMEOUT_S:-2400}"
BACKFILL_CMD="${BACKFILL_CMD:-python3 $SCRIPT_DIR/generate_images.py $DAY --dir $PUBLISH_DIR --publication $PUBLICATION --backfill}"

VRAM_USED_MB_CMD="${VRAM_USED_MB_CMD:-}"
VRAM_FREE_BELOW_MB="${VRAM_FREE_BELOW_MB:-2000}"
VRAM_WAIT_S="${VRAM_WAIT_S:-120}"
KILL_AFTER_S="${KILL_AFTER_S:-30}"
RESTORE_VRAM_WAIT_S="${RESTORE_VRAM_WAIT_S:-300}"
RESTORE_ATTEMPTS="${RESTORE_ATTEMPTS:-3}"
COMFY_WAIT_S="${COMFY_WAIT_S:-180}"
LLM_WAIT_S="${LLM_WAIT_S:-600}"
WAIT_SENT_S="${WAIT_SENT_S:-3600}"
POLL_S="${POLL_S:-30}"
LOCK_FILE="${LOCK_FILE:-/tmp/funes_run_images.lock}"
LLM_MAINTENANCE_FILE="${LLM_MAINTENANCE_FILE:-$(cd "$SCRIPT_DIR/.." && pwd)/data/llm_maintenance.json}"
IMAGE_SECONDS="${IMAGE_SECONDS:-110}"
SWAP_OVERHEAD_S="${SWAP_OVERHEAD_S:-180}"

log() { echo "[$(date -Is)] $*"; }

vram_used_mb() {
    if [ -n "$VRAM_USED_MB_CMD" ]; then $VRAM_USED_MB_CMD; return; fi
    local f
    for f in /sys/class/drm/card*/device/mem_info_vram_used; do
        [ -r "$f" ] && { echo $(( $(cat "$f") / 1048576 )); return; }
    done
    echo 999999     # unknown counts as "not free": better to give up than to guess
}

record_status() {
    python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("status",""))' \
        "$RECORD" 2>/dev/null
}

echo "=== $(date -Is) run_images $PUBLICATION $DAY ==="

# fd 9 holds the lock. Nothing this script starts may inherit it: llama-server,
# started by `launch_llama.sh start`, outlives this script, and a daemon holding
# the descriptor holds the lock with it — every later run would exit 6. So each
# spawn below says `9>&-`.
exec 9>"$LOCK_FILE"
flock -n 9 || { log "another run_images is in progress"; exit 6; }

# ── Is there anything to do? Decided before the GPU is touched ───────────────
waited=0
until [ "$(record_status)" = "sent" ]; do
    if [ "$waited" -ge "$WAIT_SENT_S" ]; then
        log "no 'sent' run record at $RECORD after ${WAIT_SENT_S}s — no images today"
        exit 2
    fi
    sleep "$POLL_S"; waited=$(( waited + POLL_S ))
done

LLM_MODEL="${LLM_MODEL:-$(serving_model || echo qwen9b)}"

# The curator is a small model and has skipped `image_prompt` before. While the
# LLM is still up, write any missing prompts directly. Best effort: a failure
# here means those posts go out without an image, never a failed run.
$BACKFILL_CMD 9>&- || log "prompt backfill failed (exit $?); continuing with what exists"

PENDING="$(python3 "$SCRIPT_DIR/generate_images.py" "$DAY" --dir "$PUBLISH_DIR" \
            --publication "$PUBLICATION" --pending)" || {
    log "could not read the issue; leaving the GPU alone"; exit 1; }
if [ "$PENDING" = "0" ]; then
    log "nothing to render (no image prompts, or all images exist)"
    exit 0
fi
log "$PENDING image(s) to render"

# ── The window. The trap is armed BEFORE anything is stopped ─────────────────
COMFY_PID=""

# Written (atomically) just before the model is stopped, removed by restore()
# whatever happened — a marker left behind would tell people "any minute now"
# about a model nothing is bringing back. Funes ignores one 30 minutes stale.
mark_away() {
    local since until tmp
    since=$(date +%s)
    until=$(( since + PENDING * IMAGE_SECONDS + SWAP_OVERHEAD_S ))
    tmp="$LLM_MAINTENANCE_FILE.tmp.$$"
    printf '{"reason": "newsletter_images", "since": %d, "until": %d, "model": "%s"}\n' \
        "$since" "$until" "$LLM_MODEL" > "$tmp" && mv -f "$tmp" "$LLM_MAINTENANCE_FILE" \
        && log "told Funes the model is away until $(date -d "@$until" +%H:%M)" \
        || log "could not write $LLM_MAINTENANCE_FILE; Funes will answer with errors meanwhile"
}
clear_away() { rm -f "$LLM_MAINTENANCE_FILE"; }
GEN_PID=""

stop_comfy() {
    [ -n "$COMFY_PID" ] || return 0
    if kill -0 "$COMFY_PID" 2>/dev/null; then
        kill -TERM "$COMFY_PID" 2>/dev/null
        for _ in $(seq 1 20); do kill -0 "$COMFY_PID" 2>/dev/null || break; sleep 1; done
        kill -KILL "$COMFY_PID" 2>/dev/null
    fi
    COMFY_PID=""
}

# A model that was stopped mid-reply can take longer than VRAM_WAIT_S to let go
# of the GPU. Starting it onto a GPU that is still full does not queue: it dies
# loading (2026-12-05: 800 MB free, out of memory at 35 s) and nothing is left
# serving. So the restore waits for the memory itself, and starts again if the
# model did not come up.
model_died() {
    local f="$LLAMA_PID_DIR/llama_$LLM_MODEL.pid" pid
    [ -e "$f" ] || return 1
    pid=$(cat "$f" 2>/dev/null) || return 1
    ! kill -0 "$pid" 2>/dev/null
}

# `stop` sends SIGTERM and llama-server can sit in "cleaning up before exit" for
# minutes with the whole GPU still held (2026-12-05, 2026-12-10: the images were
# given up on both times). It was told to stop; after KILL_AFTER_S the process
# is killed, if it is still the model's (the pid was read before `stop` removed
# its pid file, and the command line is checked against reuse of the number).
MODEL_PID=""
model_process_alive() {
    [ -n "$MODEL_PID" ] && kill -0 "$MODEL_PID" 2>/dev/null &&
        tr '\0' ' ' < "/proc/$MODEL_PID/cmdline" 2>/dev/null | grep -q -- "--port $LLM_PORT "
}

wait_for_vram() {
    local limit=$1 waited=0
    while [ "$(vram_used_mb)" -ge "$VRAM_FREE_BELOW_MB" ]; do
        [ "$waited" -ge "$limit" ] && return 1
        if [ "$waited" -ge "$KILL_AFTER_S" ] && model_process_alive; then
            log "$LLM_MODEL (pid $MODEL_PID) still holds the GPU ${waited}s after stop — killing it"
            kill -KILL "$MODEL_PID" 2>/dev/null
        fi
        sleep 1; waited=$(( waited + 1 ))
    done
}

restore() {
    local rc=$?
    trap - EXIT
    [ -n "$GEN_PID" ] && kill -TERM "$GEN_PID" 2>/dev/null
    stop_comfy
    local attempt=1 waited
    while :; do
        if $HEALTH_CMD 2>/dev/null; then break; fi
        wait_for_vram "$RESTORE_VRAM_WAIT_S" \
            || log "VRAM still in use after ${RESTORE_VRAM_WAIT_S}s ($(vram_used_mb) MB); starting anyway"
        log "giving the GPU back: starting $LLM_MODEL (attempt $attempt of $RESTORE_ATTEMPTS)"
        "$LLAMA_CTL" start "$LLM_MODEL" 9>&-
        waited=0
        until $HEALTH_CMD 2>/dev/null; do
            if [ "$waited" -ge "$LLM_WAIT_S" ] || model_died; then break; fi
            sleep "$POLL_S"; waited=$(( waited + POLL_S ))
        done
        if $HEALTH_CMD 2>/dev/null; then break; fi
        if [ "$attempt" -ge "$RESTORE_ATTEMPTS" ]; then
            clear_away
            log "FAILED: $LLM_MODEL not healthy after $attempt attempt(s) — Funes has no model"
            exit 5
        fi
        log "$LLM_MODEL did not come up; trying again"
        attempt=$(( attempt + 1 ))
    done
    clear_away
    log "$LLM_MODEL is healthy again (exit $rc)"
    exit "$rc"
}
trap restore EXIT
trap 'exit 130' INT TERM

MODEL_PID="$(cat "$LLAMA_PID_DIR/llama_$LLM_MODEL.pid" 2>/dev/null || true)"
mark_away
log "stopping $LLM_MODEL"
"$LLAMA_CTL" stop "$LLM_MODEL" 9>&-

# `stop` only sends the kill; the memory is free when the driver says so.
wait_for_vram "$VRAM_WAIT_S" || {
    log "VRAM still in use after ${VRAM_WAIT_S}s ($(vram_used_mb) MB) — giving up"
    exit 4
}
log "VRAM free ($(vram_used_mb) MB used)"

log "starting ComfyUI on :$COMFY_PORT"
setsid bash -c "$COMFY_CMD" >> "$COMFY_LOG" 2>&1 9>&- &
COMFY_PID=$!

waited=0
until curl -fsS -m 2 -o /dev/null "http://127.0.0.1:$COMFY_PORT/system_stats" 2>/dev/null; do
    if ! kill -0 "$COMFY_PID" 2>/dev/null; then
        log "ComfyUI exited during startup (see $COMFY_LOG)"; exit 1
    fi
    if [ "$waited" -ge "$COMFY_WAIT_S" ]; then
        log "ComfyUI not answering after ${COMFY_WAIT_S}s"; exit 1
    fi
    sleep 1; waited=$(( waited + 1 ))
done
log "ComfyUI is up; rendering"

# Backgrounded and waited on, not run in the foreground: bash holds a trap until
# the foreground command ends, so a SIGTERM would otherwise have waited out the
# whole batch with the model still stopped.
timeout "$GENERATE_TIMEOUT_S" $GENERATE_CMD 9>&- &
GEN_PID=$!
wait "$GEN_PID"
rc=$?
GEN_PID=""
if [ "$rc" -eq 124 ]; then
    log "rendering hit the ${GENERATE_TIMEOUT_S}s ceiling; posts without an image go out text-only"
fi
[ "$rc" -eq 0 ] || exit 1
log "rendering finished"
exit 0
