#!/usr/bin/env python3
"""mktrace.py <apps dir> <out> [seed]: a cold app-launch read trace (the same on every laptop).

Four apps start one after another. Each one loads six of its twelve libraries: it reads the
first 8 KiB (headers), then page faults hit random 4 KiB pages, about one per 64 KiB of the
library. A line is: <file> <offset> <length>."""
import os, random, sys
apps, out = sys.argv[1], sys.argv[2]
r = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 2026)
lines = []
for a in r.sample(range(8), 4):
    for f in sorted(r.sample(range(12), 6)):
        name = f'app{a}/lib{f:02d}.so'
        size = os.path.getsize(os.path.join(apps, name))
        pages = size // 4096
        lines += [(name, 0, 4096), (name, 4096, 4096)]
        for p in sorted(r.sample(range(2, pages), max(4, size // 65536))):
            lines.append((name, p * 4096, 4096))
with open(out, 'w') as fp:
    fp.write('# file offset length: a cold launch of four apps (tools/mktrace.py)\n')
    for n, o, l in lines:
        fp.write(f'{n} {o} {l}\n')
files = {n for n, _, _ in lines}
hot = sum(os.path.getsize(os.path.join(apps, n)) for n in files)
print(f'{out}: {len(lines)} reads, {len(lines) * 4096 / 2**20:.1f} MiB requested, {len(files)} files ({hot / 2**20:.1f} MiB)')
