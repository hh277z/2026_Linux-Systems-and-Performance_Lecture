#!/usr/bin/env bash
# Level 1. 세 가지 백엔드 시험과 캐시 비용, 장치 처리율을 차례로 검사한다.
source "$(dirname "$0")/common.sh"
prepare l1 root "$@"
source tools/params.sh

for how in uring threads disabled; do
    if [[ $how == disabled && ! -e /proc/sys/kernel/io_uring_disabled ]]; then
        echo "SKIP  disabled (kernel.io_uring_disabled 없음)"
        continue
    fi
    if ! measure "check-test-$how" l1_run test "$how"; then continue; fi
    summary=$(grep '^uiotest:' "$L/test-$how.txt" || true)
    want=threads
    if [[ $how == uring ]]; then want=uring; fi
    if [[ $(field "$summary" mode) == "$want" && $(field "$summary" fail) == 0 ]] \
        && compare "$(field "$summary" pass)" '>' 0; then
        ok "$how $summary"
    else
        fail "$how expected mode=$want, fail=0 ($summary)"
    fi
done

if measure check-cache l1_run cache uio "$L1_QD"; then
    file="$L/cache-uio-qd$L1_QD.txt"
    spi=$(value "$file" syscalls_per_io)
    cat "$file"
    if [[ $(value "$file" mode) == uring ]] && compare "$spi" '<=' 0.25; then
        ok "page cache QD $L1_QD, syscalls/IO $spi <= 0.25"
    else
        fail "page cache requires mode=uring and syscalls/IO <= 0.25 ($file)"
    fi
fi
if measure check-fio l1_run dev fio "$L1_QD" && measure check-uio l1_run dev uio "$L1_QD"; then
    file="$L/dev-uio-qd$L1_QD.txt"
    mine=$(value "$file" iops)
    base=$(value "$L/dev-fio-qd$L1_QD.txt" iops)
    echo "      emmcsim QD $L1_QD, uio $mine IOPS, fio $base IOPS"
    if [[ $(value "$file" mode) == uring ]] && compare "$base" '>' 0 && compare "$mine" '>=' "$base" 0.85; then
        ok "uio IOPS >= fio x 0.85"
    else
        fail "expected mode=uring and uio IOPS >= fio x 0.85"
    fi
fi
result 1
