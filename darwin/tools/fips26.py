#!/usr/bin/env python3
"""corecrypto's FIPS self test passing again on the rewritten dyld shared cache.

usage: [PACSTRIP=FILE] fips26.py CACHE_DIR [ORIGINAL_DIR]       (darwin27/dyld-strip, after pacstrip cache)

At boot launchd runs /usr/libexec/cc_fips_test (boot task "fips", RequireSuccess: a failure stops the
system). Its integrity test computes an HMAC over corecrypto's code and compares it with the value
stored in the library. pacstrip rewrote PAC instructions in that code, so the computed value differs,
and the boot ends with "FIPS_POST failed!". The value of the rewritten code is put here in place of the
stored one; then the file's page hashes are made again (pacstrip resign).

The value is HMAC-SHA256, with a key of zeros, of libcorecrypto's __TEXT,__text and nothing else, and it is
stored in its __TEXT,__fips_hmacs. That was found from the two values a boot of the iPhone 11's 27.2 printed
("In variable", "MAC generated"), and it gives Apple's own value for every cache looked at. It is held against
Apple's each time: ORIGINAL_DIR is the cache as Apple made it, by default the folder dyld beside CACHE_DIR,
and a system where it does not give the value stored there is refused.

PACSTRIP: the pacstrip that resigns, by default arch/arm64/tools/pacstrip (darwin/userland/env.sh builds it).
Run again over a cache that already has the value, it makes the page hashes of that file again: a run that
stopped between the two steps is finished, not taken for done.
"""
import hashlib
import hmac
import importlib.util
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
PACSTRIP = os.environ.get('PACSTRIP') or os.path.join(REPO, 'arch/arm64/tools/pacstrip')
LIBRARY = 'libcorecrypto.dylib'


def system_addresses():
    spec = importlib.util.spec_from_file_location('system_addresses', os.path.join(HERE, 'system-addresses.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def values(directory):
    """(the value of the library's code, the one stored in it, the cache's file with the stored one, where in it)"""
    cache = system_addresses().Cache(directory)
    code = cache.read(*cache.section(LIBRARY, '__TEXT', '__text'))
    at, size = cache.section(LIBRARY, '__TEXT', '__fips_hmacs')
    if size != 32 or not code:
        sys.exit(f'fips26: {directory}: {LIBRARY}: __fips_hmacs is {size} bytes, not one value')
    return (hmac.new(b'\0', code, hashlib.sha256).digest(), cache.read(at, size), *cache.place(at))


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    directory = sys.argv[1]
    original = sys.argv[2] if len(sys.argv) == 3 else os.path.join(os.path.dirname(os.path.abspath(directory)), 'dyld')
    # (before a byte is written: a value replaced and its pages not hashed again is a cache dyld refuses)
    if not os.access(PACSTRIP, os.X_OK):
        sys.exit(f'fips26: no pacstrip at {PACSTRIP} (darwin/userland/env.sh builds it; or PACSTRIP=FILE)')
    if not os.path.isdir(original):
        sys.exit(f'fips26: no cache as Apple made it at {original}, to hold the calculation against (ORIGINAL_DIR)')
    computed, stored, _, _ = values(original)
    if computed != stored:
        sys.exit(f'fips26: {original}: this system stores {stored.hex()}, and the calculation here gives {computed.hex()}: '
                 'its test is another one')
    computed, stored, path, at = values(directory)
    name = os.path.basename(path)
    if computed == stored:
        print(f'fips26: {name} has the value of its code already: its page hashes made again')
    else:
        with open(path, 'r+b') as f:
            f.seek(at)
            f.write(computed)
        print(f'fips26: {name} at {at:#x}: {stored.hex()[:16]}... replaced by the value of the rewritten code, {computed.hex()[:16]}...')
    subprocess.run([PACSTRIP, 'resign', str(path)], check=True)


if __name__ == '__main__':
    main()
