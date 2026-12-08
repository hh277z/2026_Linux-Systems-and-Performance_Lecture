#!/usr/bin/env bash
# l2_check.sh: Level 2 (src/apps/savelib.c) 자동 확인.
#   1. 비용: savebench를 L2_SECS초 돌리고 e2e(NAND bytes / app bytes)를 잰다
#   2. 전원 차단 L2_CUTS번: 매번 savebench check가 ok여야 한다
#   통과 조건: 전원 차단 결과 모두 ok, 비용 측정이 오류 없이 끝남, e2e <= 2.5
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh
L=logs/l2; fails=0; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
echo "-- 비용: ${L2_SECS}초"
bash tools/l2_run.sh cost > $L/cost.txt 2>&1
grep -E '^\$' $L/cost.txt
get() { grep "^$1=" $L/cost.txt | cut -d= -f2; }
echo "      record $(get records), settings $(get saves)번  host WAF $(get host_waf)  e2e $(get e2e)  flush+FUA $(get flush_fua_per_s)/s  append p99 $(get append_p99_us) us, max $(get append_max_us) us  save $(get save_mean_us) us"
[ "$(get exit)" = 0 ] && ok "savebench run이 ${L2_SECS}초를 끝냄" || fail "savebench run 오류 (logs/l2/run.err)"
e=$(get e2e)
python3 -c "import sys; sys.exit(0 if 0 < ${e:-0} <= 2.5 else 1)" && ok "e2e $e <= 2.5" || fail "e2e ${e:-?} > 2.5"
echo "-- 전원 차단 $L2_CUTS번"
bash tools/l2_run.sh cut > /dev/null 2>&1
nok=$(grep -c ' ok ' $L/cuts.txt); bad=$(grep -vc ' ok ' $L/cuts.txt)
grep -v ' ok ' $L/cuts.txt | head -n 5
[ "$bad" = 0 ] && [ "$nok" = "$L2_CUTS" ] && ok "전원 차단 $L2_CUTS번 모두 ok" \
    || fail "전원 차단 $L2_CUTS번 중 ok가 아닌 결과 $bad번 (logs/l2/cuts.txt)"
echo "== Level 2 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
