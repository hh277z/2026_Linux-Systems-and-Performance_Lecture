#!/usr/bin/env bash
# l2_run.sh <bench> <discard|nodiscard> [log name]: Level 2 측정 한 번.
#   bench: cachebench (src/apps/cachestore.c) 또는 cachebench_inplace (제자리 덮어쓰기 기준)
# time_scale=0으로 emmcsim을 띄우고, ext4를 만들어 나머지 파일(static.bin)로 거의 채운 뒤,
# store 예산(key 수 x 16 KB)만 남기고 cachebench를 돌린다. load가 끝난 뒤 eMMC counter를
# reset하므로, 결과의 NAND byte는 update 동안의 값이다.
#   app_wa     store가 file에 쓴 byte / 앱이 넘긴 value byte
#   device_waf NAND에 program한 byte / host가 쓴 byte (강의 28쪽)
#   e2e        NAND에 program한 byte / 앱이 넘긴 value byte = app_wa x device_waf (대략)
set -u
cd "$(dirname "$0")/.." || exit 1
bench=${1:?usage: l2_run.sh <cachebench|cachebench_inplace> <discard|nodiscard> [name]}; mode=${2:?}; name=${3:-$bench-$mode}
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
source tools/params.sh >/dev/null
export EMMC_CTL=/tmp/emmcsim.ctl
L=logs/l2; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
M=/mnt/emmc
budget=$(( (L2_KEYS * 16 + 1023) / 1024 )); static=$((470 - budget))
bash tools/emmc.sh up time_scale=0 gc_builtin=1 >/dev/null || exit 1
bash tools/emmc.sh mkfs $([ "$mode" = discard ] && echo discard) >/dev/null || exit 1
fio --name=s --filename=$M/static.bin --rw=write --bs=1M --size=${static}M --end_fsync=1 --output-format=terse >/dev/null 2>&1
mkdir -p $M/cache
echo "\$ bin/$bench -d $M/cache -b $budget -k $L2_KEYS -H $L2_HOT -u $L2_UPD -n 300 -R 'bin/emmcctl reset'   (ext4 $mode, static.bin ${static} MB)"
./bin/"$bench" -d $M/cache -b "$budget" -k "$L2_KEYS" -H "$L2_HOT" -u "$L2_UPD" -n 300 \
    -R "./bin/emmcctl reset >/dev/null" > "$L/$name.txt" 2>&1
rc=$?
sync; sleep 2; sync
./bin/emmcctl stat raw > "$L/$name.raw"
./bin/emmcctl stat > "$L/$name.stat"
grep -E '^(load|update|verify|ERROR)' "$L/$name.txt"
python3 - "$L/$name.txt" "$L/$name.raw" "$rc" <<'PY'
import sys
def kv(p):
    d = {}
    for l in open(p):
        if '=' in l:
            k, v = l.strip().split('=', 1)
            try: d[k] = float(v)
            except ValueError: pass
    return d
b, s, rc = kv(sys.argv[1]), kv(sys.argv[2]), int(sys.argv[3])
ub = b.get('user_bytes', 0)
e2e = s['nand_bytes'] / ub if ub else 0
print(f"app_wa={b.get('app_wa', 0):.3f}\ndevice_waf={s['waf']:.3f}\ne2e={e2e:.3f}\nmax_disk_mb={b.get('max_disk_bytes', 0) / 2**20:.1f}"
      f"\nbudget_mb={b.get('budget_bytes', 0) / 2**20:.1f}\nerrors={b.get('errors', -1):.0f}\nexit={rc}")
PY
bash tools/emmc.sh down >/dev/null 2>&1
