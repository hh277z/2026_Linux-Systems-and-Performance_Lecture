#!/usr/bin/env bash
# Assignment 14 환경 점검. Week 14 실습이 동작하는 WSL에 liburing-dev만 더 필요하다.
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

for t in gcc make dd timeout findmnt nbdkit nbd-client fio python3 mkfs.ext4 bpftrace; do
    command -v "$t" > /dev/null 2>&1 && ok "$t found" \
        || warn "$t missing (sudo apt install -y build-essential python3 nbdkit nbdkit-plugin-dev nbd-client fio e2fsprogs liburing-dev)"
done
[ -f /usr/include/nbdkit-plugin.h ] && ok "nbdkit-plugin-dev (nbdkit-plugin.h)" || warn "nbdkit-plugin.h missing (sudo apt install nbdkit-plugin-dev)"

# Level 1: liburing, io_uring, io_uring_disabled
if [ -f /usr/include/liburing.h ]; then
    ok "liburing-dev $(dpkg-query -W -f '${Version}' liburing-dev 2> /dev/null)"
else warn "liburing.h missing (sudo apt install -y liburing-dev)"; fi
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
d=$(cat /proc/sys/kernel/io_uring_disabled 2> /dev/null)
[ "${d:-0}" = 0 ] && ok "sysctl 확인 (kernel.io_uring_disabled=${d:-none})" || warn "kernel.io_uring_disabled=$d: sudo sysctl kernel.io_uring_disabled=0"
[ -n "$d" ] && ok "kernel.io_uring_disabled exists (l1_check의 fallback 시험에 쓴다)" || warn "kernel.io_uring_disabled가 없다: fallback 시험은 SKIP된다"
fio --enghelp=io_uring > /dev/null 2>&1 && ok "fio $(fio --version) io_uring engine" || warn "fio에 io_uring engine이 없다"
fio --enghelp=libaio > /dev/null 2>&1 && ok "fio libaio engine" || warn "fio에 libaio engine이 없다"
[ -d /sys/kernel/tracing/events/io_uring ] || sudo mount -t tracefs tracefs /sys/kernel/tracing 2> /dev/null
for p in raw_syscalls:sys_enter syscalls:sys_enter_io_uring_enter syscalls:sys_enter_pread64 \
    io_uring:io_uring_submit_req io_uring:io_uring_queue_async_work; do
    sudo bpftrace -l "tracepoint:$p" 2> /dev/null | grep -q . && ok "tracepoint $p" || warn "tracepoint $p not found"
done

# Level 3: cgroup v2 memory controller, memory.peak, sync_file_range와 O_DIRECT를 쓰는 ext4
c=$(cat /sys/fs/cgroup/cgroup.controllers 2> /dev/null)
echo " $c " | grep -q " memory " && ok "cgroup v2 memory controller" \
    || warn "cgroup v2 memory controller 없음 (/etc/wsl.conf의 [boot] systemd=true 후 wsl --shutdown)"
[ -f /sys/fs/cgroup/init.scope/memory.peak ] || [ -n "$(ls /sys/fs/cgroup/*/memory.peak 2> /dev/null | head -n 1)" ] \
    && ok "memory.peak" || warn "memory.peak가 없다 (kernel 5.19 이상)"

m=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
[ "$m" -ge 1536 ] && ok "MemAvailable ${m} MiB" || warn "MemAvailable ${m} MiB: 1.5 GiB 이상이 좋다 (.wslconfig의 memory를 늘린다)"
n=$(nproc)
[ "$n" -ge 2 ] && ok "nproc=$n" || warn "nproc=$n: vCPU 2개 이상이 필요하다"
