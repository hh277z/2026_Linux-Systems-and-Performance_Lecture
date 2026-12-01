# Assignment 12: FTL과 그 위의 저장 방식

과제 문서(LG_Assignment12_Final_FTL_KO.docx)의 Level 1~3에서 고칠 파일은 셋이다.

| Level | 파일 | 할 일 |
| --- | --- | --- |
| 1 | src/emmcsim/gc.c | GC victim 선택(greedy, cost-benefit), victim 정리(valid unit 복사, erase), wear leveling |
| 2 | src/apps/cachestore.c | log-structured cache store의 정책: 어느 segment에 쓸지, 어느 segment를 compaction할지, compaction 방법 |
| 3 | src/apps/maintpolicy.c | TV의 storage 관리 정책: 언제 fstrim하고, 언제 OTA를 받고, 언제 eMMC를 쉬게 둘지 |

나머지 파일은 고치지 않는다. 채점은 이 세 파일을 원래 tree에 넣어서 한다.

## 준비
```
# Week 12 실습이 돌아가는 WSL이면 된다
make
bash check_env.sh
source tools/params.sh                 # 과제 parameter 확인
```

## 자동 확인
```
bash tools/l1_check.sh     # Level 1, 몇 분
bash tools/l2_check.sh     # Level 2, 몇 분
bash tools/l3_check.sh     # Level 3, 약 4분
```
각 script는 마지막 줄에 `== Level N result: PASS` 또는 `FAIL`을 찍고, 자세한 출력은 logs/l1, logs/l2, logs/l3에 남긴다.
Level 2와 3의 script는 장치를 `gc_builtin=1`로 띄워 emmcsim 안의 greedy GC를 쓴다. 그래서 gc.c를 아직 쓰지 않았어도 Level 2와 3을 먼저 할 수 있다.

## 실험용 script
```
bash tools/l1_run.sh <name> <passes> <fio random_distribution> [emmcsim key=value ...]
bash tools/l2_run.sh <cachebench|cachebench_inplace> <discard|nodiscard> [name]
bash tools/l3_run.sh [name] [cycles] [active_s]
python3 tools/plot.py blocks logs/l1/<name>-blocks.csv out.png
```

## 디렉터리
```
a12/
├── Makefile, check_env.sh, conf/tv.conf
├── src/emmcsim/     장치 모델. gc.c가 Level 1
├── src/apps/        ftlcheck.c (Level 1 검사), cachestore*.c와 cachebench.c (Level 2),
│                    maintpolicy.*와 tvmaintd.c, uiburst.c, epgwriter.c, otawriter.c (Level 3)
└── tools/           emmc.sh, params.sh, l1~l3 run/check, tvday.sh, tvsum.py, plot.py, fiosum.py
```
