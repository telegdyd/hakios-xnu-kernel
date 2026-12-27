#!/usr/bin/env python3
"""Take Apple's FairPlay driver out of an iPhone's kernel, for ours to load (drivers/iokit/FairPlayKext.cpp).

  fairplay_kext.py IOS OUT          IOS: the unpacked restore image (unpack.sh): its kernelcache.*.im4p, which must be
                                    the one its BuildManifest.plist names; OUT: the file the small image holds as
                                    fw/FairPlayIOKit
  fairplay_kext.py --fetch IPSW IOS  the kernel of the IPSW (a file or its URL on Apple's CDN: some 20 MB) into IOS

adid, the daemon that makes the phone's identity for an Apple Account, does its cryptography in the kernel extension
com.apple.driver.FairPlayIOKit. The extension calls the kernel through pointers alone (no branch and no address of its
text leaves it), so with those pointers set to our kernel's functions it runs anywhere. What is done to it here:
  - the instructions of pointer authentication become plain ones, and signed pointers plain pointers;
  - its segments keep their distances (the text reaches the data by them), from a base the kernel chooses;
  - every pointer to Apple's kernel gets a name (fairplay_kext.names), which our kernel looks up. The names go by the
    order of the pointers in the extension, which is one version's: another version is refused.

The file (little endian): the header, then its tables, then the segments' bytes.
  header    8s magic "HKFPKEXT", u32 format, segments, rebases, binds, names, names' bytes, u64 span,
            u64 first constructor, u64 constructors, u64 where the segments' bytes begin
  segment   u64 offset from the base, u64 size, u64 bytes in the file, u32 protection (1 r, 2 w, 4 x), u32 0
  rebase    u32 offset of a pointer that holds an offset from the base
  bind      u32 offset of a pointer, u32 which name
  names     each ending in a 0: "_symbol", "CLASS[n]" (that class's method n), "CLASS[]" (its table), "?address" (not
            known: a call of it is logged and answered with 0)
"""
import ctypes
import ctypes.util
import glob
import hashlib
import os
import plistlib
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, '../../tools/sapd/native/prep')]

KEXT = 'com.apple.driver.FairPlayIOKit'
VERSION = '72.19.0'                     # the one fairplay_kext.names is for
PAGE = 0x4000
FORMAT = 1
STUB = struct.pack('<IIIIQ', 0xd2800007, 0x58000070, 0xd61f0200, 0, 0)  # mov x7, #name; ldr x16, 1f; br x16; 1: .quad


def die(text):
    sys.exit(f'fairplay_kext: {text}')


def der(data, at):
    """The element at AT: (tag, where its contents begin, their length)."""
    tag, size = data[at], data[at + 1]
    at += 2
    if size & 0x80:
        n = size & 0x7f
        size = int.from_bytes(data[at:at + n], 'big')
        at += n
    return tag, at, size


def unpack(im4p):
    """The kernel inside an IM4P."""
    _, at, size = der(im4p, 0)
    end, parts = at + size, []
    while at < end:
        tag, start, n = der(im4p, at)
        parts.append((tag, im4p[start:start + n]))
        at = start + n
    if len(parts) < 4 or parts[1][1] != b'krnl':
        die('not a kernel (IM4P krnl)')
    payload = parts[3][1]
    if payload[:3] != b'bvx':
        return payload
    if len(parts) < 5:
        die('the compressed kernel does not say its size')
    _, start, n = der(parts[4][1], 0)
    _, start, n = der(parts[4][1], start + n)
    size = int.from_bytes(parts[4][1][start:start + n], 'big')
    if not 0 < size < 1 << 28:
        die(f'a kernel of {size} bytes')
    path = os.environ.get('LZFSE_LIB') or ctypes.util.find_library('lzfse')
    if not path:
        die('no LZFSE library (Ubuntu: apt install liblzfse1; or LZFSE_LIB=PATH)')
    lib = ctypes.CDLL(path)
    out = ctypes.create_string_buffer(size + 1)
    lib.lzfse_decode_buffer.restype = ctypes.c_size_t
    lib.lzfse_decode_buffer.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
                                        ctypes.c_void_p]
    if lib.lzfse_decode_buffer(out, size + 1, payload, len(payload), None) != size:
        die('the kernel does not decompress to the size it says')
    return out.raw[:size]


class Collection:
    """A kernel collection: its segments, its extensions and its chained fixups."""

    def __init__(self, data):
        self.data = data
        self.segments, self.entries, self.chains = [], {}, None
        for command, at, _ in self.commands(0):
            if command == 0x19:
                self.segments.append(self.segment(at))
            elif command == 0x80000035:
                va, offset, name = struct.unpack_from('<QQI', data, at + 8)
                self.entries[self.text(at + name)] = (va, offset)
            elif command == 0x80000034:
                self.chains = struct.unpack_from('<I', data, at + 8)[0]
        self.base = self.segments[0][1]

    def commands(self, header):
        magic, _, _, _, count = struct.unpack_from('<IIIII', self.data, header)
        if magic != 0xfeedfacf:
            die('not a 64-bit Mach-O')
        at = header + 32
        for _ in range(count):
            command, size = struct.unpack_from('<II', self.data, at)
            yield command, at, size
            at += size

    def text(self, at):
        return self.data[at:self.data.index(b'\0', at)].decode()

    def segment(self, at):
        """(name, address, size, file offset, file size, protection)"""
        return (self.data[at + 8:at + 24].rstrip(b'\0').decode(), *struct.unpack_from('<QQQQ', self.data, at + 24),
                struct.unpack_from('<I', self.data, at + 60)[0])

    def offset(self, va):
        for _, start, _, offset, size, _ in self.segments:
            if start <= va < start + size:
                return offset + va - start
        die(f'{va:#x} is not in the file')

    def fixups(self, wanted):
        """{address: target} of the pointers whose address WANTED takes."""
        found, starts = {}, self.chains + struct.unpack_from('<I', self.data, self.chains + 4)[0]
        for i in range(struct.unpack_from('<I', self.data, starts)[0]):
            info = struct.unpack_from('<I', self.data, starts + 4 + 4 * i)[0]
            if not info:
                continue
            at = starts + info
            page, form, first, _, pages = struct.unpack_from('<HHQIH', self.data, at + 4)
            if form != 8:       # DYLD_CHAINED_PTR_64_KERNEL_CACHE
                die(f'pointers of form {form}')
            for n in range(pages):
                start = struct.unpack_from('<H', self.data, at + 22 + 2 * n)[0]
                va = self.base + first + n * page + start
                while start != 0xffff:
                    value = struct.unpack_from('<Q', self.data, self.offset(va))[0]
                    if wanted(va):
                        found[va] = self.base + (value & 0x3fffffff)
                    step = value >> 51 & 0xfff
                    if not step:
                        break
                    va += 4 * step
        return found


def leaves(text, va, inside):
    """The first instruction of TEXT, at VA, that branches or points outside the extension, or None."""
    for i, word in enumerate(struct.unpack(f'<{len(text) // 4}I', text)):
        here = va + 4 * i
        if word & 0x7c000000 == 0x14000000:                             # b, bl
            target = here + (((word & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4
            if not inside(target):
                return here
        elif word & 0x9f000000 == 0x90000000:                           # adrp
            pages = ((word >> 5 & 0x7ffff) << 2 | word >> 29 & 3) ^ 0x100000
            target = (here & ~0xfff) + (pages - 0x100000) * 0x1000
            if not inside(target) and not inside(target + 0xfff):
                return here
    return None


def read_names():
    """The names of the extension's pointers to the kernel, in their order, one for each pointer."""
    order = []
    with open(os.path.join(HERE, 'fairplay_kext.names')) as f:
        for line in f:
            words = line.split('#', 1)[0].split()
            if words:
                order.append((words[0], [int(w) for w in words[1:]]))
    slots = {}
    for name, places in order:
        for place in places:
            if place in slots:
                die(f'fairplay_kext.names: pointer {place} has two names')
            slots[place] = name
    if sorted(slots) != list(range(len(slots))):
        die('fairplay_kext.names: a pointer has no name')
    return [slots[i] for i in range(len(slots))]


def convert(kernel):
    from prep_assets import without_pac
    if KEXT not in kernel.entries:
        die(f'the kernel has no {KEXT}')
    header = kernel.entries[KEXT][1]
    segments, sections, version = [], {}, None
    for command, at, _ in kernel.commands(header):
        if command == 0x19:
            segment = kernel.segment(at)
            if segment[0] == '__LINKEDIT' or not segment[2]:
                continue
            segments.append(segment)
            for i in range(struct.unpack_from('<I', kernel.data, at + 64)[0]):
                part = at + 72 + 80 * i
                name = kernel.data[part:part + 16].rstrip(b'\0').decode()
                sections[segment[0], name] = struct.unpack_from('<QQ', kernel.data, part + 32)
        elif command == 0x2a:
            v = struct.unpack_from('<Q', kernel.data, at + 8)[0]
            version = f'{v >> 40}.{v >> 30 & 0x3ff}.{v >> 20 & 0x3ff}'
    if version != VERSION:
        die(f'{KEXT} {version}: fairplay_kext.names is for {VERSION}')

    def inside(va):
        return any(start <= va < start + size for _, start, size, *_ in segments)

    base = min(s[1] for s in segments) & ~(PAGE - 1)
    pointers = kernel.fixups(inside)
    names, order, binds, rebases, images = read_names(), [], [], [], []
    for name, va, size, offset, stored, protection in segments:
        data = bytearray(kernel.data[offset:offset + stored])
        if protection & 4:
            out = leaves(bytes(data[:len(data) & ~3]), va, inside)
            if out is not None:
                die(f'the instruction at {out:#x} leaves the extension')
            for at in range(0, len(data) & ~3, 4):
                word = struct.unpack_from('<I', data, at)[0]
                plain = without_pac(word)
                if plain != word:
                    struct.pack_into('<I', data, at, plain)
        # (its constants are only read: ours are mapped so, as Apple's are once the kernel has started)
        images.append([name, va - base, size, data, {'__DATA': 3, '__TEXT_EXEC': 5}.get(name, 1)])

    def put(va, value):
        for _, start, _, data, _ in images:
            if start <= va - base <= start + len(data) - 8:
                struct.pack_into('<Q', data, va - base - start, value)
                return
        die(f'the pointer at {va:#x} is not in the file')

    outside = [va for va in sorted(pointers) if not inside(pointers[va])]
    if len(outside) != len(names):
        die(f'{len(outside)} pointers to the kernel, fairplay_kext.names has {len(names)}')
    known = {}
    for va, name in zip(outside, names):
        if name == '?':
            name = f'?{pointers[va]:#x}'
        if known.setdefault(pointers[va], name) != name:
            die(f'{pointers[va]:#x} has two names, {known[pointers[va]]} and {name}')
        if name not in order:
            order.append(name)
        binds.append((va - base, order.index(name)))
        put(va, 0)
    if len(known) != len(order):
        die('two pointers of one name go to different places')
    for va in sorted(pointers):
        if inside(pointers[va]):
            rebases.append(va - base)
            put(va, pointers[va] - base)

    # what has no name gets a function of its own: the kernel's `_hakios_fairplay_missing' with the name's number
    end = max(start + size for _, start, size, _, _ in images)
    stubs, stubs_at = bytearray(), (end + PAGE - 1) & ~(PAGE - 1)
    if any(name[0] == '?' for name in order):
        order.append('_hakios_fairplay_missing')
        missing, numbers = len(order) - 1, {}
        for n, name in enumerate(order[:-1]):
            if name[0] == '?':
                numbers[n] = stubs_at + len(stubs)
                code = bytearray(STUB)
                struct.pack_into('<I', code, 0, 0xd2800007 | n << 5)
                stubs += code
                binds.append((stubs_at + len(stubs) - 8, missing))
        for i, (at, n) in enumerate(binds):
            if n in numbers:
                binds[i] = None
                rebases.append(at)
                put(base + at, numbers[n])
        binds = [b for b in binds if b]
        images.append(['stubs', stubs_at, len(stubs), stubs, 5])
        end = stubs_at + len(stubs)

    first, size = sections['__DATA_CONST', '__mod_init_func']
    text = b''.join(name.encode() + b'\0' for name in order)
    tables = b''.join(struct.pack('<I', at) for at in sorted(rebases))
    tables += b''.join(struct.pack('<II', *b) for b in binds) + text
    head = struct.calcsize('<8s6I4Q') + 32 * len(images)
    body = (head + len(tables) + 15) & ~15
    table = b''.join(struct.pack('<QQQII', start, size, len(data), protection, 0)
                     for _, start, size, data, protection in images)
    out = struct.pack('<8s6I4Q', b'HKFPKEXT', FORMAT, len(images), len(rebases), len(binds), len(order), len(text),
                      (end + PAGE - 1) & ~(PAGE - 1), first - base, size // 8, body) + table + tables
    out += bytes(body - len(out)) + b''.join(bytes(data) for _, _, _, data, _ in images)
    said = f'{KEXT} {version}: {len(images)} segments, {len(rebases)} pointers of its own, {len(binds)} to the kernel ' \
           f'({len(order)} names, {sum(n[0] == "?" for n in order)} not known)'
    return out, said


def manifest(ios):
    """The path and the SHA-384 of the kernel in the restore image."""
    with open(os.path.join(ios, 'BuildManifest.plist'), 'rb') as f:
        entry = plistlib.load(f)['BuildIdentities'][0]['Manifest']['KernelCache']
    return entry['Info']['Path'], entry['Digest']


def main():
    if len(sys.argv) == 4 and sys.argv[1] == '--fetch':
        import aea
        name, digest = manifest(sys.argv[3])
        out = os.path.join(sys.argv[3], os.path.basename(name) + '.im4p')
        aea.get(aea.Source(sys.argv[2]), name, out)
        found = [out]
    elif len(sys.argv) == 3 and sys.argv[1][0] != '-':
        name, digest = manifest(sys.argv[1])
        found = glob.glob(os.path.join(sys.argv[1], 'kernelcache.*.im4p'))
        if not found:
            die(f'{sys.argv[1]} has no kernelcache.*.im4p: fairplay_kext.py --fetch IPSW {sys.argv[1]}')
    else:
        sys.exit(__doc__.split('\n\n')[1])
    with open(found[0], 'rb') as f:
        im4p = f.read()
    if len(found) != 1 or hashlib.new('sha384' if len(digest) == 48 else 'sha1', im4p).digest() != digest:
        die(f'{", ".join(found)}: not the kernel BuildManifest.plist names ({name})')
    if sys.argv[1] == '--fetch':
        print(f'{found[0]}: {len(im4p)} bytes, as BuildManifest.plist has it')
        return
    out, said = convert(Collection(unpack(im4p)))
    with open(sys.argv[2], 'wb') as f:
        f.write(out)
    print(f'{said}; {len(out)} bytes')


if __name__ == '__main__':
    main()
