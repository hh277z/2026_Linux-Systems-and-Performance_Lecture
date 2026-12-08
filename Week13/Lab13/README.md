# Week 13 실습: ext4의 fsync 비용, 전원 차단과 저장 방식, SquashFS의 read amplification

12주차와 동일한 eMMC 모델 emmcsim을 /dev/nbd0로 붙이고, 그 위에 ext4와 SquashFS를 올린다. 앱이 fsync를 부르는 주기에 따라 장치에 가는 write와 flush, NAND에 기록되는 양이 어떻게 달라지는지 잰다. 설정 파일을 저장하는 도중 전원을 끊어 저장 방식마다 남는 파일을 분류한다. 읽기 전용 이미지에서는 SquashFS의 block 크기와 compressor가 random 4 KiB read 하나에 읽는 장치 bytes와 page cache를 얼마나 늘리는지 잰다. 자세한 절차와 확인 질문은 `Lab13_instructions.docx`에 있다.

I/O는 VFS, ext4(또는 SquashFS), blk-mq, nbd driver까지 실제 Linux를 지난다. 장치만 모델이다.

## 준비
```
# WSL 안 (12주차 준비가 끝났다면 e2fsprogs와 squashfs-tools만 더 설치한다)
sudo modprobe nbd && ls /dev/nbd0
sudo apt install -y nbdkit nbdkit-plugin-dev nbd-client fio e2fsprogs squashfs-tools
bash check_env.sh        # WARN이 있으면 Lab 문서의 표를 보고 조치한다
make                     # bin/emmcsim.so, bin/emmcctl, bin/savetest, bin/sqread
```
실습 폴더는 `~/course-labs/week13_lab`에 두고 사용한다.

## 실습 명령은 tools/lab.sh 하나로
```
bash tools/lab.sh                  # 단계 목록
bash tools/lab.sh 0                # 준비: ext4의 superblock, inode, extent, 파일 offset의 장치 위치
bash tools/lab.sh 1a | 1b          # 실습 1: fsync 주기와 방식이 바꾸는 장치 write, flush, NAND bytes
bash tools/lab.sh 2a | 2b          # 실습 2: 저장 도중 전원 차단, 저장 방식별 결과와 비용
bash tools/lab.sh 3a | 3b          # 실습 3: SquashFS block 크기와 compressor의 read amplification
bash tools/lab.sh down             # 장치 내리기
```
각 단계는 emmcsim을 새로 실행한다.

## 실습 구성
| 실습 | 내용 | 쓰는 도구 |
| --- | --- | --- |
| 준비 | dumpe2fs, debugfs, filefrag로 block group, inode 위치, extent를 찾고, 파일 offset이 놓인 장치 block을 직접 읽는다 | dumpe2fs, debugfs, filefrag, dd |
| 1 | 4 KiB append를 fsync 1, 16, 64번마다 부를 때와 fdatasync, 덮어쓰기, data=journal, fast_commit에서 host bytes, flush, NAND bytes, jbd2 transaction, sync latency | fio, /proc/fs/jbd2, emmcctl stat |
| 2 | settings.json을 inplace, rename, nodirsync, safe 방식으로 저장하는 도중 전원을 끊고 남은 파일을 new, old, empty, corrupt로 분류한다. 저장 한 번의 시간과 장치 비용 | savetest, emmc.sh powercut / restore, debugfs |
| 3 | 앱 파일 58.6 MiB를 SquashFS lz4/xz, block 128K/32K로 만들고 cold cache에서 random 4 KiB read 500번의 장치 read bytes, page cache, latency | mksquashfs, sqread, emmcctl stat |

## 프로그램과 도구
```
sudo bash tools/emmc.sh up [key=value ...]          # emmcsim 시작, /dev/nbd0 연결
sudo bash tools/emmc.sh mkfs [mo=opts] [mkfs opts]  # ext4를 만들고 /mnt/emmc에 mount (예: mo=data=journal, -O fast_commit)
sudo bash tools/emmc.sh image <file>                # SquashFS 이미지를 /dev/nbd0에 쓰고 /mnt/sq에 mount
sudo bash tools/emmc.sh powercut | restore | fstrim | down | status
./bin/emmcctl stat [raw] | reset | health | conf
./bin/savetest save <inplace|rename|nodirsync|safe> <dir> <interval_ms> <status file> [count]
./bin/savetest check <dir> <status file>
./bin/sqread <dir> <reads> [seed]
python3 tools/mkapps.py <dir>                       # 실습 3의 앱 파일 (모든 PC에서 동일한 내용)
python3 tools/fssum.py sync|cuts|cost|sq ...        # 실습 결과 표
```

## savetest의 저장 방식
| 방식 | 순서 |
| --- | --- |
| inplace | open(O_TRUNC), write, close |
| rename | tmp에 write, close, rename(tmp, settings.json) |
| nodirsync | tmp에 write, fsync(tmp), close, rename |
| safe | tmp에 write, fsync(tmp), close, rename, fsync(디렉터리) |

## 주의
- powercut은 장치의 write buffer에 있던 data와 처리 중이던 요청을 버린다. restore는 NAND에 남은 내용으로 emmcsim을 다시 실행하고 mount한다. ext4는 이때 journal을 replay한다.
- 실습 2의 전원 차단 시점은 6~10초 사이에서 무작위로 정한다. 실행할 때마다 분류 결과의 개수가 다를 수 있다.
- 실습 3의 이미지와 앱 파일은 /tmp에 한 번 만들고 다시 쓴다. xz 이미지는 만드는 데 시간이 더 걸린다.

## 검증 상태
- 모든 단계는 sandbox(x86_64, vCPU 2, kernel 6.18)에서 nbdfuse와 loop device로, 같은 sandbox 안의 QEMU VM(Ubuntu kernel 6.8, kernel nbd)에서 실행해 확인했다. WSL2(6.6)에서는 nbd 경로 비용이 다르므로 시간 값은 다를 수 있다.
