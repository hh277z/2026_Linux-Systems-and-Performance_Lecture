#!/usr/bin/env bash
# emmc.sh: start, stop and power-cut the emmcsim device. Run as root.
#
#   emmc.sh up [key=value ...]       start emmcsim with conf/tv.conf (keys override it), attach /dev/nbd0
#   emmc.sh mkfs [mo=opts] [mkfs opts] ext4 on /dev/nbd0, mounted on /mnt/emmc with noatime[,opts]
#                                    e.g. mkfs mo=data=journal, mkfs -O fast_commit
#   emmc.sh fstrim                   tell the device which free blocks of /mnt/emmc are unused (TRIM)
#   emmc.sh down                     unmount, detach, stop emmcsim
#   emmc.sh powercut                 cut the power now: what is not on NAND is lost
#   emmc.sh restore                  start again from the NAND image, mount (ext4 replays its journal)
#   emmc.sh status
# EMMCSIM_SO=bin/emmcsim_fifo.so emmc.sh up ...   uses another build of the plugin (default bin/emmcsim.so)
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
SO=$(readlink -f "${EMMCSIM_SO:-$LAB/bin/emmcsim.so}")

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
        kill -9 "$pid" 2> /dev/null
    fi
    rm -f "$PIDF" "$SOCK"
}

detach() {
    local loop source
    if ! running; then
        if has_device || mountpoint -q "$MNT" || mountpoint -q "$SQ"; then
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
        umount "$SQ" 2> /dev/null || umount -l "$SQ" || die "umount $SQ failed"
    fi
    for loop in $(losetup -j "$MNT/apps.sqfs" 2> /dev/null | cut -d: -f1); do
        losetup -d "$loop" || die "losetup -d $loop failed"
    done
    if mountpoint -q "$MNT"; then
        umount "$MNT" 2> /dev/null || umount -l "$MNT" || die "umount $MNT failed"
    fi
    if has_device; then
        nbd-client -d "$DEV" > /dev/null || die "disconnect $DEV failed"
    fi
    stop_nbdkit
    for _ in $(seq 50); do
        has_device || return 0
        sleep 0.1
    done
    die "disconnect $DEV timed out"
}

start() { # start <key=value ...>
    modprobe nbd 2> /dev/null
    [ -b "$DEV" ] || {
        echo "emmc.sh: $DEV not found (sudo modprobe nbd)"; exit 1
    }
    detach
    rm -f "$CTL"
    show nbdkit -f -U $SOCK --threads 32 ${SO#$LAB/} conf=conf/tv.conf "$@"
    nbdkit -f -U "$SOCK" --threads 32 "$SO" conf="$LAB/conf/tv.conf" ctl="$CTL" save="$IMG" "$@" \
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
    if ! nbd-client -unix "$SOCK" "$DEV" -b 4096; then
        tail -n 30 /tmp/emmcsim.log >&2
        stop_nbdkit
        die "nbd-client failed. See /tmp/emmcsim.log"
    fi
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
        running && echo "emmcsim running (pid $(cat "$PIDF"))" || echo "emmcsim not running"
        nbd-client -c "$DEV" > /dev/null 2>&1 && echo "$DEV attached" || echo "$DEV not attached"
        mountpoint -q "$MNT" && echo "$MNT mounted" || echo "$MNT not mounted"
        ;;
    *)
        sed -n '2,13p' "$0"
        exit 2
        ;;
esac
