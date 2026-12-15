# 14주차 실습 | I/O 성능 분석

하나의 읽기 요청을 앱, Linux 블록 계층, eMMC 모델에서 각각 관찰한다. `Lab14_instructions.docx`의 노란색 명령을 순서대로 실행하고 마지막 세 쪽의 기록지에 값을 옮긴다. 회색 상자는 소스 일부 또는 이미 만든 로그를 다시 보는 명령이다.

각 실습의 확인 질문은 3개씩 총 15개다. 직접 측정한 값을 근거로 답한 뒤 `Lab14_answers.docx`의 예시와 비교한다. 환경에 따라 수치는 달라질 수 있다.

## 1. 실행 환경

WSL2 Ubuntu에서 압축을 푼 뒤 `Makefile`과 `tools/lab.sh`가 있는 폴더에서 시작한다. x86-64, 커널 6.6 이상, 사용 가능한 CPU 0과 1을 기준으로 한다. 1주차의 perf와 5주차의 bpftrace가 필요하다.

**실습은 `/dev/nbd0`에 데이터를 쓰고 파일 시스템을 새로 만든다.** 실습 전용 장치인지 확인한다. 과제도 같은 장치와 `/mnt/emmc`, `/tmp/emmcsim.*`를 사용하므로 두 묶음은 한 번에 하나만 실행한다. 일부 실습은 시스템의 페이지 캐시를 비운다.

```bash
sudo apt update
sudo apt install -y build-essential python3 nbdkit nbdkit-plugin-dev nbd-client \
    fio e2fsprogs squashfs-tools util-linux sysstat
sudo modprobe nbd && lsblk /dev/nbd0
bash check_env.sh
make
bash tools/lab.sh
```

`WARN`이 나오면 지시서의 환경 준비 표를 확인한다. 특히 fio의 io_uring 엔진 설치와 실제 4 KiB 읽기 성공 여부를 따로 확인한다. 실습은 일반 사용자로 시작한다. `lab.sh`가 먼저 빌드하고 필요할 때 sudo를 요청한다.

## 2. 측정 순서

명령을 한 줄씩 실행한다. 다음 단계가 앞 단계의 로그를 비교에 사용하므로 같은 폴더에서 계속 진행한다.

```bash
bash tools/lab.sh 0        # 장치 설정과 커널 설정
bash tools/lab.sh 1a       # cmdq와 queue depth별 4 KiB 무작위 읽기
bash tools/lab.sh 1b       # QD 1, 16의 블록 지연과 CPU 사용
bash tools/lab.sh 2a       # page cache에 올린 256 MiB 파일
bash tools/lab.sh 2b       # /dev/nbd0에 O_DIRECT로 읽기

bash tools/lab.sh 3a       # ioprobe 단독과 otad 동시 실행
bash tools/lab.sh 3b       # 장치와 프로세스별 I/O, 스케줄링
bash tools/lab.sh 3c       # 기본값은 4 MiB/s, 한 번에 512 KiB
bash tools/lab.sh 3c 1     # 1 MiB/s, 512 KiB
bash tools/lab.sh 3c max 64
bash tools/lab.sh 3c 4 64
bash tools/lab.sh 3d       # otad는 512 KiB 유지, max_sectors_kb는 64

bash tools/lab.sh 4a       # 앱 시작 두 번과 perf 측정 한 번
bash tools/lab.sh 4b       # bpftrace, diskstats와 모델 카운터
bash tools/lab.sh 4c log
bash tools/lab.sh 4c lock
bash tools/lab.sh 4c cpu
bash tools/lab.sh 4c read
bash tools/lab.sh 4c log cpu
bash tools/lab.sh 4c log cpu lock
bash tools/lab.sh 4c log cpu lock read

bash tools/lab.sh 5a
bash tools/lab.sh 5b
bash tools/lab.sh 5c
bash tools/lab.sh down     # 장치 분리와 lab14 cgroup 정리
```

실습 1과 2는 단계마다 장치를 새로 시작한다. 3과 5는 `cmdq=0`의 장치와 `thumbs.dat`가 준비돼 있으면 재사용한다. 4는 마운트한 SquashFS를 재사용하고 앱 시작 전마다 로그와 캐시를 초기화한다. 3d의 요청 크기 한도와 4c의 CPU 한도는 해당 측정 후 복원한다.

## 3. 기록지에 옮길 값

`logs/` 아래에서 찾는다. 같은 조건을 다시 실행하면 해당 조건의 결과가 갱신된다. 이전 실험과 비교할 때는 로그를 별도 폴더에 복사해 둔다.

| 실습 | 주요 파일 | 읽는 방법 |
| --- | --- | --- |
| 0 | `lab0.txt` | 스케줄러, 요청 크기 한도, 쓰기 캐시와 FUA를 확인한다. |
| 1 | `lab1a-summary.txt`, `lab1b-qd16-biolat.txt`, `lab1b-qd16.raw`, `lab1b-qd16-perf.txt` | fio의 평균과 p99는 완료 지연인 clat이다. `cmd_wait_us`는 읽기 한 건당 모델 앞 대기다. `read_lat_mean_us`는 명령이 시작된 뒤 걸린 시간이다. |
| 2 | `lab2a-summary.txt`, `lab2b-summary.txt`, `lab2-pc-total.raw` | perf의 비용은 같은 실행의 I/O 수로 나눈다. bpftrace는 별도 실행이다. io_uring 이벤트는 시스템 전체에서 세므로 다른 작업을 중지한다. |
| 3 | `lab3a-summary.txt`, `lab3b-{iostat,iotop,summary}.txt`, `lab3c-summary.txt`, `lab3d-summary.txt` | 읽기 지연은 µs, `otad_MiBps`는 MiB/s다. `lab3d-64K-iotop.txt`에서 3b와 Q2D, D2C를 비교한다. |
| 4 | `lab4a-summary.txt`, `lab4b-summary.txt`, `lab4b.raw`, `lab4c-summary.txt` | `nr_throttled_delta`는 4a 세 번의 실행 전후 차이다. `io_by_syscall`의 괄호는 D 상태로 기다린 횟수다. 4c의 두 번 평균을 4a의 첫 두 번 평균과 비교한다. |
| 5 | `lab5-alone.out`, `lab5c-summary.txt`, `lab5a-{sched,waits,iotop}.txt` | `missed_pct`는 측정한 프레임 중 마감을 넘긴 비율이다. 각 상황은 마지막 perf 실행을 요약한다. bpftrace는 별도 실행이다. 각 상황의 스레드와 장치 기록은 a, b, c를 바꿔 찾는다. |

Q2D는 bio가 블록 계층에 들어온 때부터 요청을 발행할 때까지, D2C는 발행부터 완료까지다. `bt/biolat.bt`와 `bt/iotop.bt`는 시작 섹터로 이벤트를 연결한다. 병합·분할·동일 섹터 접근 때문에 표본이 빠지거나 잘못 연결될 수 있다.

## 4. WSL2에서 측정이 중단되었을 때

- **실행 위치**  `perf record`는 `/tmp`의 전용 디렉터리에서 기록·분석한 뒤 원본과 결과를 `logs/`로 복사한다. `perf stat`은 텍스트 통계를 직접 남긴다.
- **LZ4 점검**  `check_env.sh`가 4a와 같은 LZ4 압축과 128 KiB 블록으로 시험 이미지를 생성한다. 실패하면 함께 표시된 오류를 확인한다. 커널의 SquashFS 지원과 실제 마운트는 생성 시험과 별개다.
- **스케줄링 기록**  3b·4a·5에서 `perf record`로 모든 CPU의 `sched_switch`, `sched_wakeup`, `sched_wakeup_new`만 기록하고 `perf sched timehist --state`로 분석한다. 실행 시간은 연속된 스케줄 전환 시각으로 구한다. CPU 사용 시간 갱신 이벤트까지 수집하면 불필요하게 큰 파일이 생길 수 있다.
- **perf 메시지**  `/proc/schedstat`을 열지 못해도 기록과 요약표가 모두 완성되면 이 실습의 분석을 진행할 수 있다. `out of order events recorded`는 일부 이벤트의 기록 순서가 뒤바뀌었다는 경고다. 정밀 비교가 필요하면 해당 조건을 반복 측정한다. 원문은 `logs/*.err`에 남는다.
- **Bad address**  `bash check_env.sh`의 record/report와 sched 이벤트 기록/timehist 두 검사를 확인한다. 실패하면 `df -h /tmp .`, `perf --version`, `uname -r`과 `logs/*.err`를 확인한다. 1b는 한 QD의 perf 실패 후에도 다음 QD를 측정한다. 5a~5c는 perf 실패 시에도 별도 bpftrace 측정을 진행하고 실패 상태를 반환한다. 부분 결과는 전체 기록을 대신할 수 없다.
- **재실행**  이전에 perf 기록만 실패했다면 1b, 3b, 4a, 5a, 5b, 5c를 다시 실행한다. 4a는 기준값을 갱신하므로 4c와 비교할 때는 이전 로그를 별도로 보관하거나 같은 환경에서 4c도 다시 실행한다.
- **출력 해석**  2a와 2b의 `clat_mean_us`는 완료 지연, `lat_mean_us`는 제출을 포함한 전체 지연이다. 4b의 `unclassified`는 추적 대상 시스템 호출과 연결하지 못한 D 대기다. 4c에서 `saved_ms`와 `saved_pct`는 4a 첫 두 번 평균 대비 단축 시간과 단축률이다. 음수는 더 느려졌다는 뜻이다.
- **장치 정리**  `/mnt/sq`와 `/mnt/emmc`에서 열린 셸과 파일을 닫은 뒤 `bash tools/lab.sh down`을 실행한다. 분리가 지연되면 `sudo bash tools/emmc.sh status`로 장치와 loop 마운트를 확인한다. 현재 실습의 소유가 확인되지 않은 연결은 자동으로 해제하지 않는다.

## 5. 소스와 문제 확인

- `tools/lab.sh`에서 단계와 같은 이름의 함수(예를 들어 `step3b`)를 따라간다. `tools/w14sum.py`는 로그를 표로 변환한다. `src/apps/`에는 앱, `src/emmcsim/`에는 장치 모델, `bt/`에는 계측 코드가 있다.
- `cmdq=1`이면 여러 명령이 die와 bus를 나눠 쓸 수 있다. `cmdq=0`이면 번호표 순서대로 한 명령씩 처리한다. `conf/tv.conf`가 기본 설정이다.
- 4b와 5a~5c에서 `bt/offwait.bt`는 `sched_process_exec`에서 bpftrace가 실행한 `applaunch` 또는 `frontui`의 커널 TGID를 기록한다. `sched_switch`와 `sched_wakeup`도 커널 TID로 연결한다. WSL2에서 보이는 PID와 커널 PID는 다를 수 있다.
- `get_ns_current_pid_tgid, retcode: -22`가 반복되는 이전 버전을 사용 중이면 `bt/offwait.bt`를 교체하고 `bash tools/lab.sh 4b`를 다시 실행한다. `logs/lab4b-summary.txt`에 `applaunch`와 `init-0` 등의 스레드별 행이 있는지 확인한다. 실습 5에서도 같은 경고가 났다면 해당 단계를 다시 측정한다.
- `nbd-client` 연결에 실패하면 `sudo bash tools/emmc.sh status`, `lsblk /dev/nbd0`, `sudo tail -n 30 /tmp/emmcsim.log`로 현재 연결과 직전 오류를 확인한다. 다른 작업의 장치를 분리하지 않는다.
- `.data`는 perf 원본이다. 실험 중단 후에는 `bash tools/lab.sh down`으로 정리하고 필요한 로그를 보존한다. `/tmp/week14-app`과 `/tmp/week14-app.sqfs`는 다음 실행에서도 사용할 수 있다.
