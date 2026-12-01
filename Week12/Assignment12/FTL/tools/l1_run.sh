#!/usr/bin/env bash
# l1_run.sh <name> <passes> <fio random_distribution> [emmcsim key=value ...]: WAF 측정 한 번 (Level 1).
# time_scale=0으로 emmcsim을 띄우고, 512 MB를 순서대로 채운 뒤, random 4 KB를 512 MB x passes만큼
# 예열로 쓰고, counter를 reset한 다음 같은 양을 한 번 더 써서 잰다. 결과는 logs/l1/<name>.raw
#   예: bash tools/l1_run.sh op15-cb 2 zoned:90/10:10/90 op_pct=15 gc_policy=cb
#       bash tools/l1_run.sh op15-uniform 1 random op_pct=15
set -u
cd "$(dirname "$0")/.." || exit 1
name=${1:?usage: l1_run.sh <name> <passes> <dist> [key=value ...]}; passes=${2:?}; dist=${3:?}
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$@"; fi
shift 3
export EMMC_CTL=/tmp/emmcsim.ctl
L=logs/l1; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
F=(--filename=/dev/nbd0 --direct=1 --ioengine=libaio --output-format=terse)
bash tools/emmc.sh up time_scale=0 "$@" >/dev/null || exit 1
fio --name=fill "${F[@]}" --rw=write --bs=1M --iodepth=8 --size=512M >/dev/null 2>&1
fio --name=warm "${F[@]}" --rw=randwrite --bs=4k --iodepth=16 --size=512M --io_size=$((512 * passes))M \
    --norandommap --randseed=1 --random_distribution="$dist" >/dev/null 2>&1
./bin/emmcctl reset >/dev/null
fio --name=meas "${F[@]}" --rw=randwrite --bs=4k --iodepth=16 --size=512M --io_size=$((512 * passes))M \
    --norandommap --randseed=2 --random_distribution="$dist" >/dev/null 2>&1
./bin/emmcctl stat raw > "$L/$name.raw"
./bin/emmcctl stat > "$L/$name.stat"
./bin/emmcctl blocks > "$L/$name-blocks.csv"
grep -E '^ftl|^gc|^wear|WAF|BUG' "$L/$name.stat"
bash tools/emmc.sh down >/dev/null 2>&1
