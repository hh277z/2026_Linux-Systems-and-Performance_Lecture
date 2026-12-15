#!/usr/bin/env python3
"""fio2kv.py <fio.json> [job ...] — fio의 전체 지연과 완료 지연을 구분한다."""

import json
from pathlib import Path
import sys


def latency(stats, key):
    metric = stats[key + "_ns"]
    percentile = metric["percentile"]
    return (
        f"{key}_mean_us={metric['mean']/1000:.2f} "
        f"{key}_p50_us={percentile['50.000000']/1000:.2f} "
        f"{key}_p99_us={percentile['99.000000']/1000:.2f} "
        f"{key}_max_us={metric['max']/1000:.2f}"
    )


def summarize(job):
    name = job["jobname"]
    if job["error"]:
        raise ValueError(f"{name}: fio error={job['error']}")
    for direction in ("read", "write"):
        stats = job[direction]
        count = stats["total_ios"]
        if not count:
            continue
        # 제공된 각 job은 한 방향으로만 I/O를 보낸다.
        elapsed_s = job["job_runtime"] / 1000
        cpu_us = (job["usr_cpu"] + job["sys_cpu"]) / 100 * elapsed_s * 1e6
        yield (
            f"job={name} rw={direction} ios={count} iops={stats['iops']:.0f} "
            f"mbps={stats['bw_bytes']/1e6:.2f} {latency(stats,'lat')} "
            f"{latency(stats,'clat')} cpu_us_per_io={cpu_us/count:.3f} errors=0"
        )


def main(path, *wanted):
    jobs = json.loads(Path(path).read_text())["jobs"]
    missing = set(wanted) - {job["jobname"] for job in jobs}
    if not jobs or missing:
        raise ValueError(f"empty job list or missing jobs: {sorted(missing)}")
    for job in jobs:
        if wanted and job["jobname"] not in wanted:
            continue
        rows = list(summarize(job))
        if not rows:
            raise ValueError(f"{job['jobname']}: no completed I/O")
        print(*rows, sep="\n")


if __name__ == "__main__":
    try:
        main(*sys.argv[1:])
    except (OSError, KeyError, ValueError, TypeError) as error:
        sys.exit(
            f"fio2kv: {error}. Check fio JSON and enable both lat_percentiles and clat_percentiles."
        )
