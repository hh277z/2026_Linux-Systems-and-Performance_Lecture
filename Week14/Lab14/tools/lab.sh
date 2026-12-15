#!/usr/bin/env bash
# Week 14 실습 단계를 한 줄로 실행한다.
#
# usage: bash tools/lab.sh <step> [option]
#   0      준비    블록 계층이 /dev/nbd0를 다루는 설정(sysfs)과 io_uring 사용 가능 여부
#   1a     실습 1  QD 1~32의 4 KiB random read: IOPS, 지연, queue 길이, 장치 안 지연 (cmdq=1, cmdq=0)
#   1b     실습 1  QD 1과 16: bpftrace로 Q2D와 D2C, perf로 CPU를 쓴 process
#   2a     실습 2  page cache의 파일: psync, io_uring QD 1, QD 16 묶음 제출, SQPOLL (perf stat, bpftrace)
#   2b     실습 2  emmcsim: psync QD 1, psync 16 thread, libaio QD 16, io_uring QD 16, 묶음 제출 (perf stat, bpftrace)
#   3a     실습 3  cmdq=0인 장치에서 ioprobe 혼자, 그리고 otad(백그라운드 쓰기)와 함께
#   3b     실습 3  iostat, bpftrace로 process별 I/O와 Q2D/D2C, perf sched로 ioprobe가 기다린 시간
#   3c     실습 3  otad를 cgroup io.max로 제한하고 다시 측정 [MiB/s 또는 max, 기본 4] [otad 쓰기 KiB, 기본 512]
#   3d     실습 3  max_sectors_kb를 줄이고 다시 측정 [KiB, 기본 64]
#   4a     실습 4  앱 실행 시간, perf sched로 thread별 on-CPU와 실행 대기
#   4b     실습 4  bpftrace로 thread별 I/O 대기와 lock 대기
#   4c     실습 4  원인을 고치고 다시 측정: log, lock, cpu, read 중 하나 이상
#   5a     실습 5  상황 A: frontui와 svc A
#   5b     실습 5  상황 B: frontui와 svc B
#   5c     실습 5  상황 C: frontui와 svc C
#   down   emmcsim을 내리고 cgroup을 지운다
set -euo pipefail
export LC_ALL=C
SELF=$(readlink -f "$0")
cd "$(dirname "$SELF")/.." || exit 1
step=${1:-}

usage() { awk 'NR > 1 && /^set -/ {exit} NR > 1' "$SELF"; }
if [ -z "$step" ]; then
    usage
    exit 0
fi
if [ "$(id -u)" -ne 0 ]; then
    if [[ $step != down ]]; then make -s; fi # 빌드는 일반 사용자로 한다
    exec sudo bash "$SELF" "$@"
fi
shift
mkdir -p logs
stage=$(mktemp -d /tmp/week14-lab.XXXXXXXX)
OWNER="${SUDO_UID:-$(id -u)}:${SUDO_GID:-$(id -g)}"
# 실험 도중 오류나 Ctrl+C가 나도 측정용 프로세스와 임시 설정을 정리한다.
cleanup() {
    local rc=$? pid
    trap - EXIT INT TERM
    set +e
    for pid in $(jobs -pr); do kill "$pid" 2> /dev/null; done
    wait
    if [[ -n ${restore_queue:-} ]]; then echo "$saved_kb" > "$restore_queue" || rc=1; fi
    if [[ -n ${restore_cpu:-} ]]; then bash tools/cg.sh set app cpu.max "$restore_cpu" > /dev/null || rc=1; fi
    rm -rf -- "$stage"
    chown -R "$OWNER" logs 2> /dev/null
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# 0.25부터 delete의 반환값을 받는다. 이전 버전은 기존 문법으로 실행한다.
bt_dir=bt
case "$step" in
    1b|3b|3d|5a|5b|5c)
        version=$(bpftrace --version | awk '{print $2}')
        if [[ $version =~ ^v?0\.([0-9]+) && ${BASH_REMATCH[1]} -lt 25 ]]; then
            bt_dir=$stage
            for probe in biolat iotop; do
                sed -E 's/\$removed = delete\((@[qd]), args->sector\);/delete(\1[args->sector]);/' \
                    "bt/$probe.bt" > "$stage/$probe.bt"
            done
        fi
        ;;
esac

export EMMC_CTL=/tmp/emmcsim.ctl
MNT=/mnt/emmc
SQ=/mnt/sq

say() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
show() { echo "\$ $*"; }

dev_up() { bash tools/emmc.sh up "$@"; }
dev_mkfs() { bash tools/emmc.sh mkfs; }
reset() { ./bin/emmcctl reset > /dev/null; }
devname() { basename "$(readlink -f /dev/nbd0)"; }
majmin() { lsblk -dno MAJ:MIN "/dev/$(devname)" | tr -d ' '; }
btdev() {
    local m
    m=$(majmin)
    echo $(((${m%%:*} << 20) | ${m##*:}))
}
bt() { bpftrace "$@" 2> >(grep -v RLIMIT_MEMLOCK >&2); }
snap() {
    {
        date +%s.%N
        awk -v d="$(devname)" '$3 == d' /proc/diskstats
    } >> "$1"
}
# /mnt/c에서 실행해도 perf의 바이너리 기록과 분석은 Linux 파일 시스템에서 한다.
# 분석이 끝난 뒤에만 기존 logs/ 경로로 복사한다.
perf_error() {
    tail -n 8 "logs/$1.err" >&2
    echo "ERROR  $1 측정 실패. /tmp 여유 공간과 bash check_env.sh의 perf 결과를 확인하세요." >&2
    echo "       실행 위치: $PWD   원인 로그: logs/$1.err" >&2
    return 1
}

# 원문은 항상 보존한다. 기록이 성공한 경우에만 부가 통계 메시지를 풀어 쓴다.
record_messages() {
    local err="logs/$1.err"
    sed 's|^Failed to open /proc/schedstat$|INFO  /proc/schedstat 통계 없이 이벤트를 기록했습니다.|' "$err" >&2
    if grep -q 'out of order events recorded' "$err"; then
        echo "주의  일부 이벤트의 기록 순서가 뒤바뀌었습니다. 정밀 비교 시 해당 단계를 다시 측정하세요." >&2
    fi
}

cpu_profile() {
    local name="lab1b-qd$1-perf"
    local raw="$stage/$name.data"
    show perf record -a -e cpu-clock -F 999 -o "$raw" -- sleep 4
    if ! perf record -a -e cpu-clock -F 999 -o "$raw" -- sleep 4 \
            2> "logs/$name.err" || [[ ! -s $raw ]]; then
        perf_error "$name"; return 1
    fi
    record_messages "$name"
    show perf report -i "$raw" --sort comm --stdio
    if ! perf report -i "$raw" --sort comm --stdio 2>> "logs/$name.err" \
            | awk '/^[[:space:]]*[0-9.]+%/ {n++; if (n <= 8 || /swapper|idle/) print}
                   END {if (!n) exit 1}' > "$stage/$name.txt"; then
        perf_error "$name"; return 1
    fi
    cp "$raw" "$stage/$name.txt" logs/ || return 1
    cat "logs/$name.txt"
}

record_sched() {
    local name=$1 marker=$2
    shift 2
    local raw="$stage/$name.data"
    # timehist의 대기와 실행 시간에 필요한 이벤트만 기록한다.
    # 다른 CPU에서 발생한 wakeup도 필요하므로 모든 CPU를 포함한다.
    local sched_events=sched:sched_switch,sched:sched_wakeup,sched:sched_wakeup_new
    local cmd=(perf record -a -R -c 1 -e "$sched_events" -o "$raw" -- "$@")
    show "${cmd[@]}"
    if ! "${cmd[@]}" 2> "logs/$name.err" \
            | tee "$stage/$name.out" || [[ ! -s $raw ]] || ! grep -q "^$marker=" "$stage/$name.out"; then
        perf_error "$name"; return 1
    fi
    record_messages "$name"
    cp "$stage/$name.out" "logs/$name.out"
}

sched_sum() {
    local name=$1 pattern=$2 summary=$3
    local raw="$stage/$name.data" hist="$stage/$name-timehist.txt"
    show perf sched timehist -i "$raw" --state
    if ! perf sched timehist -i "$raw" --state > "$hist" 2>> "logs/$name.err" \
            || ! python3 tools/w14sum.py sched "$hist" "$pattern" > "$stage/$summary" 2>> "logs/$name.err"; then
        cp "$raw" "$hist" logs/ || return 1
        perf_error "$name"; return 1
    fi
    cp "$raw" "$hist" "$stage/$summary" logs/ || return 1
    cat "logs/$summary"
}

# 장치를 채우는 동안만 NAND 시간을 끈다 (time_scale 0), 측정은 time_scale 1로 한다
fill_raw() {
    show "bin/emmcctl timing 0; dd if=/dev/urandom of=/dev/nbd0 bs=1M count=$1 oflag=direct; bin/emmcctl timing 1"
    ./bin/emmcctl timing 0 > /dev/null
    dd if=/dev/urandom of=/dev/nbd0 bs=1M count="$1" oflag=direct status=none || {
        ./bin/emmcctl timing 1; return 1
    }
    ./bin/emmcctl timing 1 > /dev/null
}
fill_file() {
    show "bin/emmcctl timing 0; dd if=/dev/urandom of=$1 bs=1M count=$2 oflag=direct; bin/emmcctl timing 1"
    ./bin/emmcctl timing 0 > /dev/null
    dd if=/dev/urandom of="$1" bs=1M count="$2" oflag=direct status=none || {
        ./bin/emmcctl timing 1; return 1
    }
    ./bin/emmcctl timing 1 > /dev/null
}

# ---------- 준비 ----------
step0() {
    rm -f logs/lab0.txt
    dev_up
    local d q f
    d=$(devname)
    q=/sys/block/$d/queue
    say "블록 계층이 /dev/nbd0 ($d, $(majmin))를 다루는 설정"
    show "cd $q; grep . scheduler nr_requests max_sectors_kb max_hw_sectors_kb ..."
    for f in scheduler nr_requests max_sectors_kb max_hw_sectors_kb logical_block_size read_ahead_kb rotational write_cache fua wbt_lat_usec; do
        if [ -e "$q/$f" ]; then echo "$f: $(cat "$q/$f")"; else echo "$f: (파일 없음)"; fi
    done | tee logs/lab0.txt
    show "ls /sys/block/$d/mq; cat /sys/block/$d/mq/*/nr_tags"
    echo "hardware queue: $(ls "/sys/block/$d/mq" | wc -l)개, nr_tags: $(cat /sys/block/"$d"/mq/*/nr_tags | tr '\n' ' ')" | tee -a logs/lab0.txt
    say "io_uring을 쓸 수 있는가"
    show "zcat /proc/config.gz | grep -w CONFIG_IO_URING; cat /proc/sys/kernel/io_uring_disabled"
    {
        if [ -r /proc/config.gz ]; then
            zcat /proc/config.gz | grep -E '^# CONFIG_IO_URING is not set$|^CONFIG_IO_URING='
        elif [ -r "/boot/config-$(uname -r)" ]; then
            grep -E '^# CONFIG_IO_URING is not set$|^CONFIG_IO_URING=' "/boot/config-$(uname -r)"
        else echo "kernel config: /proc/config.gz가 없어 확인하지 못함"; fi
        echo "kernel.io_uring_disabled: $(cat /proc/sys/kernel/io_uring_disabled 2> /dev/null || echo '(파일 없음)')"
    } | tee -a logs/lab0.txt
}

# ---------- 실습 1 ----------
qd_fio() { # qd_fio <qd> <secs> [fio args]
    local qd=$1 t=$2
    shift 2
    fio --name=qd --filename=/dev/nbd0 --rw=randread --bs=4k --direct=1 --ioengine=io_uring \
        --iodepth="$qd" --size=128M --runtime="$t" --time_based "$@"
}

qd_run() { # qd_run <tag> <qd>
    local p="logs/lab1-$1-qd$2"
    say "$1, QD $2: 4 KiB random read 5초"
    show fio --filename=/dev/nbd0 --rw=randread --bs=4k --direct=1 --ioengine=io_uring --iodepth=$2 --runtime=5
    reset
    snap "$p.disk"
    qd_fio "$2" 5 --output-format=json --output="$p.json" > /dev/null
    snap "$p.disk"
    ./bin/emmcctl stat raw > "$p.raw"
    python3 tools/w14sum.py fio "$p.json"
}

step1a() {
    rm -f logs/lab1-*
    local qd prefixes=()
    dev_up
    fill_raw 128
    for qd in 1 2 4 8 16 32; do
        qd_run cmdq1 "$qd"
        prefixes+=("logs/lab1-cmdq1-qd$qd")
    done
    say "장치가 명령을 하나씩 처리하게 바꾼다 (cmdq=0)"
    show bash tools/emmc.sh up cmdq=0
    dev_up cmdq=0
    fill_raw 128
    for qd in 1 4 16; do
        qd_run cmdq0 "$qd"
        prefixes+=("logs/lab1-cmdq0-qd$qd")
    done
    say "요약"
    python3 tools/w14sum.py qd "${prefixes[@]}" | tee logs/lab1a-summary.txt
}

step1b() {
    rm -f logs/lab1b-*
    dev_up
    fill_raw 128
    local dev qd fio_pid failed=0
    dev=$(btdev)
    for qd in 1 16; do
        say "QD $qd: 블록 계층의 Q2D와 D2C (bpftrace 4초)"
        qd_fio "$qd" 6 > /dev/null &
        fio_pid=$!
        sleep 1
        reset
        show bpftrace bt/biolat.bt $dev 4
        bt "$bt_dir/biolat.bt" "$dev" 4 > "logs/lab1b-qd$qd-biolat.txt"
        ./bin/emmcctl stat raw > "logs/lab1b-qd$qd.raw"
        wait "$fio_pid"
        grep -v -e '^Attaching' -e '^$' "logs/lab1b-qd$qd-biolat.txt"
        echo "emmcsim 안의 read 지연: $(grep -E '^read_lat_(mean|p50|p99)_us' "logs/lab1b-qd$qd.raw" | tr '\n' ' ')"

        say "QD $qd: 그동안 CPU를 쓴 process (perf 4초)"
        qd_fio "$qd" 6 > /dev/null &
        fio_pid=$!
        sleep 1
        cpu_profile "$qd" || failed=1
        wait "$fio_pid"
    done
    return "$failed"
}

# ---------- 실습 2 ----------
# uring_run <tag> <fio args ...>: perf stat으로 한 번, uring.bt로 한 번 실행한다
uring_run() {
    local tag=$1
    shift
    say "$tag: $*"
    show perf stat -e raw_syscalls:sys_enter,task-clock,context-switches -- fio "$@"
    perf stat -x, -o "logs/lab2-$tag.perf" -e raw_syscalls:sys_enter,task-clock,context-switches -- \
        fio "$@" --output-format=json --output="logs/lab2-$tag.json" > /dev/null
    show bpftrace bt/uring.bt -c "'fio ...'"
    bt bt/uring.bt -c "$(command -v fio) $* --output-format=terse" > "logs/lab2-$tag.bt"
    grep -q '^@' "logs/lab2-$tag.bt" || {
        echo "bpftrace counter 없음 ($tag)" >&2; return 1
    }
}

step2a() {
    rm -f logs/lab2-pc-*
    dev_up
    dev_mkfs
    fill_file "$MNT/cache.dat" 256
    show cat $MNT/cache.dat '>' /dev/null
    cat "$MNT/cache.dat" > /dev/null # 파일 전체를 page cache에 올린다
    reset
    local c=(--name=pc --filename="$MNT/cache.dat" --rw=randread --bs=4k --size=256M --runtime=3 --time_based --invalidate=0)
    uring_run pc-psync "${c[@]}" --ioengine=psync
    uring_run pc-uring1 "${c[@]}" --ioengine=io_uring --iodepth=1
    local batch=(--ioengine=io_uring --iodepth=16 --iodepth_batch_submit=16
        --iodepth_batch_complete_min=16)
    uring_run pc-uring16 "${c[@]}" "${batch[@]}"
    uring_run pc-sqpoll "${c[@]}" "${batch[@]}" --registerfiles=1 --sqthread_poll=1
    ./bin/emmcctl stat raw > logs/lab2-pc-total.raw
    echo "장치로 간 read: $(grep '^host_reads=' logs/lab2-pc-total.raw)"
    say "요약"
    python3 tools/w14sum.py uring logs/lab2-pc-{psync,uring1,uring16,sqpoll} | tee logs/lab2a-summary.txt
}

step2b() {
    rm -f logs/lab2-dev-*
    dev_up
    fill_raw 128
    local c=(--name=dev --filename=/dev/nbd0 --rw=randread --bs=4k --direct=1 --size=128M --runtime=4 --time_based)
    uring_run dev-psync1 "${c[@]}" --ioengine=psync
    uring_run dev-psync16 "${c[@]}" --ioengine=psync --numjobs=16 --thread --group_reporting
    uring_run dev-libaio16 "${c[@]}" --ioengine=libaio --iodepth=16
    uring_run dev-uring16 "${c[@]}" --ioengine=io_uring --iodepth=16
    uring_run dev-batch8 "${c[@]}" --ioengine=io_uring --iodepth=16 --iodepth_batch_submit=8 --iodepth_batch_complete_min=8
    say "요약"
    python3 tools/w14sum.py uring logs/lab2-dev-{psync1,psync16,libaio16,uring16,batch8} | tee logs/lab2b-summary.txt
}

# ---------- 실습 3 ----------
lab3_dev() { # cmdq=0인 emmcsim, ext4, ioprobe와 frontui가 읽을 64 MiB 파일
    if ! mountpoint -q "$MNT" || [ ! -f "$MNT/thumbs.dat" ] || ! ./bin/emmcctl conf 2> /dev/null | grep -qx 'cmdq=0'; then
        show bash tools/emmc.sh up cmdq=0
        dev_up cmdq=0
        dev_mkfs
        fill_file "$MNT/thumbs.dat" 64
        rm -f logs/lab5-alone.out
    fi
    rm -f "$MNT/svc.bin" "$MNT/cache.dat"
}
otad_start() { # otad_start [cgroup] [chunk_kb]
    if [ -n "${1:-}" ]; then
        bash tools/cg.sh exec "$1" ./bin/otad "$MNT/ota.bin" 128 "${2:-512}" > logs/otad.out &
    else
        ./bin/otad "$MNT/ota.bin" 128 > logs/otad.out &
    fi
    OTAD=$!
    sleep 1
    kill -0 "$OTAD" || {
        echo "otad failed to start" >&2; return 1
    }
}
otad_stop() {
    kill "$OTAD" 2> /dev/null
    wait "$OTAD" 2> /dev/null
}

step3a() {
    rm -f logs/lab3a-*
    lab3_dev
    say "ioprobe 혼자: 10 ms마다 4 KiB read, 8초"
    show bin/ioprobe $MNT/thumbs.dat 8
    ./bin/ioprobe "$MNT/thumbs.dat" 8 | tee logs/lab3a-alone.out
    say "otad(512 KiB 순차 쓰기)를 백그라운드로 돌리면서 다시"
    show bin/otad $MNT/ota.bin 128 '&'
    otad_start
    show bin/ioprobe $MNT/thumbs.dat 8
    ./bin/ioprobe "$MNT/thumbs.dat" 8 | tee logs/lab3a-busy.out
    otad_stop
    tee -a logs/lab3a-busy.out < logs/otad.out
    say "요약"
    python3 tools/w14sum.py probe logs/lab3a-alone.out logs/lab3a-busy.out | tee logs/lab3a-summary.txt
}

step3b() {
    rm -f logs/lab3b-* logs/lab3b.raw
    lab3_dev
    local dev
    dev=$(btdev)
    say "iostat과 bpftrace: 장치로 I/O를 보낸 process, read request의 Q2D와 D2C (8초)"
    otad_start
    ./bin/ioprobe "$MNT/thumbs.dat" 9 > logs/lab3b-probe.out &
    local probe=$!
    reset
    show iostat -x -d -y 2 3 "$(devname)" '&'
    iostat -x -d -y 2 3 "$(devname)" > logs/lab3b-iostat.txt &
    local ios=$!
    show bpftrace bt/iotop.bt $dev 8
    bt "$bt_dir/iotop.bt" "$dev" 8 > logs/lab3b-iotop.txt
    ./bin/emmcctl stat raw > logs/lab3b.raw
    wait "$probe"
    wait "$ios"
    otad_stop
    python3 tools/w14sum.py iostat logs/lab3b-iostat.txt "$(devname)"
    echo
    grep -v -e '^Attaching' -e '^$' logs/lab3b-iotop.txt
    echo "emmcsim 안의 지연: $(grep -E '^(read|write)_lat_(mean|p99)_us' logs/lab3b.raw | tr '\n' ' ')"
    echo "앞 명령을 기다린 시간: $(grep -E '^(host_reads|host_writes|cmd_wait_read_ns|cmd_wait_ns|cmd_wait_max_us)=' logs/lab3b.raw | tr '\n' ' ')"

    say "perf sched: ioprobe가 기다린 시간 (6초)"
    otad_start
    local rc=0
    record_sched lab3b-sched reads ./bin/ioprobe "$MNT/thumbs.dat" 6 || rc=$?
    otad_stop
    ((rc == 0)) || return "$rc"
    sched_sum lab3b-sched '^(ioprobe|otad)$' lab3b-summary.txt
}

step3c() {
    local mib=${1:-4} ck=${2:-512} mm lim tag
    [[ $mib == max || $mib =~ ^[1-9][0-9]*$ ]] || {
        echo "3c: 양의 정수 또는 max" >&2; return 2
    }
    [[ $ck =~ ^[1-9][0-9]*$ ]] && ((ck % 4 == 0 && ck <= 131072)) || {
        echo "3c: 4 KiB의 배수 필요" >&2; return 2
    }
    lab3_dev
    mm=$(majmin)
    if [ "$mib" = max ]; then lim=max; else lim=$((mib << 20)); fi
    local rate="$mib MiB/s"
    tag="${mib}M-${ck}K"
    if [[ $mib == max ]]; then
        rate="max (제한 없음)"
        tag="max-${ck}K"
        rm -f "logs/lab3c-maxM-${ck}K.out"
    fi
    rm -f "logs/lab3c-$tag.out"
    say "cgroup lab14/bg: io.max $mm wbps=$rate, otad는 ${ck} KiB씩 쓴다"
    bash tools/cg.sh make bg
    show bash tools/cg.sh set bg io.max "\"$mm wbps=$lim\""
    bash tools/cg.sh set bg io.max "$mm wbps=$lim"
    show bash tools/cg.sh exec bg bin/otad $MNT/ota.bin 128 $ck '&'
    otad_start bg "$ck"
    show bin/ioprobe $MNT/thumbs.dat 8
    ./bin/ioprobe "$MNT/thumbs.dat" 8 | tee "logs/lab3c-$tag.out"
    otad_stop
    tee -a "logs/lab3c-$tag.out" < logs/otad.out
    say "요약"
    python3 tools/w14sum.py probe logs/lab3a-alone.out logs/lab3a-busy.out logs/lab3c-*.out | tee logs/lab3c-summary.txt
}

step3d() {
    local kb=${1:-64} d q old
    [[ $kb =~ ^[1-9][0-9]*$ ]] || {
        echo "3d: 양의 정수 필요" >&2; return 2
    }
    lab3_dev
    d=$(devname)
    q=/sys/block/$d/queue
    old=$(cat "$q/max_sectors_kb")
    restore_queue="$q/max_sectors_kb"
    saved_kb=$old
    rm -f "logs/lab3d-${kb}K"*
    say "max_sectors_kb를 $old에서 $kb로 줄이고, otad(512 KiB)와 함께 ioprobe를 다시 실행"
    show "echo $kb > $q/max_sectors_kb"
    echo "$kb" > "$q/max_sectors_kb" || exit 1
    show bin/otad $MNT/ota.bin 128 '&'
    otad_start
    iostat -x -d -y 2 3 "$d" > "logs/lab3d-${kb}K-iostat.txt" &
    local ios=$!
    # 3b처럼 실제로 대기가 늘어난 구간을 함께 기록한다.
    reset
    bpftrace "$bt_dir/iotop.bt" "$(btdev)" 6 > "logs/lab3d-${kb}K-iotop.txt" &
    local trace_pid=$!
    show bin/ioprobe $MNT/thumbs.dat 8
    ./bin/ioprobe "$MNT/thumbs.dat" 8 | tee "logs/lab3d-${kb}K.out"
    wait "$ios"
    wait "$trace_pid"
    ./bin/emmcctl stat raw > "logs/lab3d-${kb}K.raw"
    otad_stop
    tee -a "logs/lab3d-${kb}K.out" < logs/otad.out
    show "echo $old > $q/max_sectors_kb          # 원래 값으로 되돌린다"
    echo "$old" > "$q/max_sectors_kb"
    restore_queue=
    grep -E '^@read_(q2d|d2c)_avg' "logs/lab3d-${kb}K-iotop.txt"
    python3 tools/w14sum.py iostat "logs/lab3d-${kb}K-iostat.txt" "$d"
    say "요약"
    python3 tools/w14sum.py probe logs/lab3a-alone.out logs/lab3a-busy.out logs/lab3d-*K.out | tee logs/lab3d-summary.txt
}

# ---------- 실습 4 ----------
APP=/tmp/week14-app
lab4_setup() {
    if ! mountpoint -q "$SQ" || [[ ! -f $MNT/apps.sqfs ]]; then
        dev_up
        dev_mkfs
        if [ ! -f "$APP.sqfs" ]; then
            [ -d "$APP" ] || python3 tools/mkapps.py "$APP" 1 > /dev/null
            show mksquashfs $APP/app0 $APP.sqfs -comp lz4 -b 128K
            mksquashfs "$APP/app0" "$APP.sqfs" -comp lz4 -b 128K -noappend -quiet -no-progress > /dev/null || exit 1
        fi
        bash tools/emmc.sh sqfile "$APP.sqfs" || exit 1
    fi
    # 장치를 재사용해도 각 실행의 cpuset과 CPU 한도는 같은 값에서 시작한다.
    bash tools/cg.sh make app
    bash tools/cg.sh set app cpuset.cpus 0-1
    bash tools/cg.sh set app cpu.max "100000 100000"
}
launch_prep() {
    rm -f "$MNT/launch.log"
    sync
    echo 3 > /proc/sys/vm/drop_caches
    reset
}

throttle_count() {
    bash tools/cg.sh show app | awk '/ nr_throttled / {print $NF}'
}

step4a() {
    rm -f logs/lab4a-*
    lab4_setup
    local i before after
    before=$(throttle_count)
    for i in 1 2; do
        say "앱 실행 $i (cold cache): cgroup lab14/app"
        launch_prep
        show bash tools/cg.sh exec app bin/applaunch
        bash tools/cg.sh exec app ./bin/applaunch | tee "logs/lab4a-run$i.out"
        echo "cpu.max=$(bash tools/cg.sh show app | sed -n 's/.*cpu.max: //p')" > "logs/lab4a-run$i.cg"
    done
    say "perf sched: thread별 on-CPU와 실행 대기"
    launch_prep
    record_sched lab4a-sched launch_ms bash tools/cg.sh exec app ./bin/applaunch
    sched_sum lab4a-sched '^(applaunch|init-[0-9]+|load-[0-9]+)$' lab4a-summary.txt
    after=$(throttle_count)
    {
        echo "nr_throttled_delta는 4a의 기준 실행 2회와 perf 실행 1회를 합친 증가량입니다."
        bash tools/cg.sh show app | grep throttled
        echo "nr_throttled_before=$before nr_throttled_after=$after nr_throttled_delta=$((after - before))"
    } | tee -a logs/lab4a-summary.txt
}

step4b() {
    rm -f logs/lab4b-* logs/lab4b.disk logs/lab4b.raw
    lab4_setup
    say "bpftrace: thread별 I/O 대기와 lock 대기"
    launch_prep
    snap logs/lab4b.disk
    show bpftrace bt/offwait.bt -c "'bash tools/cg.sh exec app bin/applaunch'"
    bt bt/offwait.bt -c "$(command -v bash) tools/cg.sh exec app ./bin/applaunch" > logs/lab4b-offwait.txt
    snap logs/lab4b.disk
    ./bin/emmcctl stat raw > logs/lab4b.raw
    grep '^launch_ms' logs/lab4b-offwait.txt
    python3 tools/w14sum.py offwait logs/lab4b-offwait.txt | tee logs/lab4b-summary.txt
    echo
    python3 tools/w14sum.py disk logs/lab4b.disk | tee -a logs/lab4b-summary.txt
    echo "그동안 장치가 받은 명령: $(grep -E '^host_(reads|writes|flushes|fua)=' logs/lab4b.raw | tr '\n' ' ')" | tee -a logs/lab4b-summary.txt
    echo "host_fua는 host_writes에 포함된 FUA 쓰기 수입니다." | tee -a logs/lab4b-summary.txt
}

step4c() {
    [ $# -gt 0 ] || {
        echo "usage: bash tools/lab.sh 4c <log|lock|cpu|read> [...]   예: 4c log, 4c log cpu"; exit 2
    }
    lab4_setup
    local args=() tag f i
    tag=$(
        IFS=-
        echo "$*"
    )
    for f in "$@"; do
        case $f in
            log) args+=(--log batch) ;;
            lock) args+=(--lock split) ;;
            read) args+=(--load parallel) ;;
            cpu) ;;
            *)
                echo "알 수 없는 원인: $f (log, lock, cpu, read)"; exit 2
                ;;
        esac
    done
    if [[ " $* " == *" cpu "* ]]; then
        restore_cpu="100000 100000"
        bash tools/cg.sh set app cpu.max "max 100000"
    fi
    rm -f "logs/lab4c-$tag-run"{1,2}.{out,cg}
    for i in 1 2; do
        say "고친 뒤 앱 실행 $i: $*"
        launch_prep
        show bash tools/cg.sh exec app bin/applaunch "${args[@]}"
        bash tools/cg.sh exec app ./bin/applaunch "${args[@]}" | tee "logs/lab4c-$tag-run$i.out"
        echo "cpu.max=$(bash tools/cg.sh show app | sed -n 's/.*cpu.max: //p')" > "logs/lab4c-$tag-run$i.cg"
    done
    bash tools/cg.sh set app cpu.max "100000 100000" > /dev/null
    restore_cpu=
    say "요약"
    python3 tools/w14sum.py launch logs/lab4a-run*.out logs/lab4c-*-run*.out | tee logs/lab4c-summary.txt
}

# ---------- 실습 5 ----------
lab5_dev() {
    lab3_dev
    rm -f "$MNT/ota.bin"
    if [ ! -f logs/lab5-alone.out ]; then
        say "frontui 혼자 (CPU 0, 8초)"
        show taskset -c 0 bin/frontui $MNT/thumbs.dat 8
        taskset -c 0 ./bin/frontui "$MNT/thumbs.dat" 8 | tee logs/lab5-alone.out
    fi
}
svc_start() {
    taskset -c 0 ./bin/svc "$1" "$2" "$MNT/svc.bin" &
    SVC=$!
    sleep 1
    kill -0 "$SVC" || {
        echo "svc $1 failed to start" >&2; return 1
    }
}

situation() {
    local s=$1 x dev
    x=$(echo "$s" | tr 'A-C' 'a-c')
    rm -f "logs/lab5$x-"*
    lab5_dev
    dev=$(btdev)
    say "상황 $s: svc $s와 frontui를 CPU 0에서 함께 실행, perf sched (8초)"
    show taskset -c 0 bin/svc $s 11 $MNT/svc.bin '&'
    svc_start "$s" 11
    local rc=0 name="lab5$x-sched"
    record_sched "$name" frames taskset -c 0 ./bin/frontui "$MNT/thumbs.dat" 8 || rc=$?
    wait "$SVC"
    if ((rc == 0)); then
        sched_sum "$name" '^(ui|cache|svc)$' "$name.txt" || rc=$?
        if ((rc == 0)); then
            mv "logs/$name.out" "logs/lab5$x-perf.out"
        fi
    fi
    if ((rc != 0)); then
        echo "perf 측정이 불완전합니다. 별도 실행인 bpftrace 측정은 계속합니다." >&2
    fi

    say "상황 $s: 같은 실행을 bpftrace로 (offwait: frontui의 thread, iotop: 장치)"
    svc_start "$s" 11
    show bpftrace bt/iotop.bt $dev 8 '&'
    bpftrace "$bt_dir/iotop.bt" "$dev" 8 > "logs/lab5$x-iotop.txt" &
    local trace_pid=$!
    show bpftrace bt/offwait.bt -c "'taskset -c 0 bin/frontui $MNT/thumbs.dat 8'"
    bt bt/offwait.bt -c "$(command -v taskset) -c 0 ./bin/frontui $MNT/thumbs.dat 8" > "logs/lab5$x-offwait.txt"
    wait "$trace_pid"
    wait "$SVC"
    grep '^frames' "logs/lab5$x-offwait.txt"
    python3 tools/w14sum.py offwait "logs/lab5$x-offwait.txt" | tee "logs/lab5$x-waits.txt"
    echo
    grep -E '^@(read|write)_(kib|bios|q2d_avg_ns|d2c_avg_us)' "logs/lab5$x-iotop.txt"
    if ((rc != 0)); then
        echo "실습 5$x 부분 완료. waits와 iotop은 저장했습니다. perf 결과는 재측정하세요." >&2
        return "$rc"
    fi
    say "요약"
    python3 tools/w14sum.py front logs/lab5-alone.out logs/lab5?-perf.out | tee "logs/lab5$x-summary.txt"
}

step5a() { situation A; }
step5b() { situation B; }
step5c() { situation C; }

stepdown() {
    bash tools/emmc.sh down
    bash tools/cg.sh clean
    rm -f /tmp/week14-svc.sock
}

case "$step" in
    0 | 1a | 1b | 2a | 2b | 3a | 3b | 3c | 3d | 4a | 4b | 4c | 5a | 5b | 5c | down) "step$step" "$@" ;;
    *)
        echo "알 수 없는 단계: $step"
        usage; exit 2
        ;;
esac
