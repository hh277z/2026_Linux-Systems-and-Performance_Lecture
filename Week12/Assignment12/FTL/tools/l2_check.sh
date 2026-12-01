#!/usr/bin/env bash
# l2_check.sh: Level 2 (src/apps/cachestore.c) 자동 확인.
#   1. cachebench_inplace (제자리 덮어쓰기 기준)와 cachebench를 같은 조건(ext4 discard)에서 돌린다
#   2. 통과 조건: 값 오류 0, store 파일이 예산을 넘지 않음,
#      e2e(NAND byte / 앱이 넘긴 byte)가 기준의 0.9배 이하
#   3. 참고로 cachebench를 online discard 없이 한 번 더 돌린다 (통과 조건 아님)
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh
L=logs/l2; fails=0
mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
get()  { grep "^$2=" "$L/$1.out" | cut -d= -f2; }
for run in "cachebench_inplace discard base" "cachebench discard mine" "cachebench nodiscard mine-nodiscard"; do
    set -- $run
    echo "-- $3: $1, ext4 $2"
    bash tools/l2_run.sh "$1" "$2" "$3" > "$L/$3.out" 2>&1
    grep -E '^(update|verify|ERROR)' "$L/$3.out" | head -n 4
    echo "      app_wa $(get "$3" app_wa)  device_waf $(get "$3" device_waf)  e2e $(get "$3" e2e)  store max $(get "$3" max_disk_mb) MB / $(get "$3" budget_mb) MB"
done
e_b=$(get base e2e); e_m=$(get mine e2e)
[ "$(get mine errors)" = 0 ] && [ "$(get mine exit)" = 0 ] && ok "값 오류 없음" || fail "값 오류 $(get mine errors), exit $(get mine exit) (logs/l2/mine.txt)"
python3 -c "import sys; sys.exit(0 if $(get mine max_disk_mb) <= $(get mine budget_mb) else 1)" \
    && ok "store 파일 최대 $(get mine max_disk_mb) MB <= 예산 $(get mine budget_mb) MB" || fail "store 파일이 예산을 넘었다"
python3 -c "import sys; sys.exit(0 if 0 < $e_m <= 0.9 * $e_b else 1)" \
    && ok "e2e $e_m <= 기준 $e_b x 0.9" || fail "e2e $e_m > 기준 $e_b x 0.9"
echo "INFO  online discard 없이: device_waf $(get mine-nodiscard device_waf), e2e $(get mine-nodiscard e2e)"
echo "== Level 2 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
