"""W9 payload oracle independent of either server implementation."""

import struct

BLOCK_BYTES = 4096
MAX_BLOCKS = 2048
TAIL = bytes(i % 251 for i in range(4, BLOCK_BYTES))


def stream_block(index):
    if not 0 <= index < MAX_BLOCKS:
        raise ValueError("stream block index out of bounds")
    return struct.pack(">I", index) + TAIL


def require_block(index, block):
    if block != stream_block(index):
        raise ValueError(f"incorrect or incomplete data at block {index}")
