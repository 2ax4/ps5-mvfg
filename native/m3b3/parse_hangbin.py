#!/usr/bin/env python3
"""Parse the hang dump .bin: [header words stream][table chunks][pipeline stages].
Looks for GPU addresses inside the descriptor tables that may be unreachable."""
import struct
import sys

data = open(sys.argv[1], "rb").read()
HDR = struct.Struct("<IIQQ")
off = 0
records = []
while off + HDR.size <= len(data):
    kind, index, addr, nbytes = HDR.unpack_from(data, off)
    off += HDR.size
    if nbytes > len(data) - off:
        print(f"truncated record kind={kind} bytes={nbytes}")
        break
    records.append((kind, index, addr, nbytes, data[off:off + nbytes]))
    off += nbytes

print(f"{len(records)} records")
words_rec = tables = stages = 0
for kind, index, addr, nbytes, blob in records:
    if kind == 1:
        words_rec += 1
        print(f"  [1] words: index {index}, {nbytes} bytes at CPU {addr:#x}")
    elif kind == 2:
        tables += 1
        print(f"  [2] table chunk: cmd buf {index}, {nbytes} bytes at {addr:#x}")
        # scan the table for qword-ish GPU pointers (aligned, plausible ranges)
        q = struct.unpack_from(f"<{nbytes // 8}Q", blob, 0)
        from collections import Counter
        ranges = Counter()
        for v in q:
            if v == 0:
                continue
            ranges[v >> 40] += 1
        print("      top-16-bits histogram of nonzero qwords (shift40 -> count):")
        for k, c in ranges.most_common(8):
            print(f"        {k:#06x}: {c}")
        # also 32-bit pairs as addresses: print a few interesting high values
        d = struct.unpack_from(f"<{nbytes // 4}I", blob, 0)
        hi = Counter(v for v in d if v != 0 and (v >> 24) != 0)
        print("      nonzero dwords with a nonzero top byte (first 12):")
        for v, c in list(hi.items())[:12]:
            print(f"        {v:#010x} x{c}")
    elif kind == 3:
        stages += 1
        print(f"  [3] pipeline stage mapping: index {index}, {nbytes} bytes at {addr:#x}")
print(f"totals: words recs={words_rec} tables={tables} stages={stages}")
