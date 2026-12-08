#!/usr/bin/env python3
"""fssum.py: Week 13 실습 결과를 표로 정리한다.

  fssum.py sync <logs/lab1-...> ...   fsync 실험: host bytes, flush, NAND bytes, jbd2, sync latency
  fssum.py cuts <logs/lab2?-cuts.txt> 전원 차단 뒤 남은 settings.json 분류
  fssum.py cost <logs/lab2b-cost-...>  저장 한 번의 시간과 장치 비용
  fssum.py sq   <logs/lab3-...> ...     SquashFS random read의 read amplification
"""
import json, os, re, sys
from collections import Counter, OrderedDict


def kv(path):
    d = {}
    if not os.path.exists(path):
        return d
    for line in open(path):
        if '=' in line:
            k, v = line.strip().split('=', 1)
            d[k] = v
    return d


def num(d, k, default=0.0):
    try:
        return float(d.get(k, default))
    except ValueError:
        return default


def table(head, rows):
    w = [max(len(str(r[i])) for r in [head] + rows) for i in range(len(head))]
    fmt = lambda r: '  '.join(str(c).rjust(w[i]) if i else str(c).ljust(w[i]) for i, c in enumerate(r))
    print(fmt(head))
    print('  '.join('-' * x for x in w))
    for r in rows:
        print(fmt(r))


def sync(prefixes):
    rows = []
    for p in prefixes:
        raw, meta = kv(p + '.raw'), kv(p + '.meta')
        if not raw:
            continue
        app = 4 * 1024 * 1024
        lat = {}
        try:
            j = json.load(open(p + '.json'))['jobs'][0]
            app = j['write']['io_bytes'] or app
            lat = j['sync']['lat_ns']
        except (OSError, ValueError, KeyError, IndexError):
            pass
        tx, logged = '-', '-'
        if os.path.exists(p + '-jbd2.txt'):
            t = open(p + '-jbd2.txt').read()
            m = re.search(r'^(\d+) transactions', t, re.M)
            if m:
                tx = int(m.group(1)) - int(num(meta, 'jbd2_tx_before'))
            m = re.search(r'(\d+) logged blocks per transaction', t)
            if m:
                logged = m.group(1)
        fc = '-'
        if os.path.exists(p + '-fc.txt'):
            m = re.search(r'(\d+) commits', open(p + '-fc.txt').read())
            if m:
                fc = m.group(1)
        host, nand = num(raw, 'bytes_written'), num(raw, 'nand_bytes')
        pct = lat.get('percentile', {})
        rows.append([os.path.basename(p).replace('lab1-', ''),
                     f'{host / 1e6:.2f} ({host / app:.1f}x)',
                     int(num(raw, 'host_writes')), int(num(raw, 'host_flushes')), int(num(raw, 'host_fua')),
                     f'{nand / 1e6:.2f} ({nand / app:.1f}x)', f'{num(raw, "pad_bytes") / 1e6:.2f}',
                     f'{nand / host:.2f}' if host else '-', tx, logged, fc,
                     f'{lat.get("mean", 0) / 1e3:.0f}', f'{pct.get("99.000000", 0) / 1e3:.0f}'])
    print('app: 4 KiB write 1024번 = 4.19 MB.  (x) = app bytes 대비')
    table(['case', 'host MB', 'writes', 'flushes', 'fua', 'NAND MB', 'pad MB', 'NAND/host',
           'jbd2 tx', 'logged/tx', 'fc commits', 'sync mean us', 'sync p99 us'], rows)


def cuts(path):
    order = ['new', 'old', 'empty', 'missing', 'corrupt']
    res = OrderedDict()
    for line in open(path):
        m = re.match(r'(\S+)\s+cut \d+ at \S+: (\S+)', line)
        if m:
            res.setdefault(m.group(1), Counter())[m.group(2)] += 1
    table(['mode', 'cuts'] + order,
          [[k, sum(c.values())] + [c.get(o, 0) for o in order] for k, c in res.items()])


def cost(prefixes):
    rows = []
    for p in prefixes:
        raw, out = kv(p + '.raw'), {}
        if not raw:
            continue
        if os.path.exists(p + '.out'):
            for tok in open(p + '.out').read().split():
                if '=' in tok:
                    k, v = tok.split('=', 1)
                    out[k] = v
        n = num(out, 'saves', 200) or 200
        rows.append([out.get('mode', os.path.basename(p)), int(n),
                     f'{num(out, "save_mean_us"):.0f}', f'{num(out, "save_p99_us"):.0f}',
                     f'{num(raw, "bytes_written") / n / 1024:.1f}', f'{num(raw, "host_flushes") / n:.2f}',
                     f'{num(raw, "host_fua") / n:.2f}',
                     f'{num(raw, "nand_bytes") / n / 1024:.1f}'])
    print('settings.json 6 KiB를 200번 저장하고 sync한 뒤의 값을 저장 횟수로 나눈다')
    table(['mode', 'saves', 'save mean us', 'save p99 us', 'host KiB/save', 'flush/save', 'fua/save', 'NAND KiB/save'], rows)


def sq(prefixes):
    rows = []
    for p in prefixes:
        raw, meta, out = kv(p + '.raw'), kv(p + '.meta'), {}
        if not raw:
            continue
        for tok in open(p + '.out').read().split():
            if '=' in tok:
                k, v = tok.split('=', 1)
                out[k] = v
        req = num(out, 'requested_bytes') or 1
        dev, res = num(raw, 'bytes_read'), num(out, 'resident_bytes')
        rows.append([os.path.basename(p).replace('lab3-', ''),
                     f'{num(meta, "image_bytes") / 2**20:.1f}',
                     int(num(raw, 'host_reads')), f'{dev / 1e6:.2f}', f'{dev / req:.1f}',
                     f'{res / 1e6:.2f}', f'{res / req:.1f}',
                     out.get('lat_mean_us', '-'), out.get('lat_p50_us', '-'), out.get('lat_p99_us', '-')])
    print('요청: 4 KiB read 500번 = 2.05 MB.  amp = 요청 bytes 대비')
    table(['case', 'image MiB', 'dev reads', 'dev MB', 'read amp', 'cache MB', 'cache amp',
           'lat mean us', 'p50 us', 'p99 us'], rows)


if __name__ == '__main__':
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    cmd, args = sys.argv[1], sys.argv[2:]
    {'sync': sync, 'cost': cost, 'sq': sq}.get(cmd, lambda a: cuts(a[0]))(args)
