#!/bin/bash
# gufo tensor parallel over two hosts on a strix_nhi device; the ExecStart of
# tools/gufo/gufo-tp2.service, installed as /usr/local/sbin/gufo-tp2-run.
#
# Waits for the device's port to go ACTIVE (the bring-up has run and the peer
# is up), then execs gufo with this host's rank arguments. Waiting here rather
# than in ExecStartPre keeps a late peer from holding up boot; Restart= in the
# unit covers gufo exiting (for example while its peer restarts).
#
# Firewall: both hosts must accept 19475 (bootstrap), 19476 (control) and 19477
# (bulk, opened by gufo on control_port + 1 and not a flag) from each other, or
# the pair aborts after loading weights with "TP bulk accept timed out" /
# "TP bulk connect: No route to host".
#
# /etc/gufo-tp2.env (EnvironmentFile; see gufo-tp2.env.example):
#   GUFO_TP2_TOKEN      shared TP control token, the same on both hosts
#   GUFO_TP2_RANK_ARGS  rank 0: --tp-rank 0 --host 0.0.0.0 --port 8080
#                       rank 1: --tp-rank 1 --tp-bootstrap-host <rank 0 IPv4>
#   GUFO_TP2_MODEL      optional; default Qwen3.8 Flash-Next Q8_0
#   GUFO_TP2_DEVICE     optional; default strix_nhi0
#   GUFO_TP2_CONTEXT    optional; tokens per session, default 262144 (the model's
#                       maximum and gufo's cap); the same on both ranks
#   GUFO_TP2_SESSIONS   optional; concurrent request sessions, preallocated at
#                       full context, default 4; the same on both ranks
#   GUFO_TP2_CACHE_DIR  optional; continuation disk cache, default
#                       /var/lib/gufo-qwen-cache-tp2 (empty disables it). Each
#                       rank keeps its half of every snapshot in its own host's
#                       directory; rank 0 decides what is saved and restored.
#   GUFO_TP2_CACHE_BYTES / GUFO_TP2_CACHE_STAGING_BYTES  optional; default
#                       128 GiB and 4 GiB, the single-host service's budgets
set -euo pipefail
: "${GUFO_TP2_TOKEN:?GUFO_TP2_TOKEN must be set (/etc/gufo-tp2.env)}"
: "${GUFO_TP2_RANK_ARGS:?GUFO_TP2_RANK_ARGS must be set (/etc/gufo-tp2.env)}"
models=/home/jryates/models/qwen3.8-flash-next
model=${GUFO_TP2_MODEL:-$models/Q8_0/Qwen3.8-Flash-Next-Q8_0-00001-of-00006.gguf}
device=${GUFO_TP2_DEVICE:-strix_nhi0}
context=${GUFO_TP2_CONTEXT:-262144}
sessions=${GUFO_TP2_SESSIONS:-4}
cache_dir=${GUFO_TP2_CACHE_DIR-/var/lib/gufo-qwen-cache-tp2}
cache_args=()
if [ -n "$cache_dir" ]; then
    cache_args=(--cache-disk "$cache_dir"
                --cache-disk-bytes "${GUFO_TP2_CACHE_BYTES:-137438953472}"
                --cache-disk-staging-bytes "${GUFO_TP2_CACHE_STAGING_BYTES:-4294967296}")
fi

waited=0
until [ "$(cat "/sys/class/infiniband/$device/ports/1/state" 2>/dev/null)" = "4: ACTIVE" ]; do
    if [ $((waited % 60)) -eq 0 ]; then
        echo "gufo-tp2: waiting for $device port 1 ACTIVE (${waited} s)"
    fi
    sleep 2
    waited=$((waited + 2))
done

# The production sampling defaults of the single-host service (gufo.service).
# shellcheck disable=SC2086  # GUFO_TP2_RANK_ARGS is a list of arguments
exec /usr/local/bin/gufo-tp2 serve llm \
    --served-model-name qwen3.8-flash-next \
    --model "$model" \
    --mtp-model "$models/MTP/mtp-Qwen3.8-Flash-Next-shared-Q8_0.gguf" --speculative mtp \
    --context "$context" --sessions "$sessions" --max-tokens 16384 --reasoning-effort medium \
    --temperature 1.0 --top-p 0.95 --top-k 20 \
    --tp-world-size 2 --tp-bootstrap-port 19475 --tp-control-port 19476 \
    --tp-rdma-device "$device" --tp-gid-index 0 \
    --tp-control-token "$GUFO_TP2_TOKEN" \
    "${cache_args[@]}" \
    $GUFO_TP2_RANK_ARGS
