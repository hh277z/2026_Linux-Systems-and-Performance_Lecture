#!/usr/bin/env python3
"""wafsum.py: summary tables for the Week 12 lab, from "emmcctl stat raw" files.

usage:
  python3 tools/wafsum.py op   logs/lab1a-op7.raw ...           exercise 1-1
  python3 tools/wafsum.py trim logs/lab1b-trim-no.raw logs/lab1b-trim-yes.raw
  python3 tools/wafsum.py cmt  logs/lab0-conf.txt logs/lab2a-cmt512.raw ...
"""
import sys

LECTURE_P29 = {7: 7.3, 15: 3.5, 28: 2.0, 50: 1.3}     # lecture p.29, "WAF (Example: sim)"


def load(path):
    d = {}
    for line in open(path):
        if '=' in line:
            k, v = line.strip().split('=', 1)
            try:
                d[k] = float(v)
            except ValueError:
                d[k] = v
    return d


def inv(u):
    return 1 / (1 - u) if u < 1 else float('inf')


def op_table(files):
    print("OP     blocks (spare)   WAF     victim u   1/(1-u)   lecture (example sim)")
    for f in files:
        s = load(f)
        exp, blk = s['exported_blocks'], s['blocks']
        op = round(100 * (blk - exp) / exp)
        u = s['gc_victim_u']
        ref = LECTURE_P29.get(op)
        print(f"{op:3.0f}%   {blk:4.0f} ({blk - exp:3.0f})       {s['waf']:6.2f}  {u:7.3f}    {inv(u):6.2f}    "
              f"{ref if ref else '-'}")


def trim_table(files):
    print("case                   valid at device   WAF     victim u   1/(1-u)")
    for f in files:
        s = load(f)
        name = 'fstrim yes' if 'yes' in f else 'fstrim no'
        mb = s['valid_units'] * 4096 / 2**20
        print(f"{name:20s}   {mb:8.0f} MB       {s['waf']:6.2f}  {s['gc_victim_u']:7.3f}    {inv(s['gc_victim_u']):6.2f}")


def cmt_table(conf, files):
    c = load(conf)
    ts = float(c.get('time_scale', 1)) or 1
    t_r = c['t_r_us'] * ts
    chan = 4096 / c['nand_mbps'] * ts
    host = 4096 / c['host_mbps'] * ts
    base = c['t_cmd_us'] * ts + t_r + chan + host
    miss = t_r + chan
    print(f"model (reads only): mean = {base:.1f} + (1 - hit) x {miss:.1f} us"
          f"   ({base:.1f} = command + tR + channel + host bus, {miss:.1f} = translation page read)")
    print("CMT       entries   hit      translation reads   mean read (device)   model")
    for f in files:
        s = load(f)
        kb = int(s.get('cmt_kb', 0))
        hit = s['cmt_hits'] / s['cmt_lookups'] if s.get('cmt_lookups') else 1.0
        model = base + (1 - hit) * miss
        print(f"{kb:4d} KB   {kb * 1024 // 8:7d}   {100 * hit:5.1f}%   {s['map_reads']:12.0f}        "
              f"{s['read_lat_mean_us']:8.1f} us          {model:6.1f} us")


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    mode, files = sys.argv[1], sys.argv[2:]
    if mode == 'op':
        op_table(files)
    elif mode == 'trim':
        trim_table(files)
    elif mode == 'cmt':
        cmt_table(files[0], files[1:])
    else:
        sys.exit(__doc__)
