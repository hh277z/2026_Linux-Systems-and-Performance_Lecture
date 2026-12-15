#!/usr/bin/env bash
# cg.sh: lab14 아래에 cgroup v2 group을 만들고 process를 넣는다. root로 실행한다.
# usage: cg.sh make <name>                  lab14/<name>을 만든다 (cpu, cpuset, io controller 사용)
#        cg.sh set <name> <file> <value>    예: set app cpu.max "100000 100000", set bg io.max "43:0 wbps=4194304"
#        cg.sh exec <name> <command ...>    자기 자신을 group에 넣은 뒤 command로 바뀐다 (pid가 그대로다)
#        cg.sh show <name>
#        cg.sh clean                        lab14 아래 group을 모두 지운다
set -eu
root=${CG_ROOT:-/sys/fs/cgroup}
lab="$root/lab14"

enable() {
    grep -qw cpu "$root/cgroup.controllers" || {
        echo "cg.sh: no cgroup v2 cpu controller (systemd=true in /etc/wsl.conf, then wsl --shutdown)"; exit 1
    }
    for c in cpu cpuset io; do echo "+$c" > "$root/cgroup.subtree_control" 2> /dev/null || true; done
    mkdir -p "$lab"
    for c in cpu cpuset io; do echo "+$c" > "$lab/cgroup.subtree_control" 2> /dev/null || true; done
}

case "${1:-}" in
    make)
        enable
        mkdir -p "$lab/${2:?name}"
        ;;
    set)
        echo "${4:?value}" > "$lab/${2:?name}/${3:?file}" # KEY cpu.max, cpuset.cpus, io.max 등
        echo "lab14/$2 $3: $(tr '\n' ' ' < "$lab/$2/$3")"
        ;;
    exec)
        g=${2:?name}; shift 2
        echo $$ > "$lab/$g/cgroup.procs" # KEY 이 shell이 group에 들어간다
        exec "$@"
        ;;
    show)
        g="$lab/${2:?name}"
        for f in cpu.max cpuset.cpus io.max; do [ -f "$g/$f" ] && echo "lab14/$2 $f: $(tr '\n' ' ' < "$g/$f")"; done
        [ -f "$g/cpu.stat" ] && grep -E 'nr_throttled|throttled_usec' "$g/cpu.stat" | sed "s|^|lab14/$2 cpu.stat |"
        ;;
    clean)
        for g in "$lab"/*/; do
            [ -d "$g" ] || continue
            for p in $(cat "$g/cgroup.procs" 2> /dev/null); do echo "$p" > "$root/cgroup.procs" 2> /dev/null || true; done
            rmdir "$g" 2> /dev/null || true
        done
        rmdir "$lab" 2> /dev/null || true
        ;;
    *)
        sed -n '2,7p' "$0"; exit 2
        ;;
esac
