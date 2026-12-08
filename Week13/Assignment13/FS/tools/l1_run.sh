#!/usr/bin/env bash
# l1_run.sh cost [transactions]   jlog의 commit 비용: flush+FUA, host bytes, NAND bytes, commit 시간
# l1_run.sh cut  [cuts]           commit을 반복하다 0.5~3초 사이에 전원 차단, restore 뒤 jtest check
set -u
cd "$(dirname "$0")/.." || exit 1
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh >/dev/null
export EMMC_CTL=/tmp/emmcsim.ctl
L=logs/l1; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
M=/mnt/emmc
mode=${1:-cost}
case $mode in
cost)
    n=${2:-$L1_TX}
    bash tools/emmc.sh up >/dev/null || exit 1
    bash tools/emmc.sh mkfs >/dev/null || exit 1
    mountpoint -q $M || { echo "$M is not mounted"; exit 1; }
    mkdir -p $M/store
    echo "\$ bin/jtest run $M/store $L1_JOURNAL_KB /tmp/jtest.status 1 $n   (counter reset after jl_open)"
    JTEST_AFTER_OPEN="./bin/emmcctl reset >/dev/null" ./bin/jtest run $M/store "$L1_JOURNAL_KB" /tmp/jtest.status 1 "$n" > $L/cost.out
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
c, ab = o.get('commits', 0) or 1, o.get('app_bytes', 0) or 1
print(f"exit={rc}\ncommits={c:.0f}\nflush_fua_per_commit={(s['host_flushes'] + s['host_fua']) / c:.2f}"
      f"\nhost_writes_per_commit={s['host_writes'] / c:.2f}\nhost_waf={s['bytes_written'] / ab:.2f}\nnand_waf={s['nand_bytes'] / ab:.2f}"
      f"\ncommit_mean_us={o.get('commit_mean_us', 0):.0f}\ncommit_p99_us={o.get('commit_p99_us', 0):.0f}")
PY
    ;;
cut)
    n=${2:-$L1_CUTS}
    : > $L/cuts.txt
    for i in $(seq "$n"); do
        bash tools/emmc.sh up >/dev/null || exit 1
        bash tools/emmc.sh mkfs >/dev/null || exit 1
        mountpoint -q $M || { echo "$M is not mounted"; exit 1; }
        mkdir -p $M/store
        seed=$((1000 + i))
        ./bin/jtest run $M/store "$L1_JOURNAL_KB" /tmp/jtest.status $seed > /dev/null 2>$L/run.err &
        sp=$!
        t=$(shuf -i 5-30 -n 1)
        sleep "$((t / 10)).$((t % 10))"
        bash tools/emmc.sh powercut >/dev/null 2>&1        # the process is still writing when the power goes
        kill -9 "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
        bash tools/emmc.sh restore >/dev/null 2>&1
        r=$(./bin/jtest check $M/store "$L1_JOURNAL_KB" /tmp/jtest.status $seed 2>&1 | tail -n 1)
        printf 'cut %2d at %d.%ds: %s\n' "$i" "$((t / 10))" "$((t % 10))" "$r" | tee -a $L/cuts.txt
    done
    bash tools/emmc.sh down >/dev/null 2>&1
    ;;
*) echo "usage: l1_run.sh cost [transactions] | cut [cuts]"; exit 2 ;;
esac
