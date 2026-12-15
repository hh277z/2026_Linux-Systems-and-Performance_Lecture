#!/usr/bin/env bash
# run/check에서 공통으로 쓰는 준비, 로그 보존, 종료 처리.
set -euo pipefail
export LC_ALL=C
export EMMC_CTL=/tmp/emmcsim.ctl

fail_run() {
    printf 'ERROR  %s\n' "$*" >&2; exit 1
}
show() {
    printf '$'
    printf ' %q' "$@"
    printf '\n'
}

# prepare <l1|l2|l3> <root|user> [script arguments ...]
prepare() {
    local level=$1 privilege=$2 script
    shift 2
    script=$(readlink -f "$0")
    cd "$(dirname "$script")/.."
    # 소스 변경 후 재실행해도 이전 바이너리를 쓰지 않는다.
    if [[ $privilege == user && $level == l2 ]]; then
        make -s bin/hqsim bin/hqsim_fifo
    else
        make -s
    fi
    if [[ $privilege == root && $EUID != 0 ]]; then
        exec sudo bash "$script" "$@"
    fi
    source tools/params.sh > /dev/null
    L=logs/$level
    mkdir -p "$L"
    run_id="$(date +%Y%m%d-%H%M%S)-$$"
    {
        printf '%s  kernel=%s  ' "$(date -Iseconds)" "$(uname -r)"
        show bash "tools/${script##*/}" "$@"
    } >> "$L/commands.log"
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
}

# 최신 결과는 같은 경로에 둔다. 덮어쓸 파일은 한 실행 단위로 묶어 보관한다.
begin_log() {
    local prefix=$1 old
    local history="logs/history/$run_id/${L##*/}"
    for old in "$prefix".*; do
        [[ -f $old ]] || continue
        mkdir -p "$history"
        mv -- "$old" "$history/"
    done
    tail -n 1 "$L/commands.log" > "$prefix.meta"
}

start_device() {
    bash tools/emmc.sh up "$@"
    device_started=1
}

# 각 Level은 필요할 때만 정리 작업을 추가한다.
finish_level() { :; }
cleanup() {
    local status=$?
    trap - EXIT INT TERM
    set +e
    finish_level || status=1
    if [[ ${device_started:-0} == 1 ]]; then
        bash tools/emmc.sh down > /dev/null || status=1
    fi
    if [[ $EUID == 0 && -n ${SUDO_UID:-} ]]; then
        chown -R "$SUDO_UID:$SUDO_GID" logs || status=1
    fi
    exit "$status"
}

# check에서만 사용한다. 실패한 프로세스의 과거 결과를 채점하지 않는다.
fails=0
ok() { echo "OK    $*"; }
fail() {
    echo "FAIL  $*"
    fails=$((fails + 1))
}
measure() {
    local log=$1 run=$2
    shift 2
    if ! bash "tools/$run.sh" "$@" > "$L/$log.log" 2>&1; then
        fail "$run $* 실행 실패 ($L/$log.log)"
        tail -n 5 "$L/$log.log"
        return 1
    fi
}
field() {
    awk -v key="$2" '{
        for (i=1; i<=NF; ++i) {
            split($i, p, "=")
            if (p[1]==key) { print p[2]; exit }
        }
    }' <<< "$1"
}
value() { [[ -f $1 ]] && field "$(< "$1")" "$2"; }
# 측정값이 누락되거나 숫자가 아니면 0으로 간주하지 않는다.
compare() {
    [[ $1 =~ ^[0-9]+([.][0-9]+)?$ && $3 =~ ^[0-9]+([.][0-9]+)?$ ]] || return 1
    awk -v a="$1" -v op="$2" -v b="$3" -v scale="${4:-1}" 'BEGIN {
        limit=b*scale
        if (op=="<=") exit !(a<=limit)
        if (op==">=") exit !(a>=limit)
        exit !(a>limit)
    }'
}
result() {
    if ((fails)); then
        echo "== Level $1 result: FAIL ($fails)"
        exit 1
    fi
    echo "== Level $1 result: PASS"
}
