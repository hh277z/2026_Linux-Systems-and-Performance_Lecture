#!/usr/bin/env bash
# cg.sh: a14 아래에 cgroup v2 group을 만들고 process를 넣는다. root로 실행한다.
# usage: cg.sh make <name>                  a14/<name>을 만든다 (memory, io, cpu controller 사용)
#        cg.sh set <name> <file> <value>    예: set tv memory.max 80M, set app cpu.max "20000 100000"
#        cg.sh exec <name> <command ...>    자기 자신을 group에 넣은 뒤 command로 바뀐다 (pid가 그대로다)
#        cg.sh mem <name>                   memory.current, memory.peak와 memory.stat의 file 관련 값 (byte, key=value)
#        cg.sh cpu <name>                   cpu.stat의 nr_periods, nr_throttled, throttled_usec
#        cg.sh clean                        a14 아래 group을 모두 지운다
set -eu
root=${CG_ROOT:-/sys/fs/cgroup}
top="$root/a14"

enable() {
    grep -qw memory "$root/cgroup.controllers" || {
        echo "cg.sh: no cgroup v2 memory controller (systemd=true in /etc/wsl.conf, then wsl --shutdown)"; exit 1
    }
    for c in memory io cpu; do echo "+$c" > "$root/cgroup.subtree_control" 2> /dev/null || true; done
    mkdir -p "$top"
    for c in memory io cpu; do echo "+$c" > "$top/cgroup.subtree_control" 2> /dev/null || true; done
}

case "${1:-}" in
    make)
        enable
        mkdir -p "$top/${2:?name}"
        ;;
    set)
        echo "${4:?value}" > "$top/${2:?name}/${3:?file}"
        echo "a14/$2 $3: $(tr '\n' ' ' < "$top/$2/$3")"
        ;;
    exec)
        g=${2:?name}; shift 2
        echo $$ > "$top/$g/cgroup.procs"
        exec "$@"
        ;;
    mem)
        g="$top/${2:?name}"
        current=$(cat "$g/memory.current")
        peak=$(cat "$g/memory.peak")
        stats=$(awk '$1 ~ /^(file|file_dirty|file_writeback|active_file|inactive_file|workingset_refault_file|workingset_activate_file)$/ {printf "%s=%s ", $1, $2}' "$g/memory.stat")
        echo "current=$current peak=$peak $stats"
        ;;
    cpu)
        awk '$1 ~ /^(nr_periods|nr_throttled|throttled_usec)$/ {printf "%s=%s ", $1, $2} END {print ""}' "$top/${2:?name}/cpu.stat"
        ;;
    clean)
        for g in "$top"/*/; do
            [ -d "$g" ] || continue
            for p in $(cat "$g/cgroup.procs" 2> /dev/null); do echo "$p" > "$root/cgroup.procs" 2> /dev/null || true; done
            rmdir "$g" 2> /dev/null || true
        done
        rmdir "$top" 2> /dev/null || true
        ;;
    *)
        sed -n '2,8p' "$0"; exit 2
        ;;
esac
