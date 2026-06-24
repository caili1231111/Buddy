#!/usr/bin/env bash
set -euo pipefail

# Guest-side mixed-size latency test for FEMU Buddy experiments.
# By default it runs all mechanisms and all workloads in the current FEMU boot.
# Before each measured workload it resets the FEMU SSD with TRIM, preconditions
# with delay disabled, then enables delay for the measured fio run.
# It overwrites DEV. Run inside the VM.
#
# Request-size mix for every measured workload is computed from FEMU geometry.
# Each fio request covers one Buddy unit across all channel/chip pairs:
#   small  = nchs * luns_per_ch * small_superblock_pages  * flash_page_bytes
#   medium = nchs * luns_per_ch * medium_superblock_pages * flash_page_bytes
#   large  = nchs * luns_per_ch * large_superblock_pages  * flash_page_bytes

DEV="${DEV:-/dev/nvme0n1}"
CTRL="${CTRL:-/dev/nvme0}"
MAX_SECTORS_KB="${MAX_SECTORS_KB:-4096}"

# Mechanisms: baseline_large baseline_small plan plan_plus_1pct plan_plus_5pct
#             copyback buddy buddy_expansion all
# Use MECHS for one or more mechanisms. MECH is kept as a compatibility alias.
MECH="${MECH:-}"
MECHS="${MECHS:-${MECH:-all}}"

PREFILL_MB="${PREFILL_MB:-20000}"
INVALIDATE_MB="${INVALIDATE_MB:-4000}"
RANGE_MB="${RANGE_MB:-20000}"
TEST_WRITE_MB="${TEST_WRITE_MB:-4096}"

FEMU_SECSZ="${FEMU_SECSZ:-512}"
FEMU_SECS_PER_PG="${FEMU_SECS_PER_PG:-16}"
FEMU_PLS_PER_LUN="${FEMU_PLS_PER_LUN:-8}"
FEMU_LUNS_PER_CH="${FEMU_LUNS_PER_CH:-1}"
FEMU_NCHS="${FEMU_NCHS:-4}"

# Default measured runs use medium pressure for Buddy+expansion:
# enough write pressure to trigger GC, but with limited issue rate so local
# ch/lun idle windows can appear. Preconditioning remains high-throughput.
IODEPTH="${IODEPTH:-8}"
TEST_IODEPTH="${TEST_IODEPTH:-$IODEPTH}"
PRECOND_IODEPTH="${PRECOND_IODEPTH:-32}"
TEST_RATE_IOPS="${TEST_RATE_IOPS:-${RATE_IOPS:-3000}}"
NUMJOBS="${NUMJOBS:-1}"
IOENGINE="${IOENGINE:-libaio}"
PRECOND_BS="${PRECOND_BS:-64k}"
PRECOND_FILL_BS="${PRECOND_FILL_BS:-$PRECOND_BS}"
PRECOND_INVALIDATE_BS="${PRECOND_INVALIDATE_BS:-}"
PRECOND_FILL_RW="${PRECOND_FILL_RW:-write}"
PRECOND_INVALIDATE_RW="${PRECOND_INVALIDATE_RW:-randwrite}"
PRECOND_RANDSEED="${PRECOND_RANDSEED:-1107}"
PRECOND_PARTIAL_MB="${PRECOND_PARTIAL_MB:-512}"
PRECOND_PARTIAL_OFFSET_MB="${PRECOND_PARTIAL_OFFSET_MB:-0}"
PRECOND_PARTIAL_RANGE_MB="${PRECOND_PARTIAL_RANGE_MB:-4096}"
PRECOND_PARTIAL_BSSPLIT="${PRECOND_PARTIAL_BSSPLIT:-4k/70:8k/30}"
PRECOND_PARTIAL_RANDSEED="${PRECOND_PARTIAL_RANDSEED:-1207}"
TEST_RANDSEED="${TEST_RANDSEED:-2209}"
UNIFIED_RW_REPORTING="${UNIFIED_RW_REPORTING:-both}"

PAGE_KIB="$(( FEMU_SECSZ * FEMU_SECS_PER_PG / 1024 ))"
LARGE_UNIT_KIB="$(( PAGE_KIB * FEMU_PLS_PER_LUN * FEMU_LUNS_PER_CH * FEMU_NCHS ))"
MEDIUM_UNIT_KIB="$(( LARGE_UNIT_KIB / 2 ))"
SMALL_UNIT_KIB="$(( LARGE_UNIT_KIB / 4 ))"
PRECOND_INVALIDATE_BS="${PRECOND_INVALIDATE_BS:-4k}"

# Default workloads favor Buddy+expansion: enough write pressure to trigger GC,
# but with moderate pressure where background expansion has room to help.
# Set WORKLOADS=all to run the full eight-workload matrix.
# Workloads: seq100 rand100 seq75 rand75 seq70 rand70 seq50 rand50
#            seq30 rand30 seq25 rand25 all
# Use WORKLOADS for one or more workloads. WORKLOAD is kept as a compatibility alias.
WORKLOAD="${WORKLOAD:-}"
DEFAULT_WORKLOADS="${DEFAULT_WORKLOADS:-rand100 rand70}"
WORKLOADS="${WORKLOADS:-${WORKLOAD:-$DEFAULT_WORKLOADS}}"
BSSPLIT="${BSSPLIT:-${SMALL_UNIT_KIB}k/20:${MEDIUM_UNIT_KIB}k/60:${LARGE_UNIT_KIB}k/20}"
HOTCOLD_MIX="${HOTCOLD_MIX:-1}"
HOT_SMALL_PCT="${HOT_SMALL_PCT:-30}"
WARM_MEDIUM_PCT="${WARM_MEDIUM_PCT:-50}"
COLD_LARGE_PCT="${COLD_LARGE_PCT:-20}"
HOT_SMALL_BSSPLIT="${HOT_SMALL_BSSPLIT:-4k/100}"
HOT_SMALL_OFFSET_MB="${HOT_SMALL_OFFSET_MB:-0}"
HOT_SMALL_RANGE_MB="${HOT_SMALL_RANGE_MB:-4096}"
WARM_MEDIUM_OFFSET_MB="${WARM_MEDIUM_OFFSET_MB:-4096}"
WARM_MEDIUM_RANGE_MB="${WARM_MEDIUM_RANGE_MB:-8192}"
COLD_LARGE_OFFSET_MB="${COLD_LARGE_OFFSET_MB:-12288}"
COLD_LARGE_RANGE_MB="${COLD_LARGE_RANGE_MB:-$(( RANGE_MB > COLD_LARGE_OFFSET_MB ? RANGE_MB - COLD_LARGE_OFFSET_MB : 4096 ))}"

DO_PRECONDITION="${DO_PRECONDITION:-1}"
ENABLE_DELAY_FOR_TEST="${ENABLE_DELAY_FOR_TEST:-1}"
RESET_WITH_TRIM="${RESET_WITH_TRIM:-1}"
SUDO_KEEPALIVE="${SUDO_KEEPALIVE:-1}"

OUT_ROOT="${OUT_ROOT:-$HOME/femu-fio-latency}"
# Use a stable result directory by default so rerunning the same mechanism and
# workload overwrites the previous result instead of creating timestamped runs.
RAW_RUN_ID="${RUN_ID:-${MECHS}_${WORKLOADS}}"
RUN_ID="$RAW_RUN_ID"
RUN_ID="${RUN_ID// /_}"
RUN_ID="${RUN_ID//,/_}"
RUN_ID="${RUN_ID//:/_}"
RUN_ID="${RUN_ID//\//_}"
OUTDIR="${OUTDIR:-$OUT_ROOT/$RUN_ID}"
SUMMARY="$OUTDIR/latency_summary.csv"
CONFIG="$OUTDIR/run_config.txt"
PRECOND_SUMMARY="$OUTDIR/precondition_summary.csv"
OVERWRITE_SUMMARY="${OVERWRITE_SUMMARY:-1}"
PRINT_MEAN_TABLE="${PRINT_MEAN_TABLE:-1}"
SUDO_KEEPALIVE_PID=""

mkdir -p "$OUTDIR"

log() {
    printf '[INFO] %s\n' "$*"
}

die() {
    printf '[ERROR] %s\n' "$*" >&2
    exit 1
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "missing command: $1"
}

cleanup() {
    if [ -n "$SUDO_KEEPALIVE_PID" ]; then
        kill "$SUDO_KEEPALIVE_PID" 2>/dev/null || true
    fi
}

start_sudo_keepalive() {
    if [ "$(id -u)" -eq 0 ]; then
        return
    fi

    log "sudo authentication"
    sudo -v

    if [ "$SUDO_KEEPALIVE" = "1" ]; then
        while true; do
            sudo -n true 2>/dev/null || exit
            sleep 60
        done &
        SUDO_KEEPALIVE_PID="$!"
        trap cleanup EXIT
    fi
}

set_max_sectors_kb() {
    if [ "$MAX_SECTORS_KB" = "0" ]; then
        log "skip max_sectors_kb tuning because MAX_SECTORS_KB=0"
        return
    fi

    local dev_name="${DEV##*/}"
    local queue_path="/sys/block/$dev_name/queue/max_sectors_kb"
    [ -e "$queue_path" ] || die "missing queue limit path: $queue_path"

    log "set $queue_path=$MAX_SECTORS_KB"
    printf '%s\n' "$MAX_SECTORS_KB" | sudo tee "$queue_path" >/dev/null
    log "current max_sectors_kb=$(cat "$queue_path")"
}

flip() {
    local cdw10="$1"
    local label="$2"
    log "$label"
    sudo nvme admin-passthru "$CTRL" --opcode=0xef --cdw10="$cdw10" >/dev/null
}

flip_cdw11() {
    local cdw10="$1"
    local cdw11="$2"
    local label="$3"
    log "$label"
    sudo nvme admin-passthru "$CTRL" --opcode=0xef --cdw10="$cdw10" --cdw11="$cdw11" >/dev/null
}

disable_delay() {
    flip 4 "disable normal delay"
    flip 2 "disable GC delay"
}

enable_delay() {
    flip 3 "enable normal delay"
    flip 1 "enable GC delay"
}

unmount_dev() {
    local targets
    targets="$(findmnt -rn -S "$DEV" -o TARGET 2>/dev/null || true)"
    if [ -n "$targets" ]; then
        printf '%s\n' "$targets" | sort -r | while IFS= read -r mp; do
            [ -n "$mp" ] || continue
            log "unmount $mp"
            sudo umount "$mp"
        done
    fi
}

reset_device_with_trim() {
    if [ "$RESET_WITH_TRIM" != "1" ]; then
        log "skip TRIM reset because RESET_WITH_TRIM=$RESET_WITH_TRIM"
        return
    fi

    log "reset device with TRIM: $DEV"
    sudo blkdiscard -f "$DEV" 2>/dev/null || sudo blkdiscard "$DEV"
    sync
}

fio_common_args() {
    local depth="${1:-$TEST_IODEPTH}"
    printf '%s\n' \
        "--filename=$DEV" \
        "--ioengine=$IOENGINE" \
        "--direct=1" \
        "--iodepth=$depth" \
        "--numjobs=$NUMJOBS" \
        "--group_reporting"
}

fio_test_extra_args() {
    if [ -n "$TEST_RATE_IOPS" ] && [ "$TEST_RATE_IOPS" != "0" ]; then
        printf '%s\n' "--rate_iops=$TEST_RATE_IOPS"
    fi
}

precondition() {
    local tag="${1:-precondition}"
    local fill_mb="$PREFILL_MB"
    local small_prefill_mb="$PRECOND_PARTIAL_MB"
    local regular_fill_mb

    [ "$small_prefill_mb" -le "$fill_mb" ] || die "PRECOND_PARTIAL_MB=$small_prefill_mb must be <= PREFILL_MB=$fill_mb"
    regular_fill_mb="$(( fill_mb - small_prefill_mb ))"

    log "precondition[$tag]: trim=${RESET_WITH_TRIM} fill=${PREFILL_MB}MiB regular_fill=${regular_fill_mb}MiB small_prefill=${small_prefill_mb}MiB invalidate=${INVALIDATE_MB}MiB range=${RANGE_MB}MiB fill_rw=${PRECOND_FILL_RW} fill_bs=${PRECOND_FILL_BS} invalidate_rw=${PRECOND_INVALIDATE_RW} invalidate_bs=${PRECOND_INVALIDATE_BS} small_bssplit=${PRECOND_PARTIAL_BSSPLIT}"
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$tag" "$PREFILL_MB" "$regular_fill_mb" "$small_prefill_mb" \
        "$INVALIDATE_MB" "$RANGE_MB" "$PRECOND_FILL_RW" "$PRECOND_FILL_BS" \
        "$PRECOND_INVALIDATE_RW" "$PRECOND_INVALIDATE_BS" \
        "$PRECOND_PARTIAL_OFFSET_MB" "$PRECOND_PARTIAL_RANGE_MB" \
        "$PRECOND_PARTIAL_BSSPLIT" "$PRECOND_PARTIAL_RANDSEED" "$PRECOND_RANDSEED" \
        "$HOT_SMALL_PCT" "$WARM_MEDIUM_PCT" "$COLD_LARGE_PCT" "$HOT_SMALL_BSSPLIT" \
        "$HOT_SMALL_RANGE_MB" "$WARM_MEDIUM_RANGE_MB" "$COLD_LARGE_RANGE_MB" \
        "$TEST_WRITE_MB" "${TEST_RATE_IOPS:-}" "$TEST_IODEPTH" \
        >> "$PRECOND_SUMMARY"
    unmount_dev
    disable_delay
    reset_device_with_trim

    if [ "$regular_fill_mb" != "0" ]; then
        sudo fio \
            --name="${tag}_pre_fill" \
            $(fio_common_args "$PRECOND_IODEPTH") \
            --rw="$PRECOND_FILL_RW" \
            --bs="$PRECOND_FILL_BS" \
            --offset=0 \
            --size="${regular_fill_mb}M" \
            --output="$OUTDIR/${tag}_pre_fill.log"
        sync
    fi

    if [ "$small_prefill_mb" != "0" ]; then
        sudo fio \
            --name="${tag}_pre_small_fill" \
            $(fio_common_args "$PRECOND_IODEPTH") \
            --rw=randwrite \
            --bssplit="$PRECOND_PARTIAL_BSSPLIT" \
            --offset="${PRECOND_PARTIAL_OFFSET_MB}M" \
            --size="${PRECOND_PARTIAL_RANGE_MB}M" \
            --io_size="${small_prefill_mb}M" \
            --randrepeat=1 \
            --randseed="$PRECOND_PARTIAL_RANDSEED" \
            --output="$OUTDIR/${tag}_pre_small_fill.log"
        sync
    fi

    sudo fio \
        --name="${tag}_pre_invalidate" \
        $(fio_common_args "$PRECOND_IODEPTH") \
        --rw="$PRECOND_INVALIDATE_RW" \
        --bs="$PRECOND_INVALIDATE_BS" \
        --offset=0 \
        --size="${RANGE_MB}M" \
        --io_size="${INVALIDATE_MB}M" \
        --randrepeat=1 \
        --randseed="$PRECOND_RANDSEED" \
        --output="$OUTDIR/${tag}_pre_invalidate.log"
    sync
}

workload_args() {
    local workload="$1"
    local kind
    local write_pct
    local total_io_mb

    if [[ "$workload" =~ ^(seq|rand)([0-9]+)$ ]]; then
        kind="${BASH_REMATCH[1]}"
        write_pct="${BASH_REMATCH[2]}"
    else
        die "unknown WORKLOAD=$workload"
    fi

    if [ "$write_pct" -lt 1 ] || [ "$write_pct" -gt 100 ]; then
        die "invalid write percentage in WORKLOAD=$workload"
    fi

    if [ "$write_pct" -eq 100 ]; then
        if [ "$kind" = "seq" ]; then
            printf '%s\n' "--rw=write" "--io_size=${TEST_WRITE_MB}M"
        else
            printf '%s\n' "--rw=randwrite" "--io_size=${TEST_WRITE_MB}M"
        fi
        return
    fi

    total_io_mb="$(( (TEST_WRITE_MB * 100 + write_pct - 1) / write_pct ))"
    if [ "$kind" = "seq" ]; then
        printf '%s\n' "--rw=rw" "--rwmixwrite=$write_pct" "--io_size=${total_io_mb}M"
    else
        printf '%s\n' "--rw=randrw" "--rwmixwrite=$write_pct" "--io_size=${total_io_mb}M"
    fi
}

expand_workloads() {
    local normalized="${WORKLOADS//,/ }"

    if [ "$normalized" = "all" ]; then
        printf '%s\n' seq100 rand100 seq75 rand75 seq70 rand70 seq50 rand50 seq30 rand30 seq25 rand25
    else
        printf '%s\n' $normalized
    fi
}

expand_mechanisms() {
    local normalized="${MECHS//,/ }"

    if [ "$normalized" = "all" ]; then
        printf '%s\n' \
            baseline_large \
            baseline_small \
            plan \
            plan_plus_1pct \
            plan_plus_5pct \
            copyback \
            buddy \
            buddy_expansion
    else
        printf '%s\n' $normalized
    fi
}

mechanism_mode_cdw10() {
    case "$1" in
        baseline_large|large)
            printf '22'
            ;;
        baseline_small|small)
            printf '23'
            ;;
        plan)
            printf '24'
            ;;
        plan_plus|plan_plus_1|plan_plus_5|plan_plus_1pct|plan_plus_5pct)
            printf '25'
            ;;
        copyback|supercopyback)
            printf '26'
            ;;
        buddy|full|full_buddy)
            printf '20'
            ;;
        buddy_expansion|full_buddy_expansion|expansion)
            printf '21'
            ;;
        *)
            die "unknown mechanism=$1"
            ;;
    esac
}

mechanism_plan_plus_reserved() {
    case "$1" in
        plan_plus_1|plan_plus_1pct)
            printf '1'
            ;;
        plan_plus_5|plan_plus_5pct)
            printf '5'
            ;;
        plan_plus)
            printf '%s' "${PLAN_PLUS_RESERVED_PCT:-5}"
            ;;
        *)
            return 1
            ;;
    esac
}

mechanism_output_name() {
    case "$1" in
        baseline_large|large)
            printf 'baseline_large'
            ;;
        baseline_small|small)
            printf 'baseline_small'
            ;;
        plan)
            printf 'plan'
            ;;
        plan_plus_1|plan_plus_1pct)
            printf 'plan_plus_1pct'
            ;;
        plan_plus_5|plan_plus_5pct)
            printf 'plan_plus_5pct'
            ;;
        plan_plus)
            printf 'plan_plus_%spct' "${PLAN_PLUS_RESERVED_PCT:-5}"
            ;;
        copyback|supercopyback)
            printf 'copyback'
            ;;
        buddy|full|full_buddy)
            printf 'buddy'
            ;;
        buddy_expansion|full_buddy_expansion|expansion)
            printf 'buddy_expansion'
            ;;
        *)
            die "unknown mechanism=$1"
            ;;
    esac
}

switch_mechanism() {
    local mechanism="$1"
    local cdw10
    local reserved

    cdw10="$(mechanism_mode_cdw10 "$mechanism")"
    MECH="$(mechanism_output_name "$mechanism")"

    if reserved="$(mechanism_plan_plus_reserved "$mechanism")"; then
        flip_cdw11 27 "$reserved" "set PLAN+ reserved large percent=${reserved}"
    fi

    flip "$cdw10" "switch mechanism: $MECH"
    sync
}

init_summary() {
    if [ "$OVERWRITE_SUMMARY" = "1" ] || [ ! -e "$SUMMARY" ]; then
        printf 'mechanism,run_id,workload,bssplit,op,iops,bw_kib_s,lat_mean_us,lat_p50_us,lat_p95_us,lat_p99_us,lat_p999_us,lat_p9999_us,lat_min_us,lat_max_us,json\n' > "$SUMMARY"
    fi

    if [ "$OVERWRITE_SUMMARY" = "1" ] || [ ! -e "$PRECOND_SUMMARY" ]; then
        printf 'tag,prefill_mb,regular_fill_mb,small_prefill_mb,invalidate_mb,range_mb,fill_rw,fill_bs,invalidate_rw,invalidate_bs,small_prefill_offset_mb,small_prefill_range_mb,small_prefill_bssplit,small_prefill_randseed,invalidate_randseed,hot_small_pct,warm_medium_pct,cold_large_pct,hot_small_bssplit,hot_small_range_mb,warm_medium_range_mb,cold_large_range_mb,test_write_mb,test_rate_iops,test_iodepth\n' > "$PRECOND_SUMMARY"
    fi
}

write_run_config() {
    local regular_fill_mb
    regular_fill_mb="$(( PREFILL_MB - PRECOND_PARTIAL_MB ))"

    HOT_SMALL_RANGE_MB="${HOT_SMALL_RANGE_MB:-4096}"
    WARM_MEDIUM_RANGE_MB="${WARM_MEDIUM_RANGE_MB:-8192}"
    COLD_LARGE_OFFSET_MB="${COLD_LARGE_OFFSET_MB:-12288}"
    COLD_LARGE_RANGE_MB="${COLD_LARGE_RANGE_MB:-$(( RANGE_MB > COLD_LARGE_OFFSET_MB ? RANGE_MB - COLD_LARGE_OFFSET_MB : 4096 ))}"

    cat > "$CONFIG" <<EOF
RUN_ID=$RUN_ID
OUTDIR=$OUTDIR
DEV=$DEV
CTRL=$CTRL
MAX_SECTORS_KB=$MAX_SECTORS_KB

MECHS=$MECHS
WORKLOADS=$WORKLOADS

FEMU_SECSZ=$FEMU_SECSZ
FEMU_SECS_PER_PG=$FEMU_SECS_PER_PG
FEMU_PLS_PER_LUN=$FEMU_PLS_PER_LUN
FEMU_LUNS_PER_CH=$FEMU_LUNS_PER_CH
FEMU_NCHS=$FEMU_NCHS
PAGE_KIB=$PAGE_KIB
SMALL_UNIT_KIB=$SMALL_UNIT_KIB
MEDIUM_UNIT_KIB=$MEDIUM_UNIT_KIB
LARGE_UNIT_KIB=$LARGE_UNIT_KIB

PREFILL_MB=$PREFILL_MB
REGULAR_FILL_MB=$regular_fill_mb
SMALL_PREFILL_MB=$PRECOND_PARTIAL_MB
PRECOND_FILL_RW=$PRECOND_FILL_RW
PRECOND_FILL_BS=$PRECOND_FILL_BS
PRECOND_IODEPTH=$PRECOND_IODEPTH

INVALIDATE_MB=$INVALIDATE_MB
RANGE_MB=$RANGE_MB
PRECOND_INVALIDATE_RW=$PRECOND_INVALIDATE_RW
PRECOND_INVALIDATE_BS=$PRECOND_INVALIDATE_BS
PRECOND_RANDSEED=$PRECOND_RANDSEED

PRECOND_PARTIAL_MB=$PRECOND_PARTIAL_MB
PRECOND_PARTIAL_OFFSET_MB=$PRECOND_PARTIAL_OFFSET_MB
PRECOND_PARTIAL_RANGE_MB=$PRECOND_PARTIAL_RANGE_MB
PRECOND_PARTIAL_BSSPLIT=$PRECOND_PARTIAL_BSSPLIT
PRECOND_PARTIAL_RANDSEED=$PRECOND_PARTIAL_RANDSEED

HOTCOLD_MIX=$HOTCOLD_MIX
HOT_SMALL_PCT=$HOT_SMALL_PCT
WARM_MEDIUM_PCT=$WARM_MEDIUM_PCT
COLD_LARGE_PCT=$COLD_LARGE_PCT
HOT_SMALL_BSSPLIT=$HOT_SMALL_BSSPLIT
HOT_SMALL_OFFSET_MB=$HOT_SMALL_OFFSET_MB
HOT_SMALL_RANGE_MB=$HOT_SMALL_RANGE_MB
WARM_MEDIUM_OFFSET_MB=$WARM_MEDIUM_OFFSET_MB
WARM_MEDIUM_RANGE_MB=$WARM_MEDIUM_RANGE_MB
COLD_LARGE_OFFSET_MB=$COLD_LARGE_OFFSET_MB
COLD_LARGE_RANGE_MB=$COLD_LARGE_RANGE_MB

TEST_WRITE_MB=$TEST_WRITE_MB
TEST_IODEPTH=$TEST_IODEPTH
TEST_RATE_IOPS=$TEST_RATE_IOPS
NUMJOBS=$NUMJOBS
IOENGINE=$IOENGINE
UNIFIED_RW_REPORTING=$UNIFIED_RW_REPORTING
EOF
}

append_latency_summary() {
    local json="$1"
    local workload="$2"
    local mix_name="${3:-$BSSPLIT}"

    MECH="$MECH" RUN_ID="$RUN_ID" WORKLOAD_NAME="$workload" BSSPLIT_NAME="$mix_name" \
    JSON_PATH="$json" SUMMARY_PATH="$SUMMARY" python3 - <<'PY'
import csv
import json
import os

def get_pct(pct, name):
    if not pct:
        return ""
    keys = {
        "50": ["50.000000", "50"],
        "95": ["95.000000", "95"],
        "99": ["99.000000", "99"],
        "99.9": ["99.900000", "99.9"],
        "99.99": ["99.990000", "99.99"],
    }[name]
    for key in keys:
        if key in pct:
            return pct[key] / 1000.0
    return ""

def lat_us(v):
    return "" if v is None else v / 1000.0

with open(os.environ["JSON_PATH"], "r", encoding="utf-8") as f:
    data = json.load(f)

fields = [
    "mechanism", "run_id", "workload", "bssplit", "op",
    "iops", "bw_kib_s", "lat_mean_us", "lat_p50_us", "lat_p95_us",
    "lat_p99_us", "lat_p999_us", "lat_p9999_us", "lat_min_us",
    "lat_max_us", "json",
]

acc = {}
for job in data.get("jobs", []):
    seen = set()
    for sec_name, op in (("mixed", "total"), ("total", "total"), ("read", "read"), ("write", "write")):
        if op in seen:
            continue
        sec = job.get(sec_name, {})
        ios = sec.get("total_ios", 0)
        if not ios:
            continue
        seen.add(op)
        clat = sec.get("clat_ns") or sec.get("clat") or {}
        pct = clat.get("percentile", {})
        item = acc.setdefault(op, {
            "ios": 0,
            "iops": 0.0,
            "bw_kib_s": 0.0,
            "lat_mean_weighted": 0.0,
            "lat_p50_weighted": 0.0,
            "lat_p95_weighted": 0.0,
            "lat_p99_weighted": 0.0,
            "lat_p999_weighted": 0.0,
            "lat_p9999_weighted": 0.0,
            "lat_min_us": None,
            "lat_max_us": None,
        })

        item["ios"] += ios
        item["iops"] += float(sec.get("iops") or 0)
        item["bw_kib_s"] += float(sec.get("bw") or 0)

        for src, dst in (
            (lat_us(clat.get("mean")), "lat_mean_weighted"),
            (get_pct(pct, "50"), "lat_p50_weighted"),
            (get_pct(pct, "95"), "lat_p95_weighted"),
            (get_pct(pct, "99"), "lat_p99_weighted"),
            (get_pct(pct, "99.9"), "lat_p999_weighted"),
            (get_pct(pct, "99.99"), "lat_p9999_weighted"),
        ):
            if src != "":
                item[dst] += src * ios

        mn = lat_us(clat.get("min"))
        mx = lat_us(clat.get("max"))
        if mn != "":
            item["lat_min_us"] = mn if item["lat_min_us"] is None else min(item["lat_min_us"], mn)
        if mx != "":
            item["lat_max_us"] = mx if item["lat_max_us"] is None else max(item["lat_max_us"], mx)

rows = []
for op, item in acc.items():
    ios = item["ios"] or 1
    rows.append({
        "mechanism": os.environ["MECH"],
        "run_id": os.environ["RUN_ID"],
        "workload": os.environ["WORKLOAD_NAME"],
        "bssplit": os.environ["BSSPLIT_NAME"],
        "op": op,
        "iops": item["iops"],
        "bw_kib_s": item["bw_kib_s"],
        "lat_mean_us": item["lat_mean_weighted"] / ios,
        "lat_p50_us": item["lat_p50_weighted"] / ios,
        "lat_p95_us": item["lat_p95_weighted"] / ios,
        "lat_p99_us": item["lat_p99_weighted"] / ios,
        "lat_p999_us": item["lat_p999_weighted"] / ios,
        "lat_p9999_us": item["lat_p9999_weighted"] / ios,
        "lat_min_us": "" if item["lat_min_us"] is None else item["lat_min_us"],
        "lat_max_us": "" if item["lat_max_us"] is None else item["lat_max_us"],
        "json": os.environ["JSON_PATH"],
    })

with open(os.environ["SUMMARY_PATH"], "a", newline="", encoding="utf-8") as f:
    writer = csv.DictWriter(f, fieldnames=fields)
    for row in rows:
        writer.writerow(row)
PY
}

workload_write_pct() {
    local workload="$1"
    local write_pct

    if [[ "$workload" =~ ^(seq|rand)([0-9]+)$ ]]; then
        write_pct="${BASH_REMATCH[2]}"
    else
        die "unknown WORKLOAD=$workload"
    fi

    if [ "$write_pct" -lt 1 ] || [ "$write_pct" -gt 100 ]; then
        die "invalid write percentage in WORKLOAD=$workload"
    fi

    printf '%s\n' "$write_pct"
}

hotcold_io_mb() {
    local pct="$1"
    local write_pct="$2"
    printf '%d' "$(( (TEST_WRITE_MB * pct + write_pct - 1) / write_pct ))"
}

fio_rate_arg_for_pct() {
    local pct="$1"
    local rate

    if [ -z "$TEST_RATE_IOPS" ] || [ "$TEST_RATE_IOPS" = "0" ]; then
        return
    fi

    rate="$(( (TEST_RATE_IOPS * pct + 99) / 100 ))"
    if [ "$rate" -lt 1 ]; then
        rate=1
    fi
    printf '%s\n' "--rate_iops=$rate"
}

hotcold_rw_args() {
    local workload="$1"
    local locality="$2"
    local write_pct

    write_pct="$(workload_write_pct "$workload")"

    if [ "$locality" = "cold_seq" ]; then
        if [ "$write_pct" = "100" ]; then
            printf '%s\n' "--rw=write"
        else
            printf '%s\n' "--rw=rw" "--rwmixwrite=$write_pct"
        fi
    else
        if [ "$write_pct" = "100" ]; then
            printf '%s\n' "--rw=randwrite"
        else
            printf '%s\n' "--rw=randrw" "--rwmixwrite=$write_pct"
        fi
    fi
}

run_hotcold_test() {
    local workload="$1"
    local json
    local write_pct
    local small_io
    local medium_io
    local large_io
    local mix_name

    json="$OUTDIR/${MECH}_${workload}_mixed.json"
    write_pct="$(workload_write_pct "$workload")"
    small_io="$(hotcold_io_mb "$HOT_SMALL_PCT" "$write_pct")"
    medium_io="$(hotcold_io_mb "$WARM_MEDIUM_PCT" "$write_pct")"
    large_io="$(hotcold_io_mb "$COLD_LARGE_PCT" "$write_pct")"
    mix_name="hot_small_rand=${HOT_SMALL_BSSPLIT}/${HOT_SMALL_PCT}:warm_medium_rand=${MEDIUM_UNIT_KIB}k/${WARM_MEDIUM_PCT}:cold_large_seq=${LARGE_UNIT_KIB}k/${COLD_LARGE_PCT}"

    log "test: mechanism=$MECH workload=$workload hotcold=1 mix=$mix_name"
    log "hot/cold regions: hot=${HOT_SMALL_OFFSET_MB}+${HOT_SMALL_RANGE_MB}MiB warm=${WARM_MEDIUM_OFFSET_MB}+${WARM_MEDIUM_RANGE_MB}MiB cold=${COLD_LARGE_OFFSET_MB}+${COLD_LARGE_RANGE_MB}MiB"
    sudo fio \
        $(fio_common_args "$TEST_IODEPTH") \
        --randrepeat=1 \
        --randseed="$TEST_RANDSEED" \
        --percentile_list=50:95:99:99.9:99.99 \
        --unified_rw_reporting="$UNIFIED_RW_REPORTING" \
        --output-format=json \
        --output="$json" \
        --name="${MECH}_${workload}_hot_small_rand" \
        $(hotcold_rw_args "$workload" hot_rand) \
        $(fio_rate_arg_for_pct "$HOT_SMALL_PCT") \
        --bssplit="$HOT_SMALL_BSSPLIT" \
        --offset="${HOT_SMALL_OFFSET_MB}M" \
        --size="${HOT_SMALL_RANGE_MB}M" \
        --io_size="${small_io}M" \
        --name="${MECH}_${workload}_warm_medium_rand" \
        $(hotcold_rw_args "$workload" warm_rand) \
        $(fio_rate_arg_for_pct "$WARM_MEDIUM_PCT") \
        --bs="${MEDIUM_UNIT_KIB}k" \
        --offset="${WARM_MEDIUM_OFFSET_MB}M" \
        --size="${WARM_MEDIUM_RANGE_MB}M" \
        --io_size="${medium_io}M" \
        --name="${MECH}_${workload}_cold_large_seq" \
        $(hotcold_rw_args "$workload" cold_seq) \
        $(fio_rate_arg_for_pct "$COLD_LARGE_PCT") \
        --bs="${LARGE_UNIT_KIB}k" \
        --offset="${COLD_LARGE_OFFSET_MB}M" \
        --size="${COLD_LARGE_RANGE_MB}M" \
        --io_size="${large_io}M"
    sync

    append_latency_summary "$json" "$workload" "$mix_name"
}

run_bssplit_test() {
    local workload="$1"
    local json
    json="$OUTDIR/${MECH}_${workload}_mixed.json"

    log "test: mechanism=$MECH workload=$workload bssplit=$BSSPLIT"
    sudo fio \
        --name="${MECH}_${workload}_mixed" \
        $(fio_common_args "$TEST_IODEPTH") \
        $(fio_test_extra_args) \
        $(workload_args "$workload") \
        --bssplit="$BSSPLIT" \
        --offset=0 \
        --size="${RANGE_MB}M" \
        --randrepeat=1 \
        --randseed="$TEST_RANDSEED" \
        --percentile_list=50:95:99:99.9:99.99 \
        --unified_rw_reporting="$UNIFIED_RW_REPORTING" \
        --output-format=json \
        --output="$json"
    sync

    append_latency_summary "$json" "$workload"
}

run_test() {
    if [ "$HOTCOLD_MIX" = "1" ]; then
        run_hotcold_test "$1"
    else
        run_bssplit_test "$1"
    fi
}

print_mean_latency_table() {
    if [ "$PRINT_MEAN_TABLE" != "1" ]; then
        return
    fi

    SUMMARY_PATH="$SUMMARY" python3 - <<'PY'
import csv
import os
import sys

summary = os.environ["SUMMARY_PATH"]
rows = []
with open(summary, newline="", encoding="utf-8") as f:
    for row in csv.DictReader(f):
        if row.get("op") != "total":
            continue
        try:
            row["lat_mean_ms"] = float(row["lat_mean_us"]) / 1000.0
        except (TypeError, ValueError):
            continue
        rows.append(row)

if not rows:
    print("[WARN] no total latency rows found")
    sys.exit(0)

workloads = []
mechanisms = []
for row in rows:
    if row["workload"] not in workloads:
        workloads.append(row["workload"])
    if row["mechanism"] not in mechanisms:
        mechanisms.append(row["mechanism"])

values = {(row["workload"], row["mechanism"]): row["lat_mean_ms"] for row in rows}
first_col = max([len("workload")] + [len(w) for w in workloads])
col_width = 18

print("")
print("Average total IO latency (ms)")
print("".join([
    f"{'workload':<{first_col}}",
    *[f" {m:>{col_width}}" for m in mechanisms],
]))
for workload in workloads:
    line = [f"{workload:<{first_col}}"]
    for mechanism in mechanisms:
        value = values.get((workload, mechanism))
        line.append(f" {value:>{col_width}.3f}" if value is not None else f" {'-':>{col_width}}")
    print("".join(line))
print("")
PY
}

main() {
    need_cmd fio
    need_cmd nvme
    need_cmd python3
    need_cmd sudo
    if [ "$RESET_WITH_TRIM" = "1" ]; then
        need_cmd blkdiscard
    fi
    start_sudo_keepalive
    set_max_sectors_kb

    init_summary
    write_run_config
    log "output: $OUTDIR"
    log "summary: $SUMMARY"
    log "config: $CONFIG"
    log "precondition summary: $PRECOND_SUMMARY"
    log "request units: small=${SMALL_UNIT_KIB}k medium=${MEDIUM_UNIT_KIB}k large=${LARGE_UNIT_KIB}k bssplit=$BSSPLIT"
    log "hotcold_mix=$HOTCOLD_MIX hot_small=${HOT_SMALL_PCT}% hot_small_bssplit=$HOT_SMALL_BSSPLIT warm_medium=${WARM_MEDIUM_PCT}% cold_large=${COLD_LARGE_PCT}%"
    log "fio pressure: test_iodepth=$TEST_IODEPTH test_rate_iops=${TEST_RATE_IOPS:-none} precond_iodepth=$PRECOND_IODEPTH"

    if [ "${MECHS//,/ }" = "all" ]; then
        log "mechanism order: baseline_large baseline_small plan plan_plus_1pct plan_plus_5pct copyback buddy buddy_expansion"
    else
        log "mechanism order: ${MECHS//,/ }"
    fi

    if [ "${WORKLOADS//,/ }" = "all" ]; then
        log "workload order: seq100 rand100 seq70 rand70 seq50 rand50 seq30 rand30"
    else
        log "workload order: ${WORKLOADS//,/ }"
    fi

    while IFS= read -r mechanism; do
        switch_mechanism "$mechanism"

        while IFS= read -r workload; do
            if [ "$DO_PRECONDITION" = "1" ]; then
                precondition "${MECH}_${workload}"
            else
                log "skip precondition before $MECH/$workload because DO_PRECONDITION=$DO_PRECONDITION"
            fi

            if [ "$ENABLE_DELAY_FOR_TEST" = "1" ]; then
                enable_delay
            fi

            run_test "$workload"
        done < <(expand_workloads)
    done < <(expand_mechanisms)

    log "latency summary CSV: $SUMMARY"
    print_mean_latency_table
}

main "$@"
