#!/usr/bin/env python3
"""Compares two raw 16-bit PCM dumps (reference vs BAOL) sample by sample."""
import math
import struct
import sys


def load(path):
    data = open(path, 'rb').read()
    count = len(data) // 2
    return struct.unpack('<%dh' % count, data[:count * 2])


def main():
    if len(sys.argv) != 4:
        print('usage: pcm_compare.py <label> <ref.raw> <baol.raw>', file=sys.stderr)
        return 2
    label, ref_path, baol_path = sys.argv[1:4]
    a, b = load(ref_path), load(baol_path)
    n = min(len(a), len(b))
    if n == 0:
        print(f'{label}: empty output')
        return 0
    diffs = [a[i] - b[i] for i in range(n)]
    different = sum(1 for d in diffs if d)
    rms = math.sqrt(sum(d * d for d in diffs) / n)
    signal = math.sqrt(sum(x * x for x in a[:n]) / n) or 1.0
    db = 20.0 * math.log10((rms or 1e-12) / signal)
    verdict = 'BIT-EXACT' if different == 0 else ('within 1 LSB' if max(abs(d) for d in diffs) <= 1 else 'differs')
    print(f'{label:28s} ref={len(a):6d} baol={len(b):6d} samples, '
          f'{different:6d} differ ({100.0 * different / n:5.2f}%), '
          f'max|d|={max(abs(d) for d in diffs):5d}, RMS(d)={rms:8.3f} ({db:7.2f} dB), {verdict}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
