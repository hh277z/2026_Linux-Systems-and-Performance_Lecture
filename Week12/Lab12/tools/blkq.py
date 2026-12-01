#!/usr/bin/env python3
"""blkq.py: split block I/O time into Q2D and D2C from blkparse text output.

usage: python3 tools/blkq.py logs/lab3-b-blkparse.txt

  Q  the bio entered the block layer (submit_bio)
  D  the request was issued to the driver (here nbd, on a TV mmc_blk)
  C  the request completed
  Q2D = time before dispatch: scheduler, tags, requests ahead of it (host side)
  D2C = time after dispatch: driver, (nbd path), device
Lines look like:  43,0  1  5  0.001234567  321  D   R 81920 + 8 [fio]
"""
import sys


def pct(v, p):
    if not v:
        return 0.0
    v = sorted(v)
    return v[min(len(v) - 1, int(p / 100.0 * len(v)))]


def main(path):
    q, d = {}, {}
    out = {'R': {'q2d': [], 'd2c': [], 'q2c': []}, 'W': {'q2d': [], 'd2c': [], 'q2c': []}}
    for line in open(path, errors='replace'):
        f = line.split()
        if len(f) < 8 or f[5] not in ('Q', 'D', 'C') or '+' not in f:
            continue
        try:
            t = float(f[3])
            sector = int(f[7])
        except ValueError:
            continue
        rwbs = f[6]
        kind = 'R' if 'R' in rwbs else 'W' if 'W' in rwbs else None
        if kind is None:
            continue
        key = (kind, sector)
        a = f[5]
        if a == 'Q':
            q.setdefault(key, t)
        elif a == 'D':
            d[key] = t
            if key in q:
                out[kind]['q2d'].append(t - q[key])
        elif a == 'C' and key in d:
            out[kind]['d2c'].append(t - d.pop(key))
            if key in q:
                out[kind]['q2c'].append(t - q.pop(key))
    us = lambda x: x * 1e6
    for kind, name in (('R', 'read '), ('W', 'write')):
        o = out[kind]
        n = len(o['d2c'])
        if not n:
            continue
        line = f"{name} {n:6d} requests"
        for k in ('q2d', 'd2c', 'q2c'):
            v = o[k]
            if v:
                line += f"   {k.upper()} mean {us(sum(v) / len(v)):8.0f} us  p99 {us(pct(v, 99)):8.0f} us"
        print(line)


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
