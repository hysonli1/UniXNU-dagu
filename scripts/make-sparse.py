#!/usr/bin/env python3
"""Pack a raw disk image into the Android sparse format that fastboot can stream.

fastboot refuses multi-gigabyte raw images; the sparse format sends RAW/FILL/DONTCARE
chunks instead. Pure Python so the board does not depend on a third-party img2simg.

Usage: make-sparse.py INPUT [-o OUTPUT] [--block 4096]
"""
import argparse
import os
import struct
import sys

MAGIC = 0xED26FF3A
CHUNK_RAW = 0xCAC1
CHUNK_FILL = 0xCAC2
CHUNK_DONTCARE = 0xCAC3
HEADER = struct.Struct('<IHHHHIIII')
CHUNK = struct.Struct('<HHII')
MAX_CHUNK_BLOCKS = 4096  # 16 MiB at 4 KiB blocks


def emit_raw(out, blocks, payload):
    out.write(CHUNK.pack(CHUNK_RAW, 0, blocks, CHUNK.size + len(payload)))
    out.write(payload)


def emit_fill(out, blocks, value):
    out.write(CHUNK.pack(CHUNK_FILL, 0, blocks, CHUNK.size + 4))
    out.write(struct.pack('<I', value * 0x01010101))


def emit_skip(out, blocks):
    out.write(CHUNK.pack(CHUNK_DONTCARE, 0, blocks, CHUNK.size))


def main():
    parser = argparse.ArgumentParser(description='raw image -> Android sparse image')
    parser.add_argument('input')
    parser.add_argument('-o', '--output')
    parser.add_argument('--block', type=int, default=4096)
    args = parser.parse_args()

    source = args.input
    target = args.output or os.path.splitext(source)[0] + '.sparse.img'
    block = args.block
    size = os.path.getsize(source)
    if size % block:
        sys.exit('image size is not a multiple of the block size')
    total_blocks = size // block

    with open(source, 'rb') as stream, open(target, 'wb') as out:
        out.write(HEADER.pack(MAGIC, 1, 0, HEADER.size, CHUNK.size, block, total_blocks, 0, 0))
        chunks = 0
        raw = bytearray()
        raw_blocks = 0
        zero_blocks = 0
        fill_blocks = 0
        fill_byte = -1

        def flush():
            nonlocal chunks, raw, raw_blocks, zero_blocks, fill_blocks, fill_byte
            if raw_blocks:
                emit_raw(out, raw_blocks, bytes(raw))
                chunks += 1
            elif zero_blocks:
                emit_skip(out, zero_blocks)
                chunks += 1
            elif fill_blocks:
                emit_fill(out, fill_blocks, fill_byte)
                chunks += 1
            else:
                return
            raw = bytearray()
            raw_blocks = zero_blocks = fill_blocks = 0
            fill_byte = -1

        while True:
            data = stream.read(block)
            if not data:
                break
            if data.count(0) == block:
                if raw_blocks or fill_blocks:
                    flush()
                zero_blocks += 1
                if zero_blocks >= MAX_CHUNK_BLOCKS:
                    flush()
            elif data.count(data[0]) == block:
                if raw_blocks or zero_blocks or (fill_blocks and fill_byte != data[0]):
                    flush()
                fill_byte = data[0]
                fill_blocks += 1
                if fill_blocks >= MAX_CHUNK_BLOCKS:
                    flush()
            else:
                if zero_blocks or fill_blocks:
                    flush()
                raw += data
                raw_blocks += 1
                if raw_blocks >= MAX_CHUNK_BLOCKS:
                    flush()
        flush()

        out.seek(0)
        out.write(HEADER.pack(MAGIC, 1, 0, HEADER.size, CHUNK.size, block,
                              total_blocks, chunks, 0))

    print('%s -> %s: %d blocks, %d chunks, %d bytes'
          % (os.path.basename(source), os.path.basename(target), total_blocks, chunks,
             os.path.getsize(target)))


if __name__ == '__main__':
    main()
