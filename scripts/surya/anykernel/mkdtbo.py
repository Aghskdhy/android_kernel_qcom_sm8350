#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Write an Android DTBO image: mkdtbo.py <output> <overlay.dtbo>..."""
import struct
import sys

HEADER = 32
ENTRY = 32
PAGE = 4096     # BOARD_KERNEL_PAGESIZE


def main():
    out, blobs = sys.argv[1], [open(p, 'rb').read() for p in sys.argv[2:]]
    if not blobs:
        sys.exit(__doc__)
    offset = HEADER + ENTRY * len(blobs)
    entries = b''
    for blob in blobs:
        if blob[:4] != b'\xd0\x0d\xfe\xed':
            sys.exit('not a flattened device tree')
        # size, offset, id, rev, custom[4]
        entries += struct.pack('>8I', len(blob), offset, 0, 0, 0, 0, 0, 0)
        offset += len(blob)
    # magic, total, header size, entry size, count, entries offset, page, version
    head = struct.pack('>8I', 0xd7b7ab1e, offset, HEADER, ENTRY, len(blobs),
                       HEADER, PAGE, 0)
    with open(out, 'wb') as f:
        f.write(head + entries + b''.join(blobs))


if __name__ == '__main__':
    main()
