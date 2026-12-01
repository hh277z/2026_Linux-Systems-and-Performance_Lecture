# Week 12 실습: FTL의 GC, 매핑 cache, TRIM을 직접 재기

11주차의 eMMC 모델 emmcsim에 GC를 하는 FTL을 넣었다. 4 KB 단위 page mapping, 4 MB block, free block pool, foreground GC와 idle GC, DFTL의 CMT가 들어 있다. 이 장치를 /dev/nbd0로 붙여 OP와 TRIM이 WAF를 얼마나 바꾸는지, CMT가 작을 때 read가 얼마나 느려지는지, GC가 OTA 중의 앱 실행 read를 얼마나 기다리게 하는지 잰다. 자세한 절차와 확인 질문은 `Lab12_instructions.docx`에 있다.

I/O는 VFS, ext4, blk-mq, nbd driver까지 실제 Linux를 지난다. 장치만 모델이다.

## 준비
```
# WSL 안 (11주차 준비가 끝났다면 blktrace만 더 설치한다)
sudo modprobe nbd && ls /dev/nbd0
sudo apt install -y nbdkit nbdkit-plugin-dev nbd-client fio blktrace python3-matplotlib
bash check_env.sh        # WARN이 있으면 Lab 문서의 표를 보고 조치한다
make                     # bin/emmcsim.so, bin/emmcctl, bin/otawriter
```
실습 폴더는 `~/course-labs/week12_lab`에 두고 사용한다.

## 실습 명령은 tools/lab.sh 하나로
```
bash tools/lab.sh                  # 단계 목록
bash tools/lab.sh 0                # 준비: FTL 설정과 stat 읽기
bash tools/lab.sh 1a | 1b          # 실습 1: OP와 TRIM이 WAF를 바꾸는 정도
bash tools/lab.sh 2a | 2b          # 실습 2: DFTL의 CMT 크기와 read latency
bash tools/lab.sh 3a | 3b | 3c     # 실습 3: OTA 중의 GC와 앱 실행 read, blktrace
bash tools/lab.sh down             # 장치 내리기
```
모든 단계가 시작할 때 sudo 암호를 한 번 묻는다(nbd-client, mount, fstrim, blktrace). 각 단계는 emmcsim을 새로 띄운다.

## 실습 구성
| 실습 | 내용 | 쓰는 도구 |
| --- | --- | --- |
| 1 | OP 7, 15, 28, 50%에서 random overwrite의 WAF와 victim의 valid 비율, ext4에서 파일을 지운 뒤 fstrim의 효과 (강의 7, 23, 28, 29, 68쪽) | fio, fstrim, emmcctl stat |
| 2 | CMT 512, 128, 32 KB에서 uniform과 zipf random read의 CMT hit rate와 장치 안 read 시간 (강의 14~19쪽) | fio, emmcctl stat |
| 3 | 오래 쓴 eMMC에서 OTA를 쓸 때 foreground GC가 앱 실행 read와 OTA를 얼마나 늦추는지, fstrim과 쉬는 시간이 무엇을 바꾸는지 (강의 31, 46, 47, 62~64쪽) | otawriter, fio, blktrace, btt, emmcctl |

## 프로그램과 도구
```
sudo bash tools/emmc.sh up [key=value ...]   # emmcsim 시작, /dev/nbd0 연결 (conf/tv.conf의 값을 덮어쓴다)
sudo bash tools/emmc.sh mkfs [discard] | fstrim | down | status
./bin/emmcctl stat [raw] | reset | health | blocks | trace [clear] | conf | timing <time_scale>
./bin/otawriter -f FILE -s size_mb [-c chunk_kb] [-r mb_per_s] [-y sync_every_mb] [-d]
python3 tools/wafsum.py op|trim|cmt ...      # 실습 1, 2의 표
python3 tools/blkq.py logs/lab3-b-blkparse.txt   # read와 write의 Q2D, D2C
python3 tools/fiosum.py logs/*.json
python3 tools/plot.py timeline logs/lab3-b-trace.csv out.png | blocks logs/lab0-blocks.csv out.png
```

## emmcsim 설정 (conf/tv.conf)
| key | 기본값 | 근거 |
| --- | --- | --- |
| dies, planes, page_kb | 2, 2, 16 | 11주차 강의 45쪽 |
| pages_per_block | 64 | 64 page x 16 KB x 2 die x 2 plane = 4 MB block (강의 6쪽의 4 MB block) |
| t_r_us, t_prog_us, t_bers_us | 60, 1000, 3000 | 11주차 강의 32, 42, 44, 45쪽 |
| host_mbps, nand_mbps, buffer_kb | 400, 1600, 16 | 11주차 강의 25, 30, 42쪽 |
| size | 512M | data를 RAM에 두므로 강의의 32 GB보다 작게. block 128개 |
| op_pct | 7 | spare block / 노출 block (강의 29쪽의 7%) |
| gc_low, gc_high | 2, 8 | free block이 gc_low 이하면 host write 안에서 GC (강의 31쪽). 쉬는 동안 gc_high까지 채운다 |
| bg_idle_ms | 0 | 요청이 이만큼 없으면 background GC를 시작한다. 0이면 하지 않는다 |
| gc_policy | greedy | greedy 또는 cb(cost-benefit) (강의 27쪽) |
| wl, wl_gap | 0, 50 | wear leveling (강의 30쪽) |
| cmt_kb | 0 | 0이면 page map 전체가 SRAM에, 0보다 크면 이 크기의 CMT를 쓰는 DFTL (강의 14~19쪽) |
| time_scale | 1 | 모든 장치 시간에 곱하는 배수. 0이면 시간 없이 개수만 센다 (긴 WAF 측정용) |

## 주의
- time_scale=0이면 장치 시간이 0이다. WAF, GC, CMT counter만 의미가 있고 latency는 보지 않는다.
- 장치 시간은 모델이지만 fio가 보는 시간에는 nbd 경로와 kernel이 더한 시간이 들어 있다. `emmcctl stat`의 "latency inside the device"가 장치만의 시간이다.
- 실습 출력은 logs/에 남는다.

## 검증 상태
- emmcsim의 FTL과 timing은 sandbox(x86_64, vCPU 2)에서 fio의 nbd engine으로, ext4가 필요한 부분은 같은 sandbox에서 nbdfuse와 loop device로 확인했다.
- tools/lab.sh의 모든 단계는 같은 sandbox 안의 QEMU VM(Ubuntu kernel 6.8, kernel nbd, ext4, blktrace)에서 실행해 확인했다. VM은 CPU를 흉내 내므로 fio가 본 시간은 매우 길다. 장치 안의 시간과 counter만 그대로 쓸 수 있다. WSL2(6.6)에서는 nbd 경로 비용이 다르다.
