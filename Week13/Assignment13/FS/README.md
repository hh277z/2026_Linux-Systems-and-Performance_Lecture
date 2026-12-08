# Assignment 13: 파일시스템 위의 durability와 읽기 전용 이미지

과제 문서(LG_Assignment13_Final_FS.docx)의 Level 1~3에서 수정할 파일은 세 개이다.

| Level | 파일 | 구현할 내용 |
| --- | --- | --- |
| 1 | src/apps/jlog.c | slot 저장소의 transaction을 write-ahead journal로 all-or-nothing으로 만든다 (commit, checkpoint, replay) |
| 2 | src/apps/savelib.c | 설정 저장(sl_save, sl_load)과 손실 window를 지키는 batched log(sl_log_*) |
| 3 | src/policy/imgpolicy.py | 앱 파일을 SquashFS 이미지 1~2개로 나누고 compressor와 block 크기를 정하는 plan() |

나머지 파일은 수정하지 않는다. 채점은 이 세 파일을 원래 tree에 넣어 수행한다.

## 준비
```
# Week 13 실습이 동작하는 WSL이면 된다
make
bash check_env.sh
source tools/params.sh                 # 과제 parameter 확인
```

## 자동 확인
```
bash tools/l1_check.sh     # Level 1, 약 2분 30초
bash tools/l2_check.sh     # Level 2, 약 3분
bash tools/l3_check.sh     # Level 3, 약 1분 (xz 이미지를 처음 만들 때 더 걸린다)
```
각 script는 마지막 줄에 `== Level N result: PASS` 또는 `FAIL`을 출력하며, 자세한 출력은 logs/l1, logs/l2, logs/l3에 남긴다.
세 Level은 서로의 코드를 사용하지 않으므로 어느 Level부터 시작해도 된다.

## 실험용 script
```
bash tools/l1_run.sh cost [transactions]    # commit 비용: flush+FUA, host WAF, NAND WAF, commit 시간
bash tools/l1_run.sh cut [cuts]             # 전원 차단 뒤 jtest check
bash tools/l2_run.sh cost                   # e2e, flush+FUA/s, append와 save 시간
bash tools/l2_run.sh cut [cuts]             # 전원 차단 뒤 savebench check
bash tools/l3_run.sh [policy.py] [name]     # 이미지를 만들고 launch trace를 cold cache에서 다시 읽기
python3 tools/mktrace.py /tmp/week13-apps /tmp/other.trace 7   # 다른 seed의 launch trace
```

## 디렉터리
```
a13/
├── Makefile, check_env.sh, conf/tv.conf, conf/launch.trace
├── src/emmcsim/     장치 모델 (Week 13 실습과 동일)
├── src/common/      crc32.h
├── src/apps/        jlog.h, jlog.c (Level 1), jtest.c (Level 1 검사)
│                    savelib.h, savelib.c (Level 2), savebench.c (Level 2 검사)
│                    replay.c (Level 3 trace 재생)
├── src/policy/      imgpolicy.py (Level 3)
└── tools/           emmc.sh, params.sh, l1~l3 run/check, l3_build.py, base_policy.py, mkapps.py, mktrace.py
```
