#!/usr/bin/env bash
# Week 13 실습 단계를 한 줄로 실행한다.
#
# usage: bash tools/lab.sh <step>
#   0      준비      ext4의 on-disk layout: superblock, inode, extent, 파일 offset이 놓인 LBA
#   1a     실습 1-1  4 KiB append를 fsync 1 / 16 / 64번마다: host bytes, flush, NAND bytes, jbd2 transaction
#   1b     실습 1-2  fdatasync, 덮어쓰기, data=journal, fast_commit에서 같은 측정
#   2a     실습 2-1  settings 저장 inplace / rename / safe 중 전원 차단, 남은 파일 분류
#   2b     실습 2-2  dir fsync를 뺀 저장(nodirsync)의 전원 차단과 저장 방식별 비용
#   3a     실습 3-1  SquashFS block 128K / 32K (lz4): cold random 4 KiB read의 read amplification
#   3b     실습 3-2  같은 측정을 xz로: 이미지 크기, 장치 read, 4 KiB read 지연
#   down   emmcsim을 내린다
set -u
cd "$(dirname "$0")/.." || exit 1
step=${1:-}

if [ -z "$step" ]; then sed -n '2,12p' "$0"; exit 0; fi
if [ "$(id -u)" -ne 0 ]; then
    make -s || exit 1                                # 빌드는 일반 사용자로 한다
    exec sudo bash "$0" "$step"
fi
mkdir -p logs
OWNER="${SUDO_UID:-$(id -u)}:${SUDO_GID:-$(id -g)}"
trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
export EMMC_CTL=/tmp/emmcsim.ctl
MNT=/mnt/emmc
SQ=/mnt/sq

say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
show() { echo "\$ $*"; }

dev_up()    { bash tools/emmc.sh up "$@" >/dev/null || exit 1; }
dev_mkfs()  { bash tools/emmc.sh mkfs "$@" >/dev/null || exit 1; }
reset()     { ./bin/emmcctl reset >/dev/null; }
stat_save() { ./bin/emmcctl stat > "$1"; ./bin/emmcctl stat raw > "${1%.txt}.raw"; }
devname()   { basename "$(readlink -f /dev/nbd0)"; }

# ---------- 준비 ----------
step0() {
    say "emmcsim을 올리고 ext4를 만든다"
    dev_up time_scale=0
    dev_mkfs
    show mkfs.ext4 /dev/nbd0 '&&' mount -o noatime /dev/nbd0 $MNT
    say "superblock: block 크기, block group, inode, journal"
    show dumpe2fs -h /dev/nbd0
    dumpe2fs -h /dev/nbd0 2>/dev/null > logs/lab0-dumpe2fs.txt
    grep -E '^(Block size|Inode size|Block count|Inode count|Blocks per group|Inodes per group|Flex block group size|Total journal size|Journal inode|Filesystem features)' logs/lab0-dumpe2fs.txt
    show dumpe2fs /dev/nbd0 '|' grep -A6 "^Group 0"
    dumpe2fs /dev/nbd0 2>/dev/null > logs/lab0-groups.txt
    grep -A6 '^Group 0:' logs/lab0-groups.txt

    say "파일 하나를 쓰고 inode와 extent를 찾는다"
    python3 - "$MNT/notes.txt" <<'EOF'
import sys
with open(sys.argv[1], 'w') as f:
    for b in range(3):
        f.write((f'file block {b}: ' + 'webOS ' * 700)[:4095] + '\n')
EOF
    sync
    show ls -i $MNT/notes.txt
    ls -i "$MNT/notes.txt"
    show debugfs -R '"stat /notes.txt"' /dev/nbd0
    debugfs -R "stat /notes.txt" /dev/nbd0 2>/dev/null | tee logs/lab0-stat.txt | grep -E '^Inode:|Size:|EXTENTS|^\('
    show debugfs -R '"imap /notes.txt"' /dev/nbd0
    debugfs -R "imap /notes.txt" /dev/nbd0 2>/dev/null | tee logs/lab0-imap.txt
    show filefrag -v $MNT/notes.txt
    filefrag -v "$MNT/notes.txt" | tee logs/lab0-filefrag.txt | sed -n '2,5p'

    say "파일 offset 8192 (logical block 2)이 놓인 장치 위치를 읽는다"
    show debugfs -R '"bmap /notes.txt 2"' /dev/nbd0
    pb=$(debugfs -R "bmap /notes.txt 2" /dev/nbd0 2>/dev/null)
    echo "$pb"
    echo "physical block $pb = byte $((pb * 4096)) = LBA $((pb * 8)) (512 B sector)"
    # O_DIRECT 읽기: uutils coreutils의 dd는 iflag=direct 입력에서 실패할 수 있으므로 GNU dd(gnudd)가 있으면 그것을 쓴다
    local DD=dd out rc
    command -v gnudd >/dev/null 2>&1 && DD=gnudd
    reset                                            # bmap 조회가 끝난 뒤 counter를 비운다
    show $DD if=/dev/nbd0 bs=4096 skip="$pb" count=1 iflag=direct '|' head -c 40
    out=$($DD if=/dev/nbd0 bs=4096 skip="$pb" count=1 iflag=direct status=none | head -c 40; exit "${PIPESTATUS[0]}")
    rc=$?
    echo "$out"
    ./bin/emmcctl stat raw | grep -E '^(host_reads|bytes_read)='
    { echo "pblock=$pb"; echo "dd=$DD"; echo "dd_exit=$rc"; ./bin/emmcctl stat raw; } > logs/lab0-bmap.txt
    if [ "$rc" -ne 0 ]; then
        echo "직접 읽기 실패: $DD exit $rc"
        if ! $DD --version 2>&1 | head -n 1 | grep -q "GNU coreutils"; then
            echo "$($DD --version 2>&1 | head -n 1): GNU coreutils가 아닌 dd(uutils coreutils 등)는 iflag=direct 읽기에서 이 오류가 날 수 있다."
            echo "GNU dd를 설치한 뒤 다시 실행한다: sudo apt install gnu-coreutils  (gnudd가 있으면 lab.sh가 gnudd를 사용한다)"
        fi
    fi

    say "journal inode (inode 8)"
    show debugfs -R '"stat <8>"' /dev/nbd0
    debugfs -R "stat <8>" /dev/nbd0 2>/dev/null | tee logs/lab0-journal.txt | grep -E '^Inode:|Size:|EXTENTS|^\('
    bash tools/emmc.sh down >/dev/null
}

# ---------- 실습 1 ----------
# sync_run <tag> <before: none|prefill> <mkfs args ...> -- <fio args ...>
sync_run() {
    local tag=$1 pre=$2 mk=() fa=()
    shift 2
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do mk+=("$1"); shift; done
    shift
    fa=("$@")
    dev_up
    dev_mkfs "${mk[@]}"
    if [ "$pre" = prefill ]; then
        dd if=/dev/urandom of="$MNT/app.log" bs=1M count=4 conv=fsync status=none
        sync
    fi
    local j d
    j=/proc/fs/jbd2/$(devname)-8
    d=$(devname)
    local t0 f0
    t0=$(awk '/transactions/ {print $1; exit}' "$j/info" 2>/dev/null)
    f0=$(cat "/sys/fs/ext4/$d/lifetime_write_kbytes" 2>/dev/null)
    reset
    show fio --filename=$MNT/app.log --rw=write --bs=4k --size=4M --ioengine=psync --fallocate=none "${fa[@]}"
    fio --name=log --filename="$MNT/app.log" --rw=write --bs=4k --size=4M --ioengine=psync --fallocate=none \
        "${fa[@]}" --output-format=json --output="logs/lab1-$tag.json" >/dev/null 2>&1
    stat_save "logs/lab1-$tag.txt"
    {
        echo "case=$tag"
        echo "mkfs=${mk[*]}"
        echo "fio=${fa[*]}"
        echo "jbd2_tx_before=${t0:-0}"
        echo "fs_kb_before=${f0:-0}"
        echo "fs_kb_after=$(cat "/sys/fs/ext4/$d/lifetime_write_kbytes" 2>/dev/null)"
    } > "logs/lab1-$tag.meta"
    cp "$j/info" "logs/lab1-$tag-jbd2.txt" 2>/dev/null
    [ -f "/proc/fs/ext4/$d/fc_info" ] && cp "/proc/fs/ext4/$d/fc_info" "logs/lab1-$tag-fc.txt"
    grep -E 'transactions|blocks per transaction|commit time' "$j/info" 2>/dev/null | sed 's/^ */    jbd2: /'
}

step1a() {
    rm -f logs/lab1-a-*
    for n in 1 16 64; do
        say "4 KiB append 4 MiB, ${n}번 write마다 fsync"
        sync_run "a-fsync$n" none -- --fsync="$n"
    done
    say "요약"
    python3 tools/fssum.py sync logs/lab1-a-fsync1 logs/lab1-a-fsync16 logs/lab1-a-fsync64 | tee logs/lab1a-summary.txt
}

step1b() {
    rm -f logs/lab1-b-*
    [ -f logs/lab1-a-fsync1.raw ] || { say "기준: 4 KiB append, 매번 fsync"; sync_run a-fsync1 none -- --fsync=1; }
    say "append, 매번 fdatasync"
    sync_run b-fdatasync none -- --fdatasync=1
    say "이미 있는 4 MiB 파일을 덮어쓰기, 매번 fdatasync"
    sync_run b-overwrite prefill -- --fdatasync=1
    say "data=journal, append, 매번 fsync"
    sync_run b-journal none mo=data=journal -- --fsync=1
    say "fast_commit, append, 매번 fsync"
    sync_run b-fastcommit none -O fast_commit -- --fsync=1
    say "요약"
    python3 tools/fssum.py sync logs/lab1-a-fsync1 logs/lab1-b-fdatasync logs/lab1-b-overwrite \
        logs/lab1-b-journal logs/lab1-b-fastcommit | tee logs/lab1b-summary.txt
}

# ---------- 실습 2 ----------
# cut_run <mode> <cycles> <log>: 저장을 반복하다 6~10초 사이에 전원을 끊고, 다시 켜서 파일을 확인한다
cut_run() {
    local mode=$1 n=$2 log=$3 i t sp r
    for i in $(seq "$n"); do
        dev_up
        dev_mkfs
        ./bin/savetest save "$mode" "$MNT" 20 /tmp/save.status &
        sp=$!
        t=$(shuf -i 60-100 -n 1)
        sleep "$((t / 10)).$((t % 10))"
        bash tools/emmc.sh powercut >/dev/null 2>&1
        kill "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
        bash tools/emmc.sh restore >/dev/null 2>&1
        r=$(./bin/savetest check "$MNT" /tmp/save.status)
        printf '%-9s cut %d at %d.%ds: %s\n' "$mode" "$i" "$((t / 10))" "$((t % 10))" "$r" | tee -a "$log"
        if [ "$i" = 1 ]; then
            od -c "$MNT/settings.json" 2>/dev/null | head -3 > "logs/lab2-$mode-cut1-head.txt"
            debugfs -R "stat /settings.json" /dev/nbd0 2>/dev/null > "logs/lab2-$mode-cut1-inode.txt"
        fi
    done
    bash tools/emmc.sh down >/dev/null 2>&1
}

step2a() {
    rm -f logs/lab2a-cuts.txt
    for m in inplace rename safe; do
        say "$m: 20 ms마다 settings.json 저장, 6~10초 사이에 전원 차단 (4번)"
        show bin/savetest save $m $MNT 20 /tmp/save.status
        cut_run "$m" 4 logs/lab2a-cuts.txt
    done
    say "요약"
    python3 tools/fssum.py cuts logs/lab2a-cuts.txt | tee logs/lab2a-summary.txt
}

step2b() {
    rm -f logs/lab2b-cuts.txt logs/lab2b-cost-*
    say "nodirsync: tmp에 쓰고 fsync, rename (dir fsync 없음), 전원 차단 (4번)"
    show bin/savetest save nodirsync $MNT 20 /tmp/save.status
    cut_run nodirsync 4 logs/lab2b-cuts.txt
    for m in inplace rename nodirsync safe; do
        say "$m: 20 ms마다 200번 저장한 뒤 sync, 저장 한 번의 비용"
        dev_up
        dev_mkfs
        reset
        show bin/savetest save $m $MNT 20 /tmp/save.status 200 '&&' sync
        ./bin/savetest save "$m" "$MNT" 20 /tmp/save.status 200 | tee "logs/lab2b-cost-$m.out"
        sync
        stat_save "logs/lab2b-cost-$m.txt"
    done
    bash tools/emmc.sh down >/dev/null 2>&1
    say "요약"
    { python3 tools/fssum.py cuts logs/lab2b-cuts.txt; echo
      python3 tools/fssum.py cost logs/lab2b-cost-inplace logs/lab2b-cost-rename logs/lab2b-cost-nodirsync logs/lab2b-cost-safe; } | tee logs/lab2b-summary.txt
}

# ---------- 실습 3 ----------
APPS=/tmp/week13-apps
sq_image() {   # sq_image <comp> <block>: 이미지를 한 번 만들어 /tmp에 둔다
    local img=/tmp/week13-sq-$1-$2.img
    [ -d "$APPS" ] || python3 tools/mkapps.py "$APPS" >/dev/null
    if [ ! -f "$img" ]; then
        show mksquashfs $APPS "$img" -comp "$1" -b "$2" -noappend
        mksquashfs "$APPS" "$img" -comp "$1" -b "$2" -noappend -quiet -no-progress >/dev/null || exit 1
    fi
    echo "$img"
}

sq_run() {     # sq_run <comp> <block>
    local tag="$1-$2" img
    img=$(sq_image "$1" "$2" | tail -n 1)
    say "$1 block $2: 이미지 $(stat -c %s "$img") bytes, cold cache에서 random 4 KiB read 500번"
    dev_up
    bash tools/emmc.sh image "$img" >/dev/null || exit 1
    show mount -t squashfs -o ro /dev/nbd0 $SQ
    sync; echo 3 > /proc/sys/vm/drop_caches
    reset
    show bin/sqread $SQ 500 1
    ./bin/sqread "$SQ" 500 1 | tee "logs/lab3-$tag.out"
    stat_save "logs/lab3-$tag.txt"
    { echo "image=$img"; echo "image_bytes=$(stat -c %s "$img")"; echo "apps_bytes=$(du -sb "$APPS" | cut -f1)"; } > "logs/lab3-$tag.meta"
    bash tools/emmc.sh down >/dev/null 2>&1
}

step3a() {
    say "앱 파일 96개 (58.6 MiB)를 만든다"
    show python3 tools/mkapps.py $APPS
    [ -d "$APPS" ] || python3 tools/mkapps.py "$APPS"
    sq_run lz4 128K
    sq_run lz4 32K
    say "요약"
    python3 tools/fssum.py sq logs/lab3-lz4-128K logs/lab3-lz4-32K | tee logs/lab3a-summary.txt
}

step3b() {
    sq_run xz 128K
    sq_run xz 32K
    say "요약"
    local l=()
    for t in lz4-128K lz4-32K xz-128K xz-32K; do [ -f "logs/lab3-$t.raw" ] && l+=("logs/lab3-$t"); done
    python3 tools/fssum.py sq "${l[@]}" | tee logs/lab3b-summary.txt
}

stepdown() { bash tools/emmc.sh down; }

case "$step" in
    0|1a|1b|2a|2b|3a|3b|down) "step$step" ;;
    *) echo "알 수 없는 단계: $step"; sed -n '4,12p' "$0"; exit 2 ;;
esac
