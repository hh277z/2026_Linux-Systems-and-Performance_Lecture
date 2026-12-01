#!/usr/bin/env bash
# tvday.sh: one TV day on emmcsim, with tvmaintd deciding the maintenance (Level 3).
#
#   sudo bash tools/tvday.sh <out_dir> [cycles] [active_s] [standby_s] [ota_mb] [epg_mb_per_s]
#
# 1. an eMMC that has been used for a while: every block of ext4 written at
#    least once, DB and cache files rewritten at random, the cache and older
#    downloads deleted without fstrim (lecture p.29)
# 2. cycles x (standby, active): the TV sleeps, then someone watches. Today's
#    OTA is available from the first standby on. Active: app launches (uiburst:
#    50 random 4 KB reads every second) and EPG downloads (epgwriter).
#    Standby: nothing but what tvmaintd decides (OTA, fstrim).
# The eMMC starts background GC after 1 s without a request (bg_idle_ms=1000):
# while someone is watching, the app reads every second keep it from starting.
# 3. eMMC counters at the start and end of every period, so the foreground GC
#    in active periods can be counted
# Writes <out_dir>/tvmaintd.log, <out_dir>/c<N>-{active,standby}-{0,1}.raw,
# <out_dir>/c<N>-ui.csv and <out_dir>/summary.txt.
set -u
LAB=$(cd "$(dirname "$0")/.." && pwd)
cd "$LAB" || exit 1
OUT=${1:?usage: tvday.sh <out_dir> [cycles] [active_s] [standby_s] [ota_mb] [epg_mb_per_s]}
NC=${2:-3}; ACT=${3:-20}; STB=${4:-30}; OTA=${5:-96}; EPG=${6:-2}
[ "$(id -u)" -eq 0 ] || { echo "tvday.sh: run as root"; exit 1; }
mkdir -p "$OUT"; rm -f "$OUT"/c*-*.raw "$OUT"/c*-ui.csv "$OUT"/*.log "$OUT"/summary.txt
export EMMC_CTL=/tmp/emmcsim.ctl LAB
M=/mnt/emmc; STATE=/tmp/tvday.state; CNT=/tmp/tvday.deleted
C=./bin/emmcctl
mono() { python3 -c 'import time; print("%.3f" % time.monotonic())'; }
snap() { $C stat raw > "$OUT/$1.raw"; }

echo "tvday: $NC cycles of active ${ACT} s + standby ${STB} s, OTA ${OTA} MB, EPG ${EPG} MB/s"
bash tools/emmc.sh up time_scale=0 gc_builtin=1 bg_idle_ms=1000 gc_high=26 >/dev/null || exit 1
bash tools/emmc.sh mkfs >/dev/null || exit 1
for f in apps:64 ota_cur:$OTA db:64; do
    fio --name=w --filename="$M/${f%:*}.bin" --rw=write --bs=1M --size="${f#*:}M" --end_fsync=1 --output-format=terse >/dev/null 2>&1
done
CACHE=$(( $(df -m --output=avail $M | tail -n 1) - 8 ))       # the cache takes the rest of ext4
fio --name=w --filename=$M/cache.bin --rw=write --bs=1M --size=${CACHE}M --end_fsync=1 --output-format=terse >/dev/null 2>&1
fio --name=age --directory=$M --filename=db.bin:cache.bin --file_service_type=random --rw=randwrite --bs=4k \
    --direct=1 --ioengine=libaio --iodepth=16 --io_size=400M --norandommap --randseed=7 \
    --output-format=terse >/dev/null 2>&1
rm -f $M/cache.bin; sync          # deleted, never trimmed: the eMMC still thinks it is valid
mkdir -p $M/epg; echo 0 > $CNT
$C timing "${TS:-1}" >/dev/null
echo "tvday: device ready: $($C health | tr '\n' ' ')"

echo "standby 1 $NC $(python3 -c "import time; print('%.3f' % (time.monotonic() + $STB))")" > $STATE
./bin/tvmaintd -m $M -s $STATE -o "$OTA" -c $CNT -l "$OUT/tvmaintd.log" &
MP=$!
for c in $(seq "$NC"); do
    echo "standby $c $NC $(python3 -c "import time; print('%.3f' % (time.monotonic() + $STB))")" > $STATE
    snap "c$c-standby-0"
    sleep "$STB"
    snap "c$c-standby-1"
    echo "tvday: cycle $c standby: $($C health | tr '\n' ' ')"
    echo "active $c $NC $(python3 -c "import time; print('%.3f' % (time.monotonic() + $ACT))")" > $STATE
    snap "c$c-active-0"
    ./bin/uiburst -f $M/apps.bin -n 50 -p 1000 -d "$ACT" -o "$OUT/c$c-ui.csv" > "$OUT/c$c-ui.txt" 2>&1 &
    U=$!
    ./bin/epgwriter -d $M/epg -r "$EPG" -k 24 -t "$ACT" -c $CNT > "$OUT/c$c-epg.txt" 2>&1 &
    E=$!
    wait $U $E
    snap "c$c-active-1"
    echo "tvday: cycle $c active:  $(cat "$OUT/c$c-ui.txt")"
done
echo end > $STATE
wait $MP
python3 tools/tvsum.py "$OUT" "$NC" | tee "$OUT/summary.txt"
