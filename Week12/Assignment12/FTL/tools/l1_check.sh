#!/usr/bin/env bash
# l1_check.sh: Level 1 (src/emmcsim/gc.c) 자동 확인.
# time_scale=0(시간 없이 개수만)으로 돌리므로 몇 분이면 끝난다. 결과는 logs/l1/에 남는다.
#   1. ftlcheck: greedy, cost-benefit, cost-benefit + WL 각각에서 쓰고 trim하고 다시 읽어 모든 4 KB를 확인
#   2. uniform random 4 KB: greedy의 WAF가 참고 구현과 비슷한가, 1/(1-u)와 맞는가 (강의 28쪽)
#   3. hot/cold: cost-benefit의 WAF가 greedy의 0.9배 이하인가 (강의 27쪽)
#   4. 공간의 절반만 계속 덮어쓸 때: WL을 켜면 block erase 횟수의 최대-최소 차이가 wl_gap + 8 이하인가 (강의 30쪽)
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo SIZE="${SIZE:-}" bash "$0" "$@"; fi
source tools/params.sh
export EMMC_CTL=/tmp/emmcsim.ctl
SIZE=${SIZE:-512M}; MB=${SIZE%M}
L=logs/l1; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
declare -A REF=([10]=6.77 [15]=4.57 [20]=3.41)    # 참고 구현의 greedy WAF (512 MB, uniform, 아래와 같은 fio)
fails=0
ok()   { echo "OK    $*"; }
fail() { echo "FAIL  $*"; fails=$((fails + 1)); }
raw()  { grep "^$2=" "$1" | cut -d= -f2; }
up()   { bash tools/emmc.sh up time_scale=0 size="$SIZE" op_pct="$L1_OP" "$@" >/dev/null || { echo "emmcsim did not start"; exit 1; }; }
fio_w() {    # fio_w <name> <passes> <dist> [seed]
    fio --name="$1" --filename=/dev/nbd0 --direct=1 --ioengine=libaio --rw=randwrite --bs=4k --iodepth=16 \
        --size="$SIZE" --io_size=$((MB * $2))M --norandommap --randseed="${4:-1}" --random_distribution="$3" \
        --output-format=terse >/dev/null 2>&1
}
fill() { fio --name=fill --filename=/dev/nbd0 --direct=1 --ioengine=libaio --rw=write --bs=1M --iodepth=8 \
             --size="$SIZE" --output-format=terse >/dev/null 2>&1; }
waf_run() {  # waf_run <log> <passes> <dist> <emmcsim keys...>
    local log=$1 passes=$2 dist=$3
    shift 3
    up "$@"; fill; fio_w warm "$passes" "$dist" 1; ./bin/emmcctl reset >/dev/null
    fio_w meas "$passes" "$dist" 2
    ./bin/emmcctl stat raw > "$L/$log.raw"
    bugs "$log" "$L/$log.raw"
}
bugs() {     # bugs <name> <raw>: lost_units와 bad_picks는 0이어야 한다
    local lost bad
    lost=$(raw "$2" lost_units); bad=$(raw "$2" bad_picks)
    [ "$lost" = 0 ] && [ "$bad" = 0 ] || fail "$1: lost_units=$lost bad_picks=$bad (gc.c가 valid unit을 지웠거나 잘못된 block을 골랐다)"
}
echo "Level 1 확인"

echo "-- 1. ftlcheck (${MB} MB 채우기, random 4 KB $((MB * 2)) MB, trim 섞음, 전부 다시 읽기)"
for keys in "gc_policy=greedy" "gc_policy=cb" "gc_policy=cb wl=1 wl_gap=$L1_GAP"; do
    tag=$(echo "$keys" | tr ' =' '_-')
    up $keys
    ./bin/ftlcheck -d /dev/nbd0 -w $((MB * 2)) -t 4 > "$L/ftlcheck-$tag.txt" 2>&1
    rc=$?
    ./bin/emmcctl stat raw > "$L/ftlcheck-$tag.raw"
    if [ $rc -eq 0 ]; then ok "ftlcheck $keys: $(tail -n 2 "$L/ftlcheck-$tag.txt" | head -n 1 | sed 's/ftlcheck: //')"
    else fail "ftlcheck $keys: $(grep -m1 ERROR "$L/ftlcheck-$tag.txt") ($(tail -n 1 "$L/ftlcheck-$tag.txt"))"; fi
    bugs "ftlcheck $keys" "$L/ftlcheck-$tag.raw"
done

echo "-- 2. uniform random 4 KB, greedy (채우기, $((MB)) MB 예열, $((MB)) MB 측정)"
waf_run uniform-greedy 1 random gc_policy=greedy
w=$(raw $L/uniform-greedy.raw waf); u=$(raw $L/uniform-greedy.raw gc_victim_u)
inv=$(python3 -c "print('%.2f' % (1 / (1 - $u)))")
echo "      WAF $w, victim u $u, 1/(1-u) $inv"
python3 -c "import sys; sys.exit(0 if abs($w - $inv) / $w < 0.05 else 1)" \
    && ok "WAF와 1/(1-u)가 5% 안에서 같다" || fail "WAF $w와 1/(1-u) $inv가 다르다"
if [ "$SIZE" = 512M ]; then
    python3 -c "import sys; sys.exit(0 if $w <= ${REF[$L1_OP]} * 1.10 else 1)" \
        && ok "greedy WAF $w <= 참고 구현 ${REF[$L1_OP]} x 1.10" || fail "greedy WAF $w > 참고 구현 ${REF[$L1_OP]} x 1.10"
else
    echo "INFO  SIZE=$SIZE: 참고 구현과는 비교하지 않는다"
fi

echo "-- 3. hot/cold $L1_ZNAME: greedy와 cost-benefit (각각 채우기, $((MB * 2)) MB 예열, $((MB * 2)) MB 측정)"
waf_run zoned-greedy 2 "$L1_ZONE" gc_policy=greedy
waf_run zoned-cb 2 "$L1_ZONE" gc_policy=cb
wg=$(raw $L/zoned-greedy.raw waf); wc=$(raw $L/zoned-cb.raw waf)
echo "      greedy WAF $wg (u $(raw $L/zoned-greedy.raw gc_victim_u)), cost-benefit WAF $wc (u $(raw $L/zoned-cb.raw gc_victim_u))"
python3 -c "import sys; sys.exit(0 if $wc <= 0.9 * $wg else 1)" \
    && ok "cost-benefit WAF $wc <= greedy $wg x 0.9" || fail "cost-benefit WAF $wc > greedy $wg x 0.9"

echo "-- 4. 공간의 절반만 덮어쓰기 ($((MB * 4)) MB씩), cost-benefit: WL 끔 / 켬 (wl_gap $L1_GAP)"
waf_run wl-off 4 zoned:100/50:0/50 gc_policy=cb wl=0
waf_run wl-on 4 zoned:100/50:0/50 gc_policy=cb wl=1 wl_gap="$L1_GAP"
s0=$(( $(raw $L/wl-off.raw erase_max) - $(raw $L/wl-off.raw erase_min) ))
s1=$(( $(raw $L/wl-on.raw erase_max) - $(raw $L/wl-on.raw erase_min) ))
echo "      erase 횟수 최대-최소: WL 끔 $s0, WL 켬 $s1 (wear leveling으로 옮긴 block $(raw $L/wl-on.raw gc_wl), WAF $(raw $L/wl-off.raw waf) -> $(raw $L/wl-on.raw waf))"
[ "$s1" -le $((L1_GAP + 8)) ] && [ "$s1" -lt "$s0" ] && ok "WL 켬: 최대-최소 $s1 <= wl_gap + 8" \
    || fail "WL 켬: 최대-최소 $s1 (wl_gap + 8 = $((L1_GAP + 8)), WL 끔 $s0)"

bash tools/emmc.sh down >/dev/null 2>&1
echo "== Level 1 result: $([ $fails -eq 0 ] && echo PASS || echo "FAIL ($fails)")"
[ $fails -eq 0 ]
