#!/usr/bin/env python3
"""The addresses in Apple's shared cache that our libraries use, for the very system an image is made from.

Two systems can have one build number and other caches: 27.2 is 24B119 on the iPhone 11 and on the iPad 9 both, and no
address of one is right in the other. So a system is told by its cache's UUID (the one in the cache's header), and each
has a file of its own in darwin/systems/.

  system-addresses.py header IOS OUT.h          OUT.h: a #define for each address, for the system unpacked in IOS
                                                (darwin/userland/inj26.sh); stops when darwin/systems/ has none for it
  system-addresses.py check IOS                 each address against the cache's own symbols
  system-addresses.py find KNOWN-IOS IOS OUT    a file for the system in IOS, from the one of KNOWN-IOS: each function is
                                                found by its instructions in the new cache, and data by the code that uses it
  system-addresses.py name IOS IMAGE 0xADDRESS  the symbol there, for a new line of a file

A file of darwin/systems/:

  product iPhone12,1                            what it is, for people (and with `build`, how it is found while its
  build   24B119                                cache's UUID is not known: cache unknown)
  cache   555bfdaad93031aca915d472c273c527
  address NAME 0x2274356b8 IMAGE SYMBOL[+0xOFFSET]
                                                IMAGE: the end of its path, as much as makes it the only one; SYMBOL: - where
                                                the cache has no name for it (Apple redacts many). A slot of the
                                                cache's own, outside any image: the IMAGE whose code uses it
  absent  NAME why                              this system has none: NAME is 0, and the code that would use it is left out

Every file names the same addresses, so a new one cannot be forgotten in one of them.
"""
import bisect
import mmap
import os
import plistlib
import re
import struct
import sys
from pathlib import Path

SYSTEMS = Path(__file__).resolve().parents[1] / 'systems'
LC_SEGMENT_64, LC_SYMTAB = 0x19, 0x2
N_STAB, N_TYPE, N_SECT = 0xE0, 0x0E, 0x0E


def die(text):
    sys.exit(f'system-addresses: {text}')


class System:
    """a file of darwin/systems/"""
    def __init__(self, path):
        self.path, self.addresses, self.absent = path, {}, {}
        for number, line in enumerate(path.read_text().splitlines(), 1):
            words = line.split('#', 1)[0].split(None, 4)
            if not words:
                continue
            if words[0] in ('product', 'build', 'cache') and len(words) == 2:
                setattr(self, words[0], words[1])
            elif words[0] == 'address' and len(words) == 5 and re.fullmatch('0x[0-9a-f]+', words[2]):
                self.addresses[words[1]] = (int(words[2], 16), words[3], words[4].strip())
            elif words[0] == 'absent' and len(words) >= 3:
                self.absent[words[1]] = ' '.join(words[2:])
            else:
                die(f'{path}:{number}: not understood: {line}')
        for key in ('product', 'build', 'cache'):
            if not hasattr(self, key):
                die(f'{path}: no {key}')
        both = self.addresses.keys() & self.absent.keys()
        if both:
            die(f'{path}: {", ".join(sorted(both))}: both an address and absent')

    def names(self):
        return self.addresses.keys() | self.absent.keys()


def systems():
    found = [System(p) for p in sorted(SYSTEMS.glob('*.conf'))]
    if not found:
        die(f'{SYSTEMS}: no system')
    everything = set().union(*(s.names() for s in found))
    for s in found:
        missing = everything - s.names()
        if missing:
            die(f'{s.path}: {", ".join(sorted(missing))}: in another system\'s file and not here (an address, or absent)')
    return found


def identity(ios):
    """the cache's UUID, the products and the build of an unpacked system"""
    # (the rewritten cache, the one that goes into the image; pacstrip leaves the UUID as it was)
    cache = next((c for c in (Path(ios) / d / 'dyld_shared_cache_arm64e' for d in ('dyld-strip', 'dyld')) if c.is_file()), None)
    if cache is None:
        die(f'{ios}: no shared cache')
    with open(cache, 'rb') as f:
        head = f.read(0x68)
    if head[:7] != b'dyld_v1':
        die(f'{ios}: no shared cache')
    manifest = plistlib.loads((Path(ios) / 'BuildManifest.plist').read_bytes())
    return head[0x58:0x68].hex(), manifest['SupportedProductTypes'], manifest['ProductBuildVersion']


def system_of(ios):
    uuid, products, build = identity(ios)
    found = systems()
    for s in found:
        if s.cache == uuid:
            return s
    for s in found:
        if s.cache == 'unknown' and s.product in products and s.build == build:
            return s
    die(f'{ios}: {products[0]} {build}, cache {uuid}: no file in {SYSTEMS} has this cache. Another system\'s addresses are '
        'never right in it, same build number or not: make its file (system-addresses.py find)')


class Cache:
    """the shared cache in a directory: its memory, and its images' symbols"""
    def __init__(self, directory):
        self.maps, self.symbols, self.files = [], None, {}
        main = None
        for f in sorted(Path(directory).iterdir()):
            if not f.name.startswith('dyld_shared_cache_arm64e') or f.name.endswith(('.map', '.atlas', '.a2s')):
                continue
            with open(f, 'rb') as handle:
                data = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
            if data[:7] != b'dyld_v1':
                continue
            if f.name == 'dyld_shared_cache_arm64e':
                main = data
            if f.name.endswith('.symbols'):
                self.symbols = data
                continue
            at, count = struct.unpack_from('<II', data, 0x10)
            for i in range(count):
                address, size, offset = struct.unpack_from('<QQQ', data, at + 32 * i)
                self.maps.append((address, size, data, offset))
                self.files[address] = f
        if main is None:
            die(f'{directory}: no shared cache')
        self.maps.sort(key=lambda m: m[0])
        self.starts = [m[0] for m in self.maps]
        at, count = struct.unpack_from('<II', main, 0x1C0)
        self.images = {}                # path: its header's address
        for i in range(count):
            address, _, _, path = struct.unpack_from('<QQQI', main, at + 32 * i)
            self.images[main[path:main.find(b'\0', path)].decode()] = address
        self._segments, self._tables, self._text = {}, {}, {}

    def read(self, address, size):
        i = bisect.bisect_right(self.starts, address) - 1
        if i < 0 or address + size > self.maps[i][0] + self.maps[i][1]:
            return None
        start, _, data, offset = self.maps[i]
        return data[offset + address - start: offset + address - start + size]

    def place(self, address):
        """(the cache's file that has ADDRESS, where in it)"""
        start, size, _, offset = self.maps[bisect.bisect_right(self.starts, address) - 1]
        if not start <= address < start + size:
            die(f'{address:#x} is not in the cache')
        return self.files[start], offset + address - start

    def path(self, image):
        """the one path that ends in IMAGE, or None"""
        found = [p for p in self.images if p.endswith('/' + image.lstrip('/'))]
        if len(found) > 1:
            die(f'{image}: {", ".join(found)}: write more of its path')
        return found[0] if found else None

    def segments(self, image):
        """(name, address, size) of the image's segments, its symbol table's command, and where its linkedit is"""
        if image not in self._segments:
            base = self.images.get(self.path(image))
            if base is None:
                die(f'no image {image} in the cache')
            count, size = struct.unpack_from('<II', self.read(base, 32), 16)
            commands, at, found, table, link = self.read(base + 32, size), 0, [], None, None
            for _ in range(count):
                command, length = struct.unpack_from('<II', commands, at)
                if command == LC_SEGMENT_64:
                    name = commands[at + 8:at + 24].rstrip(b'\0').decode()
                    address, extent, offset = struct.unpack_from('<QQQ', commands, at + 24)
                    found.append((name, address, extent))
                    if name == '__LINKEDIT':
                        link = address - offset
                elif command == LC_SYMTAB:
                    table = struct.unpack_from('<IIII', commands, at + 8)
                at += length
            self._segments[image] = found, table, link
        return self._segments[image]

    def section(self, image, segment, name):
        """(address, size) of a section of the image"""
        base = self.images.get(self.path(image))
        if base is None:
            die(f'no image {image} in the cache')
        count, size = struct.unpack_from('<II', self.read(base, 32), 16)
        commands, at = self.read(base + 32, size), 0
        for _ in range(count):
            command, length = struct.unpack_from('<II', commands, at)
            if command == LC_SEGMENT_64:
                for i in range(struct.unpack_from('<I', commands, at + 64)[0]):
                    here = at + 72 + 80 * i
                    if commands[here:here + 32] == name.encode().ljust(16, b'\0') + segment.encode().ljust(16, b'\0'):
                        return struct.unpack_from('<QQ', commands, here + 32)
            at += length
        die(f'{image} has no section {segment},{name}')

    def table(self, image):
        """the image's symbols, [(address, name)], exported and local"""
        if image in self._tables:
            return self._tables[image]
        out = set()
        _, table, link = self.segments(image)

        def take(lists, count, strings):
            for k in range(count):
                string, kind, _, _, value = struct.unpack_from('<IBBHQ', lists, 16 * k)
                if not kind & N_STAB and kind & N_TYPE == N_SECT and value:
                    out.add((value, strings(string)))
        if table and link is not None:
            lists, text = self.read(link + table[0], table[1] * 16), self.read(link + table[2], table[3])
            if lists and text:
                take(lists, table[1], lambda s: text[s:text.find(b'\0', s)].decode(errors='replace'))
        if self.symbols is not None:
            s = self.symbols
            base = struct.unpack_from('<Q', s, 0x48)[0]
            lists, _, strings, _, entries, count = struct.unpack_from('<IIIIII', s, base)
            wanted = self.images[self.path(image)] - self.maps[0][0]
            for e in range(count):
                image_at, first, number = struct.unpack_from('<QII', s, base + entries + 16 * e)
                if image_at == wanted:
                    at = base + lists + 16 * first

                    def local(string):
                        start = base + strings + string
                        return s[start:s.find(b'\0', start)].decode(errors='replace')
                    take(s[at:at + 16 * number], number, local)
        self._tables[image] = sorted(out)
        return self._tables[image]

    def where(self, image, text):
        """SYMBOL[+0xOFFSET] of IMAGE as an address: every one it can be (a name may be there more than once)"""
        found = re.fullmatch(r'(.*?)(?:\+(0x[0-9a-f]+))?', text)
        offset = int(found.group(2), 16) if found.group(2) else 0
        return [value + offset for value, name in self.table(image) if name == found.group(1)]

    def is_code(self, image, address):
        return any(name.startswith('__TEXT') and start <= address < start + size
                   for name, start, size in self.segments(image)[0])

    def text(self, image):
        """(address, bytes) of the image's code"""
        if image not in self._text:
            address, size = next((a, n) for name, a, n in self.segments(image)[0] if name == '__TEXT')
            self._text[image] = address, self.read(address, size & ~3)
        return self._text[image]

    def users(self, image, address, within=3):
        """(where an adrp and one of the WITHIN instructions after it make ADDRESS in the image's code, where that one is)"""
        start, text = self.text(image)
        out = []
        for m in re.finditer(rb'[\x90\xb0\xd0\xf0]', text):
            at = m.start() - 3
            if at & 3 or at + 64 > len(text):
                continue
            words = struct.unpack_from('<16I', text, at)
            if page_of(words[0], start + at) != address & ~0xFFF:
                continue
            for j in range(1, within + 1):
                if made_by(words[0], words[j]) == address & 0xFFF:
                    out.append((start + at, start + at + 4 * j))
                    break
        return out

    def made_at(self, first, second):
        """the address an adrp at FIRST and the instruction at SECOND make"""
        a, b = (struct.unpack('<I', self.read(x, 4))[0] for x in (first, second))
        if a & 0x9F000000 != 0x90000000 or made_by(a, b) is None:
            return None
        return page_of(a, first) + made_by(a, b)


def page_of(adrp, at):
    far = adrp >> 29 & 3 | (adrp >> 5 & 0x7FFFF) << 2
    return (at & ~0xFFF) + (((far ^ 1 << 20) - (1 << 20)) << 12)


def made_by(adrp, word):
    """what an instruction after an adrp adds to its page: add, or a load or store with an unsigned offset"""
    if word >> 5 & 31 != adrp & 31:
        return None
    if word & 0xFFC00000 == 0x91000000:
        return word >> 10 & 0xFFF
    if word & 0x3B000000 == 0x39000000:
        size = 4 if word & 0x04800000 == 0x04800000 else word >> 30
        return (word >> 10 & 0xFFF) << size
    return None


def masked(word):
    """an instruction without what the place of things decides: branches' and adr(p)'s distances, and the low 12 bits that
    follow an adrp (add, and loads and stores with an unsigned offset)"""
    if word & 0x7C000000 == 0x14000000:         # b, bl
        return word & 0xFC000000
    if word & 0x1F000000 == 0x10000000:         # adr, adrp
        return word & 0x9F00001F
    if word & 0x7F800000 == 0x11000000 or word & 0x3B000000 == 0x39000000:      # add immediate; ldr, str immediate
        return word & 0xFFC003FF
    return word


def same_code(known, new, image, address):
    """(where the code at ADDRESS of the known cache's IMAGE is in the new one's, how many instructions are alike, of how
    many), or None. The longest run of instructions that no place changes is searched for, and what is round it compared."""
    (start, ours), (base, theirs) = known.text(image), new.text(image)
    at = address - start
    raw = struct.unpack_from(f'<{min(64, (len(ours) - at) // 4)}I', ours, at)
    want = [masked(w) for w in raw]
    runs, run = [], 0
    for i, w in enumerate(raw + (None,)):
        if w is not None and want[i] == w:
            run += 1
        elif run:
            runs.append((run, i - run))
            run = 0
    if not runs or max(runs)[0] < 2:
        return None
    length, first = max(runs, key=lambda r: (r[0], -r[1]))
    needle, scores, hit = ours[at + 4 * first:at + 4 * (first + length)], [], -1
    while (hit := theirs.find(needle, hit + 1)) >= 0:
        there = hit - 4 * first
        if hit & 3 or there < 0 or there + 4 * len(want) > len(theirs):
            continue
        words = struct.unpack_from(f'<{len(want)}I', theirs, there)
        scores.append((sum(masked(w) == x for w, x in zip(words, want)), there))
    if not scores:
        return None
    # (equals: functions compiled from the same text. The one as far from the image's start as the known one is ours)
    top = max(scores)[0]
    best = [there for score, there in scores if score == top]
    if len(best) > 1:
        best = [there for there in best if there == at]
    return (base + best[0], top, len(want)) if best else None


def found(known, new, image, address, symbol):
    """(the new address of a known one or None, how it was found)"""
    if new.path(image) is None:
        return None, 'the new cache has no such image'
    if known.is_code(image, address) and address % 4 == 0:
        hit = same_code(known, new, image, address)
        if hit and hit[1] >= hit[2] * 3 // 4:
            return hit[0], f'{hit[1]} of {hit[2]} instructions alike'
        return None, f'only {hit[1]} of {hit[2]} instructions alike at {hit[0]:#x}' if hit else 'no such code'
    places = new.where(image, symbol) if symbol != '-' else []
    answers = set()
    # (right behind each other first: further on the register may be another's by then)
    for first, second in (known.users(image, address) or known.users(image, address, 15))[:200]:
        # (the code from 8 instructions before: an adrp and what follows it are nothing by themselves)
        hit = same_code(known, new, image, first - 32)
        if hit and hit[1] >= hit[2] * 3 // 4:
            answers.add(new.made_at(hit[0] + 32, hit[0] + 32 + second - first))
    answers.discard(None)
    if len(answers) == 1 and (not places or answers == set(places)):
        return answers.pop(), 'by the code that uses it' + (' and its name' if places else '')
    if not answers and len(places) == 1:
        return places[0], 'by its name'
    return None, f'{len(places)} places by name, {len(answers)} by the code that uses it'


def header(ios, out):
    s = system_of(ios)
    lines = [f'/* {s.product} {s.build}: darwin/systems/{s.path.name}, written by darwin/tools/system-addresses.py.',
             ' * An address that is 0: this system has none, and what would use it is left out. */', '#pragma once']
    uuid = bytes.fromhex(s.cache) if s.cache != 'unknown' else bytes(1)
    lines += [f'#define HAKIOS_SYSTEM "{s.product} {s.build}"',
              f'#define HAKIOS_CACHE_UUID {{ {", ".join(f"0x{b:02x}" for b in uuid)} }}']
    lines += [f'#define {name} {s.addresses[name][0]:#x}UL' if name in s.addresses else f'#define {name} 0UL'
              for name in sorted(s.names())]
    text = '\n'.join(lines) + '\n'
    out = Path(out)
    if not out.is_file() or out.read_text() != text:
        out.write_text(text)
    print(f'system-addresses: {s.product} {s.build}, cache {s.cache[:8]}: {len(s.addresses)} addresses, {len(s.absent)} absent')


def check(ios):
    s, cache, bad, unnamed = system_of(ios), Cache(Path(ios) / 'dyld'), 0, 0
    for name, (address, image, symbol) in sorted(s.addresses.items()):
        if symbol == '-':
            unnamed += 1
            if not any(start <= address < start + size for _, start, size in cache.segments(image)[0]) and \
                    not cache.users(image, address):
                bad += 1
                print(f'  WRONG {name}: {address:#x} is not in {image}, nor does its code use it')
            continue
        places = cache.where(image, symbol)
        if address not in places:
            bad += 1
            print(f'  WRONG {name}: {address:#x}, but {symbol} of {image} is at {", ".join(map(hex, places)) or "no address"}')
    print(f'system-addresses: {s.path.name}: {bad} of {len(s.addresses)} addresses wrong ({unnamed} have no name in the cache)')
    return bad


def find(known_ios, ios, out):
    s, known, new = system_of(known_ios), Cache(Path(known_ios) / 'dyld'), Cache(Path(ios) / 'dyld')
    uuid, products, build = identity(ios)
    lines, missing, moved = [], 0, 0
    for line in s.path.read_text().splitlines():
        words = line.split(None, 2)
        if words[:1] in (['product'], ['build'], ['cache']):
            line = f'{words[0]:<7} ' + {'product': products[0], 'build': build, 'cache': uuid}[words[0]]
        elif words[:1] == ['address']:
            name = words[1]
            address, image, symbol = s.addresses[name]
            there, how = found(known, new, image, address, symbol)
            missing += there is None
            moved += there not in (None, address)
            print(f'  {"LOOK" if there is None else "same" if there == address else "ok  "} {name} {there or 0:#x}: {image} {symbol}: {how}')
            line = f'absent  {name} not found: {image} {symbol}: {how}' if there is None else \
                f'address {name} {there:#x} {image} {symbol}'
        lines.append(line)
    Path(out).write_text('\n'.join(lines) + '\n')
    print(f'system-addresses: {out}: {len(s.addresses) - missing} found, {moved} of them elsewhere than in {s.product}; {missing} to look at')


def name_of(ios, image, address):
    cache = Cache(Path(ios) / 'dyld')
    table = cache.table(image)
    i = bisect.bisect_right(table, (address, '\uffff')) - 1
    names = [n for a, n in table if i >= 0 and a == table[i][0]]
    print(f'{address:#x} {cache.path(image)}: ' + (f'{names[0]}+{address - table[i][0]:#x}' if names else 'no name'))


def main():
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == 'header':
        header(a[1], a[2])
    elif len(a) == 2 and a[0] == 'check':
        sys.exit(1 if check(a[1]) else 0)
    elif len(a) == 4 and a[0] == 'find':
        find(a[1], a[2], a[3])
    elif len(a) == 4 and a[0] == 'name':
        name_of(a[1], a[2], int(a[3], 16))
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
