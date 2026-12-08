"""base_policy.py: the baseline for Level 3. One image, xz, 128 KiB blocks (a typical release image)."""


def plan(files, trace, budget):
    return [{'name': 'all', 'comp': 'xz', 'block': 131072, 'files': sorted(files)}]
