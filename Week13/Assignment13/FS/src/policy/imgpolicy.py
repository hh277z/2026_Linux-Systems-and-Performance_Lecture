"""imgpolicy.py: Level 3. Decide how the app files are packed into read-only SquashFS images.

plan(files, trace, budget) returns 1 or 2 partitions. Each partition is a dict:
    name   a short name (the image is mounted on /mnt/sq/<name>)
    comp   'xz', 'lz4' or 'none' (uncompressed)
    block  SquashFS block size in bytes, a power of two from 4096 to 1048576
    files  the files in this image; every file goes to exactly one partition

Arguments
    files   {name: size in bytes} for every file, e.g. 'app3/lib07.so'
    trace   [(name, offset, length), ...]: the reads of a cold launch (conf/launch.trace)
    budget  bytes: the images together must not be larger

This version packs everything into one image the way a release build often does: xz with
128 KiB blocks. It is the smallest image, and the most expensive launch (Week 13 lab, exercise 3).
tools/l3_check.sh builds your plan, replays the trace with a cold cache and scores it.
"""


def plan(files, trace, budget):
    return [{'name': 'all', 'comp': 'xz', 'block': 131072, 'files': sorted(files)}]
