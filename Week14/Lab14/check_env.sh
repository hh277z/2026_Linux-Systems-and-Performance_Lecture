#!/usr/bin/env bash
# Week 14 실습 환경 점검.
set -u
export LC_ALL=C
ok() { printf 'OK    %s\n' "$*"; }
warn() { printf 'WARN  %s\n' "$*"; }
ver_ge() { [ -n "$1" ] && [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | head -n 1)" = "$2" ]; }

k=$(uname -r)
ver_ge "$(echo "$k" | grep -oE '^[0-9]+\.[0-9]+')" 6.6 && ok "kernel $k" \
    || warn "kernel $k: 6.6 이상이 필요하다 (Windows PowerShell에서 wsl --update 후 wsl --shutdown)"
if [ -b /dev/nbd0 ] || { sudo modprobe nbd 2> /dev/null && [ -b /dev/nbd0 ]; }; then
    ok "nbd module, /dev/nbd0"
else warn "nbd module을 올릴 수 없다: wsl --update로 커널 6.6 이상을 받는다"; fi

for t in gcc make dd timeout findmnt nbdkit nbd-client fio python3 mkfs.ext4 mksquashfs losetup lsblk taskset iostat; do
    command -v "$t" > /dev/null 2>&1 && ok "$t found" \
        || warn "$t missing (sudo apt install -y build-essential python3 nbdkit nbdkit-plugin-dev nbd-client fio e2fsprogs squashfs-tools util-linux sysstat)"
done
[ -f /usr/include/nbdkit-plugin.h ] && ok "nbdkit-plugin-dev (nbdkit-plugin.h)" || warn "nbdkit-plugin.h missing (sudo apt install nbdkit-plugin-dev)"
ver_ge "$(nbdkit --version 2> /dev/null | awk '{print $2}')" 1.24 && ok "nbdkit $(nbdkit --version | awk '{print $2}')" || warn "nbdkit 1.24 이상이 필요하다"

# 실습 1, 2: fio의 io_uring engine, kernel의 io_uring
fio --enghelp=io_uring > /dev/null 2>&1 && ok "fio $(fio --version) io_uring engine" || warn "fio에 io_uring engine이 없다 (fio 3.13 이상)"
fio --enghelp=libaio > /dev/null 2>&1 && ok "fio libaio engine" || warn "fio에 libaio engine이 없다 (Ubuntu의 fio package에는 포함되어 있다)"
# 설정값만으로는 실제 ring 생성 가능 여부를 알 수 없다.
if command -v fio > /dev/null; then
    probe_file=$(mktemp)
    if dd if=/dev/zero of="$probe_file" bs=4096 count=1 status=none \
        && sudo fio --name=probe --filename="$probe_file" --rw=read --ioengine=io_uring \
            --bs=4k --size=4k --iodepth=1 --readonly > /dev/null 2>&1; then
        ok "fio io_uring 4 KiB read"
    else
        warn "fio io_uring 4 KiB read failed. io_uring_setup 권한과 fio engine 확인"
    fi
    rm -f "$probe_file"
fi
d=$(cat /proc/sys/kernel/io_uring_disabled 2> /dev/null || echo 0)
[ "$d" = 0 ] && ok "sysctl 확인 (kernel.io_uring_disabled=0)" || warn "kernel.io_uring_disabled=$d: sudo sysctl kernel.io_uring_disabled=0"

# perf와 SquashFS 시험 파일은 실습 파일과 분리한다.
check_dir=$(mktemp -d /tmp/week14-check.XXXXXXXX) || exit 1
trap 'rm -rf -- "$check_dir"' EXIT
[ -d /sys/kernel/tracing/events/block ] || sudo mount -t tracefs tracefs /sys/kernel/tracing 2> /dev/null
sudo perf stat -e raw_syscalls:sys_enter,task-clock,context-switches -o "$check_dir/stat" -- true > /dev/null 2>&1 \
    && ok "perf stat (raw_syscalls tracepoint, task-clock)" || warn "perf stat 실패 (tracefs, Week 1 tools/perf.sh)"
# 사용자가 소유한 임시 디렉터리에 일반 사용자 권한으로 텍스트를 기록한다.
# shellcheck disable=SC2024
if sudo perf record -a -e cpu-clock -F 999 -o "$check_dir/cpu.data" -- sleep 0.3 2> "$check_dir/cpu.err" \
    && sudo perf report --stdio --sort comm -i "$check_dir/cpu.data" > "$check_dir/cpu.txt" 2>> "$check_dir/cpu.err" \
    && grep -Eq '^[[:space:]]*[0-9.]+%' "$check_dir/cpu.txt"; then
    ok "perf record/report (/tmp)"
else
    warn "perf record/report 실패. /tmp 여유 공간 및 Week 1 perf를 확인하세요."
    tail -n 5 "$check_dir/cpu.err"
fi
# 실습 3~5에서 timehist에 사용하는 이벤트만 같은 방식으로 시험한다.
sched_events=sched:sched_switch,sched:sched_wakeup,sched:sched_wakeup_new
# shellcheck disable=SC2024
if sudo perf record -a -R -c 1 -e "$sched_events" -o "$check_dir/sched.data" -- sleep 0.3 2> "$check_dir/sched.err" \
    && sudo perf sched timehist -i "$check_dir/sched.data" --state > "$check_dir/sched.txt" 2>> "$check_dir/sched.err" \
    && grep -Eq '^[[:space:]]*[0-9]+\.[0-9]+ +\[' "$check_dir/sched.txt"; then
    ok "perf record (sched events) / perf sched timehist --state (/tmp)"
else
    warn "perf sched 기록 또는 분석 실패. tracefs와 perf 버전을 확인하세요."
    tail -n 5 "$check_dir/sched.err"
fi

# bpftrace (Week 5에서 설치)와 이번 주에 쓰는 probe
v=$(bpftrace --version 2> /dev/null | awk '{print $2}' | tr -d v)
ver_ge "$v" 0.20 && ok "bpftrace $v" || warn "bpftrace $v: 0.20 이상이 필요하다 (Week 5의 tools/install_bpftrace.sh)"
for p in block:block_rq_issue block:block_rq_complete block:block_bio_queue sched:sched_switch sched:sched_wakeup sched:sched_process_exec \
    io_uring:io_uring_submit_req io_uring:io_uring_complete io_uring:io_uring_queue_async_work \
    syscalls:sys_enter_io_uring_enter syscalls:sys_enter_io_pgetevents syscalls:sys_enter_pread64 syscalls:sys_enter_io_submit syscalls:sys_enter_io_getevents raw_syscalls:sys_exit; do
    sudo bpftrace -l "tracepoint:$p" 2> /dev/null | grep -q . && ok "tracepoint $p" || warn "tracepoint $p not found"
done
sudo bpftrace -l 'uprobe:/lib/x86_64-linux-gnu/libc.so.6:pthread_mutex_lock' 2> /dev/null | grep -q pthread_mutex_lock \
    && ok "uprobe on libc pthread_mutex_lock" || warn "libc uprobe not found (/lib/x86_64-linux-gnu/libc.so.6)"

# 실습 3, 4: cgroup v2의 cpu, cpuset, io controller
c=$(cat /sys/fs/cgroup/cgroup.controllers 2> /dev/null)
for x in cpu cpuset io; do
    echo " $c " | grep -q " $x " && ok "cgroup v2 $x controller" \
        || warn "cgroup v2 $x controller 없음 (/etc/wsl.conf의 [boot] systemd=true 후 wsl --shutdown)"
done

# 실습 4: SquashFS 이미지를 loop device(direct I/O)로 mount
if grep -qw squashfs /proc/filesystems || sudo modprobe squashfs 2> /dev/null; then
    ok "kernel squashfs"
else warn "kernel이 squashfs를 읽지 못한다"; fi
# 버전에 따라 -help에 압축기 목록이 없다. 4a와 같은 설정으로 직접 생성한다.
if command -v mksquashfs > /dev/null; then
    if {
        mkdir "$check_dir/source" &&
        printf 'Week 14 SquashFS test\n' > "$check_dir/source/sample.txt" &&
        mksquashfs "$check_dir/source" "$check_dir/test.sqfs" -comp lz4 -b 128K \
            -noappend -no-progress -quiet -processors 1 &&
        [[ -s $check_dir/test.sqfs ]]
    } > "$check_dir/lz4.log" 2>&1; then
        ok "mksquashfs -comp lz4 (시험 이미지 생성, 블록 128 KiB)"
    else
        warn "LZ4 시험 이미지 생성 실패. 아래 오류와 /tmp 여유 공간을 확인하세요."
        tail -n 5 "$check_dir/lz4.log"
    fi
fi
losetup --help 2>&1 | grep -q -- --direct-io && ok "losetup --direct-io" || warn "losetup이 --direct-io를 지원하지 않는다 (util-linux 2.30 이상)"

m=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
[ "$m" -ge 1536 ] && ok "MemAvailable ${m} MiB" || warn "MemAvailable ${m} MiB: 1.5 GiB 이상이 좋다 (.wslconfig의 memory를 늘린다)"
n=$(nproc)
[ "$n" -ge 2 ] && ok "nproc=$n" || warn "nproc=$n: 실습 4, 5는 CPU 0과 1을 사용한다. vCPU 2개 이상이 필요하다"

# taskset과 cpuset은 사용 가능한 CPU 번호에 의존한다.
if taskset -c 0 true && taskset -c 1 true; then
    ok "CPU 0, 1 사용 가능"
else warn "CPU 0, 1에서 실행할 수 없음. cpuset과 WSL vCPU 설정 확인"; fi
