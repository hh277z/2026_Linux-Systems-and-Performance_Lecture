#!/usr/bin/env bash
# l3_run.sh [policy.py] [name] [trace]: Level 3 측정 한 번 (trace 기본값: tools/params.sh의 L3_TRACE).
#   policy의 plan()으로 이미지를 만들고 (tools/l3_build.py), 1 MiB 경계에 맞춰 eMMC에 쓴 뒤
#   partition마다 loop device(direct I/O, offset)를 만들어 /mnt/sq/<name>에 mount한다.
#   page cache를 비우고 counter를 reset한 뒤 launch trace를 bin/replay로 다시 읽는다.
#     image_mib   이미지 크기의 합
#     dev_bytes   eMMC에서 읽은 bytes
#     cache_*     trace가 page cache에 채운 bytes (compressor별, 압축을 풀었거나 복사한 양)
#     cost        dev_bytes + cache_lz4 + 20 x cache_xz   (압축 해제 속도 lz4 약 1 GB/s, xz 약 50 MB/s)
set -u
cd "$(dirname "$0")/.." || exit 1
pol=${1:-src/policy/imgpolicy.py}; name=${2:-mine}
if [ "$(id -u)" -ne 0 ]; then make -s || exit 1; exec sudo bash "$0" "$pol" "$name" ${3:+"$3"}; fi
source tools/params.sh >/dev/null
TRACE=${3:-$L3_TRACE}
export EMMC_CTL=/tmp/emmcsim.ctl PYTHONDONTWRITEBYTECODE=1
L=logs/l3; mkdir -p $L
OWNER="${SUDO_UID:-0}:${SUDO_GID:-0}"; trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
APPS=/tmp/week13-apps
OUT=/tmp/a13-l3/$name
[ -d $APPS ] || python3 tools/mkapps.py $APPS >/dev/null
python3 tools/l3_build.py "$pol" $APPS "$TRACE" "$L3_BUDGET_MB" $OUT > $L/$name.build 2>&1
rc=$?
cat $L/$name.build
[ $rc = 0 ] || { echo "exit=$rc"; exit 0; }
bash tools/emmc.sh up >/dev/null || exit 1
loops=()
while read -r part comp block size off; do
    dd if=$OUT/$part.img of=/dev/nbd0 bs=1M seek=$((off >> 20)) oflag=direct conv=notrunc status=none || exit 1
    lo=$(losetup --direct-io=on -b 4096 -f --show -o "$off" --sizelimit "$(( (size + 4095) / 4096 * 4096 ))" /dev/nbd0) || exit 1
    loops+=("$lo")
    mkdir -p /mnt/sq/$part
    mount -t squashfs -o ro "$lo" /mnt/sq/$part || exit 1
done < $OUT/layout.txt
sync; echo 3 > /proc/sys/vm/drop_caches
./bin/emmcctl reset >/dev/null
echo "\$ bin/replay $OUT/map.txt $TRACE"
./bin/replay $OUT/map.txt "$TRACE" > $L/$name.out
./bin/emmcctl stat raw > $L/$name.raw
./bin/emmcctl stat > $L/$name.stat
while read -r part _; do umount /mnt/sq/$part; done < $OUT/layout.txt
for lo in "${loops[@]}"; do losetup -d "$lo"; done
bash tools/emmc.sh down >/dev/null 2>&1
python3 - $L/$name.out $L/$name.raw $OUT/layout.txt <<'PY'
import sys
def kv(p):
    d = {}
    for l in open(p):
        if '=' in l:
            k, v = l.strip().split('=', 1)
            try: d[k] = float(v)
            except ValueError: pass
    return d
o, s = kv(sys.argv[1]), kv(sys.argv[2])
img = sum(int(l.split()[3]) for l in open(sys.argv[3]) if l.strip())
lz, xz, no = o.get('cache_lz4', 0), o.get('cache_xz', 0), o.get('cache_none', 0)
cost = s['bytes_read'] + lz + 20 * xz
print(f"exit=0\nimage_mib={img / 2**20:.2f}\nmissing={o.get('missing', 0):.0f}\nrequested_bytes={o.get('requested_bytes', 0):.0f}"
      f"\ndev_reads={s['host_reads']:.0f}\ndev_bytes={s['bytes_read']:.0f}\ncache_none={no:.0f}\ncache_lz4={lz:.0f}\ncache_xz={xz:.0f}\ncost={cost:.0f}"
      f"\ncost_mb={cost / 1e6:.2f}\nread_ms_total={o.get('read_us_total', 0) / 1e3:.1f}")
PY
