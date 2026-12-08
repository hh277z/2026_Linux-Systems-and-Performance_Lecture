#!/usr/bin/env python3
"""l3_build.py <policy.py> <apps dir> <trace> <budget MiB> <out dir>

Calls plan() in the policy file, checks the plan, builds one SquashFS image per partition with
mksquashfs and writes:
  <out>/<part>.img   the images
  <out>/layout.txt   part compressor block image_bytes offset (offsets are 1 MiB aligned on the eMMC)
  <out>/map.txt      trace name, path under /mnt/sq, compressor (for bin/replay)
"""
import importlib.util, os, shutil, subprocess, sys

COMPS = ('xz', 'lz4', 'none')
BLOCKS = [2 ** k for k in range(12, 21)]          # 4 KiB .. 1 MiB


def die(msg):
    print('PLAN ERROR: ' + msg)
    sys.exit(3)


def main():
    pol, apps, trace_path, budget_mb, out = sys.argv[1:6]
    spec = importlib.util.spec_from_file_location('imgpolicy', pol)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    files = {}
    for root, _, names in os.walk(apps):
        for n in names:
            p = os.path.join(root, n)
            files[os.path.relpath(p, apps)] = os.path.getsize(p)
    trace = []
    for line in open(trace_path):
        if line.startswith('#') or not line.strip():
            continue
        n, o, l = line.split()
        trace.append((n, int(o), int(l)))
    parts = m.plan(dict(files), list(trace), int(float(budget_mb) * 2 ** 20))
    if not isinstance(parts, list) or not 1 <= len(parts) <= 2:
        die('plan() must return a list of 1 or 2 partitions')
    seen = {}
    for p in parts:
        for k in ('name', 'comp', 'block', 'files'):
            if k not in p:
                die(f'partition without "{k}"')
        if not str(p['name']).isidentifier():
            die(f'bad partition name {p["name"]!r}')
        if p['comp'] not in COMPS:
            die(f'{p["name"]}: comp must be one of {COMPS}')
        if p['block'] not in BLOCKS:
            die(f'{p["name"]}: block must be a power of two from 4096 to 1048576')
        for f in p['files']:
            if f not in files:
                die(f'{p["name"]}: no such file {f}')
            if f in seen:
                die(f'{f} is in {seen[f]} and {p["name"]}')
            seen[f] = p['name']
    if len(seen) != len(files):
        die(f'{len(files) - len(seen)} files are in no partition')
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    off, lay, mp = 0, [], []
    for p in parts:
        stage = os.path.join(out, 'stage', p['name'])
        for f in p['files']:
            dst = os.path.join(stage, f)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            try:
                os.link(os.path.join(apps, f), dst)
            except OSError:
                shutil.copy(os.path.join(apps, f), dst)
            mp.append(f'{f} /mnt/sq/{p["name"]}/{f} {p["comp"]}')
        img = os.path.join(out, p['name'] + '.img')
        cmd = ['mksquashfs', stage, img, '-b', str(p['block']), '-noappend', '-quiet', '-no-progress', '-all-root']
        cmd += ['-noI', '-noD', '-noF', '-noX'] if p['comp'] == 'none' else ['-comp', p['comp']]
        print('$ ' + ' '.join(cmd[:2] + [os.path.basename(img)] + cmd[3:]))
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        size = os.path.getsize(img)
        lay.append(f'{p["name"]} {p["comp"]} {p["block"]} {size} {off}')
        print(f'  {p["name"]}: {len(p["files"])} files, {sum(files[f] for f in p["files"]) / 2**20:.1f} MiB -> image {size / 2**20:.2f} MiB')
        off += (size + 2 ** 20 - 1) // 2 ** 20 * 2 ** 20
    shutil.rmtree(os.path.join(out, 'stage'))
    open(os.path.join(out, 'layout.txt'), 'w').write('\n'.join(lay) + '\n')
    open(os.path.join(out, 'map.txt'), 'w').write('\n'.join(mp) + '\n')


if __name__ == '__main__':
    main()
