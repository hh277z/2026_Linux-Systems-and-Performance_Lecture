#!/usr/bin/env python3
"""w14sum.py: tables for the Week 14 lab logs (called by tools/lab.sh).

w14sum.py fio <file.json>           실습 1: 개별 읽기 결과 한 줄 요약
w14sum.py qd <prefix ...>            실습 1: fio json + /proc/diskstats + emmcctl stat raw
w14sum.py uring <prefix ...>         실습 2: fio json + perf stat (-x,) + uring.bt output
w14sum.py probe <file.out ...>       실습 3: ioprobe output lines
w14sum.py sched <timehist> <regex>   실습 3, 4, 5: perf sched timehist --state, thread별 합계
w14sum.py offwait <bpftrace output>  실습 4, 5: offwait.bt maps as a table
w14sum.py launch <file.out ...>      실습 4: launch_ms of each run
w14sum.py front <file.out ...>       실습 5: frontui output lines
w14sum.py iostat <iostat -x output> <dev>   실습 3: selected iostat columns of one device
w14sum.py disk <file.disk>           실습 4: /proc/diskstats deltas (read, write, flush)
"""

import json
import os
import re
import sys
from collections import defaultdict


def kv(path):
    d = {}
    if os.path.exists(path):
        for line in open(path):
            if "=" in line:
                k, v = line.strip().split("=", 1)
                d[k] = v
    return d


def num(s, default=0.0):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def table(head, rows):
    w = [max(len(str(x)) for x in col) for col in zip(head, *rows)]

    def line(row):
        return "  ".join(
            str(item).rjust(width) if i else str(item).ljust(width)
            for i, (item, width) in enumerate(zip(row, w))
        )

    if not rows:
        raise SystemExit("표를 만들 측정값이 없습니다. 입력 로그와 측정 도구를 확인하세요.")
    print(line(head))
    print("  ".join("-" * n for n in w))
    for r in rows:
        print(line(r))


def fio_read(path):
    with open(path) as stream:
        job = json.load(stream)["jobs"][0]
    j = job["read"]
    if job.get("error") or not j["total_ios"]:
        raise SystemExit(f"{path}: fio failed or no reads completed")
    c = j["clat_ns"]
    return {
        "iops": j["iops"],
        "ios": j["total_ios"],
        "mean_us": c["mean"] / 1000,
        "lat_us": j["lat_ns"]["mean"] / 1000 if j.get("lat_ns", {}).get("mean") is not None else None,
        "p99_us": c["percentile"]["99.000000"] / 1000,
    }


# ---------- 실습 1 ----------
def cmd_fio(path):
    result = fio_read(path)
    print(f"IOPS {result['iops']:.0f}, clat mean {result['mean_us']:.0f} us")


def snapshots(path):
    """시각과 장치 카운터가 한 쌍이다. 서로 다른 실험의 스냅샷을 섞지 않는다."""
    with open(path) as stream:
        lines = [line.split() for line in stream if line.strip()]
    if len(lines) != 4 or min(len(lines[1]), len(lines[3])) < 14:
        raise SystemExit(f"{path}: diskstats 스냅샷 두 개가 필요합니다.")
    start, end = lines[1], lines[3]
    elapsed = float(lines[2][0]) - float(lines[0][0])
    if elapsed <= 0 or start[:3] != end[:3] or len(start) != len(end):
        raise SystemExit(f"{path}: 측정 시각 또는 대상 장치를 확인하세요.")
    # 앞 세 칸(major, minor, name) 뒤는 커널 문서의 1번 필드부터 시작한다.
    delta = [int(b) - int(a) for a, b in zip(start[3:], end[3:])]
    return elapsed, delta


def diskstats(path):
    elapsed, delta = snapshots(path)
    return {
        "reads": delta[0],
        "util": 100 * delta[9] / (elapsed * 1000),
        "aqu": delta[10] / (elapsed * 1000),
    }


def cmd_qd(prefixes):
    rows = []
    for p in prefixes:
        if not os.path.exists(p + ".json"):
            continue
        qd = re.search(r"qd(\d+)$", p).group(1)
        f = fio_read(p + ".json")
        s = diskstats(p + ".disk")
        r = kv(p + ".raw")
        el = num(r.get("elapsed_ns"), 1)
        die = (num(r.get("die0_read_ns")) + num(r.get("die1_read_ns"))) / 2 / el * 100
        cw = num(r.get("cmd_wait_read_ns")) / max(num(r.get("host_reads"), 1), 1) / 1000
        rows.append(
            [
                r.get("cmdq", "1"),
                qd,
                f'{f["iops"]:.0f}',
                f'{f["mean_us"]:.0f}',
                f'{f["p99_us"]:.0f}',
                f'{f["iops"] * f["mean_us"] / 1e6:.1f}',
                f'{s["aqu"]:.1f}',
                f"{cw:.0f}",
                f'{num(r.get("read_lat_mean_us")):.0f}',
                f'{num(r.get("read_lat_p99_us")):.0f}',
                f"{die:.0f}",
            ]
        )
    table(
        [
            "cmdq",
            "QD",
            "IOPS",
            "fio_mean_us",
            "fio_p99_us",
            "IOPSxmean",
            "aqu-sz",
            "cmd_wait_us",
            "dev_mean_us",
            "dev_p99_us",
            "die_read_%",
        ],
        rows,
    )
    print(
        "\nfio_*: fio 완료 지연(clat, µs)  IOPSxmean: Little의 법칙으로 계산한 평균 동시 I/O 수  aqu-sz: /proc/diskstats의 평균 queue 길이"
    )
    print("cmd_wait_us: read 하나가 앞 명령이 끝나기를 기다린 평균 시간 (cmdq=0일 때만)")
    print(
        "dev_*: 명령이 시작된 뒤 emmcsim 안에서 걸린 read 시간  die_read_%: die가 read로 바쁜 시간 비율"
    )


# ---------- 실습 2 ----------
def perf_csv(path):
    """perf stat -x, 출력에서 event 이름을 찾아 단위를 ms로 통일한다."""
    required = {"raw_syscalls:sys_enter", "task-clock", "context-switches"}
    counts = {}
    with open(path) as stream:
        for line in stream:
            fields = [part.strip() for part in line.split(",")]
            if len(fields) < 3 or fields[2] not in required:
                continue
            value, unit, event = fields[:3]
            try:
                count = float(value)
            except ValueError:
                raise SystemExit(f"{path}: {event} = {value}")
            if event == "task-clock":
                count *= {
                    "ns": 1e-6,
                    "nsec": 1e-6,
                    "us": 1e-3,
                    "usec": 1e-3,
                    "sec": 1000,
                    "s": 1000,
                }.get(unit, 1)
            counts[event] = count
    if missing := required.difference(counts):
        raise SystemExit(f"{path}: missing perf counters {sorted(missing)}")
    return counts


def bt_counts(path):
    d = {}
    if not os.path.exists(path):
        return d
    for line in open(path):
        m = re.match(r"@(\w+)(?:\[(.*)\])?:\s+(\d+)", line)
        if m:
            k = m.group(1) + (f"[{m.group(2)}]" if m.group(2) else "")
            d[k] = int(m.group(3))
    return d


def latency_us(value):
    if value is None:
        return "-"
    return "<0.001" if 0 < value < 0.001 else f"{value:.3f}"


def cmd_uring(prefixes):
    rows = []
    for p in prefixes:
        if not os.path.exists(p + ".json"):
            continue
        f = fio_read(p + ".json")
        s = perf_csv(p + ".perf")
        b = bt_counts(p + ".bt")
        if not b:
            raise SystemExit(f"{p}.bt: no bpftrace counters")
        n = f["ios"]
        sub = sorted(k for k in b if k.startswith("submit_req"))
        who = " ".join(f"{k[11:-1]}:{b[k]}" for k in sub) or "-"
        rows.append(
            [
                os.path.basename(p).split("-", 1)[1],
                f'{f["iops"]:.0f}',
                latency_us(f["mean_us"]),
                latency_us(f["lat_us"]),
                f'{s.get("raw_syscalls:sys_enter", 0) / n:.3f}',
                f'{s.get("task-clock", 0) * 1000 / n:.2f}',
                f'{s.get("context-switches", 0) / n:.3f}',
                b.get("pread64", 0),
                b.get("io_submit", 0),
                b.get("io_getevents", 0),
                b.get("io_uring_enter", 0),
                b.get("iowq", 0),
                who,
            ]
        )
    table(
        [
            "config",
            "IOPS",
            "clat_mean_us",
            "lat_mean_us",
            "syscall/IO",
            "CPU_us/IO",
            "cs/IO",
            "pread64",
            "io_submit",
            "io_getevents",
            "uring_enter",
            "iowq",
            "submit_req(comm:n)",
        ],
        rows,
    )
    print("\nclat_mean_us: fio 평균 완료 지연, lat_mean_us: 제출 시간을 포함한 평균 전체 지연 (µs)")
    print(
        "syscall/IO, CPU_us/IO, cs/IO: perf stat 값(raw_syscalls:sys_enter, task-clock, context-switches)을 fio의 I/O 수로 나눈 값"
    )
    print(
        "pread64 ~ submit_req: 같은 설정을 한 번 더 돌리며 uring.bt로 센 값 (iowq: io-wq worker로 넘어간 요청 수)"
    )


# ---------- 실습 3 ----------
def cmd_probe(files):
    rows = []
    for p in files:
        if not os.path.exists(p):
            continue
        d = {}
        for line in open(p):
            d.update(dict(x.split("=", 1) for x in line.split() if "=" in x))
        if not d.get("reads") or int(d["reads"]) <= 0:
            raise SystemExit(f"{p}: no ioprobe reads")
        rows.append(
            [
                os.path.basename(p).rsplit(".", 1)[0],
                d["reads"],
                d.get("mean_us", "-"),
                d.get("p50_us", "-"),
                d.get("p99_us", "-"),
                d.get("max_us", "-"),
                d.get("over_10ms", "-"),
                d.get("mibps", d.get("mbps", "-")),
            ]
        )
    table(
        ["run", "reads", "mean_us", "p50_us", "p99_us", "max_us", "over_10ms", "otad_MiBps"], rows
    )


# ---------- perf sched timehist ----------
LINE = re.compile(
    r"^\s*\d+\.\d+\s+\[\d+\]\s+(.+?)\[(\d+)(?:/(\d+))?\]\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+(\S+)\s*$"
)


def cmd_sched(path, regex):
    want = re.compile(regex)
    acc = defaultdict(lambda: defaultdict(float))
    last = {}
    for line in open(path):
        m = LINE.match(line)
        if not m:
            continue
        comm, tid = m.group(1), m.group(2)
        wait, delay, run, state = (
            float(m.group(4)),
            float(m.group(5)),
            float(m.group(6)),
            m.group(7),
        )
        # timehist 행 끝의 상태는 다음 대기의 원인이다. 현재 wait에는 직전 상태를 사용한다.
        prev = last.get(tid)
        last[tid] = state
        comm = comm.strip()
        if not want.search(comm):
            continue
        a = acc[comm]
        a["run"] += run
        a["n"] += 1
        if prev is None:
            a["runq"] += delay
            a["maxq"] = max(a["maxq"], delay)
        elif prev in ("S", "D", "I", "T", "t"):
            a["runq"] += delay  # 깨어난 뒤 CPU를 받기까지
            a["maxq"] = max(a["maxq"], delay)
            a[prev if prev in ("S", "D") else "S"] += max(wait - delay, 0)
        else:  # R, R+, W 등: 밀려나서 runnable로 기다렸다
            a["runq"] += wait
            a["maxq"] = max(a["maxq"], wait)
    rows = [
        [
            c,
            f'{a["run"]:.0f}',
            f'{a["runq"]:.3f}',
            f'{a["maxq"]:.3f}',
            f'{a["D"]:.0f}',
            f'{a["S"]:.0f}',
            int(a["n"]),
        ]
        for c, a in sorted(acc.items(), key=lambda x: x[0])
    ]
    if not rows:
        raise SystemExit(f"{path}: perf sched timehist에서 대상 스레드를 찾을 수 없습니다. 원본과 --state 출력을 확인하세요.")
    table(["thread", "run_ms", "runq_ms", "max_runq_ms", "D_ms", "S_ms", "sched_in"], rows)
    print(
        "\nrun: CPU에서 실행  runq: runnable로 CPU를 기다림 (깨어난 뒤의 지연, 밀려난 시간, cpu.max로 막힌 시간)"
    )
    print(
        "D: uninterruptible로 잠듦 (I/O 등)  S: interruptible로 잠듦 (lock, join, sleep 등)  같은 이름의 thread는 합친다"
    )
    if any(row[2] == "0.000" for row in rows):
        print("runq 0.000은 기록에서 확인된 대기가 0 ms라는 뜻입니다. 기록 정밀도와 wakeup 누락 여부도 확인하세요.")


# ---------- offwait.bt ----------
def cmd_offwait(path):
    skip = {"bash", "bpftrace", "taskset"}
    io = defaultdict(dict)
    ion = defaultdict(dict)
    one = defaultdict(dict)
    for line in open(path):
        m = re.match(r"@(\w+)\[([^,\]]+)(?:,\s*([^\]]*))?\]:\s+(\d+)", line)
        if not m:
            continue
        name, comm, sc, v = m.group(1), m.group(2), (m.group(3) or "").strip(), int(m.group(4))
        if comm in skip:
            continue
        if name == "io_ms":
            io[comm][sc or "unclassified"] = v
        elif name == "io_n":
            ion[comm][sc or "unclassified"] = v
        else:
            one[comm][name] = v
    threads = sorted(set(io) | set(one))
    if not threads:
        raise SystemExit(f"{path}: no offwait counters")
    rows = []
    for c in threads:
        parts = [
            f"{sc} {ms}({ion[c].get(sc, 0)})"
            for sc, ms in sorted(io[c].items(), key=lambda x: -x[1])
            if ms > 0 or ion[c].get(sc, 0)
        ]
        o = one[c]
        rows.append(
            [
                c,
                sum(io[c].values()),
                ", ".join(parts) or "-",
                o.get("lock_ms", 0),
                o.get("lock_n", 0),
                o.get("other_ms", 0),
                o.get("runq_ms", 0),
            ]
        )
    table(
        ["thread", "io_ms", "io_by_syscall ms(n)", "lock_ms", "lock_n", "other_ms", "runq_ms"], rows
    )
    print(
        "\nio: D 상태 대기 (괄호는 횟수)  lock: pthread_mutex_lock 안의 대기  other: 그 밖의 S 대기 (join, sleep 등)"
    )
    print("runq: CPU를 받기까지 runnable로 기다린 시간. unclassified: 추적한 시스템 호출과 연결되지 않은 D 대기.")
    print("io_by_syscall의 ms(n)은 대기 합계 ms와 대기 횟수 n이다. 시스템 호출 횟수는 별도로 확인한다.")


# ---------- 실습 4 ----------
def cmd_launch(files):
    rows = []
    for p in files:
        if not os.path.exists(p):
            continue
        for line in open(p):
            if line.startswith("launch_ms="):
                d = dict(x.split("=", 1) for x in line.split())
                rows.append(
                    [
                        os.path.basename(p).rsplit(".", 1)[0],
                        d["launch_ms"],
                        d.get("load", ""),
                        d.get("lock", ""),
                        d.get("log", ""),
                        kv(p.rsplit(".", 1)[0] + ".cg").get("cpu.max", ""),
                    ]
                )
    table(["run", "launch_ms", "load", "lock", "log", "cpu.max"], rows)

    # 두 번 모두 측정한 경우에만 기준 대비 차이를 계산한다.
    pairs = defaultdict(dict)
    for tag, ms, *config in rows:
        match = re.fullmatch(r"(lab4a|lab4c-.+)-run([12])", tag)
        if match:
            pairs[match[1]][match[2]] = (float(ms), config)
    averages = {}
    for tag, runs in pairs.items():
        if len(runs) != 2 or runs["1"][1] != runs["2"][1]:
            print(f"WARN  {tag} 두 실행이 누락됐거나 조건이 달라 평균에서 제외했습니다.")
            continue
        averages[tag] = (runs["1"][0] + runs["2"][0]) / 2
    baseline = averages.get("lab4a")
    if not baseline:
        print("WARN  4a의 두 기준 실행을 확인하세요. 기준 대비 차이를 계산할 수 없습니다.")
        return
    print("\n4a 두 번 평균 기준. saved_ms가 음수이면 실행 시간이 더 길어졌습니다.")
    table(["config", "avg_ms", "saved_ms", "saved_pct"], [
        [tag, f"{avg:.1f}", f"{baseline-avg:.1f}", f"{100*(baseline-avg)/baseline:.1f}"]
        for tag, avg in averages.items()
    ])


# ---------- 실습 5 ----------
def cmd_front(files):
    rows = []
    for p in files:
        if not os.path.exists(p):
            continue
        for line in open(p):
            if line.startswith("frames="):
                d = dict(x.split("=", 1) for x in line.split())
                frames, missed = int(d["frames"]), int(d["missed"])
                if frames <= 0 or not 0 <= missed <= frames:
                    raise SystemExit(f"{p}: frames와 missed 값을 확인하세요.")
                rows.append(
                    [
                        os.path.basename(p).rsplit(".", 1)[0],
                        frames,
                        missed,
                        f"{100 * missed / frames:.1f}",
                        d["p50_ms"],
                        d["p99_ms"],
                        d["max_ms"],
                    ]
                )
    table(["run", "frames", "missed", "missed_pct", "p50_ms", "p99_ms", "max_ms"], rows)
    print("\nmissed_pct는 그린 프레임 중 16.7 ms 마감을 넘긴 비율(%)입니다. 각 상황은 perf 실행 기준입니다.")


# ---------- iostat -x ----------
def cmd_iostat(path, dev):
    want = [
        "r/s",
        "r_await",
        "w/s",
        "wkB/s",
        "w_await",
        "wareq-sz",
        "f/s",
        "f_await",
        "aqu-sz",
        "%util",
    ]
    head, rows = None, []
    for line in open(path):
        f = line.split()
        if f and f[0].startswith("Device"):
            head = f
        elif head and f and f[0] == dev:
            d = dict(zip(head, f))
            rows.append([str(len(rows) + 1)] + [d.get(k, "-") for k in want])
    if not rows:
        raise SystemExit(f"{path}: no iostat rows for {dev}")
    table(["sample"] + want, rows)
    print(
        "\nr_await, w_await: request 하나의 평균 시간(ms, request 할당 이후의 통계로 Q2D 전체를 포함하지 않을 수 있음)  aqu-sz: 평균 queue 길이  wareq-sz: 쓰기 request의 평균 크기(KiB)"
    )


# ---------- /proc/diskstats deltas ----------
def cmd_disk(path):
    elapsed, delta = snapshots(path)
    rows = []
    # 각 종류의 완료 건수와 누적 시간(ms)을 나란히 사용한다.
    for name, count, duration in (("read", 0, 3), ("write", 4, 7), ("flush", 15, 16)):
        if len(delta) > duration:
            n = delta[count]
            mean = f"{delta[duration] / n:.2f}" if n else "-"
            rows.append([name, n, mean])
    table(["request", "count", "avg_ms"], rows)
    print(
        f"\n/proc/diskstats, {elapsed:.1f}초 동안 블록 계층이 완료한 request (flush는 FLUSH request)"
    )


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    mode, args = sys.argv[1], sys.argv[2:]
    {
        "fio": lambda a: cmd_fio(a[0]),
        "qd": cmd_qd,
        "uring": cmd_uring,
        "probe": cmd_probe,
        "launch": cmd_launch,
        "front": cmd_front,
        "offwait": lambda a: cmd_offwait(a[0]),
        "sched": lambda a: cmd_sched(a[0], a[1]),
        "iostat": lambda a: cmd_iostat(a[0], a[1]),
        "disk": lambda a: cmd_disk(a[0]),
    }[mode](args)
