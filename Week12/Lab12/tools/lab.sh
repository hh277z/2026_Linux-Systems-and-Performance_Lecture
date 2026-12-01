#!/usr/bin/env bash
# Week 12 실습 단계를 한 줄로 실행한다.
#
# usage: bash tools/lab.sh <step>
#   0      준비      FTL 설정을 보고, 장치를 한 번 가득 쓴 뒤 stat의 FTL 줄을 읽는다
#   1a     실습 1-1  OP 7 / 15 / 28 / 50%: random 4 KB overwrite의 WAF (시간 없이 개수만 센다)
#   1b     실습 1-2  ext4를 거의 채우고 파일 절반을 지운 뒤, fstrim 없이 / fstrim 하고 같은 overwrite
#   2a     실습 2-1  DFTL: CMT 512 / 128 / 32 KB에서 256 MB 범위 uniform random 4 KB read
#   2b     실습 2-2  같은 측정, 자주 읽는 곳이 몰린 경우 (zipf)
#   3a     실습 3-1  오래 쓴 장치를 만들고 앱 실행 read만 (기준)
#   3b     실습 3-2  캐시 파일을 지우고 바로 새 OTA 96 MB + 앱 실행 read (fstrim 없음)
#   3c     실습 3-3  캐시 파일을 지우고 fstrim, 10초 쉰 뒤 새 OTA 96 MB + 앱 실행 read
#   down   emmcsim을 내린다
#
# 장치 시간을 같은 배수로 늘리려면: TS=4 bash tools/lab.sh 2a
set -u
cd "$(dirname "$0")/.." || exit 1
step=${1:-}

if [ -z "$step" ]; then sed -n '2,16p' "$0"; exit 0; fi
if [ "$(id -u)" -ne 0 ]; then
    make -s || exit 1                                # 빌드는 일반 사용자로 한다
    exec sudo TS="${TS:-}" bash "$0" "$step"
fi
mkdir -p logs
OWNER="${SUDO_UID:-$(id -u)}:${SUDO_GID:-$(id -g)}"
trap 'chown -R "$OWNER" logs 2>/dev/null' EXIT
export EMMC_CTL=/tmp/emmcsim.ctl
MNT=/mnt/emmc

say()  { printf '\n\033[1m== %s\033[0m\n' "$*"; }
show() { echo "\$ $*"; }
ts_key() { [ -n "${TS:-}" ] && echo "time_scale=$TS"; }

dev_up()    { bash tools/emmc.sh up "$@" || exit 1; }
dev_mkfs()  { bash tools/emmc.sh mkfs >/dev/null || exit 1; echo "\$ mkfs.ext4 /dev/nbd0 && mount /dev/nbd0 $MNT"; }
reset()     { ./bin/emmcctl reset >/dev/null; }
stat_save() { ./bin/emmcctl stat > "$1"; ./bin/emmcctl stat raw > "${1%.txt}.raw"; }

fio_q() {      # fio_q <fio args...>: 결과는 버리고 명령만 보여 준다
    show fio "$@"
    fio "$@" --output-format=terse >/dev/null 2>&1
}

fio_raw() {    # fio_raw <log name> <fio args...>: /dev/nbd0에 직접 (파일시스템 없이)
    local name=$1
    shift
    show fio --filename=/dev/nbd0 --direct=1 --ioengine=libaio "$@"
    fio --name="${name##*-}" --filename=/dev/nbd0 --direct=1 --ioengine=libaio \
        "$@" --output-format=json --output="logs/$name.json" >/dev/null 2>&1
}

# ---------- 준비 ----------
step0() {
    say "FTL 설정 (conf/tv.conf)"
    dev_up time_scale=0
    ./bin/emmcctl conf | tee logs/lab0-conf.txt | grep -E '^(size|block_kb|blocks|exported_blocks|op_pct|gc_low|gc_high|gc_policy|cmt_kb)='
    say "512 MB를 한 번 순서대로 쓰고, 다시 random 4 KB로 512 MB를 덮어쓴다"
    fio_raw lab0-fill --rw=write --bs=1M --iodepth=8 --size=512M
    ./bin/emmcctl stat > logs/lab0-after-fill.txt
    grep -E '^ftl|^gc|WAF' logs/lab0-after-fill.txt
    fio_raw lab0-rand --rw=randwrite --bs=4k --iodepth=16 --size=512M --io_size=512M --norandommap --randseed=1
    stat_save logs/lab0-stat.txt
    grep -E '^ftl|units|^gc|^wear|WAF' logs/lab0-stat.txt
    show bin/emmcctl health
    ./bin/emmcctl health | tr '\n' ' '; echo
    show "bin/emmcctl blocks > logs/lab0-blocks.csv"
    ./bin/emmcctl blocks > logs/lab0-blocks.csv
}

# ---------- 실습 1 ----------
step1a() {
    rm -f logs/lab1a-op*.raw
    for op in 7 15 28 50; do
        say "OP ${op}%: 512 MB 채우기, random 4 KB 512 MB (예열), counter reset, random 4 KB 512 MB (측정)"
        dev_up time_scale=0 op_pct="$op"
        fio_raw "lab1a-op$op-fill" --rw=write --bs=1M --iodepth=8 --size=512M
        fio_raw "lab1a-op$op-warm" --rw=randwrite --bs=4k --iodepth=16 --size=512M --io_size=512M --norandommap --randseed=1
        reset
        fio_raw "lab1a-op$op" --rw=randwrite --bs=4k --iodepth=16 --size=512M --io_size=512M --norandommap --randseed=2
        stat_save "logs/lab1a-op$op.txt"
        grep -E '^ftl|^gc' "logs/lab1a-op$op.txt"
    done
    say "정리"
    python3 tools/wafsum.py op logs/lab1a-op7.raw logs/lab1a-op15.raw logs/lab1a-op28.raw logs/lab1a-op50.raw \
        | tee logs/lab1a-summary.txt
}

step1b() {
    for trim in no yes; do
        say "fstrim $trim: 48 MB 파일 9개로 ext4를 채우고 5개를 지운 뒤, 남은 4개(192 MB)에 random 4 KB overwrite"
        dev_up time_scale=0
        dev_mkfs
        for i in 1 2 3 4 5 6 7 8 9; do
            fio --name=f$i --filename=$MNT/f$i --rw=write --bs=1M --size=48M --end_fsync=1 --output-format=terse >/dev/null 2>&1
        done
        echo "\$ fio --filename=$MNT/f1 ... f9 --rw=write --bs=1M --size=48M   (9개)"
        df -h "$MNT" | tail -n 1
        show rm $MNT/f5 ... $MNT/f9
        rm -f $MNT/f5 $MNT/f6 $MNT/f7 $MNT/f8 $MNT/f9; sync
        [ "$trim" = yes ] && bash tools/emmc.sh fstrim
        ./bin/emmcctl stat raw | grep -E '^(valid_units|units_trimmed)=' | tr '\n' ' '; echo
        local F=(--directory=$MNT --filename=f1:f2:f3:f4 --file_service_type=random --rw=randwrite --bs=4k
                 --direct=1 --ioengine=libaio --iodepth=16 --size=192M --io_size=192M --norandommap)
        fio_q --name=warm "${F[@]}" --randseed=1
        reset
        fio_q --name=meas "${F[@]}" --randseed=2
        stat_save "logs/lab1b-trim-$trim.txt"
        grep -E 'WAF|^ftl|^gc' "logs/lab1b-trim-$trim.txt"
    done
    say "정리"
    python3 tools/wafsum.py trim logs/lab1b-trim-no.raw logs/lab1b-trim-yes.raw | tee logs/lab1b-summary.txt
}

# ---------- 실습 2 ----------
cmt_run() {    # cmt_run <dist>
    local dist=$1 tag=$2 files=()
    for kb in 512 128 32; do
        say "CMT ${kb} KB, $tag: 256 MB를 쓰고 flush, 3초 예열, 5초 측정 (4 KB read, QD 1)"
        dev_up cmt_kb="$kb" $(ts_key)
        fio_raw "lab2$tag-cmt$kb-fill" --rw=write --bs=1M --iodepth=4 --size=256M --end_fsync=1
        fio_raw "lab2$tag-cmt$kb-warm" --rw=randread --bs=4k --iodepth=1 --size=256M --norandommap --randseed=11 \
            --random_distribution="$dist" --runtime=3 --time_based
        reset
        fio_raw "lab2$tag-cmt$kb" --rw=randread --bs=4k --iodepth=1 --size=256M --norandommap --randseed=22 \
            --random_distribution="$dist" --runtime=5 --time_based
        stat_save "logs/lab2$tag-cmt$kb.txt"
        grep -E 'read   latency|^dftl' "logs/lab2$tag-cmt$kb.txt"
        python3 tools/fiosum.py "logs/lab2$tag-cmt$kb.json"
        files+=("logs/lab2$tag-cmt$kb.raw")
    done
    say "정리"
    python3 tools/wafsum.py cmt logs/lab0-conf.txt "${files[@]}" | tee "logs/lab2$tag-summary.txt"
}
step2a() { [ -f logs/lab0-conf.txt ] || { dev_up; ./bin/emmcctl conf > logs/lab0-conf.txt; }; cmt_run random a; }
step2b() { [ -f logs/lab0-conf.txt ] || { dev_up; ./bin/emmcctl conf > logs/lab0-conf.txt; }; cmt_run zipf:1.1 b; }

# ---------- 실습 3 ----------
# 오래 쓴 TV의 eMMC: 모든 LBA가 한 번 이상 쓰였고, 지운 파일은 trim된 적이 없다.
age_device() {
    say "오래 쓴 장치 만들기: 파일 4개로 ext4를 채우고, DB와 캐시에 random 4 KB 616 MB"
    dev_up time_scale=0 bg_idle_ms=300 gc_high=26
    dev_mkfs
    local f
    for f in apps:64 ota_cur:96 db:128 cache:180; do
        fio --name=w --filename="$MNT/${f%:*}.bin" --rw=write --bs=1M --size="${f#*:}M" --end_fsync=1 \
            --output-format=terse >/dev/null 2>&1
    done
    echo "\$ fio --rw=write --bs=1M: apps.bin 64 MB, ota_cur.bin 96 MB, db.bin 128 MB, cache.bin 180 MB"
    fio_q --name=age --directory=$MNT --filename=db.bin:cache.bin --file_service_type=random --rw=randwrite --bs=4k \
        --direct=1 --ioengine=libaio --iodepth=16 --io_size=616M --norandommap --randseed=5
    df -h "$MNT" | tail -n 1
    ./bin/emmcctl stat raw | grep -E '^(valid_units|free_blocks)=' | tr '\n' ' '; echo
    show bin/emmcctl timing ${TS:-1}
    ./bin/emmcctl timing "${TS:-1}" >/dev/null
}

ui_fio() {     # ui_fio <name> <runtime>: 앱 실행 read, 4 KB random, QD 1
    fio --name=ui --filename=$MNT/apps.bin --rw=randread --bs=4k --direct=1 --ioengine=psync \
        --runtime="$2" --time_based --output-format=json --output="logs/lab3-$1-ui.json" >/dev/null 2>&1
}

# blktrace는 출력 파일을 mmap으로 쓰므로 /tmp에 받는다
bt_start() { mountpoint -q /sys/kernel/debug || mount -t debugfs debugfs /sys/kernel/debug
             rm -f /tmp/lab3-$1-bt.blktrace.*
             blktrace -d /dev/nbd0 -D /tmp -o "lab3-$1-bt" >"logs/lab3-$1-bt.log" 2>&1 & BT=$!; sleep 0.5; }
bt_stop()  { kill -INT "$BT"; wait "$BT" 2>/dev/null
             blkparse -i "lab3-$1-bt" -D /tmp -d "/tmp/lab3-$1-bt.bin" \
                 -o "logs/lab3-$1-blkparse.txt" >/dev/null 2>&1   # stdout에는 "Input file ... added"만 나온다
             ( cd /tmp && btt -i "/tmp/lab3-$1-bt.bin" ) > "logs/lab3-$1-btt.txt" 2>/dev/null   # btt는 *_fp.dat를 현재 폴더에 만든다
             rm -f /tmp/lab3-$1-bt.blktrace.* "/tmp/lab3-$1-bt.bin" /tmp/*_iops_fp.dat /tmp/*_mbps_fp.dat; }

ota_with_ui() {    # ota_with_ui <name>
    local name=$1
    reset; ./bin/emmcctl trace clear >/dev/null
    show "blktrace -d /dev/nbd0 -D /tmp &   fio (앱 실행 read) &   bin/otawriter -f $MNT/ota_new.bin -s 96 -y 8"
    bt_start "$name"
    ui_fio "$name" 300 &
    local fp=$!
    sleep 0.5
    ./bin/otawriter -f "$MNT/ota_new.bin" -s 96 -y 8 | tee "logs/lab3-$name-ota.txt"
    sleep 0.5
    pkill -INT -f "fio --name=ui" ; wait "$fp" 2>/dev/null
    stat_save "logs/lab3-$name-stat.txt"
    HEALTH_AFTER=$(./bin/emmcctl health | tr '\n' ' ')
    bt_stop "$name"
    ./bin/emmcctl trace > "logs/lab3-$name-trace.csv"
    grep -E 'read   latency|write  latency|^die|^gc|WAF' "logs/lab3-$name-stat.txt"
    python3 tools/fiosum.py "logs/lab3-$name-ui.json"
    python3 tools/blkq.py "logs/lab3-$name-blkparse.txt" | tee "logs/lab3-$name-q2d.txt"
}

step3a() {
    age_device
    say "앱 실행 read만 10초 (기준)"
    reset
    show "blktrace -d /dev/nbd0 -D /tmp &   fio --filename=$MNT/apps.bin --rw=randread --bs=4k --direct=1 --runtime=10"
    bt_start a
    ui_fio a 10
    stat_save logs/lab3-a-stat.txt
    bt_stop a
    grep -E 'read   latency' logs/lab3-a-stat.txt
    python3 tools/fiosum.py logs/lab3-a-ui.json
    python3 tools/blkq.py logs/lab3-a-blkparse.txt | tee logs/lab3-a-q2d.txt
}

step3b() {
    age_device
    say "캐시 파일(180 MB)을 지우고 바로 새 OTA 96 MB (fstrim 없음, 쉬는 시간 없음)"
    show rm $MNT/cache.bin
    rm -f $MNT/cache.bin
    ota_with_ui b
    echo "${HEALTH_AFTER}(OTA 직후)"
}

step3c() {
    age_device
    say "캐시 파일(180 MB)을 지우고 fstrim, 10초 쉰 뒤 새 OTA 96 MB"
    show rm $MNT/cache.bin
    rm -f $MNT/cache.bin; sync
    bash tools/emmc.sh fstrim
    ./bin/emmcctl health | tr '\n' ' '; echo "(fstrim 직후)"
    show sleep 10
    sleep 10
    ./bin/emmcctl health | tr '\n' ' '; echo "(10초 뒤)"
    ota_with_ui c
}

stepdown() { bash tools/emmc.sh down; }

case "$step" in
    0|1a|1b|2a|2b|3a|3b|3c|down) "step$step" ;;
    *) echo "알 수 없는 단계: $step"; sed -n '4,13p' "$0"; exit 2 ;;
esac
