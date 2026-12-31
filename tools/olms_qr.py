#!/usr/bin/env python3
# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

"""Pure-Python zero-dependency ISO/IEC 18004 QR Code SVG generator.

Supports Byte mode, Error Correction Level M, Versions 1..10 (up to 213 UTF-8 bytes).
"""

from __future__ import annotations

import argparse
import sys
import xml.etree.ElementTree as ET
from typing import List, Tuple

# ISO/IEC 18004 Table 9 — Level M block structure for Versions 1..10:
# (total_codewords, ec_per_block, g1_blocks, g1_data_cw, g2_blocks, g2_data_cw)
_LEVEL_M_SPECS = {
    1:  (26,  10, 1, 16, 0, 0),
    2:  (44,  16, 1, 28, 0, 0),
    3:  (70,  26, 1, 44, 0, 0),
    4:  (100, 18, 2, 32, 0, 0),
    5:  (134, 24, 2, 43, 0, 0),
    6:  (172, 16, 4, 27, 0, 0),
    7:  (196, 18, 4, 31, 0, 0),
    8:  (242, 22, 2, 38, 2, 39),
    9:  (292, 22, 3, 36, 2, 37),
    10: (346, 26, 4, 43, 1, 44),
}

# ISO/IEC 18004 Table E.1 — Alignment pattern center coordinates
_ALIGNMENT_COORDS = {
    1:  (),
    2:  (6, 18),
    3:  (6, 22),
    4:  (6, 26),
    5:  (6, 30),
    6:  (6, 34),
    7:  (6, 22, 38),
    8:  (6, 24, 42),
    9:  (6, 26, 46),
    10: (6, 28, 50),
}

# ISO/IEC 18004 Table 1 — Remainder bits after final codeword
_REMAINDER_BITS = {
    1: 0, 2: 7, 3: 7, 4: 7, 5: 7, 6: 7, 7: 0, 8: 0, 9: 0, 10: 0,
}

# ISO/IEC 18004 Table C.1 — Precomputed 15-bit format info for Level M, masks 0..7
_FORMAT_BITS_M = [
    0x5412, 0x5125, 0x5E7C, 0x5B4B, 0x45F9, 0x40CE, 0x4F97, 0x4AA0,
]

# ISO/IEC 18004 Table D.1 — Precomputed 18-bit version info for Versions 7..10
_VERSION_BITS = {
    7:  0x07C94,
    8:  0x085BC,
    9:  0x09A99,
    10: 0x0A4D3,
}

# GF(256) exp/log tables with primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D)
_GF_EXP = [0] * 512
_GF_LOG = [0] * 256
_x = 1
for _i in range(255):
    _GF_EXP[_i] = _x
    _GF_LOG[_x] = _i
    _x <<= 1
    if _x & 0x100:
        _x ^= 0x11D
for _i in range(255, 512):
    _GF_EXP[_i] = _GF_EXP[_i - 255]


def _gf_mul(a: int, b: int) -> int:
    if a == 0 or b == 0:
        return 0
    return _GF_EXP[_GF_LOG[a] + _GF_LOG[b]]


def _gf_inv(a: int) -> int:
    if a == 0:
        raise ZeroDivisionError("inverse of 0 in GF(256)")
    return _GF_EXP[255 - _GF_LOG[a]]


def _poly_mul(p: List[int], q: List[int]) -> List[int]:
    out = [0] * (len(p) + len(q) - 1)
    for i, a in enumerate(p):
        if a == 0:
            continue
        for j, b in enumerate(q):
            out[i + j] ^= _gf_mul(a, b)
    return out


def _rs_generator(ec_len: int) -> List[int]:
    g = [1]
    for i in range(ec_len):
        g = _poly_mul(g, [1, _GF_EXP[i]])
    return g


def _rs_encode(data: List[int], ec_len: int) -> List[int]:
    gen = _rs_generator(ec_len)
    buf = list(data) + [0] * ec_len
    for i in range(len(data)):
        coef = buf[i]
        if coef != 0:
            for j in range(1, len(gen)):
                buf[i + j] ^= _gf_mul(gen[j], coef)
    return buf[len(data):]


def _choose_version(byte_len: int) -> int:
    for v in range(1, 11):
        _, _, g1_b, g1_d, g2_b, g2_d = _LEVEL_M_SPECS[v]
        data_cw = g1_b * g1_d + g2_b * g2_d
        char_count_bits = 8 if v <= 9 else 16
        capacity_bytes = (data_cw * 8 - 4 - char_count_bits) // 8
        if byte_len <= capacity_bytes:
            return v
    raise ValueError(f"QR payload too long ({byte_len} bytes; max 213 for Level M v1..10)")


def _build_data_codewords(payload: bytes, version: int) -> List[int]:
    _, _, g1_b, g1_d, g2_b, g2_d = _LEVEL_M_SPECS[version]
    data_cw = g1_b * g1_d + g2_b * g2_d
    char_count_bits = 8 if version <= 9 else 16

    bits: List[int] = []

    def push(val: int, width: int) -> None:
        for shift in range(width - 1, -1, -1):
            bits.append((val >> shift) & 1)

    push(0b0100, 4)  # Byte mode indicator
    push(len(payload), char_count_bits)
    for b in payload:
        push(b, 8)

    # Terminator (up to 4 zero bits)
    total_data_bits = data_cw * 8
    term_len = min(4, total_data_bits - len(bits))
    bits.extend([0] * term_len)

    # Pad to byte boundary
    while len(bits) % 8 != 0:
        bits.append(0)

    out = []
    for i in range(0, len(bits), 8):
        byte = 0
        for j in range(8):
            byte = (byte << 1) | bits[i + j]
        out.append(byte)

    pad_bytes = (0xEC, 0x11)
    idx = 0
    while len(out) < data_cw:
        out.append(pad_bytes[idx & 1])
        idx += 1
    return out


def _interleave_codewords(data_cw: List[int], version: int) -> Tuple[List[int], List[Tuple[List[int], List[int]]]]:
    total_cw, ec_len, g1_b, g1_d, g2_b, g2_d = _LEVEL_M_SPECS[version]
    blocks: List[Tuple[List[int], List[int]]] = []
    pos = 0
    for _ in range(g1_b):
        blk = data_cw[pos:pos + g1_d]
        pos += g1_d
        blocks.append((blk, _rs_encode(blk, ec_len)))
    for _ in range(g2_b):
        blk = data_cw[pos:pos + g2_d]
        pos += g2_d
        blocks.append((blk, _rs_encode(blk, ec_len)))

    max_data = max(len(b[0]) for b in blocks)
    interleaved: List[int] = []
    for i in range(max_data):
        for d, _ in blocks:
            if i < len(d):
                interleaved.append(d[i])
    for i in range(ec_len):
        for _, ec in blocks:
            interleaved.append(ec[i])

    if len(interleaved) != total_cw:
        raise RuntimeError(f"Codeword count mismatch: got {len(interleaved)}, expected {total_cw}")
    return interleaved, blocks


def _place_finder(grid: List[List[bool]], reserved: List[List[bool]], top: int, left: int, size: int) -> None:
    for dr in range(-1, 8):
        r = top + dr
        if r < 0 or r >= size:
            continue
        for dc in range(-1, 8):
            c = left + dc
            if c < 0 or c >= size:
                continue
            if 0 <= dr <= 6 and 0 <= dc <= 6:
                dark = (
                    dr in (0, 6)
                    or dc in (0, 6)
                    or (2 <= dr <= 4 and 2 <= dc <= 4)
                )
            else:
                dark = False
            grid[r][c] = dark
            reserved[r][c] = True


def _place_alignment(grid: List[List[bool]], reserved: List[List[bool]], cr: int, cc: int) -> None:
    for dr in range(-2, 3):
        for dc in range(-2, 3):
            r = cr + dr
            c = cc + dc
            dark = max(abs(dr), abs(dc)) in (0, 2)
            grid[r][c] = dark
            reserved[r][c] = True


def _reserve_format_and_version(grid: List[List[bool]], reserved: List[List[bool]], version: int, size: int) -> None:
    # Format info around top-left finder
    for i in range(9):
        if i != 6:
            reserved[8][i] = True
            reserved[i][8] = True
    # Format info bottom-left and top-right
    for i in range(8):
        reserved[8][size - 1 - i] = True
    for i in range(7):
        reserved[size - 1 - i][8] = True

    # Dark module at (4*version + 9, 8)
    grid[4 * version + 9][8] = True
    reserved[4 * version + 9][8] = True

    # Version info for v >= 7
    if version >= 7:
        bits = _VERSION_BITS[version]
        for i in range(18):
            bit = bool((bits >> i) & 1)
            a = size - 11 + (i % 3)
            b = i // 3
            # Bottom-left block (3x6)
            grid[a][b] = bit
            reserved[a][b] = True
            # Top-right block (6x3)
            grid[b][a] = bit
            reserved[b][a] = True


def _write_format_bits(grid: List[List[bool]], mask: int, size: int) -> None:
    bits = _FORMAT_BITS_M[mask]
    # Bit 14 is MSB placed near top-left; bit 0 is LSB placed at top-right/bottom-left
    tl_coords_1 = [
        (8, 0), (8, 1), (8, 2), (8, 3), (8, 4), (8, 5),
        (8, 7), (8, 8), (7, 8),
        (5, 8), (4, 8), (3, 8), (2, 8), (1, 8), (0, 8),
    ]
    for idx in range(15):
        val = bool((bits >> (14 - idx)) & 1)
        r, c = tl_coords_1[idx]
        grid[r][c] = val

    # Split copy: bottom-left (bits 14..8) and top-right (bits 7..0)
    for i in range(7):
        val = bool((bits >> (14 - i)) & 1)
        grid[size - 1 - i][8] = val
    for i in range(8):
        val = bool((bits >> (7 - i)) & 1)
        grid[8][size - 8 + i] = val


def _mask_condition(mask: int, r: int, c: int) -> bool:
    if mask == 0:
        return (r + c) % 2 == 0
    if mask == 1:
        return r % 2 == 0
    if mask == 2:
        return c % 3 == 0
    if mask == 3:
        return (r + c) % 3 == 0
    if mask == 4:
        return ((r // 2) + (c // 3)) % 2 == 0
    if mask == 5:
        return ((r * c) % 2 + (r * c) % 3) == 0
    if mask == 6:
        return (((r * c) % 2) + ((r * c) % 3)) % 2 == 0
    if mask == 7:
        return (((r + c) % 2) + ((r * c) % 3)) % 2 == 0
    raise ValueError(f"Invalid QR mask index: {mask}")


def _place_data_bits(grid: List[List[bool]], reserved: List[List[bool]], bit_stream: List[int], size: int) -> None:
    bit_idx = 0
    col = size - 1
    upward = True
    while col > 0:
        if col == 6:
            col -= 1
        rows = range(size - 1, -1, -1) if upward else range(size)
        for r in rows:
            for c in (col, col - 1):
                if not reserved[r][c]:
                    if bit_idx < len(bit_stream):
                        grid[r][c] = bool(bit_stream[bit_idx])
                        bit_idx += 1
                    else:
                        grid[r][c] = False
        upward = not upward
        col -= 2


def _penalty_score(grid: List[List[bool]]) -> int:
    n = len(grid)
    score = 0

    # Rule 1: runs of 5+ identical modules in rows/columns
    for r in range(n):
        run = 1
        for c in range(1, n):
            if grid[r][c] == grid[r][c - 1]:
                run += 1
            else:
                if run >= 5:
                    score += 3 + (run - 5)
                run = 1
        if run >= 5:
            score += 3 + (run - 5)
    for c in range(n):
        run = 1
        for r in range(1, n):
            if grid[r][c] == grid[r - 1][c]:
                run += 1
            else:
                if run >= 5:
                    score += 3 + (run - 5)
                run = 1
        if run >= 5:
            score += 3 + (run - 5)

    # Rule 2: 2x2 blocks of identical color
    for r in range(n - 1):
        for c in range(n - 1):
            v = grid[r][c]
            if grid[r][c + 1] == v and grid[r + 1][c] == v and grid[r + 1][c + 1] == v:
                score += 3

    # Rule 3: finder-like patterns 1:1:3:1:1 with 4 light modules on either side
    pat_a = (True, False, True, True, True, False, True, False, False, False, False)
    pat_b = (False, False, False, False, True, False, True, True, True, False, True)
    for r in range(n):
        row = grid[r]
        for c in range(n - 10):
            seg = tuple(row[c:c + 11])
            if seg == pat_a or seg == pat_b:
                score += 40
    for c in range(n):
        for r in range(n - 10):
            seg = tuple(grid[r + k][c] for k in range(11))
            if seg == pat_a or seg == pat_b:
                score += 40

    # Rule 4: dark module balance relative to 50%
    dark_count = sum(1 for r in range(n) for c in range(n) if grid[r][c])
    pct = (dark_count * 100) // (n * n)
    prev5 = abs(pct - (pct % 5) - 50) // 5
    next5 = abs(pct + (5 - (pct % 5)) - 50) // 5
    score += min(prev5, next5) * 10
    return score


def _build_base_matrix(version: int, bit_stream: List[int]) -> Tuple[List[List[bool]], List[List[bool]]]:
    size = 17 + 4 * version
    grid = [[False] * size for _ in range(size)]
    reserved = [[False] * size for _ in range(size)]

    # Finder patterns + separators
    _place_finder(grid, reserved, 0, 0, size)
    _place_finder(grid, reserved, 0, size - 7, size)
    _place_finder(grid, reserved, size - 7, 0, size)

    # Alignment patterns (skip corners overlapping finder patterns)
    coords = _ALIGNMENT_COORDS[version]
    if coords:
        last = coords[-1]
        for cr in coords:
            for cc in coords:
                if (cr == 6 and cc == 6) or (cr == 6 and cc == last) or (cr == last and cc == 6):
                    continue
                _place_alignment(grid, reserved, cr, cc)

    # Timing patterns
    for i in range(8, size - 8):
        dark = (i % 2 == 0)
        grid[6][i] = dark
        reserved[6][i] = True
        grid[i][6] = dark
        reserved[i][6] = True

    _reserve_format_and_version(grid, reserved, version, size)
    _place_data_bits(grid, reserved, bit_stream, size)
    return grid, reserved


def encode_qr_matrix(text: str) -> List[List[bool]]:
    """Encode a UTF-8 string as a QR Code Level-M matrix (list of rows of bool)."""
    payload = text.encode("utf-8")
    version = _choose_version(len(payload))
    data_cw = _build_data_codewords(payload, version)
    codewords, _ = _interleave_codewords(data_cw, version)

    bit_stream: List[int] = []
    for cw in codewords:
        for shift in range(7, -1, -1):
            bit_stream.append((cw >> shift) & 1)
    bit_stream.extend([0] * _REMAINDER_BITS[version])

    base_grid, reserved = _build_base_matrix(version, bit_stream)
    size = len(base_grid)

    best_score = None
    best_grid = None
    for mask in range(8):
        cand = [row[:] for row in base_grid]
        for r in range(size):
            for c in range(size):
                if not reserved[r][c] and _mask_condition(mask, r, c):
                    cand[r][c] = not cand[r][c]
        _write_format_bits(cand, mask, size)
        s = _penalty_score(cand)
        if best_score is None or s < best_score:
            best_score = s
            best_grid = cand
    return best_grid  # type: ignore[return-value]


def qr_to_svg(text: str, border: int = 4, module_px: int = 8) -> str:
    """Render a UTF-8 string as a compact, valid standalone QR SVG document."""
    matrix = encode_qr_matrix(text)
    n = len(matrix)
    total_modules = n + 2 * border
    px_size = total_modules * module_px

    # Merge horizontal dark runs per row for compact SVG path data
    cmds: List[str] = []
    for r, row in enumerate(matrix):
        y = r + border
        c = 0
        while c < n:
            if row[c]:
                start = c
                while c < n and row[c]:
                    c += 1
                width = c - start
                cmds.append(f"M{start + border},{y}h{width}v1h-{width}z")
            else:
                c += 1

    path_d = "".join(cmds)
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" '
        f'width="{px_size}" height="{px_size}" '
        f'viewBox="0 0 {total_modules} {total_modules}" '
        f'shape-rendering="crispEdges">'
        f'<rect width="{total_modules}" height="{total_modules}" fill="#FFFFFF"/>'
        f'<path fill="#000000" d="{path_d}"/>'
        f'</svg>\n'
    )


def _bch_check(val: int, gen: int, width: int) -> int:
    v = val
    for shift in range(width - 1, -1, -1):
        if v & (1 << shift):
            deg = gen.bit_length() - 1
            if shift >= deg:
                v ^= gen << (shift - deg)
    return v


def _self_test() -> int:
    # 1. GF(256) mul/inv identities
    assert _gf_mul(0, 123) == 0
    assert _gf_mul(1, 217) == 217
    for a in (1, 2, 7, 19, 42, 127, 255):
        assert _gf_mul(a, _gf_inv(a)) == 1, f"GF inverse failed for {a}"

    # 2. Verify precomputed BCH(15,5) format strings (after unmasking 0x5412)
    for mask, fmt in enumerate(_FORMAT_BITS_M):
        raw = fmt ^ 0x5412
        assert _bch_check(raw, 0x537, 15) == 0, f"Bad format BCH for mask {mask}"
        assert ((raw >> 13) & 0b11) == 0b00, f"Format EC level != M for mask {mask}"
        assert ((raw >> 10) & 0b111) == mask, f"Format mask mismatch for mask {mask}"

    # 3. Verify precomputed BCH(18,6) version strings for v7..v10
    for v, vbits in _VERSION_BITS.items():
        assert _bch_check(vbits, 0x1F25, 18) == 0, f"Bad version BCH for v{v}"
        assert (vbits >> 12) == v, f"Version bits mismatch for v{v}"

    # 4. Reed-Solomon zero-syndrome check + geometry + SVG check across versions 1..10
    test_payloads = [
        "https://a.io",                                                  # v1
        "https://www.cat-core.de",                                       # v2
        "https://www.trusstilt.de",                                      # v2
        "https://www.keyhelmshop.it/",                                   # v3
        "https://spettacolo.live/",                                      # v2
        "https://openlivemixingsystem.org/become-an-angel.html",         # v4
        "X" * 80,                                                        # v5
        "Y" * 105,                                                       # v6
        "Z" * 120,                                                       # v7
        "A" * 150,                                                       # v8
        "B" * 178,                                                       # v9
        "C" * 213,                                                       # v10
    ]
    seen_versions = set()
    for text in test_payloads:
        payload = text.encode("utf-8")
        v = _choose_version(len(payload))
        seen_versions.add(v)
        data_cw = _build_data_codewords(payload, v)
        _, blocks = _interleave_codewords(data_cw, v)
        ec_len = _LEVEL_M_SPECS[v][1]
        # Zero syndrome check for every RS block: P(alpha^i) == 0 for i in 0..ec_len-1
        for d_blk, ec_blk in blocks:
            cw = d_blk + ec_blk
            for root_exp in range(ec_len):
                x = _GF_EXP[root_exp]
                acc = 0
                for coef in cw:
                    acc = _gf_mul(acc, x) ^ coef
                assert acc == 0, f"RS syndrome non-zero for v{v}, root={root_exp}"

        mat = encode_qr_matrix(text)
        size = 17 + 4 * v
        assert len(mat) == size and all(len(r) == size for r in mat)

        # Finder patterns at 3 corners
        for top, left in ((0, 0), (0, size - 7), (size - 7, 0)):
            for dr in range(7):
                for dc in range(7):
                    expected = (
                        dr in (0, 6)
                        or dc in (0, 6)
                        or (2 <= dr <= 4 and 2 <= dc <= 4)
                    )
                    assert mat[top + dr][left + dc] is expected, f"Finder mismatch v{v} ({top},{left})"

        # Dark module
        assert mat[4 * v + 9][8] is True, f"Dark module missing v{v}"

        # Timing patterns
        for i in range(8, size - 8):
            expected = (i % 2 == 0)
            assert mat[6][i] is expected, f"H timing mismatch v{v} col {i}"
            assert mat[i][6] is expected, f"V timing mismatch v{v} row {i}"

        # SVG validity
        svg = qr_to_svg(text)
        root = ET.fromstring(svg)
        assert root.tag.endswith("svg")
        assert len(list(root)) == 2  # background rect + merged path

    assert seen_versions == set(range(1, 11)), f"Did not exercise all versions 1..10: {sorted(seen_versions)}"
    print(f"[OK] olms_qr self-test passed (versions {sorted(seen_versions)}, RS syndromes=0, SVG valid)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="OLMS offline QR Code SVG generator (Level M, v1..10)")
    parser.add_argument("--self-test", action="store_true", help="Run GF(256), RS syndrome, geometry, and SVG tests")
    parser.add_argument("--text", help="Text/URL to encode as SVG")
    parser.add_argument("--out", help="Output SVG file path (default: stdout)")
    parser.add_argument("--border", type=int, default=4, help="Quiet zone width in modules (default: 4)")
    parser.add_argument("--module-px", type=int, default=8, help="Rendered pixel scale per module (default: 8)")
    args = parser.parse_args()

    if args.self_test:
        return _self_test()
    if not args.text:
        parser.error("Provide --text or --self-test")
    svg = qr_to_svg(args.text, border=args.border, module_px=args.module_px)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as fh:
            fh.write(svg)
    else:
        sys.stdout.write(svg)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
