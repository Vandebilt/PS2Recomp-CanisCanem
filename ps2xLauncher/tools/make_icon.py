#!/usr/bin/env python3
"""Draws src/launcher.ico: the disc of src/artwork.h with the sign of play on it. Only to be run when it changes."""
import math
import pathlib
import struct
import zlib


def disc(x, y, small):
    """The colour (red, green, blue, cover) at a point of a disc of radius 1."""
    part, angle = math.hypot(x, y), math.atan2(y, x)
    if part > 1:
        return 0, 0, 0, 0
    # The sign of play, on a plain centre
    if -0.22 <= x <= 0.36 and abs(y) <= (0.36 - x) * 0.60:
        return 0.98, 0.74, 0.27, 1
    if part < 0.56:
        return 0.070, 0.082, 0.105, 1
    warm, cool = abs(math.cos(angle + 0.85)) ** 10, abs(math.cos(angle - 0.62)) ** 14
    base = (0.30, 0.33, 0.39) if small else (0.22, 0.25, 0.30)
    edge = 0.25 if part > 0.94 or part < 0.60 else 0
    return tuple(min(1, b + warm * 0.75 * w + cool * 0.55 * c + edge) for b, w, c in zip(base, (0.86, 0.56, 0.20), (0.30, 0.42, 0.62))) + (1,)


def png(side):
    fine, rows = 4, bytearray()
    for y in range(side):
        rows.append(0)
        for x in range(side):
            total = [0.0] * 4
            for i in range(fine * fine):
                at = [((v + (k + 0.5) / fine) / side * 2 - 1) * 1.02 for v, k in ((x, i % fine), (y, i // fine))]
                for c, value in enumerate(disc(*at, side <= 32)):
                    total[c] += value
            cover = total[3]
            rows += bytes(round(255 * v / cover) if cover else 0 for v in total[:3]) + bytes([round(255 * cover / fine / fine)])
    chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", side, side, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b"")


if __name__ == "__main__":
    sides = (16, 20, 24, 32, 48, 64, 128, 256)
    pictures = [png(side) for side in sides]
    icon, at = struct.pack("<3H", 0, 1, len(sides)), 6 + 16 * len(sides)
    for side, picture in zip(sides, pictures):
        icon += struct.pack("<4B2H2I", side % 256, side % 256, 0, 0, 1, 32, len(picture), at)
        at += len(picture)
    (pathlib.Path(__file__).parents[1] / "src" / "launcher.ico").write_bytes(icon + b"".join(pictures))
