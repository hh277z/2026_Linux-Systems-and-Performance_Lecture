#!/usr/bin/env python3
"""mkapps.py <dir>: build the same 'apps' tree on every laptop (seeded), about 2:1 compressible.
Each 4 KiB piece is half random bytes and half text, like code mixed with strings and tables."""
import os, random, sys
out = sys.argv[1]
r = random.Random(13)
words = [b'webos', b'luna', b'service', b'settings', b'picture', b'channel', b'audio', b'launch',
         b'surface', b'manager', b'resource', b'string', b'locale', b'config', b'enable', b'value']
sizes = [64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048]       # KiB
total = 0
for a in range(8):
    d = os.path.join(out, f'app{a}')
    os.makedirs(d, exist_ok=True)
    for f in range(12):
        kib = r.choice(sizes)
        with open(os.path.join(d, f'lib{f:02d}.so'), 'wb') as fp:
            for _ in range(kib // 4):
                rnd = r.randbytes(1536)
                txt = b' '.join(r.choice(words) for _ in range(400))[:2560].ljust(2560, b" ")
                fp.write(rnd + txt)
        total += kib
print(f'{out}: 96 files, {total / 1024:.1f} MiB')
