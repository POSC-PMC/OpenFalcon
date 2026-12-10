#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Convert AOSP PinyinIME raw dict_pinyin.dat into an 8-byte aligned read-only
binary blob (magic "OFPYDIC1") suitable for zero-copy .rodata mmap/incbin
across both 32-bit armv7l and 64-bit aarch64/x86_64 targets.
"""

import argparse
import os
import struct
import sys


MAGIC = b"OFPYDIC1"
K_MAX_LEMMA_SIZE = 8
K_CODEBOOK_SIZE = 256
SIZEOF_LMA_NODE_LE0 = 16
SIZEOF_LMA_NODE_GE1 = 10


def align8_pad(buf: bytearray) -> None:
    rem = len(buf) & 7
    if rem:
        buf.extend(b"\x00" * (8 - rem))


def append_aligned(buf: bytearray, payload: bytes) -> None:
    align8_pad(buf)
    buf.extend(payload)
    align8_pad(buf)


def convert(in_path: str, out_path: str) -> None:
    with open(in_path, "rb") as f:
        data = f.read()

    off = 0
    total = len(data)

    # 1. SpellingTrie
    if off + 13 > total:
        raise ValueError("Truncated SpellingTrie header")
    spl_size, spl_num, score_amp, avg_score = struct.unpack_from("<IIfB", data, off)
    off += 13
    spl_buf_bytes = spl_size * spl_num
    if off + spl_buf_bytes > total:
        raise ValueError("Truncated SpellingTrie buf")
    spl_buf = data[off : off + spl_buf_bytes]
    off += spl_buf_bytes

    # 2. DictList
    dl_hdr_size = 4 + (K_MAX_LEMMA_SIZE + 1) * 4 * 2
    if off + dl_hdr_size > total:
        raise ValueError("Truncated DictList header")
    scis_num = struct.unpack_from("<I", data, off)[0]
    off += 4
    start_pos = struct.unpack_from(f"<{K_MAX_LEMMA_SIZE + 1}I", data, off)
    off += (K_MAX_LEMMA_SIZE + 1) * 4
    start_id = list(struct.unpack_from(f"<{K_MAX_LEMMA_SIZE + 1}I", data, off))
    off += (K_MAX_LEMMA_SIZE + 1) * 4
    for i in range(K_MAX_LEMMA_SIZE):
        if start_pos[i + 1] >= start_pos[i]:
            cnt = (start_pos[i + 1] - start_pos[i]) // (i + 1)
            min_end_id = start_id[i] + cnt
            if start_id[i + 1] < min_end_id:
                start_id[i + 1] = min_end_id

    scis_hz_bytes = scis_num * 2
    scis_splid_bytes = scis_num * 2
    buf_bytes = start_pos[K_MAX_LEMMA_SIZE] * 2
    if off + scis_hz_bytes + scis_splid_bytes + buf_bytes > total:
        raise ValueError("Truncated DictList arrays")
    scis_hz = data[off : off + scis_hz_bytes]
    off += scis_hz_bytes
    scis_splid = data[off : off + scis_splid_bytes]
    off += scis_splid_bytes
    dl_buf = data[off : off + buf_bytes]
    off += buf_bytes

    # 3. DictTrie
    if off + 16 > total:
        raise ValueError("Truncated DictTrie header")
    le0_num, ge1_num, idx_len, top_num = struct.unpack_from("<4I", data, off)
    off += 16
    le0_bytes = le0_num * SIZEOF_LMA_NODE_LE0
    ge1_bytes = ge1_num * SIZEOF_LMA_NODE_GE1
    if off + le0_bytes + ge1_bytes + idx_len > total:
        raise ValueError("Truncated DictTrie arrays")
    le0_data = data[off : off + le0_bytes]
    off += le0_bytes
    ge1_data = data[off : off + ge1_bytes]
    off += ge1_bytes
    idx_data = data[off : off + idx_len]
    off += idx_len

    # 4. NGram
    if off + 4 > total:
        raise ValueError("Truncated NGram header")
    idx_num = struct.unpack_from("<I", data, off)[0]
    off += 4
    freq_codes_bytes = K_CODEBOOK_SIZE * 2
    if off + freq_codes_bytes + idx_num > total:
        raise ValueError("Truncated NGram arrays")
    freq_codes = data[off : off + freq_codes_bytes]
    off += freq_codes_bytes
    lma_freq_idx = data[off : off + idx_num]
    off += idx_num

    if off != total:
        raise ValueError(f"Unexpected trailing bytes: {total - off}")

    out = bytearray()
    out.extend(MAGIC)  # 8B

    # SpellingTrie section: 16B header + 8B-aligned spelling_buf
    out.extend(struct.pack("<IIfI", spl_size, spl_num, score_amp, avg_score))
    append_aligned(out, spl_buf)

    # DictList section: 80B header + 8B-aligned scis_hz, scis_splid, buf
    out.extend(struct.pack("<II", scis_num, 0))
    out.extend(struct.pack(f"<{K_MAX_LEMMA_SIZE + 1}I", *start_pos))
    out.extend(struct.pack(f"<{K_MAX_LEMMA_SIZE + 1}I", *start_id))
    append_aligned(out, scis_hz)
    append_aligned(out, scis_splid)
    append_aligned(out, dl_buf)

    # DictTrie section: 16B header + 8B-aligned root_, nodes_ge1_, lma_idx_buf_
    out.extend(struct.pack("<4I", le0_num, ge1_num, idx_len, top_num))
    append_aligned(out, le0_data)
    append_aligned(out, ge1_data)
    append_aligned(out, idx_data)

    # NGram section: 8B header + 8B-aligned freq_codes_, lma_freq_idx_
    out.extend(struct.pack("<II", idx_num, 0))
    append_aligned(out, freq_codes)
    append_aligned(out, lma_freq_idx)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(out)

    print(
        f"Packed {in_path} ({total} B) -> {out_path} ({len(out)} B): "
        f"spl={spl_num}, scis={scis_num}, le0={le0_num}, ge1={ge1_num}, idx={idx_num}"
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("input", help="Input AOSP dict_pinyin.dat")
    parser.add_argument("output", help="Output 8B-aligned dict_pinyin_aligned.bin")
    args = parser.parse_args()
    convert(args.input, args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
