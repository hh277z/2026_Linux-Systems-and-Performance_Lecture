#!/usr/bin/env bash
# params.sh: 과제의 모든 Level이 함께 쓰는 parameter. usage: source tools/params.sh
#   Level 1  journal 크기, 전원 차단 횟수, 비용 측정의 transaction 수
#   Level 2  log record 크기와 속도, 손실 허용 window(bytes, ms), settings 저장 주기, 실행 시간, 전원 차단 횟수
#   Level 3  이미지 크기 예산(MiB), launch trace
L1_JOURNAL_KB=1024
L1_CUTS=30
L1_TX=300
L2_REC=128
L2_RATE=500
L2_WIN_KB=64
L2_WIN_MS=1000
L2_SET_MS=5000
L2_SECS=20
L2_CUTS=20
L3_BUDGET_MB=31
L3_TRACE=conf/launch.trace
export L1_JOURNAL_KB L1_CUTS L1_TX L2_REC L2_RATE L2_WIN_KB L2_WIN_MS L2_SET_MS L2_SECS L2_CUTS L3_BUDGET_MB L3_TRACE
echo "parameter: L1 journal ${L1_JOURNAL_KB} KiB, cuts $L1_CUTS | L2 record ${L2_REC} B x ${L2_RATE}/s, window ${L2_WIN_KB} KiB / ${L2_WIN_MS} ms, settings every ${L2_SET_MS} ms | L3 image budget ${L3_BUDGET_MB} MiB, trace $L3_TRACE"
