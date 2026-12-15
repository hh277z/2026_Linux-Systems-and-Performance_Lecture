# 14주차 과제 | io_uring, 호스트 I/O 스케줄링, 다운로드 저장

전체 명세와 제출물은 `../LG_Assignment14_Final_IO.docx`에서 확인한다. 이 문서의 모든 명령은 압축을 푼 뒤 **`IO/` 폴더 안**에서 실행한다.

## 1. 구현 범위

| Level | 수정할 파일 | 함께 읽을 명세 | 구현 목표 |
| --- | --- | --- | --- |
| 1 | `src/apps/uio.c` | `src/apps/uio.h` | 요청을 묶어서 제출한 뒤 태그로 완료를 연결한다. 짧은 전송, 쓰기와 동기화 연결, 등록 버퍼, SQPOLL과 스레드 풀 전환을 처리한다. |
| 2 | `src/emmcsim/hostq.c` | `src/emmcsim/hostq.h` | `cmdq=0`에서 다음 요청과 한 번에 처리할 크기를 결정한다. 읽기 대기, OTA 처리율과 최장 쓰기 대기를 함께 고려한다. |
| 3 | `src/apps/dlstore.c` | `src/apps/dlstore.h` | `DL_WINDOW`와 `DL_DIRECT`를 구현한다. 파일 길이, 저장 완료와 캐시를 거치지 않는 내용 검증을 보장한다. |

채점할 때는 위 세 파일을 제공된 소스에 넣어 빌드한다. 헤더, 기준 구현, 측정 도구와 스크립트는 그대로 둔다. 비교 실험용 소스는 따로 보관하고 마지막에 최종 구현을 복원한다.

**초기 코드도 빌드된다.** `uio`는 동기 방식(`mode=skeleton`), `hostq`는 요청 전체를 처리하는 FIFO, `dlstore`는 모든 모드에서 버퍼드 쓰기로 시작한다. 처음에는 `short_read`와 일부 성능 검사가 실패할 수 있다. Level 3의 `DL_DIRECT`는 Level 1 API를 사용한다. Level 1에서 `cmdq=0`을 측정할 때는 당시 Level 2 정책도 함께 적는다.

## 2. 준비

14주차 실습 패키지와 도구가 설치된 WSL2 Ubuntu(x86-64, 커널 6.6 이상, vCPU 2개)를 사용한다. Linux 홈에 압축을 풀고 실습 폴더에서 `bash tools/lab.sh down`으로 기존 실습을 종료한다. 그 뒤 **과제의 `IO/` 폴더**로 이동한다.

```bash
ls Makefile tools/params.sh
sudo apt update
sudo apt install -y liburing-dev
make
bash check_env.sh
source tools/params.sh
```

- `dev`, `live`와 Level 3은 실험별로 eMMC 모델을 새로 연결하고 **`/dev/nbd0`을 덮어쓴다**. 과제 전용 장치인지 확인한 뒤 한 번에 한 실험만 실행한다.
- 각 실행 스크립트가 빌드하고 필요할 때 sudo를 요청한다. `l2_run.sh sim`은 일반 사용자 권한으로 `hqsim` 두 개만 빌드해 실행할 수 있다.
- `test disabled`와 `l1_check.sh`는 가능하면 커널 전체의 `kernel.io_uring_disabled` 값을 잠시 2로 설정한 뒤 복원한다. `cold`와 Level 3의 일반 실험은 준비 과정에서 시스템 캐시를 비운다. 수업 전용 환경에서 실행한다.

## 3. 실행 예시

지시서 5~7장의 전체 실험을 진행하기 전 아래 명령으로 각 경로를 확인한다.

### Level 1

```bash
bash tools/l1_run.sh test
bash tools/l1_run.sh test threads
bash tools/l1_run.sh test disabled
bash tools/l1_run.sh cache psync 1
bash tools/l1_run.sh cache uio 16
bash tools/l1_run.sh cache uio 16 write
bash tools/l1_run.sh cold uio 16
bash tools/l1_run.sh dev fio 16
bash tools/l1_run.sh dev uio 16
bash tools/l1_run.sh dev uio 16 cmdq=0
```

엔진은 `psync`(QD 1), `uio`, `uio-threads`, `uio-fixed`, `uio-sqpoll`, `fio` 중에서 고른다. `fio`는 fio의 io_uring 엔진을 사용한다. `cache`는 파일을 먼저 읽어 두며 `cold`는 시작 직전에 한 번 캐시를 비운다. `dev`는 ext4 파일을 O_DIRECT로 읽는다.

`logs/l1/`의 `.txt`에서 `mode`, `errors`, `syscalls_per_io`와 `lat_p99_us`를 확인한다. `.bt`에는 계측 원본이 있다. io_uring 이벤트는 시스템 전체에서 세므로 동시에 다른 I/O 시험을 돌리지 않는다. `uiobench`의 지연 통계는 먼저 완료한 최대 2²²건을 사용한다.

### Level 2

```bash
bash tools/l2_run.sh sim fifo
bash tools/l2_run.sh sim
bash tools/l2_run.sh live ota fifo
bash tools/l2_run.sh live ota
bash tools/l2_run.sh live scan fifo
bash tools/l2_run.sh live scan
```

`fifo`는 제공된 기준 정책, 생략하면 `hostq.c`의 현재 정책이다. `sim`은 ota와 scan을 각각 한 번, mixed를 seed 1~3으로 실행한다. `live`는 `conf/l2-ota.fio` 또는 `conf/l2-scan.fio`를 읽어 8초 동안 장치에 I/O를 보낸다.

- `logs/l2/sim-mine.txt`의 `read_qwait_p99_us`는 요청별 대기 합의 p99, `write_part_wait_max_us`는 쓰기 조각 하나의 최장 대기다. 종료 후 남은 요청을 처리할 때 완료한 바이트는 처리율에서 제외한다.
- `logs/l2/live-ota-mine.txt`의 `job=front`에서 `clat_p99_us`가 채점에 쓰인다. `lat_p99_us`는 제출 시간을 포함한 전체 지연이다. `job=ota`의 `mbps`는 MB/s다. live scan의 최장 쓰기 대기는 `hq_write_wait_max_us`를 사용한다.

### Level 3

```bash
bash tools/l3_run.sh base
bash tools/l3_run.sh window
bash tools/l3_run.sh direct
bash tools/l3_run.sh cut buffered
bash tools/l3_run.sh cut window
bash tools/l3_run.sh cut direct
```

`base`는 제공된 `dlstore_base.c`로 빌드한 `dlsave_base`를 쓴다. `buffered`, `window`, `direct`와 모든 `cut` 실험은 과제 파일인 `dlstore.c`를 쓴다. `cut`은 24 MiB + 1,234 B를 저장한 프로그램이 성공적으로 종료되면 모델의 전원을 차단하고 복구한 파일을 검증한다.

마지막 인수는 결과 파일 이름이다. 예를 들어 4 MiB 윈도를 **소스에 적용한 뒤** `bash tools/l3_run.sh window window-4m`을 실행한다. 이름은 매개변수를 바꾸지 않는다. 영문자, 숫자, 하이픈과 밑줄만 사용하고 `commands`는 피한다.

| 확인할 항목 | `logs/l3/`에서 찾을 값 |
| --- | --- |
| 앱 읽기 | `.app`의 `base_pass_ms`는 처음 두 번을 제외한 준비 구간의 중앙값이다. `pass_p99_ms`는 다운로드 중 온전히 측정한 순회의 p99다. |
| 메모리 | `cache_growth_mib`는 새 cgroup의 `memory.peak`에서 다운로드 직전 `memory.current`를 뺀 값이다. 워밍업과 파일 이외 메모리도 포함된다. `refault_pages`는 그룹 전체의 `workingset_refault_file` 증가량이다. |
| 쓰기 | `.mem`은 약 100 ms 간격의 표본이다. `dirty_max_mib`는 관측한 `file_dirty`의 최댓값이다. `.dl`에서 `lag_max_ms`, `finish_ms`, `cpu_ms`와 `mbps`를 확인한다. |
| 무결성 | `.txt`에서 `rc=0`, `check=ok`와 정확한 바이트 수를 확인한다. 복구 결과는 `after_powercut` 줄에 있다. |

## 4. 자동 검사와 제출 근거

```bash
set -o pipefail
bash tools/l1_check.sh 2>&1 | tee logs/l1-check.txt
bash tools/l2_check.sh 2>&1 | tee logs/l2-check.txt
bash tools/l3_check.sh 2>&1 | tee logs/l3-check.txt
```

최종 줄의 `PASS`와 `FAIL`을 확인한다. 실패 시 종료 상태도 0이 아니다. `SKIP`은 해당 조건을 시험하지 못했다는 뜻이다. 실패한 하위 명령은 각 Level의 `check-*.log`에서 확인한다. 측정 전에 예측을 남기고 조건별로 반복한다. `commands.log`와 `.meta`에는 시각, 커널과 명령이 남는다. 같은 이름으로 다시 측정하면 이전 결과를 `logs/history/`로 옮긴다. 보고서의 각 측정 행에 원본 로그 경로와 소스 버전을 기록한다.

## 5. 지시서 8장의 분석 자료

`traces/case1`부터 `case3`까지는 Linux 6.18, vCPU 2개, loop0 환경에서 수집했다. 앞단 fio의 목표는 초당 100회이며 달성한 IOPS는 `app.txt`에 있다.

- `qdc.txt`에서 4 KiB 읽기 행마다 `D−Q`, `C−D`, `C−Q`를 먼저 구한다. 각각의 분포에서 p50과 p99를 계산하고 표본 수와 백분위수 계산 방법을 적는다.
- `app.txt`는 slat, clat, lat 평균과 clat 백분위수를 제공한다. `iostat.txt`의 r_await는 ms, `qdc.txt`의 시각은 µs다.
- `case3/sched.txt`의 `throttled_time`은 cgroup v1의 ns 단위 값이다. 이 자료와 실습 환경의 cgroup v2 `throttled_usec`를 구분한다.
