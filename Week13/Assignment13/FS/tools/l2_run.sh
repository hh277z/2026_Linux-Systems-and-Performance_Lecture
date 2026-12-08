#!/usr/bin/env bash
# l2_run.sh cost          savebench를 L2_SECS초 동안: e2e(NAND bytes / app bytes), flush+FUA, append 시간
# l2_run.sh cut [cuts]    savebench를 돌리다 전원 차단, restore 뒤 savebench check
#                         홀수 번째는 2~6초 사이 무작위, 짝수 번째는 두 번째 settings 저장이 끝난 직후에 끊는다
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh >/dev/null
export EMMC_CTL=/tmp/emmcsim.ctl
L=logs/l2; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
M=/mnt/emmc
ST=/tmp/savebench.status
ARGS="$L2_REC $L2_RATE $L2_WIN_KB $L2_WIN_MS $L2_SET_MS"
mode=${1:-cost}
case $mode in
cost)
    bash tools/emmc.sh up >/dev/null || exit 1
    bash tools/emmc.sh mkfs >/dev/null || exit 1
    mountpoint -q $M || { echo "$M is not mounted"; exit 1; }
    mkdir -p $M/svc
    echo "\$ bin/savebench run $M/svc $ST $ARGS $L2_SECS   (counter reset after sl_log_open)"
    SAVEBENCH_AFTER_OPEN="./bin/emmcctl reset >/dev/null" ./bin/savebench run $M/svc $ST $ARGS "$L2_SECS" > $L/cost.out 2> $L/run.err
    rc=$?
    ./bin/emmcctl stat raw > $L/cost.raw
    ./bin/emmcctl stat > $L/cost.stat
    bash tools/emmc.sh down >/dev/null 2>&1
    python3 - $L/cost.out $L/cost.raw $rc <<'PY'
import sys
def kv(p):
    d = {}
    for l in open(p):
        if '=' in l:
            k, v = l.strip().split('=', 1)
            try: d[k] = float(v)
            except ValueError: pass
    return d
o, s, rc = kv(sys.argv[1]), kv(sys.argv[2]), int(sys.argv[3])
ab, el = o.get('app_bytes', 0) or 1, o.get('elapsed_s', 0) or 1
print(f"exit={rc}\nrecords={o.get('records', 0):.0f}\nsaves={o.get('saves', 0):.0f}\napp_bytes={ab:.0f}"
      f"\nhost_waf={s['bytes_written'] / ab:.2f}\ne2e={s['nand_bytes'] / ab:.2f}\nflush_fua_per_s={(s['host_flushes'] + s['host_fua']) / el:.1f}"
      f"\nappend_p99_us={o.get('append_p99_us', 0):.0f}\nappend_max_us={o.get('append_max_us', 0):.0f}\nsave_mean_us={o.get('save_mean_us', 0):.0f}\nelapsed_s={el:.1f}")
PY
    ;;
cut)
    n=${2:-$L2_CUTS}
    : > $L/cuts.txt
    for i in $(seq "$n"); do
        bash tools/emmc.sh up >/dev/null || exit 1
        bash tools/emmc.sh mkfs >/dev/null || exit 1
        mountpoint -q $M || { echo "$M is not mounted"; exit 1; }
        mkdir -p $M/svc
        ./bin/savebench run $M/svc $ST $ARGS > /dev/null 2>$L/run.err &
        sp=$!
        if [ $((i % 2)) = 1 ]; then
            t=$(shuf -i 20-60 -n 1)
            sleep "$((t / 10)).$((t % 10))"
            when="at $((t / 10)).$((t % 10))s"
        else
            for _ in $(seq 2000); do grep -q '^s 2$' $ST 2>/dev/null && break; sleep 0.005; done
            when="after save 2"
        fi
        bash tools/emmc.sh powercut >/dev/null 2>&1        # the process is still writing when the power goes
        kill -9 "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
        bash tools/emmc.sh restore >/dev/null 2>&1
        r=$(./bin/savebench check $M/svc $ST $L2_REC $L2_WIN_KB $L2_WIN_MS 2>&1 | tail -n 1)
        printf 'cut %2d %-13s %s\n' "$i" "$when:" "$r" | tee -a $L/cuts.txt
    done
    bash tools/emmc.sh down >/dev/null 2>&1
    ;;
*) echo "usage: l2_run.sh cost | cut [cuts]"; exit 2 ;;
esac
