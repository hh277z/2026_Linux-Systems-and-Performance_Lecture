#!/usr/bin/env bash
# l3_check.sh: Level 3 (src/apps/maintpolicy.c) 자동 확인.
# tools/tvday.sh로 TV의 하루(active 20초 + standby, 3번)를 돌리고 확인한다.
#   1. 제품 규칙: OTA와 fstrim은 standby에서만, 오늘의 OTA는 하루 안에 끝난다 (tvmaintd.log의 RULE 줄)
#   2. active 동안 foreground GC가 1번 이하 (강의 31쪽: 앱 실행 read가 GC 뒤에서 기다리지 않게)
#   3. 하루 WAF(NAND byte / host byte)가 1.5 이하 (강의 28, 29쪽: 지운 data를 GC가 복사하지 않게)
# 앱 실행 burst의 p90과 최댓값은 참고로 출력한다.
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo TS="${TS:-}" bash "$0" "$@"; fi
source tools/params.sh
OUT=logs/l3/check; fails=0
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
bash tools/tvday.sh "$OUT" 3 20 "$L3_STB" "$L3_OTA" "$L3_EPG" | grep -v '^tvday: cycle'
get() { grep "^$1=" "$OUT/summary.txt" | cut -d= -f2; }
echo "-- tvmaintd.log의 결정"
grep -E 'START_OTA|FSTRIM|OTA done|RULE' "$OUT/tvmaintd.log" | sed 's/^/      /'
[ "$(get rules)" = 0 ] && ok "제품 규칙 위반 없음" || fail "제품 규칙 위반 $(get rules)번 (RULE 줄)"
[ "$(get ota_done)" = 1 ] && ok "OTA가 하루 안에 끝났다" || fail "OTA가 끝나지 않았다"
[ "$(get fg_gc_active)" -le 1 ] && ok "active 동안 foreground GC $(get fg_gc_active)번 (1번 이하)" \
    || fail "active 동안 foreground GC $(get fg_gc_active)번"
python3 -c "import sys; sys.exit(0 if $(get day_waf) <= 1.5 else 1)" \
    && ok "하루 WAF $(get day_waf) <= 1.5" || fail "하루 WAF $(get day_waf) > 1.5"
echo "INFO  앱 실행 burst (read 50개) p90 $(get burst_p90_ms) ms, 최대 $(get burst_max_ms) ms"
bash tools/emmc.sh down >/dev/null 2>&1
echo "== Level 3 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
