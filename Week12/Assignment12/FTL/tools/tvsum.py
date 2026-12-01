#!/usr/bin/env python3
"""tvsum.py: summary of one tools/tvday.sh run. usage: python3 tools/tvsum.py OUT_DIR CYCLES"""
import csv
import os
import sys


def load(p):
    d = {}
    for line in open(p):
        if '=' in line:
            k, v = line.strip().split('=', 1)
            try:
                d[k] = float(v)
            except ValueError:
                pass
    return d


def main(out, nc):
    fg_active = 0
    bursts = []
    print("cycle  period    fg GC  bg GC  free blocks at end")
    first = load(f"{out}/c1-standby-0.raw")
    last = load(f"{out}/c{nc}-active-1.raw")
    for c in range(1, nc + 1):
        for per in ('standby', 'active'):
            a, b = load(f"{out}/c{c}-{per}-0.raw"), load(f"{out}/c{c}-{per}-1.raw")
            fg, bg = b['gc_fg'] - a['gc_fg'], b['gc_bg'] - a['gc_bg']
            if per == 'active':
                fg_active += fg
            print(f"{c:5d}  {per:8s} {fg:6.0f} {bg:6.0f}  {b['free_blocks']:6.0f}")
        p = f"{out}/c{c}-ui.csv"
        if os.path.exists(p):
            bursts += [float(r['burst_us']) / 1000 for r in csv.DictReader(open(p))]
    bursts.sort()
    p90 = bursts[int(0.9 * (len(bursts) - 1))] if bursts else 0
    mx = bursts[-1] if bursts else 0
    rules, ota = 0, 0
    for line in open(f"{out}/tvmaintd.log"):
        if line.startswith('rules='):
            rules = int(line.split('=')[1])
        if line.startswith('ota_done='):
            ota = int(line.split('=')[1])
    host = last['bytes_written'] - first['bytes_written']
    nand = last['nand_bytes'] - first['nand_bytes']
    print(f"day: host wrote {host / 2**20:.0f} MB, NAND programmed {nand / 2**20:.0f} MB")
    print(f"day_waf={nand / host if host else 0:.3f}")
    print(f"fg_gc_active={fg_active:.0f}")
    print(f"burst_p90_ms={p90:.1f}")
    print(f"burst_max_ms={mx:.1f}")
    print(f"rules={rules}")
    print(f"ota_done={ota}")


if __name__ == '__main__':
    main(sys.argv[1], int(sys.argv[2]))
