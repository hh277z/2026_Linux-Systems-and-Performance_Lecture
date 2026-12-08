#!/usr/bin/env bash
# Assignment 13 환경 점검 (Week 13 실습과 동일하다).
set -u
ok()   { printf 'OK    %s\n' "$*"; }
warn() { printf 'WARN  %s\n' "$*"; }

k=$(uname -r)
kv=$(echo "$k" | grep -oE '^[0-9]+\.[0-9]+')
[ "$(printf '%s\n6.6\n' "$kv" | sort -V | head -n 1)" = "6.6" ] && ok "kernel $k" \
    || warn "kernel $k: 6.6 이상이 필요하다 (Windows PowerShell에서 wsl --update 후 wsl --shutdown)"
if sudo modprobe nbd 2>/dev/null && [ -b /dev/nbd0 ]; then ok "nbd module, /dev/nbd0"
else warn "nbd module을 올릴 수 없다: wsl --update로 커널 6.6 이상을 받는다"; fi

for t in gcc make nbdkit nbd-client fio python3 mkfs.ext4 debugfs dumpe2fs filefrag mksquashfs; do
    command -v "$t" >/dev/null 2>&1 && ok "$t found" \
        || warn "$t missing (sudo apt install -y nbdkit nbdkit-plugin-dev nbd-client fio e2fsprogs squashfs-tools)"
done
[ -f /usr/include/nbdkit-plugin.h ] && ok "nbdkit-plugin-dev (nbdkit-plugin.h)" || warn "nbdkit-plugin.h missing (sudo apt install nbdkit-plugin-dev)"
v=$(nbdkit --version 2>/dev/null | awk '{print $2}')
[ -n "$v" ] && [ "$(printf '%s\n1.24\n' "$v" | sort -V | head -n 1)" = "1.24" ] && ok "nbdkit $v" || warn "nbdkit $v: 1.24 이상이 필요하다"

# fast_commit은 e2fsprogs 1.46부터 mkfs.ext4 -O fast_commit으로 만들 수 있다 (실습 1-2)
e=$(mkfs.ext4 -V 2>&1 | awk 'NR==1 {print $2}')
[ -n "$e" ] && [ "$(printf '%s\n1.46\n' "$e" | sort -V | head -n 1)" = "1.46" ] && ok "e2fsprogs $e (fast_commit)" \
    || warn "e2fsprogs $e: 1.46 이상이어야 실습 1-2의 fast_commit을 만들 수 있다"

# SquashFS: kernel이 읽고 (lz4, xz), mksquashfs가 만든다 (실습 3)
if grep -qw squashfs /proc/filesystems || sudo modprobe squashfs 2>/dev/null; then ok "kernel squashfs"
else warn "kernel이 squashfs를 읽지 못한다"; fi
for c in lz4 xz; do
    mksquashfs -help 2>&1 | grep -qw "$c" && ok "mksquashfs -comp $c" || warn "mksquashfs에 $c compressor가 없다 (squashfs-tools 4.4 이상)"
done

python3 -c 'import sys; sys.exit(sys.version_info < (3, 9))' 2>/dev/null && ok "python3 $(python3 -V | awk '{print $2}')" \
    || warn "python3 3.9 이상이 필요하다 (tools/mkapps.py)"
m=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
[ "$m" -ge 1536 ] && ok "MemAvailable ${m} MB" || warn "MemAvailable ${m} MB: 1.5 GB 이상이 좋다 (.wslconfig의 memory를 늘린다)"
n=$(nproc)
[ "$n" -ge 2 ] && ok "nproc=$n" || warn "nproc=$n: vCPU 2개 이상이 필요하다"
