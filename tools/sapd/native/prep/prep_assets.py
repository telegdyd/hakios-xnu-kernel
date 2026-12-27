#!/usr/bin/env python3
"""
prep_assets.py — Offline Asset Preparation Tool for Native ARM64 sapd (T1.1)

Takes the 7 pinned macOS 27 (26A434) arm64e assets from ipatool's cache,
verifies their SHA-256 digests and sizes, strips ARM64e PAC instructions
from all instruction sections of the 6 Mach-O files, copies CoreFP.icxs
untouched, and emits compact packed binary .reloc sidecars strictly matching
include/sapd_reloc.h.

Stdlib only — zero external dependencies.
"""

import hashlib
import os
import shutil
import struct
import sys

# ---------------------------------------------------------------------------
# Pinned macOS 27 (26A434) arm64e assets (from ipatool internal/sap/assets)
# ---------------------------------------------------------------------------
PINNED_ASSETS = {
    "AppleMediaServices": (
        14813888,
        "95f4558aa2c0ccd9f96ed479e336b630b46bf4b4e0baabc1c1ac8c7d55e21ab4",
    ),
    "commerce": (
        2735088,
        "c4b2088dd39aeb353f59cb57597902e8317aec66ae7da0414b03c5f932771343",
    ),
    "adid": (
        3047808,
        "43419a206c28bc93ecb8884256088d18306a0a462350f83adbced8e60a94e390",
    ),
    "CoreFP": (
        30764976,
        "afbc123e688a822d980d5816cc2b52f69fde669d1dca92cf85627e1cbee587f6",
    ),
    "CoreFP.icxs": (
        7365344,
        "cb8f55330ec567da3e692dab5f5388bed0312dd9093340477c5759078cc2aa7b",
    ),
    "fairplayd": (
        17389744,
        "1e58d37e9602dd0ca5e24b14762063b6c310248b4d3a94272771d815e4ea1784",
    ),
    "FairPlayIOKit": (
        2132320,
        "47452960ec010d3a80b02cceec73a65f8a9758850fd0fb7b2fdac7a5d1b81025",
    ),
    "AppleAccount": (
        4771992,
        "3ce4f8abcfadbd1728983b7f55b23098ef2ac14a3ea6f821d43e47dd79bbd145",
    ),
}

# ---------------------------------------------------------------------------
# macOS 27 (26A434) shared-cache references used by AppleMediaServices
# (from ipatool internal/sap/machine/macos27.go)
# ---------------------------------------------------------------------------
MACOS27_SC_FUNCTIONS = {
    0x0000000180675CE8: "_malloc",
    0x00000001806766F0: "_free",
    0x00000001806CF570: "_dispatch_once",
    0x000000018071ACC8: "_sysctlbyname",
    0x000000018071BEC4: "_gettimeofday",
    0x0000000180721FB8: "_arc4random",
    0x00000001807238A4: "___memset_chk",
    0x00000001807903C4: "_abort",
    0x0000000180849604: "___error",
    0x0000000180889BC4: "_pthread_once",
    0x000000018088A6F8: "_pthread_rwlock_unlock",
    0x000000018088A7C0: "_pthread_rwlock_wrlock",
    0x000000018088B2D8: "_pthread_rwlock_init",
    0x0000000180894B40: "_strlen",
    0x00000001808CF540: "_CFStringCreateWithCString",
    0x00000001808D4200: "_CFStringGetLength",
    0x00000001808D44DC: "_CFStringGetCString",
    0x00000001808D7278: "_CFRelease",
    0x00000001808E89E8: "_CFDataGetLength",
    0x0000000184D6B4CC: "_IOServiceMatching",
    0x0000000184D6C168: "_IOServiceGetMatchingServices",
    0x0000000184D6C4FC: "_IOIteratorNext",
    0x0000000184D6CB50: "_IOObjectRelease",
}

MACOS27_SC_SLOTS = {
    0x00000001E02205C0: "___stack_chk_guard",
    0x00000001E800C958: "___chkstk_darwin",
}

# Additional macOS 27 (26A434) shared-cache references used by AppleAccount NAC
# (after NamiOS phone/store/naminacd.mm)
MACOS27_AA_SC_FUNCTIONS = {
    0x000000018069373C: "_malloc_type_malloc",
    0x000000018071A0A4: "___snprintf_chk",
    0x000000018071ACA0: "___memcpy_chk",
    0x0000000180721B44: "_time",
    0x0000000180723148: "___strcpy_chk",
    0x00000001807257E8: "_sscanf",
    0x0000000180727CD4: "_arc4random_uniform",
    0x0000000180849164: "_getpid",
    0x000000018084A8FC: "_proc_pidpath",
    0x0000000180894AA0: "__platform_strnlen",
    0x0000000184D6CB74: "_IOServiceOpen",
    0x0000000184D6DDB0: "_IOConnectCallStructMethod",
    0x0000000184D91264: "_IOMasterPort",
    0x00000001A0103810: "_CFGetTypeID",
    0x00000001A0103900: "_CFRelease",
    0x00000001A0103BF0: "_MGCopyAnswer",
    0x00000001A0104940: "___stack_chk_fail",
    0x00000001A0104E60: "_dispatch_once",
    0x00000001A0104FE0: "_free",
    0x00000001A0105380: "_malloc_type_malloc",
    0x00000001A0106540: "_free",
    0x00000001A0108050: "_CFDataGetBytes",
    0x00000001A0108060: "_CFDataGetLength",
    0x00000001A0108070: "_CFDataGetTypeID",
    0x00000001A010B480: "_CFStringGetTypeID",
    0x00000001A010B810: "_IOObjectRelease",
    0x00000001A010B850: "_IORegistryEntryCreateCFProperty",
    0x00000001A010B860: "_IORegistryEntryFromPath",
    0x00000001A010BED0: "_CFStringGetCString",
    0x00000001A010BEE0: "_CFStringGetLength",
    0x00000001A010BEF0: "_CFStringGetMaximumSizeForEncoding",
    0x00000001A010C070: "_ccdigest_init",
    0x00000001A010C080: "_ccdigest_update",
    0x00000001A010C170: "_ccsha256_di",
    0x00000001A0115F00: "_CFStringCreateWithCStringNoCopy",
}

MACOS27_AA_SC_SLOTS = {
    0x00000001E01B0BF0: "_kCFAllocatorDefault",
    0x00000001E01B0C10: "_kCFAllocatorNull",
    0x00000001E01BEE30: "_kIOMainPortDefault",
}

# ---------------------------------------------------------------------------
# sapd_reloc.h constants
# ---------------------------------------------------------------------------
SAPD_RELOC_MAGIC = 0x43525053  # "SPRC" little-endian
SAPD_RELOC_VERSION = 1

SAPD_RELOC_FLAG_PAC_STRIPPED = 1 << 0
SAPD_RELOC_FLAG_HAS_SHARED_CACHE = 1 << 1
SAPD_RELOC_FLAG_HAS_KERNEL_BASE = 1 << 2

SAPD_BIND_FLAG_WEAK = 1 << 0

SAPD_SC_PATCH_FUNC = 1
SAPD_SC_PATCH_SLOT = 2

FAIRPLAY_KERNEL_BASE = 0xFFFFFE0007004000
FAIRPLAY_REQUIRED_PAGE_OFFSET = 0x510

# Mach-O constants
MH_MAGIC_64 = 0xFEEDFACF
LC_SYMTAB = 0x02
LC_SEGMENT_64 = 0x19
LC_DYLD_EXPORTS_TRIE = 0x80000033
LC_DYLD_CHAINED_FIXUPS = 0x80000034

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

N_TYPE = 0x0E
N_SECT = 0x0E
N_EXT = 0x01

# Chained fixups pointer formats
DYLD_CHAINED_PTR_ARM64E = 1
DYLD_CHAINED_PTR_64 = 2
DYLD_CHAINED_PTR_64_OFFSET = 6
DYLD_CHAINED_PTR_ARM64E_USERLAND = 9
DYLD_CHAINED_PTR_ARM64E_USERLAND24 = 12

DYLD_CHAINED_IMPORT = 1
DYLD_CHAINED_IMPORT_ADDEND = 2
DYLD_CHAINED_IMPORT_ADDEND64 = 3

DYLD_CHAINED_PTR_START_NONE = 0xFFFF
DYLD_CHAINED_PTR_START_MULTI = 0x8000

ARM64_NOP = 0xD503201F


# ---------------------------------------------------------------------------
# String table builder
# ---------------------------------------------------------------------------
class StringTable:
    def __init__(self):
        self._buf = bytearray(b"\x00")  # offset 0 = ""
        self._offsets = {"": 0}

    def add(self, s: str) -> int:
        if s in self._offsets:
            return self._offsets[s]
        off = len(self._buf)
        self._buf.extend(s.encode("utf-8"))
        self._buf.append(0)
        self._offsets[s] = off
        return off

    def bytes(self) -> bytes:
        return bytes(self._buf)


# ---------------------------------------------------------------------------
# PAC instruction stripping (exact port of WithoutPointerAuthentication)
# ---------------------------------------------------------------------------
def without_pac(insn: int) -> int:
    hi = insn & 0xFFFFFC00
    if hi in (0xD71F0800, 0xD71F0C00, 0xD61F0800, 0xD61F0C00):
        return 0xD61F0000 | (insn & 0x3E0)  # br xN
    if hi in (0xD73F0800, 0xD73F0C00, 0xD63F0800, 0xD63F0C00):
        return 0xD63F0000 | (insn & 0x3E0)  # blr xN
    if hi in (
        0xDAC10000,
        0xDAC10400,
        0xDAC10800,
        0xDAC10C00,
        0xDAC11000,
        0xDAC11400,
        0xDAC11800,
        0xDAC11C00,
    ):
        return ARM64_NOP
    if insn in (0xD65F0BFF, 0xD65F0FFF):
        return 0xD65F03C0  # ret
    if insn in (
        0xD503211F,
        0xD503215F,
        0xD503219F,
        0xD50321DF,
        0xD503233F,
        0xD503237F,
        0xD50323BF,
        0xD50323FF,
        0xD50320FF,
    ):
        return ARM64_NOP
    op = insn & 0xFFFFFFE0
    if op in (
        0xDAC123E0,
        0xDAC127E0,
        0xDAC12BE0,
        0xDAC12FE0,
        0xDAC133E0,
        0xDAC137E0,
        0xDAC13BE0,
        0xDAC13FE0,
        0xDAC143E0,
        0xDAC147E0,
    ):
        return ARM64_NOP
    return insn


def sign_extend(val: int, bits: int) -> int:
    sign_bit = 1 << (bits - 1)
    return (val & (sign_bit - 1)) - (val & sign_bit)


def read_uleb128(data: bytes, off: int):
    result = 0
    shift = 0
    while True:
        b = data[off]
        off += 1
        result |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return result, off
        shift += 7


def read_cstr(data: bytes, off: int) -> str:
    end = data.index(b"\x00", off)
    return data[off:end].decode("utf-8", errors="replace")


# ---------------------------------------------------------------------------
# Mach-O parsing helpers
# ---------------------------------------------------------------------------
def parse_macho(data: bytes):
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != MH_MAGIC_64:
        raise ValueError(f"Expected MH_MAGIC_64, got {magic:#x}")
    _, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from(
        "<IIIIIIII", data, 0
    )

    segments = []
    sections = []
    symtab_cmd = None
    chained_cmd = None
    exports_cmd = None

    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].rstrip(b"\x00").decode("utf-8")
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, segflags = (
                struct.unpack_from("<QQQQIIII", data, off + 24)
            )
            segments.append(
                {
                    "name": segname,
                    "vmaddr": vmaddr,
                    "vmsize": vmsize,
                    "fileoff": fileoff,
                    "filesize": filesize,
                    "maxprot": maxprot,
                    "initprot": initprot,
                    "flags": segflags,
                }
            )
            sect_off = off + 72
            for _ in range(nsects):
                sname = data[sect_off : sect_off + 16].rstrip(b"\x00").decode("utf-8")
                sseg = (
                    data[sect_off + 16 : sect_off + 32]
                    .rstrip(b"\x00")
                    .decode("utf-8")
                )
                saddr, ssize = struct.unpack_from("<QQ", data, sect_off + 32)
                soff, salign, sreloff, snreloc, sflags = struct.unpack_from(
                    "<IIIII", data, sect_off + 48
                )
                sections.append(
                    {
                        "name": sname,
                        "segname": sseg,
                        "addr": saddr,
                        "size": ssize,
                        "offset": soff,
                        "flags": sflags,
                    }
                )
                sect_off += 80
        elif cmd == LC_SYMTAB:
            symtab_cmd = struct.unpack_from("<IIII", data, off + 8)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            chained_cmd = struct.unpack_from("<II", data, off + 8)
        elif cmd == LC_DYLD_EXPORTS_TRIE:
            exports_cmd = struct.unpack_from("<II", data, off + 8)
        off += cmdsize

    return segments, sections, symtab_cmd, chained_cmd, exports_cmd


def fileoff_to_seg_offset(segments, image_base, fileoff):
    for s in segments:
        if s["name"] == "__PAGEZERO":
            continue
        if s["filesize"] > 0 and s["fileoff"] <= fileoff < s["fileoff"] + s["filesize"]:
            return (s["vmaddr"] + (fileoff - s["fileoff"])) - image_base
    raise ValueError(f"fileoff {fileoff:#x} not inside any loadable segment")


def contains_addr(segments, addr, include_linkedit=True):
    for s in segments:
        if s["name"] == "__PAGEZERO":
            continue
        if not include_linkedit and s["name"] == "__LINKEDIT":
            continue
        if s["vmaddr"] <= addr < s["vmaddr"] + s["vmsize"]:
            return True
    return False


def parse_symtab(data: bytes, symtab_cmd):
    if symtab_cmd is None:
        return []
    symoff, nsyms, stroff, strsize = symtab_cmd
    syms = []
    for i in range(nsyms):
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from(
            "<IBBHQ", data, symoff + i * 16
        )
        name = read_cstr(data, stroff + n_strx) if n_strx < strsize else ""
        syms.append((name, n_type, n_sect, n_desc, n_value))
    return syms


def parse_exports_trie(data: bytes, exports_cmd):
    if exports_cmd is None:
        return []
    trie_off, trie_size = exports_cmd
    if trie_size == 0:
        return []
    trie = data[trie_off : trie_off + trie_size]
    exports = []

    def walk(node_off: int, prefix: str):
        term_size, pos = read_uleb128(trie, node_off)
        if term_size != 0:
            flags, p = read_uleb128(trie, pos)
            # Re-export (0x08) or stub-and-resolver (0x10)
            if (flags & 0x08) == 0:
                offset, _ = read_uleb128(trie, p)
                exports.append((prefix, offset))
            pos += term_size
        child_count = trie[pos]
        pos += 1
        for _ in range(child_count):
            end = trie.index(b"\x00", pos)
            edge = trie[pos:end].decode("utf-8", errors="replace")
            pos = end + 1
            child_off, pos = read_uleb128(trie, pos)
            walk(child_off, prefix + edge)

    walk(0, "")
    return exports


def decode_chained_fixups(data: bytes, segments, image_base: int, chained_cmd):
    """Returns (rebases, binds) where:
    rebases: list of (seg_offset, target_offset)
    binds:   list of (seg_offset, addend, sym_name, weak_bool)
    """
    rebases = []
    binds = []
    if chained_cmd is None:
        return rebases, binds

    base_off, _ = chained_cmd
    (
        fixups_version,
        starts_offset,
        imports_offset,
        symbols_offset,
        imports_count,
        imports_format,
        symbols_format,
    ) = struct.unpack_from("<IIIIIII", data, base_off)

    # Parse imports table
    imports = []
    imp_off = base_off + imports_offset
    sym_base = base_off + symbols_offset
    for _ in range(imports_count):
        if imports_format == DYLD_CHAINED_IMPORT:
            val = struct.unpack_from("<I", data, imp_off)[0]
            imp_off += 4
            weak = bool((val >> 8) & 1)
            name_off = (val >> 9) & 0x7FFFFF
            addend = 0
        elif imports_format == DYLD_CHAINED_IMPORT_ADDEND:
            val, addend = struct.unpack_from("<Ii", data, imp_off)
            imp_off += 8
            weak = bool((val >> 8) & 1)
            name_off = (val >> 9) & 0x7FFFFF
        elif imports_format == DYLD_CHAINED_IMPORT_ADDEND64:
            val, addend = struct.unpack_from("<Qq", data, imp_off)
            imp_off += 16
            weak = bool((val >> 16) & 1)
            name_off = (val >> 17) & 0x7FFFFFFFFFF
        else:
            raise ValueError(f"Unsupported imports_format {imports_format}")
        name = read_cstr(data, sym_base + name_off)
        imports.append((name, weak, addend))

    # Parse starts_in_image
    starts_base = base_off + starts_offset
    seg_count = struct.unpack_from("<I", data, starts_base)[0]

    for seg_idx in range(seg_count):
        seg_info_rel = struct.unpack_from("<I", data, starts_base + 4 + seg_idx * 4)[0]
        if seg_info_rel == 0:
            continue
        seg_info_off = starts_base + seg_info_rel
        (
            size,
            page_size,
            pointer_format,
            segment_offset,
            max_valid_pointer,
            page_count,
        ) = struct.unpack_from("<IHHIQH", data, seg_info_off)

        # Locate the Mach-O segment corresponding to seg_idx
        seg = segments[seg_idx]
        if pointer_format in (
            DYLD_CHAINED_PTR_ARM64E,
            DYLD_CHAINED_PTR_ARM64E_USERLAND,
            DYLD_CHAINED_PTR_ARM64E_USERLAND24,
        ):
            stride = 8
        elif pointer_format in (DYLD_CHAINED_PTR_64, DYLD_CHAINED_PTR_64_OFFSET):
            stride = 4
        else:
            raise ValueError(f"Unsupported pointer_format {pointer_format}")

        page_starts = [
            struct.unpack_from("<H", data, seg_info_off + 22 + p * 2)[0]
            for p in range(page_count)
        ]

        for p_idx, page_start in enumerate(page_starts):
            if page_start == DYLD_CHAINED_PTR_START_NONE:
                continue
            if page_start & DYLD_CHAINED_PTR_START_MULTI:
                raise ValueError("DYLD_CHAINED_PTR_START_MULTI not supported")

            loc = seg["fileoff"] + p_idx * page_size + page_start
            while True:
                raw = struct.unpack_from("<Q", data, loc)[0]
                seg_offset = fileoff_to_seg_offset(segments, image_base, loc)

                if pointer_format in (
                    DYLD_CHAINED_PTR_ARM64E,
                    DYLD_CHAINED_PTR_ARM64E_USERLAND,
                    DYLD_CHAINED_PTR_ARM64E_USERLAND24,
                ):
                    is_auth = bool((raw >> 63) & 1)
                    is_bind = bool((raw >> 62) & 1)
                    next_off = (raw >> 51) & 0x7FF

                    if is_bind:
                        if pointer_format == DYLD_CHAINED_PTR_ARM64E_USERLAND24:
                            ordinal = raw & 0xFFFFFF
                            addend = 0 if is_auth else sign_extend((raw >> 32) & 0x7FFFF, 19)
                        else:
                            ordinal = raw & 0xFFFF
                            addend = 0 if is_auth else sign_extend((raw >> 32) & 0x7FFFF, 19)
                        sym_name, weak, imp_addend = imports[ordinal]
                        binds.append((seg_offset, addend + imp_addend, sym_name, weak))
                    else:
                        if is_auth:
                            target = raw & 0xFFFFFFFF
                        else:
                            target = raw & 0x7FFFFFFFFFF
                            if pointer_format == DYLD_CHAINED_PTR_ARM64E:
                                if target >= image_base:
                                    target -= image_base
                        rebases.append((seg_offset, target))
                else:
                    # DYLD_CHAINED_PTR_64 / DYLD_CHAINED_PTR_64_OFFSET
                    is_bind = bool((raw >> 63) & 1)
                    next_off = (raw >> 51) & 0xFFF
                    if is_bind:
                        ordinal = raw & 0xFFFFFF
                        addend = (raw >> 24) & 0xFF
                        sym_name, weak, imp_addend = imports[ordinal]
                        binds.append((seg_offset, addend + imp_addend, sym_name, weak))
                    else:
                        target = raw & 0xFFFFFFFFF
                        if pointer_format == DYLD_CHAINED_PTR_64:
                            if target >= image_base:
                                target -= image_base
                        rebases.append((seg_offset, target))

                if next_off == 0:
                    break
                loc += next_off * stride

    return rebases, binds


# ---------------------------------------------------------------------------
# Per-image processor
# ---------------------------------------------------------------------------
def verify_sha256(path: str, expected_size: int, expected_digest: str) -> bytes:
    with open(path, "rb") as f:
        data = f.read()
    if len(data) != expected_size:
        raise ValueError(
            f"{os.path.basename(path)}: size {len(data)} != expected {expected_size}"
        )
    digest = hashlib.sha256(data).hexdigest()
    if digest != expected_digest:
        raise ValueError(
            f"{os.path.basename(path)}: SHA-256 {digest} != expected {expected_digest}"
        )
    return data


def strip_pac_instructions(data: bytearray, sections) -> int:
    patched = 0
    for sect in sections:
        flags = sect["flags"]
        if not (flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)):
            continue
        start = sect["offset"]
        end = start + sect["size"]
        for off in range(start, end - 3, 4):
            insn = struct.unpack_from("<I", data, off)[0]
            repl = without_pac(insn)
            if repl != insn:
                struct.pack_into("<I", data, off, repl)
                patched += 1
    return patched


def write_reloc_sidecar(
    out_path: str,
    flags: int,
    image_base: int,
    image_span: int,
    required_page_offset: int,
    kernel_base: int,
    loadable_segments,
    rebases,
    binds,
    sc_patches,
    kcache_rebases,
    exports,
):
    strtab = StringTable()

    seg_bytes = bytearray()
    for s in loadable_segments:
        name_b = s["name"].encode("utf-8")[:15].ljust(16, b"\x00")
        seg_bytes.extend(
            struct.pack(
                "<16sQQQQIIII",
                name_b,
                s["vmaddr"],
                s["vmsize"],
                s["fileoff"],
                s["filesize"],
                s["maxprot"],
                s["initprot"],
                s["flags"],
                0,
            )
        )

    rebase_bytes = bytearray()
    for seg_off, target_off in rebases:
        rebase_bytes.extend(struct.pack("<QQ", seg_off, target_off))

    bind_bytes = bytearray()
    for seg_off, addend, sym_name, weak in binds:
        sym_off = strtab.add(sym_name)
        bflags = SAPD_BIND_FLAG_WEAK if weak else 0
        bind_bytes.extend(struct.pack("<QqII", seg_off, addend, sym_off, bflags))

    sc_bytes = bytearray()
    for orig_addr, sym_name, kind in sc_patches:
        sym_off = strtab.add(sym_name)
        sc_bytes.extend(struct.pack("<QII", orig_addr, sym_off, kind))

    kcache_bytes = bytearray()
    for seg_off, target_off in kcache_rebases:
        kcache_bytes.extend(struct.pack("<QQ", seg_off, target_off))

    export_bytes = bytearray()
    for exp_name, exp_off in exports:
        name_off = strtab.add(exp_name)
        export_bytes.extend(struct.pack("<QII", exp_off, name_off, 0))

    strtab_bytes = strtab.bytes()

    hdr_size = 104
    cur = hdr_size

    segments_off = cur
    cur += len(seg_bytes)
    rebases_off = cur
    cur += len(rebase_bytes)
    binds_off = cur
    cur += len(bind_bytes)
    sc_patches_off = cur
    cur += len(sc_bytes)
    kcache_rebases_off = cur
    cur += len(kcache_bytes)
    exports_off = cur
    cur += len(export_bytes)
    strtab_off = cur
    cur += len(strtab_bytes)

    total_size = cur

    header = struct.pack(
        "<IIIIQQQQIIIIIIIIIIIIII",
        SAPD_RELOC_MAGIC,
        SAPD_RELOC_VERSION,
        flags,
        total_size,
        image_base,
        image_span,
        required_page_offset,
        kernel_base,
        segments_off,
        len(loadable_segments),
        rebases_off,
        len(rebases),
        binds_off,
        len(binds),
        sc_patches_off,
        len(sc_patches),
        kcache_rebases_off,
        len(kcache_rebases),
        exports_off,
        len(exports),
        strtab_off,
        len(strtab_bytes),
    )
    assert len(header) == 104, f"Header size {len(header)} != 104"

    with open(out_path, "wb") as f:
        f.write(header)
        f.write(seg_bytes)
        f.write(rebase_bytes)
        f.write(bind_bytes)
        f.write(sc_bytes)
        f.write(kcache_bytes)
        f.write(export_bytes)
        f.write(strtab_bytes)

    return total_size


def process_macho(name: str, data: bytes, out_dir: str):
    segments, sections, symtab_cmd, chained_cmd, exports_cmd = parse_macho(data)

    # Strip PAC instructions into a mutable copy
    buf = bytearray(data)
    pac_count = strip_pac_instructions(buf, sections)

    out_bin = os.path.join(out_dir, name)
    with open(out_bin, "wb") as f:
        f.write(buf)

    loadable = [s for s in segments if s["name"] != "__PAGEZERO"]
    image_base = min(s["vmaddr"] for s in loadable)
    span_segs = [s for s in loadable if s["name"] != "__LINKEDIT"]
    image_span = max(s["vmaddr"] + s["vmsize"] for s in span_segs) - image_base

    flags = SAPD_RELOC_FLAG_PAC_STRIPPED
    required_page_offset = 0
    kernel_base = 0
    rebases = []
    binds = []
    sc_patches = []
    kcache_rebases = []

    syms = parse_symtab(data, symtab_cmd)

    if chained_cmd is not None:
        rebases, binds = decode_chained_fixups(data, segments, image_base, chained_cmd)

    if name == "FairPlayIOKit":
        flags |= SAPD_RELOC_FLAG_HAS_KERNEL_BASE
        required_page_offset = FAIRPLAY_REQUIRED_PAGE_OFFSET
        kernel_base = FAIRPLAY_KERNEL_BASE

        ext_syms = {}
        for sname, n_type, n_sect, n_desc, n_value in syms:
            if n_value != 0 and not contains_addr(segments, n_value):
                ext_syms[n_value] = sname

        for s in loadable:
            if s["name"] in ("__TEXT", "__TEXT_EXEC", "__LINKEDIT") or s["filesize"] < 8:
                continue
            start = s["fileoff"]
            rem = s["vmaddr"] % 4
            if rem != 0:
                start += 4 - rem
            end = s["fileoff"] + s["filesize"]
            for off in range(start, end - 7, 4):
                raw = struct.unpack_from("<Q", data, off)[0]
                target = raw & 0x3FFFFFFF
                cache_level = (raw >> 30) & 0x3
                if cache_level != 0 or target == 0:
                    continue
                original = kernel_base + target
                seg_off = (s["vmaddr"] + (off - s["fileoff"])) - image_base
                if contains_addr(segments, original):
                    kcache_rebases.append((seg_off, original - image_base))
                elif original in ext_syms:
                    binds.append((seg_off, 0, ext_syms[original], False))

    elif name in ("AppleMediaServices", "AppleAccount"):
        flags |= SAPD_RELOC_FLAG_HAS_SHARED_CACHE
        sc_funcs = dict(MACOS27_SC_FUNCTIONS)
        sc_slots = dict(MACOS27_SC_SLOTS)
        if name == "AppleAccount":
            sc_funcs.update(MACOS27_AA_SC_FUNCTIONS)
            sc_slots.update(MACOS27_AA_SC_SLOTS)
        sc_map = {}
        for addr, sname in sc_funcs.items():
            sc_patches.append((addr, sname, SAPD_SC_PATCH_FUNC))
            sc_map[addr] = sname
        for addr, sname in sc_slots.items():
            sc_patches.append((addr, sname, SAPD_SC_PATCH_SLOT))
            sc_map[addr] = sname

        for s in loadable:
            if s["name"] in ("__TEXT", "__LINKEDIT") or s["filesize"] < 8:
                continue
            start = s["fileoff"]
            end = s["fileoff"] + s["filesize"]
            for off in range(start, end - 7, 8):
                raw = struct.unpack_from("<Q", data, off)[0]
                seg_off = (s["vmaddr"] + (off - s["fileoff"])) - image_base
                if raw in sc_map:
                    binds.append((seg_off, 0, sc_map[raw], False))
                elif raw >= image_base and contains_addr(segments, raw, include_linkedit=False):
                    rebases.append((seg_off, raw - image_base))

    # Build deduplicated exports table from both symtab and exports trie
    # Note: AppleMediaServices SAP and AppleAccount NAC symbols have N_PEXT | N_SECT (0x1e, no N_EXT).
    required_private_syms = {
        "_cp2g1b9ro",
        "_Mib5yocT",
        "_Fc3vhtJDvr",
        "_IPaI1oem5iL",
        "_jEHf8Xzsv8K",
        "_KxmB0CKvgWt",
        "_nDYmeMqvWb",
        "_t1BoNctgaUu66",
        "_IW1PcFszqNK",
        "_Be81a395Bf0",
    }
    export_map = {}
    for exp_name, exp_off in parse_exports_trie(data, exports_cmd):
        if exp_name:
            export_map[exp_name] = exp_off
    for sname, n_type, n_sect, n_desc, n_value in syms:
        if (n_type & N_TYPE) == N_SECT and n_value >= image_base:
            if (n_type & N_EXT) != 0 or sname in required_private_syms:
                if sname and sname not in export_map:
                    export_map[sname] = n_value - image_base
    exports = sorted(export_map.items(), key=lambda kv: kv[0])

    reloc_path = os.path.join(out_dir, name + ".reloc")
    reloc_size = write_reloc_sidecar(
        reloc_path,
        flags,
        image_base,
        image_span,
        required_page_offset,
        kernel_base,
        loadable,
        rebases,
        binds,
        sc_patches,
        kcache_rebases,
        exports,
    )

    print(
        f"  {name:20s} pac={pac_count:6d} segs={len(loadable)} "
        f"rebases={len(rebases):5d} binds={len(binds):4d} "
        f"sc={len(sc_patches):2d} kcache={len(kcache_rebases):4d} "
        f"exports={len(exports):5d} reloc={reloc_size}B"
    )
    return {
        "name": name,
        "pac": pac_count,
        "segs": len(loadable),
        "rebases": len(rebases),
        "binds": len(binds),
        "sc": len(sc_patches),
        "kcache": len(kcache_rebases),
        "exports": len(exports),
        "reloc_size": reloc_size,
    }


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <input_dir> <output_dir>", file=sys.stderr)
        sys.exit(2)

    in_dir, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)

    print(f"Preparing assets: {in_dir} -> {out_dir}")
    for name, (expected_size, expected_digest) in PINNED_ASSETS.items():
        in_path = os.path.join(in_dir, name)
        data = verify_sha256(in_path, expected_size, expected_digest)
        if name == "CoreFP.icxs":
            shutil.copy2(in_path, os.path.join(out_dir, name))
            print(f"  {name:20s} copied untouched ({len(data)}B)")
        else:
            process_macho(name, data, out_dir)

    print("Done.")


if __name__ == "__main__":
    main()
