#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Reference generator for the large-object `document` payload kind.

This file is deliberately independent of the C/C++/Rust/C# implementations.
It defines the bytes and the golden digest used by every language's selftest.
"""

from __future__ import annotations

import struct

DOC_BYTES = 4096
DOC_MAGIC = 0x31434F44434D504D  # b"MPMCDOC1" little-endian
FIELD_MASK = 0x1F
VALUE_PRIME = 0x9E3779B97F4A7C15
HASH_OFFSET = 0xCBF29CE484222325
HASH_PRIME = 0x100000001B3
SECOND_OFFSET = 0x84222325CBF29CE4
MASK64 = (1 << 64) - 1


def _u64(value: int) -> int:
    return value & MASK64


def _put_u32(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", buf, offset, value & 0xFFFFFFFF)


def _put_u64(buf: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<Q", buf, offset, value & MASK64)


def document(stream_id: int, record_index: int) -> bytes:
    """Generate one 4096-byte document. All arithmetic is modulo 2^64."""
    buf = bytearray(DOC_BYTES)
    string_len = 32 + record_index % 193
    map_count = 8 + record_index % 25
    tree_nodes = 8 << (record_index % 3)
    graph_edges = 16 + record_index % 49

    _put_u64(buf, 0, DOC_MAGIC)
    _put_u64(buf, 8, record_index)
    _put_u64(buf, 16, stream_id)
    _put_u32(buf, 24, DOC_BYTES)
    _put_u32(buf, 28, FIELD_MASK)
    _put_u32(buf, 32, string_len)
    _put_u32(buf, 36, map_count)
    _put_u32(buf, 40, tree_nodes)
    _put_u32(buf, 44, graph_edges)
    _put_u32(buf, 48, 1)
    _put_u32(buf, 52, 0)
    _put_u64(buf, 56, 0)

    for j in range(string_len):
        byte = (stream_id >> ((j % 8) * 8)) & 0xFF
        value = _u64(record_index * 37 + j * 11 + byte) % 95
        buf[64 + j] = 0x20 + value

    for k in range(map_count):
        key = _u64(record_index * VALUE_PRIME) ^ _u64(k * HASH_PRIME)
        value = key ^ _u64(stream_id + k)
        _put_u64(buf, 320 + k * 16, key)
        _put_u64(buf, 320 + k * 16 + 8, value)

    for n in range(tree_nodes):
        parent = MASK64 if n == 0 else (n - 1) // 2
        value = _u64(record_index * VALUE_PRIME + n)
        child_mask = 0
        if 2 * n + 1 < tree_nodes:
            child_mask |= 1
        if 2 * n + 2 < tree_nodes:
            child_mask |= 2
        _put_u64(buf, 832 + n * 24, parent)
        _put_u64(buf, 832 + n * 24 + 8, value)
        _put_u64(buf, 832 + n * 24 + 16, child_mask)

    mask = tree_nodes - 1
    for e in range(graph_edges):
        source = (record_index + e * 7) & mask
        target = (record_index + e * 13 + 1) & mask
        weight = stream_id ^ _u64(record_index * VALUE_PRIME) ^ e
        _put_u64(buf, 1600 + e * 24, source)
        _put_u64(buf, 1600 + e * 24 + 8, target)
        _put_u64(buf, 1600 + e * 24 + 16, weight)

    for i in range(960):
        buf[3136 + i] = (0x5A + record_index * 31 + i * 17) & 0xFF

    return bytes(buf)


def document_slice(stream_id: int, offset: int, length: int) -> bytes:
    """Return the first `length` bytes of the infinite document stream at offset."""
    out = bytearray()
    position = offset
    remaining = length
    while remaining:
        record = position // DOC_BYTES
        within = position % DOC_BYTES
        take = min(remaining, DOC_BYTES - within)
        out += document(stream_id, record)[within : within + take]
        position += take
        remaining -= take
    return bytes(out)


def hash_wire(data: bytes, seed: int = HASH_OFFSET) -> int:
    """Hash `data` as little-endian 64-bit words followed by any tail bytes."""
    value = seed
    index = 0
    while index + 8 <= len(data):
        word = int.from_bytes(data[index : index + 8], "little")
        value = _u64((value ^ word) * HASH_PRIME)
        index += 8
    while index < len(data):
        value = _u64((value ^ data[index]) * HASH_PRIME)
        index += 1
    return value


def hash_byte(data: bytes, seed: int = SECOND_OFFSET) -> int:
    """Hash `data` byte by byte (the second golden aggregate)."""
    value = seed
    for byte in data:
        value = _u64((value ^ byte) * HASH_PRIME)
    return value


def _slices() -> list[tuple[str, int, int, int, int, int]]:
    """Return the slice cases as name, stream, record, begin, end, whole_document."""
    return [
        ("record0", 0x0123456789ABCDEF, 0, 0, DOC_BYTES, 1),
        ("record1", 0x0123456789ABCDEF, 1, 0, DOC_BYTES, 1),
        ("record2", 0x0123456789ABCDEF, 2, 0, DOC_BYTES, 1),
        ("record-2^32+3", 0x0123456789ABCDEF, (1 << 32) + 3, 0, DOC_BYTES, 1),
        ("record-max", 0xFEDCBA9876543210, MASK64, 0, DOC_BYTES, 1),
        ("record-max-fields", 0x0123456789ABCDEF, 709274, 0, DOC_BYTES, 1),
        ("stream-wrap", 0xFFFFFFFFFFFFFFFD, 0, 0, DOC_BYTES, 1),
        ("slice-mid", 0x0123456789ABCDEF, 1, 1000, 2000, 0),
        ("slice-tail", 0x0123456789ABCDEF, 2, 0, 32, 0),
        ("slice-tail-13", 0xFEDCBA9876543210, 3, 0, 13, 0),
    ]


def cross_4g_slice() -> tuple[str, int, int, int, int, int]:
    """Return the case whose slice crosses the 4 GiB record boundary."""
    record = (1 << 32) // DOC_BYTES + 7
    return ("slice-4g-cross", 0x0123456789ABCDEF, record, 123, 5123, 0)


def chunked_hash_golden() -> int:
    """Return the golden wire hash of record 0 hashed in two chunks."""
    record = document(0x0123456789ABCDEF, 0)
    value = hash_wire(record[:13])
    return hash_wire(record[13:], value)


def golden() -> tuple[int, int]:
    """Return the aggregate wire and byte hashes over every golden case."""
    aggregate_wire = HASH_OFFSET
    aggregate_byte = SECOND_OFFSET
    for case in _slices():
        _name, stream, record, begin, end, _whole = case
        data = document(stream, record)[begin:end]
        aggregate_wire = hash_wire(data, aggregate_wire)
        aggregate_byte = hash_byte(data, aggregate_byte)
    _name, stream, record, begin, end, _whole = cross_4g_slice()
    data = document_slice(stream, record * DOC_BYTES + begin, end - begin)
    aggregate_wire = hash_wire(data, aggregate_wire)
    aggregate_byte = hash_byte(data, aggregate_byte)
    return aggregate_wire, aggregate_byte


def main() -> None:
    """Print the golden vectors consumed by the C, C++, Rust, and C# examples."""
    for name, stream, record, begin, end, _whole in _slices():
        data = document(stream, record)[begin:end]
        print(  # noqa: T201 - CLI output
            f"{name}: stream=0x{stream:016x} record={record} "
            f"bytes={len(data)} wire=0x{hash_wire(data):016x} "
            f"byte=0x{hash_byte(data):016x}"
        )
    name, stream, record, begin, end, _whole = cross_4g_slice()
    data = document_slice(stream, record * DOC_BYTES + begin, end - begin)
    print(  # noqa: T201 - CLI output
        f"{name}: stream=0x{stream:016x} global={record * DOC_BYTES + begin} "
        f"bytes={len(data)} wire=0x{hash_wire(data):016x} "
        f"byte=0x{hash_byte(data):016x}"
    )
    wire, byte = golden()
    print(f"aggregate: wire=0x{wire:016x} byte=0x{byte:016x}")  # noqa: T201 - CLI output
    print(f"chunked-wire: 0x{chunked_hash_golden():016x}")  # noqa: T201 - CLI output
    print("record0 prefix:", document(0x0123456789ABCDEF, 0)[:32].hex())  # noqa: T201 - CLI output


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    main()
