#!/usr/bin/env bash
# Level 3. base는 제공된 dlstore_base.c, window와 direct는 학생의 dlstore.c를 쓴다.
source "$(dirname "$0")/common.sh"
prepare l3 root "$@"
source tools/params.sh

valid_file() {
    local expected=$(($2 * 1048576 + 1234))
    [[ $(value "$1" rc) == 0 ]] && grep -qx "${3:-}check=ok bytes=$expected" "$1"
}

check_store() {
    local mode=$1 file="$L/$1-check.txt"
    local base_ms p99 refault growth lag rate
    if ! measure "check-$mode" l3_run "$mode" "$mode-check"; then return 0; fi
    cat "$file"
    if valid_file "$file" "$L3_DL_MB"; then ok "$mode file"; else fail "$mode file"; fi

    growth=$(value "$file" cache_growth_mib)
    refault=$(value "$file" refault_pages)
    if compare "$growth" '<=' 16; then ok "$mode memory growth"; else fail "$mode growth $growth MiB (<= 16)"; fi
    if compare "$refault" '<=' 256; then ok "$mode refaults"; else fail "$mode refault $refault (<= 256)"; fi

    base_ms=$(value "$file" base_pass_ms)
    p99=$(value "$file" pass_p99_ms)
    if compare "$(value "$file" passes)" '>' 0 && compare "$base_ms" '>' 0 \
        && compare "$p99" '>' 0 && compare "$p99" '<=' "$base_ms" 4; then
        ok "$mode pass p99 $p99 ms <= $base_ms ms x 4"
    else
        fail "$mode invalid app sample or p99 > 4 x baseline"
    fi
    lag=$(value "$file" lag_max_ms)
    rate=$(value "$file" mbps)
    if compare "$lag" '<=' 200 && compare "$rate" '>=' "$baseline" 0.9; then
        ok "$mode lag $lag ms, throughput $rate MB/s"
    else
        fail "$mode requires lag <= 200 ms and throughput >= $baseline MB/s x 0.9"
    fi
}

base="$L/base-check.txt"
if ! measure check-base l3_run base base-check; then result 3; fi
baseline=$(value "$base" mbps)
if ! valid_file "$base" "$L3_DL_MB" || ! compare "$baseline" '>' 0; then
    fail "invalid baseline ($base)"
    result 3
fi
echo "      base $baseline MB/s"
for mode in window direct; do
    check_store "$mode"
    if measure "check-cut-$mode" l3_run cut "$mode" "cut-$mode-check"; then
        if valid_file "$L/cut-$mode-check.txt" "$L3_CUT_MB" "after_powercut "; then
            ok "$mode power cut and restore"
        else
            fail "$mode saved file or restore check failed"
        fi
    fi
done
result 3
