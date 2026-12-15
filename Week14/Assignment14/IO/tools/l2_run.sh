#!/usr/bin/env bash
# l2_run.sh sim [fifo]               hqsim 모의 시간으로 ota, scan, mixed 3개 seed를 실행한다.
# l2_run.sh live <ota|scan> [fifo]   emmcsim(cmdq=0)과 실제 fio를 실행한다.
# fifo를 붙이면 hostq_fifo.c를 사용한다. 기본값은 hostq.c다.
source "$(dirname "$0")/common.sh"

run_sim() {
    local scenario seed rc text status=0
    local out="$L/sim-$policy"
    begin_log "$out"
    for scenario in ota scan mixed; do
        local seeds=(1)
        if [[ $scenario == mixed ]]; then seeds=(1 2 3); fi
        for seed in "${seeds[@]}"; do
            show "$sim" "$scenario" "$L2_SIM_SECS" "$seed"
            rc=0
            text=$(timeout 60 "$sim" "$scenario" "$L2_SIM_SECS" "$seed") || rc=$?
            # tr이나 tee의 종료 코드로 시뮬레이터의 실패를 가리지 않는다.
            echo "${text//$'\n'/ } seed=$seed exit=$rc" | tee -a "$out.txt"
            if ((rc != 0)); then status=1; fi
        done
    done
    return "$status"
}

run_live() {
    local scenario=$1 rc=0
    local out="$L/live-$scenario-$policy"
    begin_log "$out"
    export EMMCSIM_SO="$plugin"
    start_device cmdq=0
    dd if=/dev/urandom of=/dev/nbd0 bs=1M count=64 oflag=direct status=none
    bin/emmcctl reset > /dev/null
    show fio "conf/l2-$scenario.fio"
    timeout "$((L2_LIVE_SECS + 60))" fio "conf/l2-$scenario.fio" --output-format=json --output="$out.json" || rc=$?
    bin/emmcctl stat > "$out.stat"
    bin/emmcctl stat raw > "$out.raw"
    echo "fio_exit=$rc" >> "$out.meta"
    ((rc == 0)) || fail_run "fio failed ($rc) — $out.json"
    {
        python3 tools/fio2kv.py "$out.json"
        grep '^hq_' "$out.raw" | tr '\n' ' '
        printf '\npolicy=%s fio_exit=%s\n' "$policy" "$rc"
    } > "$out.txt"
    cat "$out.txt"
    grep '^queue' "$out.stat"
}

case ${1:-} in
    sim)
        prepare l2 user "$@"
        policy=${2:-mine}
        ;;
    live)
        [[ ${2:-} == ota || ${2:-} == scan ]] || fail_run "expected ota or scan"
        prepare l2 root "$@"
        policy=${3:-mine}
        ;;
    *)
        sed -n '2,4p' "$0"; exit 2
        ;;
esac
case $policy in
    mine)
        sim=bin/hqsim
        plugin=bin/emmcsim.so
        ;;
    fifo)
        sim=bin/hqsim_fifo
        plugin=bin/emmcsim_fifo.so
        ;;
    *) fail_run "unknown policy: $policy" ;;
esac
if [[ $1 == sim ]]; then run_sim; else run_live "$2"; fi
