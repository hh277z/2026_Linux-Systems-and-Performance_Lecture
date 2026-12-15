#!/usr/bin/env bash
# Level 2. 모의 시간 기준과 같은 장치에서 측정한 FIFO 대비 비율을 구분한다.
source "$(dirname "$0")/common.sh"
prepare l2 root "$@"
source tools/params.sh

if measure check-sim l2_run sim; then
    sim="$L/sim-mine.txt"
    cat "$sim"
    ota=$(grep '^scenario=ota ' "$sim" || true)
    scan=$(grep '^scenario=scan ' "$sim" || true)
    if compare "$(field "$ota" read_qwait_p99_us)" '<=' 1500 \
        && compare "$(field "$ota" ota_mbps)" '>=' 58; then
        ok "ota read wait p99 <= 1500 us, OTA >= 58 MB/s"
    else
        fail "ota requires read wait p99 <= 1500 us and OTA >= 58 MB/s"
    fi
    if compare "$(field "$scan" write_part_wait_max_us)" '<=' 500000 \
        && compare "$(field "$scan" ota_mbps)" '>=' 5; then
        ok "scan write wait <= 500 ms, OTA >= 5 MB/s"
    else
        fail "scan requires write wait <= 500 ms and OTA >= 5 MB/s"
    fi
    for seed in 1 2 3; do
        row=$(grep "^scenario=mixed .* seed=$seed " "$sim" || true)
        if [[ $(field "$row" exit) == 0 && $(field "$row" bad_picks) == 0
            && $(field "$row" errors) == 0 && $(field "$row" not_completed) == 0 ]] \
            && compare "$(field "$row" mixed_reqs)" '>' 0; then
            ok "mixed seed $seed"
        else
            fail "mixed seed $seed ($sim)"
        fi
    done
fi

# 원래 과제의 채점 대상은 fio clat이다. lat(slat + clat)은 분석용으로 함께 남긴다.
job_value() {
    local row
    row=$(grep "^job=$2 " "$L/live-ota-$1.txt" || true)
    field "$row" "$3"
}
if measure check-fifo l2_run live ota fifo && measure check-live l2_run live ota; then
    base_p99=$(job_value fifo front clat_p99_us)
    mine_p99=$(job_value mine front clat_p99_us)
    base_mb=$(job_value fifo ota mbps)
    mine_mb=$(job_value mine ota mbps)
    bad=$(value "$L/live-ota-mine.txt" hq_bad_picks)
    echo "      front clat p99 $mine_p99 us (FIFO $base_p99), OTA $mine_mb MB/s (FIFO $base_mb), bad picks $bad"
    if compare "$base_p99" '>' 0 && compare "$base_mb" '>' 0 && compare "$mine_p99" '>' 0 \
        && compare "$mine_p99" '<=' "$base_p99" 0.3 && compare "$mine_mb" '>=' "$base_mb" 0.85 \
        && [[ $bad == 0 ]]; then
        ok "emmcsim front clat p99 <= FIFO x 0.3, OTA >= FIFO x 0.85, bad picks 0"
    else
        fail "emmcsim live ota ($L/live-ota-*.txt)"
    fi
fi
result 2
