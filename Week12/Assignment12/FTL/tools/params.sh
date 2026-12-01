#!/usr/bin/env bash
# params.sh: 과제의 모든 Level이 함께 쓰는 parameter. usage: source tools/params.sh
#   Level 1  OP, hot/cold 비율(쓰기의 몇 %가 공간의 몇 %에 몰리나), static WL 기준 erase 차이
#   Level 2  key 수(store 예산 = key 수 x 16 KB), hot key 비율, hot key로 가는 update 비율
#   Level 3  standby 길이, OTA 크기, EPG 다운로드 속도
L1_OP=10
L1_ZONE="zoned:90/10:10/90"; L1_ZNAME="90/10"
L1_GAP=16
L2_KEYS=8000
L2_HOT=20
L2_UPD=90
L3_STB=25
L3_OTA=96
L3_EPG=2
export L1_OP L1_ZONE L1_ZNAME L1_GAP L2_KEYS L2_HOT L2_UPD L3_STB L3_OTA L3_EPG
echo "parameter: L1 OP ${L1_OP}%, hot/cold $L1_ZNAME, wl_gap $L1_GAP | L2 key $L2_KEYS, hot key ${L2_HOT}%, hot update ${L2_UPD}% | L3 standby ${L3_STB} s, OTA ${L3_OTA} MB, EPG ${L3_EPG} MB/s"
