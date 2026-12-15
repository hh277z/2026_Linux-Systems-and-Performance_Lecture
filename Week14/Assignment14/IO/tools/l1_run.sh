#!/usr/bin/env bash
# l1_run.sh test [uring|threads|disabled]   uio.h의 동작 확인
# l1_run.sh cache <engine> [qd] [read|write]   미리 읽어 둔 파일
# l1_run.sh cold <engine> [qd]                캐시를 한 번 비운 직후 읽기
# l1_run.sh dev <engine> [qd] [cmdq=0|cmdq=1] ext4 위에서 O_DIRECT 읽기
# engine은 uio, uio-threads, uio-fixed, uio-sqpoll, psync, fio 중 하나다.
source "$(dirname "$0")/common.sh"
prepare l1 root "$@"

sysctl_path=/proc/sys/kernel/io_uring_disabled
finish_level() {
    if [[ -n ${saved_uring:-} ]]; then
        echo "$saved_uring" > "$sysctl_path" || return 1
    fi
    if [[ -n ${test_dir:-} ]]; then
        # timeout 때 uiotest의 작은 tmpfs가 남을 수 있다.
        if mountpoint -q "$test_dir/small"; then umount "$test_dir/small" || return 1; fi
        rm -rf -- "$test_dir"
    fi
}

run_tests() {
    local how=$1 rc=0 args=()
    local out="$L/test-$how"
    case "$how" in
        uring) ;;
        threads) args=(threads) ;;
        disabled)
            [[ -e $sysctl_path ]] || fail_run "kernel.io_uring_disabled not available"
            saved_uring=$(< "$sysctl_path")
            echo 2 > "$sysctl_path"
            [[ $(< "$sysctl_path") == 2 ]] || fail_run "io_uring disable failed"
            ;;
        *) fail_run "test mode: uring, threads, disabled" ;;
    esac
    begin_log "$out"
    test_dir=$(mktemp -d "$L/testdir-XXXXXX")
    show bin/uiotest "$test_dir" "${args[@]}"
    timeout 120 bin/uiotest "$test_dir" "${args[@]}" | tee "$out.txt" || rc=$?
    echo "exit=$rc" >> "$out.txt"
    return "$rc"
}

# @syscalls는 필수다. 실행이 실패한 경우와 실제로 이벤트가 0회인 경우를 구분한다.
counter() { awk -v k="@$2:" '$1==k {print $2; exit}' "$1"; }
bench() {
    local out=$1 file=$2 direct=$3 rw=$4 comm=uiobench cmd line
    local ios syscalls iowq enters per_io
    begin_log "$out"
    if [[ $engine == fio ]]; then
        comm=fio
        cmd="$(command -v fio) --name=r --filename=$file --ioengine=io_uring --iodepth=$qd"
        cmd+=" --rw=rand$rw --bs=4k --direct=$direct --invalidate=0 --time_based --runtime=$L1_SECS"
        cmd+=" --clat_percentiles=1 --lat_percentiles=1 --output-format=json --output=$out.json"
    else
        cmd="bin/uiobench $file $engine $qd $L1_SECS 4 $direct $rw"
    fi
    show bpftrace bt/uiocount.bt "$comm" -c "$cmd"
    bpftrace bt/uiocount.bt "$comm" -c "$cmd" > "$out.bt" 2>&1 || fail_run "bpftrace failed ($out.bt)"
    if [[ $engine == fio ]]; then
        line=$(python3 tools/fio2kv.py "$out.json" r)
        line="engine=fio mode=uring qd=$qd direct=$direct ${line#job=r }"
    else
        line=$(grep '^engine=' "$out.bt") || fail_run "uiobench result missing ($out.bt)"
    fi
    ios=$(field "$line" ios)
    syscalls=$(counter "$out.bt" syscalls)
    enters=$(counter "$out.bt" io_uring_enter)
    iowq=$(counter "$out.bt" iowq)
    compare "$ios" '>' 0 && compare "$syscalls" '>' 0 || fail_run "missing I/O or syscall counts ($out.bt)"
    per_io=$(awk -v s="$syscalls" -v n="$ios" 'BEGIN {printf "%.6f",s/n}')
    echo "$line syscalls=$syscalls io_uring_enter=${enters:-0} iowq=${iowq:-0} syscalls_per_io=$per_io" | tee "$out.txt"
    [[ $(field "$line" errors) == 0 ]] || fail_run "I/O errors ($out.txt)"
}

kind=${1:-}
case $kind in
    test)
        run_tests "${2:-uring}"; exit 0
        ;;
    cache | cold | dev) ;;
    *)
        sed -n '2,6p' "$0"; exit 2
        ;;
esac
engine=${2:?engine}
qd=${3:-$L1_QD}
case $engine in uio | uio-threads | uio-fixed | uio-sqpoll | psync | fio) ;; *) fail_run "unknown engine" ;; esac
[[ $qd =~ ^[1-9][0-9]*$ && $qd -le 256 ]] || fail_run "qd: 1..256"
[[ $engine != psync || $qd == 1 ]] || fail_run "psync uses QD 1"
out="$L/$kind-$engine-qd$qd"

if [[ $kind == dev ]]; then
    cmdq=${4:-cmdq=1}
    case $cmdq in cmdq=0) out+=-cmdq0 ;; cmdq=1) ;; *) fail_run "use cmdq=0 or cmdq=1" ;; esac
    start_device "$cmdq"
    bash tools/emmc.sh mkfs
    dd if=/dev/urandom of=/mnt/emmc/app.dat bs=1M count="$L1_FILE_MB" oflag=direct status=none
    bin/emmcctl reset > /dev/null
    bench "$out" /mnt/emmc/app.dat 1 read
    bin/emmcctl stat > "$out.stat"
    bin/emmcctl stat raw > "$out.raw"
else
    rw=${4:-read}
    [[ $rw == read || ($kind == cache && $rw == write) ]] || fail_run "invalid direction"
    if [[ $rw == write ]]; then out+=-w; fi
    file=bin/l1-cache.dat
    size=$((L1_FILE_MB << 20))
    if [[ ! -f $file || $(stat -c %s "$file") != "$size" ]]; then head -c "$size" /dev/urandom > "$file"; fi
    if [[ $kind == cold ]]; then
        sync
        echo 3 > /proc/sys/vm/drop_caches
    else
        cat "$file" > /dev/null
    fi
    bench "$out" "$file" 0 "$rw"
fi
