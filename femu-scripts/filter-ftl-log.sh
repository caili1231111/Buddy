#!/usr/bin/env bash

set -euo pipefail

if [[ $# -lt 2 ]]; then
    cat <<'EOF'
Usage:
  filter-ftl-log.sh LOGFILE MODE [ARGS...]

Modes:
  anomaly
      Show only abnormal FDP/GC tags.

  gc
      Show the main GC/RU transition timeline.

  ruh RUHID
      Show lines related to one RU handle.

  tag TAG
      Show lines for one FDP tag, e.g. GC_NO_VICTIM.

  window LINE [RADIUS]
      Show a line window around LINE. Default radius is 20.

  first-fail [RADIUS]
      Find the first abnormal tag and print a window around it.
EOF
    exit 1
fi

logfile=$1
mode=$2

if [[ ! -f "$logfile" ]]; then
    echo "log file not found: $logfile" >&2
    exit 1
fi

if ! command -v rg >/dev/null 2>&1; then
    echo "rg is required" >&2
    exit 1
fi

abnormal_tags='ALLOC_RU_FAIL|GC_NO_VICTIM|BGC_NO_VICTIM|FGC_NO_VICTIM|FGC_NO_DEST_RU|BGC_NO_DEST_RU|WRITE_NO_CURR_RU_BEFORE_FGC|WRITE_NO_RU_AFTER_FGC|WRITE_STALL_NO_RU|RU_ADV_ALLOC_NEW_FAIL'
gc_tags='RU_ADV_EXHAUST_BEFORE_CLASSIFY|RU_ADV_TO_VICTIM|RU_ADV_TO_FULL|RU_ADV_ALLOC_NEW_BEFORE_GC|RU_ADV_ALLOC_NEW_AFTER_GC|RU_ADV_ALLOC_NEW_OK|RU_ADV_ALLOC_NEW_FAIL|GC_FREE_RU|GC_NO_VICTIM|BGC_NO_VICTIM|FGC_NO_VICTIM|FGC_NO_DEST_RU|BGC_NO_DEST_RU'

show_window() {
    local line=$1
    local radius=${2:-20}
    local start=$(( line > radius ? line - radius : 1 ))
    local end=$(( line + radius ))
    awk -v start="$start" -v end="$end" 'NR >= start && NR <= end { printf "%d:%s\n", NR, $0 }' "$logfile"
}

case "$mode" in
    anomaly)
        rg -n "FDP\\[($abnormal_tags)\\]|FTL-Err|ssd_stream_write: stall|No reclaim unit available" "$logfile"
        ;;
    gc)
        rg -n "FDP\\[($gc_tags)\\]" "$logfile"
        ;;
    ruh)
        if [[ $# -lt 3 ]]; then
            echo "ruh mode requires RUHID" >&2
            exit 1
        fi
        ruhid=$3
        rg -n "ruh=$ruhid\\b|ruhid=$ruhid\\b|curr_ru=.* ruhid=$ruhid\\b" "$logfile"
        ;;
    tag)
        if [[ $# -lt 3 ]]; then
            echo "tag mode requires TAG" >&2
            exit 1
        fi
        tag=$3
        rg -n "FDP\\[$tag\\]" "$logfile"
        ;;
    window)
        if [[ $# -lt 3 ]]; then
            echo "window mode requires LINE" >&2
            exit 1
        fi
        line=$3
        radius=${4:-20}
        show_window "$line" "$radius"
        ;;
    first-fail)
        radius=${3:-20}
        first_line=$(rg -n -m 1 "FDP\\[($abnormal_tags)\\]|FTL-Err|ssd_stream_write: stall|No reclaim unit available" "$logfile" | awk -F: 'NR == 1 { print $1 }')
        if [[ -z "${first_line:-}" ]]; then
            echo "no abnormal tag found"
            exit 0
        fi
        show_window "$first_line" "$radius"
        ;;
    *)
        echo "unknown mode: $mode" >&2
        exit 1
        ;;
esac
