#!/usr/bin/env bash
# l3_run.sh <base|buffered|window|direct> [name]  같은 cgroup에서 앱 읽기와 다운로드를 실행한다.
# l3_run.sh cut <buffered|window|direct> [name]  짧은 다운로드가 성공하면 전원을 끊고 복구한다.
# .txt는 결과, .mem은 cgroup 표본, .app과 .dl은 프로그램의 원래 출력이다.
source "$(dirname "$0")/common.sh"
prepare l3 root "$@"
mount_dir=/mnt/emmc
image=$mount_dir/dl/ota.img
downloader=bin/dlsave
cg() { bash tools/cg.sh "$@"; }
mib() { awk -v n="$1" 'BEGIN {printf "%.3f",n/1048576}'; }

finish_level() {
    if [[ -n ${sampler_pid:-} ]]; then
        kill "$sampler_pid" 2> /dev/null || true
        wait "$sampler_pid" 2> /dev/null || true
    fi
    if [[ -n ${app_pid:-} ]]; then
        kill -TERM "$app_pid" 2> /dev/null || true
        wait "$app_pid" 2> /dev/null || true
    fi
    if [[ ${group_created:-0} == 1 ]]; then cg clean; fi
}

sample_memory() {
    while [[ -f $out.sampling ]]; do
        local snapshot
        snapshot=$(cg mem tv)
        printf '%s %s\n' "$(date +%s.%N)" "$snapshot"
        sleep 0.1
    done
}

summarize_memory() {
    local current peak ref0 ref1 dirty
    current=$(field "$before" current)
    peak=$(field "$after" peak)
    ref0=$(field "$before" workingset_refault_file)
    ref1=$(field "$after" workingset_refault_file)
    dirty=$(awk '{for(i=1;i<=NF;i++) if($i ~ /^file_dirty=/) {
            split($i,a,"="); if(a[2]+0>max) max=a[2]; n++
        }} END {if(!n) exit 1; print max+0}' "$out.mem")
    for v in "$current" "$peak" "$ref0" "$ref1" "$dirty"; do
        [[ $v =~ ^[0-9]+$ ]] || fail_run "missing cgroup counter"
    done
    ((peak >= current && ref1 >= ref0)) || fail_run "invalid cgroup counters"
    printf 'refault_pages=%s cache_growth_mib=%s dirty_max_mib=%s file_mib_before=%s file_mib_after=%s\n' \
        "$((ref1 - ref0))" "$(mib "$((peak - current))")" "$(mib "$dirty")" \
        "$(mib "$(field "$before" file)")" "$(mib "$(field "$after" file)")"
}

run_download() {
    # 새 cgroup의 memory.peak에는 워밍업도 포함된다.
    local bytes=$((L3_DL_MB * 1048576 + 1234)) before after i
    for ((i = 1; i <= L3_APP_MB / 2; i++)); do
        head -c 2M /dev/urandom > "$mount_dir/apps/lib$i.so"
    done
    sync
    echo 3 > /proc/sys/vm/drop_caches
    cg clean
    cg make tv
    group_created=1
    cg set tv memory.max "$L3_MEM"
    bash tools/cg.sh exec tv bin/appread "$mount_dir/apps" "$L3_PERIOD_MS" > "$out.app" &
    app_pid=$!
    sleep 3
    before=$(cg mem tv)
    bin/emmcctl reset > /dev/null

    touch "$out.sampling"
    sample_memory > "$out.mem" &
    sampler_pid=$!
    kill -USR1 "$app_pid"
    show bash tools/cg.sh exec tv "$downloader" "$image" "$bytes" "$mode" "$L3_NET_MBPS"
    cg exec tv "$downloader" "$image" "$bytes" "$mode" "$L3_NET_MBPS" > "$out.dl"
    kill -USR2 "$app_pid"
    after=$(cg mem tv)
    rm -f "$out.sampling"
    wait "$sampler_pid"
    sampler_pid=
    kill -TERM "$app_pid"
    wait "$app_pid"
    app_pid=
    bin/emmcctl stat > "$out.stat"
    bin/emmcctl stat raw > "$out.raw"
    {
        cat "$out.dl" "$out.app"
        summarize_memory
        echo "memory_before: $before"
        echo "memory_after:  $after"
    } > "$out.txt"
    # 이 별도의 바이트 비교는 메모리 측정이 끝난 뒤 수행한다.
    bin/dlsave check "$image" "$bytes" >> "$out.txt" || {
        cat "$out.txt"; return 1
    }
    cat "$out.txt"
}

run_cut() {
    local bytes=$((L3_CUT_MB * 1048576 + 1234)) check rc=0
    # 여기서 실패하면 powercut을 수행하지 않는다. 성공과 차단 사이에 sync를 넣지 않는다.
    bin/dlsave "$image" "$bytes" "$mode" "$L3_NET_MBPS" > "$out.dl"
    bash tools/emmc.sh powercut
    # common.sh의 EXIT 처리에서 장치 상태를 읽는다.
    # shellcheck disable=SC2034
    device_started=0
    bash tools/emmc.sh restore
    # shellcheck disable=SC2034
    device_started=1
    check=$(bin/dlsave check "$image" "$bytes") || rc=$?
    {
        cat "$out.dl"
        echo "after_powercut $check"
    } | tee "$out.txt"
    return "$rc"
}

case ${1:-} in
    cut)
        mode=${2:?mode}
        name=${3:-cut-$mode}
        ;;
    base)
        mode=buffered
        name=${2:-base}
        downloader=bin/dlsave_base
        ;;
    buffered | window | direct)
        mode=$1
        name=${2:-$mode}
        ;;
    *)
        sed -n '2,4p' "$0"; exit 2
        ;;
esac
[[ $name != commands ]] || fail_run "commands is reserved for the command log"
[[ $name =~ ^[a-zA-Z0-9_-]+$ ]] || fail_run "use letters, digits, - or _ for name"
case $mode in buffered | window | direct) ;; *) fail_run "invalid mode" ;; esac
out="$L/$name"
begin_log "$out"
start_device cmdq=1
bash tools/emmc.sh mkfs
mkdir -p "$mount_dir/apps" "$mount_dir/dl"
if [[ $1 == cut ]]; then
    run_cut
else
    run_download
fi
