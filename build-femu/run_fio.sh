#!/usr/bin/env bash
set -euo pipefail

# Guest-side wrapper for reproducing the FIO hot/warm/cold experiment.
# Copy this script and fio_latency_mixed_guest.sh into the FEMU guest, then run:
#   ~/run_fio.sh
#
# By default this wrapper runs all mechanisms except standalone buddy. It keeps
# buddy_expansion in the comparison.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FIO_GUEST_SCRIPT="${FIO_GUEST_SCRIPT:-$HOME/fio_latency_mixed_guest.sh}"

if [ ! -x "$FIO_GUEST_SCRIPT" ]; then
    if [ -x "$SCRIPT_DIR/fio_latency_mixed_guest.sh" ]; then
        FIO_GUEST_SCRIPT="$SCRIPT_DIR/fio_latency_mixed_guest.sh"
    else
        echo "[ERROR] fio_latency_mixed_guest.sh is not executable." >&2
        echo "        Expected: $FIO_GUEST_SCRIPT" >&2
        echo "        Or place it next to this script: $SCRIPT_DIR/fio_latency_mixed_guest.sh" >&2
        exit 1
    fi
fi

OUT_ROOT="${OUT_ROOT:-$HOME/femu-results}"
RUN_ID="${RUN_ID:-L3M3S4_rand100_to10_buddy_expansion}"

exec env \
    OUT_ROOT="$OUT_ROOT" \
    RUN_ID="$RUN_ID" \
    MECHS="${MECHS:-baseline_large baseline_small plan plan_plus_1pct plan_plus_5pct copyback buddy_expansion}" \
    WORKLOADS="${WORKLOADS:-rand100 rand90 rand80 rand70 rand60 rand50 rand40 rand30 rand20 rand10}" \
    PREFILL_MB="${PREFILL_MB:-16384}" \
    INVALIDATE_MB="${INVALIDATE_MB:-8192}" \
    RANGE_MB="${RANGE_MB:-16384}" \
    PRECOND_PARTIAL_MB="${PRECOND_PARTIAL_MB:-2048}" \
    PRECOND_PARTIAL_BSSPLIT="${PRECOND_PARTIAL_BSSPLIT:-4k/100}" \
    PRECOND_PARTIAL_RANGE_MB="${PRECOND_PARTIAL_RANGE_MB:-2048}" \
    PRECOND_INVALIDATE_BS="${PRECOND_INVALIDATE_BS:-4k}" \
    HOT_SMALL_PCT="${HOT_SMALL_PCT:-40}" \
    WARM_MEDIUM_PCT="${WARM_MEDIUM_PCT:-30}" \
    COLD_LARGE_PCT="${COLD_LARGE_PCT:-30}" \
    HOT_SMALL_BSSPLIT="${HOT_SMALL_BSSPLIT:-4k/100}" \
    TEST_WRITE_MB="${TEST_WRITE_MB:-2048}" \
    TEST_IODEPTH="${TEST_IODEPTH:-4}" \
    TEST_RATE_IOPS="${TEST_RATE_IOPS:-1200}" \
    "$FIO_GUEST_SCRIPT"
