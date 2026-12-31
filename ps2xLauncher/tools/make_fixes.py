#!/usr/bin/env python3
"""Writes fixes.bin: how to make, out of the files on a disc, those that the game needs a little different (see src/fixes.h). It has
what is new in each of them and where the rest is on the disc, so the disc itself is needed to make them.

    python make_fixes.py <the disc's folder or drive> <fixes.bin> <name>=<folder> [<name>=<folder>...]

Each folder has files with their paths on the disc, or those in a folder of their own (144/SCRIPTS/SCRIPTS.IMG); what is not on the disc
is left out. The results go to <name>/... of whoever plays.
"""
import hashlib
import pathlib
import struct
import sys

KEY, STEP, NEW = 12, 8, 0xFFFFFFFF


def pieces(old, new):
    """`new` as (length, where in `old` or NEW), and the bytes that are new."""
    places = {}
    for at in range(0, len(old) - KEY + 1, STEP):
        places.setdefault(old[at:at + KEY], at)

    def same(a, b):
        most, count, step = min(len(old) - a, len(new) - b), 0, 4096
        while step:
            while count + step <= most and old[a + count:a + count + step] == new[b + count:b + count + step]:
                count += step
            step //= 4
        return count

    result, added, at, said, shift = [], bytearray(), 0, 0, 0
    while at < len(new):
        source = at + shift # goes on from where it was, when only a few bytes were others
        length = same(source, at) if 0 <= source < len(old) else 0
        if length < KEY:
            source = places.get(new[at:at + KEY], -1)
            length = same(source, at) if source >= 0 else 0
        if length < KEY:
            at += 1
            continue
        while source > 0 and at > said and old[source - 1] == new[at - 1]:
            source, at, length = source - 1, at - 1, length + 1
        if at > said:
            result.append((at - said, NEW))
            added += new[said:at]
        result.append((length, source))
        at += length
        said, shift = at, source + length - at
    if at > said:
        result.append((at - said, NEW))
        added += new[said:at]
    return result, bytes(added)


def rebuilt(old, parts, added):
    result, at = bytearray(), 0
    for length, source in parts:
        result += added[at:at + length] if source == NEW else old[source:source + length]
        at += length if source == NEW else 0
    return bytes(result)


def on_disc(disc, path):
    """The file of the disc that `path` is about, whatever the case of its name, and its path there."""
    parts = pathlib.PurePath(path).parts
    for first in range(len(parts)):
        place, found = disc, []
        for part in parts[first:]:
            place = next((entry for entry in place.iterdir() if entry.name.upper() == part.upper()), None) if place.is_dir() else None
            if place is None:
                break
            found.append(place.name)
        if place is not None and place.is_file():
            return place, "/".join(found)
    return None, None


def make(disc, folders):
    content, count = b"", 0
    for name, folder in folders.items():
        for path in sorted(p for p in pathlib.Path(folder).rglob("*") if p.is_file()):
            place, source = on_disc(pathlib.Path(disc), path.relative_to(folder))
            if place is None:
                continue
            old, new = place.read_bytes(), path.read_bytes()
            parts, added = pieces(old, new)
            assert rebuilt(old, parts, added) == new
            blocks = {old[at:at + 32] for at in range(0, len(old) - 31, 16)}
            assert not any(added[at:at + 32] in blocks and len(set(added[at:at + 32])) > 4 for at in range(len(added) - 31)), "something of the disc would go with it"
            result = f"{name}/{path.relative_to(folder).as_posix()}"
            print(f"  {result}: {len(added)} new bytes of {len(new)}, in {len(parts)} pieces")
            for text in (source, result):
                content += struct.pack("<I", len(text)) + text.encode()
            content += struct.pack("<I", len(old)) + hashlib.sha256(old).digest() + struct.pack("<I", len(new)) + hashlib.sha256(new).digest()
            content += struct.pack("<I", len(parts)) + b"".join(struct.pack("<2I", *part) for part in parts) + struct.pack("<I", len(added)) + added
            count += 1
    return b"PS2XFIX1" + struct.pack("<I", count) + content


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    pathlib.Path(sys.argv[2]).write_bytes(make(sys.argv[1], dict(word.split("=", 1) for word in sys.argv[3:])))
