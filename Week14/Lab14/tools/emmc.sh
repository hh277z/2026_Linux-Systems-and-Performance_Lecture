#!/usr/bin/env bash
# emmc.sh: start, stop and power-cut the emmcsim device. Run as root.
#
#   emmc.sh up [key=value ...]       start emmcsim with conf/tv.conf (keys override it), attach /dev/nbd0
#   emmc.sh mkfs [mo=opts] [mkfs opts] ext4 on /dev/nbd0, mounted on /mnt/emmc with noatime[,opts]
#                                    e.g. mkfs mo=data=journal, mkfs -O fast_commit
#   emmc.sh image <file>             write a read-only image (SquashFS) to /dev/nbd0, mount it on /mnt/sq
#   emmc.sh sqfile <file>            copy a SquashFS image into /mnt/emmc, mount it on /mnt/sq via a loop device
#   emmc.sh fstrim                   tell the device which free blocks of /mnt/emmc are unused (TRIM)
#   emmc.sh down                     unmount, detach, stop emmcsim
#   emmc.sh powercut                 cut the power now: what is not on NAND is lost
#   emmc.sh restore                  start again from the NAND image, mount (ext4 replays its journal)
#   emmc.sh status
set -u
LAB=$(cd "$(dirname "$0")/.." && pwd)
SOCK=/tmp/emmcsim.sock
CTL=/tmp/emmcsim.ctl
PIDF=/tmp/emmcsim.pid
IMG=/tmp/emmcsim.img
KEYS=/tmp/emmcsim.keys
MOPT=/tmp/emmcsim.mountopt
SQ=/mnt/sq
DEV=/dev/nbd0
MNT=/mnt/emmc
export EMMC_CTL=$CTL

[ "$(id -u)" -eq 0 ] || {
    echo "emmc.sh: run as root (sudo)"; exit 1
}
show() { echo "\$ $*"; }

# 이전 실습에서 남은 PID가 다른 프로세스에 재할당됐는지 확인한다.
running() {
    local pid
    [[ -f $PIDF ]] || return 1
    pid=$(< "$PIDF")
    [[ $pid =~ ^[1-9][0-9]*$ && -r /proc/$pid/cmdline ]] || return 1
    [[ $(readlink "/proc/$pid/exe") == */nbdkit ]] \
        && grep -azFxq -- "$SOCK" "/proc/$pid/cmdline"
}

die() {
    echo "emmc.sh: $*" >&2; exit 1
}
has_device() {
    [[ -s /sys/block/nbd0/pid ]] && grep -qE '^[1-9]' /sys/block/nbd0/pid 2> /dev/null && return 0
    [[ $(cat /sys/block/nbd0/size 2> /dev/null) =~ ^[1-9] ]]
}
require_device() {
    running && has_device && [[ -S $CTL ]] || die "이 실습에서 연결한 $DEV 장치가 없습니다."
}

stop_nbdkit() {
    if running; then
        local pid
        pid=$(cat "$PIDF")
        kill "$pid" 2> /dev/null
        for _ in $(seq 50); do
            kill -0 "$pid" 2> /dev/null || break
            sleep 0.1
        done
        if running && [[ $(< "$PIDF") == "$pid" ]]; then
            kill -9 "$pid" 2> /dev/null
        fi
    fi
    rm -f "$PIDF" "$SOCK"
}

detach() {
    local loop source
    if ! running; then
        if has_device || mountpoint -q "$MNT" || mountpoint -q "$SQ"; then
            status >&2
            die "$DEV 또는 마운트 경로가 이미 사용 중입니다. 기존 연결을 확인하세요."
        fi
        return 0
    fi
    if mountpoint -q "$MNT" && [[ $(findmnt -nro SOURCE --target "$MNT") != "$DEV" ]]; then
        die "$MNT is not on $DEV"
    fi
    if mountpoint -q "$SQ"; then
        source=$(findmnt -nro SOURCE --target "$SQ")
        if [[ $source != "$DEV" && $(losetup -lnO BACK-FILE "$source" 2> /dev/null) != "$MNT/apps.sqfs" ]]; then
            die "$SQ is in use by another device"
        fi
        umount "$SQ" || die "$SQ 사용 중. 해당 경로를 사용하는 셸·앱을 닫고 bash tools/lab.sh down을 다시 실행하세요."
    fi
    for loop in $(losetup -j "$MNT/apps.sqfs" 2> /dev/null | cut -d: -f1); do
        losetup -d "$loop" || die "losetup -d $loop failed"
    done
    # loop 해제가 지연되면 ext4를 강제로 떼지 않고 실제 해제를 기다린다.
    for _ in $(seq 50); do
        [[ -z $(losetup -j "$MNT/apps.sqfs" 2> /dev/null) ]] && break
        sleep 0.1
    done
    if mountpoint -q "$MNT"; then
        umount "$MNT" || die "$MNT 사용 중. 해당 경로를 사용하는 셸·앱을 닫고 bash tools/lab.sh down을 다시 실행하세요."
    fi
    if has_device; then
        nbd-client -d "$DEV" > /dev/null || die "disconnect $DEV failed"
    fi
    # 분리가 확인될 때까지 nbdkit과 PID 파일을 보존해 재시도할 수 있게 한다.
    for _ in $(seq 150); do
        if ! has_device; then
            stop_nbdkit
            return 0
        fi
        sleep 0.1
    done
    status >&2
    die "disconnect $DEV timed out (15s). 마운트 사용자를 확인한 후 bash tools/lab.sh down을 다시 실행하세요."
}

start() { # start <key=value ...>
    modprobe nbd 2> /dev/null
    [ -b "$DEV" ] || {
        echo "emmc.sh: $DEV not found (sudo modprobe nbd)"; exit 1
    }
    detach
    rm -f "$CTL"
    show nbdkit -f -U $SOCK --threads 32 bin/emmcsim.so conf=conf/tv.conf "$@"
    nbdkit -f -U "$SOCK" --threads 32 "$LAB/bin/emmcsim.so" conf="$LAB/conf/tv.conf" ctl="$CTL" save="$IMG" "$@" \
        < /dev/null > /tmp/emmcsim.log 2>&1 &
    echo $! > "$PIDF"
    for _ in $(seq 100); do
        [ -S "$SOCK" ] && break
        sleep 0.05
    done
    if [[ ! -S $SOCK ]]; then
        tail -n 30 /tmp/emmcsim.log >&2
        stop_nbdkit
        die "nbdkit did not start"
    fi
    show nbd-client -unix "$SOCK" "$DEV" -b 4096
    local negotiation
    negotiation=$(mktemp /tmp/week14-nbd.XXXXXXXX) || die "mktemp failed"
    if ! nbd-client -unix "$SOCK" "$DEV" -b 4096 > "$negotiation" 2>&1; then
        cat "$negotiation" >&2
        rm -f "$negotiation"
        tail -n 30 /tmp/emmcsim.log >&2
        stop_nbdkit
        die "nbd-client failed. See /tmp/emmcsim.log"
    fi
    sed -e 's/^Warning: the oldstyle protocol is no longer supported\.$/NBD: newstyle (기본 export)/' \
        -e '/^This method now uses the newstyle protocol with a default export$/d' "$negotiation"
    rm -f "$negotiation"
    for _ in $(seq 100); do
        if [[ $(cat /sys/block/nbd0/size 2> /dev/null) =~ ^[1-9] && -S $CTL ]] && running; then
            return 0
        fi
        sleep 0.05
    done
    tail -n 30 /tmp/emmcsim.log >&2
    detach
    die "device or control socket did not become ready"
}

status() {
    running && echo "emmcsim running (pid $(cat "$PIDF"))" || echo "emmcsim not running"
    nbd-client -c "$DEV" > /dev/null 2>&1 && echo "$DEV attached" || echo "$DEV not attached"
    echo "$DEV sysfs: pid=$(cat /sys/block/nbd0/pid 2>/dev/null || echo -) sectors=$(cat /sys/block/nbd0/size 2>/dev/null || echo -)"
    local m
    for m in "$MNT" "$SQ"; do
        findmnt -n -M "$m" -o TARGET,SOURCE,FSTYPE || echo "$m not mounted"
    done
    losetup -j "$MNT/apps.sqfs" 2>/dev/null || true
}

case "${1:-}" in
    up)
        shift
        start "$@"
        printf '%s\n' "$@" > "$KEYS"
        rm -f "$IMG"
        ;;
    mkfs)
        require_device
        shift
        opt=noatime
        mk=()
        for a in "$@"; do
            case $a in
                discard) opt="$opt,discard" ;;
                mo=*) opt="$opt,${a#mo=}" ;;
                *) mk+=("$a") ;;
            esac
        done
        show mkfs.ext4 -q -F -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 "${mk[@]}" $DEV
        mkfs.ext4 -q -F -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 "${mk[@]}" "$DEV" || exit 1
        mkdir -p "$MNT"
        echo "$opt" > "$MOPT"
        show mount -o $opt $DEV $MNT
        mount -o "$opt" "$DEV" "$MNT" && chmod 1777 "$MNT"
        ;;
    image)
        require_device
        [ -f "${2:-}" ] || {
            echo "emmc.sh: image file not found: ${2:-}"; exit 1
        }
        show dd if=$2 of=$DEV bs=1M oflag=direct
        dd if="$2" of="$DEV" bs=1M oflag=direct status=none || exit 1
        mkdir -p "$SQ"
        show mount -t squashfs -o ro $DEV $SQ
        mount -t squashfs -o ro "$DEV" "$SQ"
        ;;
    sqfile)
        require_device
        [ -f "${2:-}" ] || {
            echo "emmc.sh: image file not found: ${2:-}"; exit 1
        }
        mountpoint -q "$MNT" || {
            echo "emmc.sh: $MNT is not mounted"; exit 1
        }
        show cp $2 $MNT/apps.sqfs
        cp "$2" "$MNT/apps.sqfs" || die "SquashFS copy failed"
        sync
        show losetup -f --show -r --direct-io=on --sector-size 4096 $MNT/apps.sqfs
        loop=$(losetup -f --show -r --direct-io=on --sector-size 4096 "$MNT/apps.sqfs") || exit 1
        mkdir -p "$SQ"
        show mount -t squashfs -o ro $loop $SQ
        mount -t squashfs -o ro "$loop" "$SQ"
        ;;
    fstrim)
        require_device
        mountpoint -q "$MNT" || {
            echo "emmc.sh: $MNT is not mounted"; exit 1
        }
        show fstrim -v $MNT
        fstrim -v "$MNT"
        ;;
    down)
        detach
        ;;
    powercut)
        running || {
            echo "emmc.sh: emmcsim is not running"; exit 1
        }
        show bin/emmcctl powercut
        reply=$("$LAB/bin/emmcctl" powercut) || die "powercut failed"
        echo "$reply"
        detach
        [[ $reply == "power cut: data on NAND saved to "* && -s $IMG ]] || die "invalid power-cut image"
        ;;
    restore)
        [ -f "$IMG" ] || {
            echo "emmc.sh: no image $IMG (run powercut first)"; exit 1
        }
        keys=()
        while IFS= read -r k; do [ -n "$k" ] && keys+=("$k"); done < "$KEYS"
        start "${keys[@]}" image="$IMG"
        mkdir -p "$MNT"
        opt=noatime
        [ -f "$MOPT" ] && opt=$(cat "$MOPT")
        show mount -o $opt $DEV $MNT
        mount -o "$opt" "$DEV" "$MNT" && chmod 1777 "$MNT"
        ;;
    status)
        status
        ;;
    *)
        sed -n '2,13p' "$0"
        exit 2
        ;;
esac
