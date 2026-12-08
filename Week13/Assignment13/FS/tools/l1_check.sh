#!/usr/bin/env bash
# l1_check.sh: Level 1 (src/apps/jlog.c) 자동 확인.
#   1. 비용: transaction L1_TX개를 commit하고 commit 하나의 flush+FUA를 센다
#   2. 전원 차단 L1_CUTS번: 매번 jtest check가 ok여야 한다 (lost, mixed, corrupt가 하나도 없음)
#   통과 조건: 전원 차단 결과 모두 ok, 비용 측정이 오류 없이 끝남, flush+FUA / commit <= 2.3
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh
L=logs/l1; fails=0; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
echo "-- 비용: transaction $L1_TX개"
bash tools/l1_run.sh cost > $L/cost.txt 2>&1
grep -E '^\$' $L/cost.txt
get() { grep "^$1=" $L/cost.txt | cut -d= -f2; }
echo "      flush+FUA/commit $(get flush_fua_per_commit)  host write/commit $(get host_writes_per_commit)  host WAF $(get host_waf)  NAND WAF $(get nand_waf)  commit mean $(get commit_mean_us) us, p99 $(get commit_p99_us) us"
[ "$(get exit)" = 0 ] && ok "jtest run이 transaction $L1_TX개를 끝냄" || fail "jtest run 오류 (logs/l1/cost.out, logs/l1/run.err)"
f=$(get flush_fua_per_commit)
python3 -c "import sys; sys.exit(0 if 0 < ${f:-0} <= 2.3 else 1)" && ok "flush+FUA/commit $f <= 2.3" || fail "flush+FUA/commit ${f:-?} > 2.3"
echo "-- 전원 차단 $L1_CUTS번"
bash tools/l1_run.sh cut > /dev/null 2>&1
nok=$(grep -c ': ok ' $L/cuts.txt); bad=$(grep -vc ': ok ' $L/cuts.txt)
nc=$(grep ': ok ' $L/cuts.txt | grep -vc 'committed=0 ')
grep -v ': ok ' $L/cuts.txt | head -n 5
[ "$bad" = 0 ] && [ "$nok" = "$L1_CUTS" ] && ok "전원 차단 $L1_CUTS번 모두 ok (그중 commit이 있었던 경우 $nc번)" \
    || fail "전원 차단 $L1_CUTS번 중 ok가 아닌 결과 $bad번 (logs/l1/cuts.txt)"
echo "== Level 1 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
