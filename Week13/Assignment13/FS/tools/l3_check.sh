#!/usr/bin/env bash
# l3_check.sh: Level 3 (src/policy/imgpolicy.py) 자동 확인.
#   1. 기준: 앱 파일 전체를 xz, 128 KiB block 이미지 하나로 (tools/base_policy.py)
#   2. 내 plan()으로 이미지를 만들고 같은 launch trace를 cold cache에서 다시 읽는다
#   통과 조건: plan이 규칙에 맞음, trace의 파일을 모두 읽음, 이미지 합 <= L3_BUDGET_MB,
#             cost <= 기준 cost x 0.05   (cost = eMMC read bytes + lz4 cache bytes + 20 x xz cache bytes)
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh
L=logs/l3; fails=0; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
for run in "tools/base_policy.py base" "src/policy/imgpolicy.py mine"; do
    set -- $run
    echo "-- $2: $1"
    bash tools/l3_run.sh "$1" "$2" > $L/$2.txt 2>&1
    grep -E '^(\$|  |PLAN)' $L/$2.txt | grep -v '^\$ bin/replay'
    g() { grep "^$1=" $L/$2.txt | cut -d= -f2; }
    [ "$(g exit "$2")" = 0 ] && echo "      image $(g image_mib "$2") MiB  eMMC read $(g dev_reads "$2")번 $(g dev_bytes "$2") B  cache none/lz4/xz $(g cache_none "$2")/$(g cache_lz4 "$2")/$(g cache_xz "$2") B  cost $(g cost_mb "$2") MB  (read 시간 합 $(g read_ms_total "$2") ms)"
done
get() { grep "^$2=" $L/$1.txt | cut -d= -f2; }
[ "$(get base exit)" = 0 ] || { echo "기준 측정 실패 (logs/l3/base.txt)"; exit 1; }
if [ "$(get mine exit)" != 0 ]; then
    fail "plan()을 이미지로 만들지 못했다 (logs/l3/mine.txt)"
else
    [ "$(get mine missing)" = 0 ] && ok "trace의 read를 모두 수행" || fail "trace에서 읽지 못한 read $(get mine missing)개"
    python3 -c "import sys; sys.exit(0 if $(get mine image_mib) <= $L3_BUDGET_MB else 1)" \
        && ok "이미지 합 $(get mine image_mib) MiB <= 예산 $L3_BUDGET_MB MiB" || fail "이미지 합 $(get mine image_mib) MiB > 예산 $L3_BUDGET_MB MiB"
    cb=$(get base cost); cm=$(get mine cost)
    python3 -c "import sys; sys.exit(0 if $cm <= 0.05 * $cb else 1)" \
        && ok "cost $(get mine cost_mb) MB <= 기준 $(get base cost_mb) MB x 0.05" || fail "cost $(get mine cost_mb) MB > 기준 $(get base cost_mb) MB x 0.05"
fi
echo "== Level 3 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
