#!/usr/bin/env python3
"""What the AIR front end's kernels compute, run on softpipe (air_run, no GPU) and held against the same worked out here.

    values_check.py AIR_RUN DIR        DIR holds the kernels' bitcode (out/host/kernels); `make values MESA=1` runs it

refs.ll   an array of buffers as one value, in structs, functions, linked functions, phis (the shape of MPS's kernels)
forms.ll  bfloat and the 8-bit floats, and the small operations of the same kernels
two_rounds.ll  an array filled by a loop of two rounds that ends by a truth
totals_out.ll  an array read by a large loop of six rounds
Their heads say which result is which. Exact, except the three of a transcendental function (a relative 2e-6).

SPDX-License-Identifier: MIT
"""
import math
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from fractions import Fraction


def bits(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def number(b):
    return struct.unpack("<f", struct.pack("<I", b & 0xffffffff))[0]


def run(air_run, block, buffers, *args, constant=None):
    cmd = [air_run, "--block", f"{block},1,1"]
    for n, words in buffers.items():
        cmd += ["--buffer", f"{n}@0=" + struct.pack(f"<{len(words)}I", *words).hex()]
    if constant is not None:
        cmd += ["--fc", f"0={constant:#x}"]
    r = subprocess.run(cmd + list(args), capture_output=True, text=True, timeout=50)
    got = {}
    for m in re.finditer(r"device buffer (\d+) after the dispatch.*?\n((?:  \[ *\d+\].*\n)*)", r.stdout):
        got[int(m[1])] = [int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})", m[2])]
    if r.returncode or not got:
        sys.exit(f"values_check.py: {' '.join(cmd[:1] + list(args))}: exit {r.returncode}\n{r.stdout[-600:]}{r.stderr[-1200:]}")
    return got


def refs(air_run, kernels):
    """six numbers a thread (refs.ll)"""
    a, b, off, scale = [1.0 + i for i in range(64)], [100.0 + 3 * i for i in range(64)], 9, 0.5
    threads = 16
    out = run(air_run, 6 * threads, {0: map_bits(a), 1: map_bits(b), 3: [off, bits(scale)]},
              "--link", f"prefix={kernels}/refs_prefix.bc", f"{kernels}/refs.bc", "refs")[2]
    for g in range(threads):
        first = (b if g & 1 else a)[g + off]
        want = [first, first * scale + a[g], (b if g & 2 else a)[g + off], a[g] + b[g] + a[g + 1] + b[g + 2],
                a[g + 5] if g & 1 else b[g + 7], float(-g) if g & 4 else 2.0 * g + 1]
        for k, w in enumerate(want):
            yield f"refs: thread {g} result {k}", number(out[6 * g + k]), w, 0


def two_rounds(air_run, kernels):
    """one number a thread (two_rounds.ll)"""
    a, old, threads = [7 * i * i + 3 for i in range(64)], [1000 * i for i in range(16)], 16
    out = run(air_run, threads, {0: a, 1: old}, f"{kernels}/two_rounds.bc", "two_rounds")[1]
    for g in range(threads):
        total = 0
        for row in range(4):
            for k in range(4):
                total = (3 * total + a[g + 8 * row + k]) & 0xffffffff
        yield f"two_rounds: thread {g}", out[g], (old[g] + total) & 0xffffffff, 0


def totals_out(air_run, kernels):
    """six numbers a thread, some of them left as they were (totals_out.ll); as many words are said as there are threads"""
    a, threads = [7 * i * i + 3 for i in range(192)], 96
    out = run(air_run, threads, {0: a, 1: [77] * (6 * threads)}, f"{kernels}/totals_out.bc", "totals_out")[1]
    for g in range(threads // 6):
        for row in range(6):
            v = row
            for k in range(32):
                v = (((v ^ (a[g + 16 * row + k % 16] * (16 * row + k % 16 + 1) & 0xffffffff)) * 33) + (v >> 5) + k % 16) & 0xffffffff
            yield f"totals_out: thread {g} row {row}", out[6 * g + row], v if row + g < 12 else 77, 0


def map_bits(v):
    return [bits(x) for x in v]


def small(b, mant, bias, fn, width=8):
    """the number the WIDTH bits of B are in a format of MANT bits and BIAS; FN: no infinity, all ones is the NaN"""
    top = (1 << (width - 1 - mant)) - 1
    sign = -1 if b >> (width - 1) & 1 else 1
    e, m = b >> mant & top, b & ((1 << mant) - 1)
    if fn and e == top and m == (1 << mant) - 1:
        return math.nan
    if e == top and not fn:
        return math.nan if m else sign * math.inf
    if e == 0:
        return sign * math.ldexp(m, 1 - bias - mant)
    return sign * math.ldexp(m + (1 << mant), e - bias - mant)


def nearest(x, mant, bias, fn, width=8):
    """the bits of the number of that format nearest X (a Fraction or a float), a half to even"""
    sign = 1 << (width - 1)
    ones = sign - 1
    top = ((1 << (width - 1 - mant)) - 1) << mant
    if isinstance(x, float):
        if math.isnan(x):
            return None
        if math.isinf(x):
            return (sign if x < 0 else 0) | (ones if fn else top)
        s = sign if math.copysign(1, x) < 0 else 0
        x = Fraction(x)
    else:
        s = sign if x < 0 else 0
    x = abs(x)
    greatest = ones - 1 if fn else top - 1
    lo, hi = 0, greatest
    while lo < hi:
        mid = (lo + hi + 1) // 2
        lo, hi = (mid, hi) if Fraction(small(mid, mant, bias, fn, width)) <= x else (lo, mid - 1)
    below = Fraction(small(lo, mant, bias, fn, width))
    step = Fraction(small(lo, mant, bias, fn, width)) - Fraction(small(lo - 1, mant, bias, fn, width)) if lo == greatest else \
        Fraction(small(lo + 1, mant, bias, fn, width)) - below
    if 2 * (x - below) > step or (2 * (x - below) == step and lo & 1):
        lo += 1   # (past the greatest: infinity's bits, or FN's NaN)
    return s | lo


BF = (7, 127, False, 16)


def forms(air_run, kernels):
    """24 results a word (forms.ll)"""
    words = [bits(x) for x in (0.0, 1.0, -1.5, 0.3, 1.00390625, 1.01171875, 3.14159274, -240.0, 247.9, 248.1, 500.0, 60000.0, 0.0078125, 0.0009765625,
                               0.00146484375, -1e-5, 3e-5, 1e20)]
    words += [0x7f800000, 0xff800000, 0x7fc00000, 0x3f804080, 0x3f80bfc0, 0xc2f7417f, 0x40e13e01, 0x41200080, 0x3f818000, 0x3f808000, 0x3f808001, 0x12345678]
    words += [bits(small(b, *f)) for b in (0x01, 0x07, 0x08, 0x79, 0x7b, 0xfe) for f in ((3, 7, True), (2, 15, False))]
    # each word a function constant: softpipe has no 16-bit numbers, and the compiler's own evaluation has every width
    with ThreadPoolExecutor(4) as pool:
        rows = list(pool.map(lambda w: run(air_run, 24, {}, f"{kernels}/forms.bc", "forms", constant=w)[1][:24], words))

    def is_nan(b, f):
        return math.isnan(small(b, *f))

    for i, w in enumerate(words):
        got = rows[i]
        f, lo16, hi16 = number(w), w & 0xffff, w >> 16
        lo, hi = small(lo16, *BF), small(hi16, *BF)
        name = f"forms: {w:#010x} result "
        # numbers written as bits: which format holds them
        for k, fmt in ((0, BF), (1, (3, 7, True)), (2, (3, 7, False)), (3, (2, 15, False))):
            want = nearest(f, *fmt)
            yield name + str(k), got[k] if want is not None or not is_nan(got[k], fmt) else None, want, 0
        for k, fmt in ((4, (3, 7, True)), (5, (3, 7, False)), (6, (2, 15, False))):
            yield name + str(k), number(got[k]), small(w & 0xff, *fmt), 0
        # (a GPU takes a denormal for zero, in and out: such words are left to the exact host)
        for k, op in ((7, lambda a, b: a * b), (8, lambda a, b: a + b)):
            try:
                want = op(lo, hi) if not (math.isfinite(lo) and math.isfinite(hi)) else op(Fraction(lo), Fraction(hi))
                b = nearest(want if isinstance(want, float) else want or op(lo, hi), *BF)
            except OverflowError:
                continue
            if math.isfinite(float(small(b or 0, *BF))) and b is not None and 0 < abs(small(b, *BF)) < 2 ** -126:
                continue
            yield name + str(k), got[k] if b is not None or not is_nan(got[k], BF) else None, b, 0
        yield name + "9", got[9], int(lo < hi), 0
        yield name + "10", got[10], (w << 7 | w >> 25) & 0xffffffff, 0
        yield name + "11", got[11], (lo16 << 16 | hi16) >> 5 & 0xffff, 0
        yield name + "12", got[12], abs(w - (1 << 32) if w >> 31 else w), 0
        yield name + "13", got[13], bin(lo16).count("1"), 0
        if lo == 0 or not abs(lo) < 2 ** -126:
            yield name + "14", number(got[14]), lo, 0
        if math.isfinite(f):
            yield name + "15", number(got[15]), math.asinh(f), 2e-6
            yield name + "16", number(got[16]), math.acosh(number(bits(abs(f) + 1.0))), 2e-6
            q = number(bits(f / number(bits(abs(f) + 1.0))))
            yield name + "17", number(got[17]), math.atanh(q) if abs(q) < 1 else math.copysign(math.inf, q), 2e-6
            pair = [max(-128, min(127, round(x))) & 0xff for x in (f, q)]   # (round: a half to even)
            yield name + "20", got[20], pair[0] | pair[1] << 8, 0
            yield name + "23", number(got[23]), max(f, 0.25), 0
        fields = [lo16 >> 4 * k & 15 for k in range(4)]
        for k, signed in ((18, True), (19, False)):
            v = [n - 16 if signed and n > 7 else n for n in fields]
            yield name + str(k), number(got[k]), float(v[0] + 32 * v[1] + 1024 * v[2] + 32768 * v[3]), 0
        yield name + "21", got[21], int(small((lo16 & 0x837f) | 0x4080, *BF)) & 0xffffffff, 0
        yield name + "22", got[22], nearest(Fraction(w - (1 << 32) if w >> 31 else w), *BF), 0


def main():
    air_run, kernels = sys.argv[1:3]
    checked = wrong = 0
    for what in (refs, forms, two_rounds, totals_out):
        for name, got, want, near in what(air_run, kernels):
            checked += 1
            same = got == want or (isinstance(want, float) and isinstance(got, float) and
                                   ((math.isnan(got) and math.isnan(want)) or (near and abs(got - want) <= near * abs(want))))
            if not same:
                wrong += 1
                if wrong <= 40:
                    print(f"FAIL {name}: {got if isinstance(got, float) or got is None else hex(got)}, "
                          f"want {want if isinstance(want, float) or want is None else hex(want)}")
    print(f"{checked} values, {wrong} wrong")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
