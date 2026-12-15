#!/usr/bin/env bash
# params.sh: 과제의 모든 Level이 함께 쓰는 parameter. usage: source tools/params.sh
#   Level 1  측정 파일 크기, queue depth, 측정 시간
#   Level 2  hqsim 시간, 실제 emmcsim 측정 시간 (판정 기준은 l2_check.sh)
#   Level 3  cgroup memory.max, 앱 파일 크기, 다운로드 크기와 네트워크 속도, 앱이 파일을 다시 읽는 주기, 전원 차단 시험의 다운로드 크기
L1_FILE_MB=64
L1_QD=16
L1_SECS=5
L2_SIM_SECS=10
L2_LIVE_SECS=8
L3_MEM=80M
L3_APP_MB=48
L3_DL_MB=256
L3_NET_MBPS=32
L3_PERIOD_MS=200
L3_CUT_MB=24
export L1_FILE_MB L1_QD L1_SECS L2_SIM_SECS L2_LIVE_SECS L3_MEM L3_APP_MB L3_DL_MB L3_NET_MBPS L3_PERIOD_MS L3_CUT_MB
echo "parameter: L1 file ${L1_FILE_MB} MiB, QD ${L1_QD}, ${L1_SECS} s | L2 hqsim ${L2_SIM_SECS} s, emmcsim ${L2_LIVE_SECS} s | L3 memory.max ${L3_MEM}, app ${L3_APP_MB} MiB every ${L3_PERIOD_MS} ms, download ${L3_DL_MB} MiB + 1234 B at ${L3_NET_MBPS} MB/s, power-cut download ${L3_CUT_MB} MiB + 1234 B"
