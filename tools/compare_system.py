"""Measure changed system-image regions in retained full builds, read-only."""

import argparse
import hashlib
import json
from pathlib import Path
from time import perf_counter


MIB = 1 << 20


def verified_image(build):
    record = json.loads((build / 'build.json').read_text())
    image = build / 'system.apfs'
    entry = record['files'].get(image.name)
    if record.get('kernel_only') or not entry:
        raise ValueError(f'{build}: expected a full build')
    size = image.stat().st_size
    if not size or size != entry['size']:
        raise ValueError(f'{image}: invalid size')
    digest = hashlib.sha256()
    with image.open('rb') as stream:
        for chunk in iter(lambda: stream.read(4 * MIB), b''):
            digest.update(chunk)
    if digest.hexdigest() != entry['sha256']:
        raise ValueError(f'{image}: SHA-256 mismatch')
    return image, size, record['board']


def compare(old, new, size, region):
    """Count whole target regions, clipping both reads at the target end."""
    changed = ranges = largest = run = 0
    with old.open('rb') as before, new.open('rb') as after:
        for offset in range(0, size, region):
            length = min(region, size - offset)
            target = after.read(length)
            if len(target) != length:
                raise ValueError(f'{new}: short read at {offset}')
            if before.read(length) == target:
                run = 0
                continue
            if not run:
                ranges += 1
            run += length
            largest = max(largest, run)
            changed += length
    return changed, ranges, largest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('old', type=Path, help='baseline build directory')
    parser.add_argument('new', type=Path, nargs='?', help='target build (omit for self-control)')
    parser.add_argument('--change', help='system change between builds')
    args = parser.parse_args()
    try:
        old, baseline, board = verified_image(args.old)
        new, size, other = verified_image(args.new) if args.new else (old, baseline, board)
        if board != other:
            parser.error('builds are for different boards')
        control = old.samefile(new)
        print(f'{board}: {old.parent.name} ({baseline} bytes) -> {new.parent.name} ({size} bytes)')
        print('Self-comparison' if control else args.change or 'Change unspecified')
        print(f'Added bytes: {max(0, size - baseline)}, excluded old tail: {max(0, baseline - size)}')
        print('MiB  changed_bytes  target_pct  ranges  largest_bytes  seconds')
        for mib in (1, 4, 16, 64):
            start = perf_counter()
            changed, ranges, largest = compare(old, new, size, mib * MIB)
            elapsed = perf_counter() - start
            print(f'{mib:3} {changed:14} {100 * changed / size:11.6f} {ranges:7} '
                  f'{largest:14} {elapsed:8.3f}', flush=True)
            if control and changed:
                parser.error('self-comparison failed')
    except (OSError, KeyError, ValueError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
