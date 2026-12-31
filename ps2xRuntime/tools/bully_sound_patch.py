#!/usr/bin/env python3
"""Bully (SLUS-21269): copies of the two sound modules of the disc that do not wait for the screen while they load a bank of sounds.

A bank is loaded by a thread of the console's other processor, while the game stands still. On the way it waits for the next refresh of
the screen, twice, and sleeps for another two when the way into the memory of the sounds is taken: some 60 milliseconds that nobody saw
next to the ones that the disc took to read it. Here the disc answers at once, so those are the hitch that is felt when a place or a
mission brings its sounds. The copies look again after a millisecond. The clock of the sounds stays as it is, and so does the music.

The big banks, those of the bicycles, the steps and the fights, waited for more: they are read over the memory where the voices and the
music come in, so first these had to end. There was no room for more in the console. The copy asks for all of it, 268 KB more, behind the
memory that the console had (IopMemory::ExtraBase), and gives all the banks a place of their own. What it had before is left for the rest.

    python bully_sound_patch.py <the disc's folder or drive> <PS2X_DISC_FIXES>

The copies go in modules/SYSTEM of that folder.
"""
import pathlib
import struct
import sys

CODE = 0xA0  # where the code of either module begins in its file
NAP = 0x240403E8  # li a0, 1000: for DelayThread, a millisecond

# Where the banks are read, and behind it the two voices, the third one and the music: (register, first half, second half) of the distance
# from the beginning, for each. There are two places that ask for that memory, when the module starts and when it takes it again.
LUI, ORI = 0x3C020000, 0x34420000  # lui v0 / ori v0, v0
BEFORE = (0x2B000, 0x37000, 0x43000, 0x5B000)
MORE = 0x6E000 - 0x2B000  # the biggest bank, BathRm.bnk, is 0x6E000 bytes long


def places(ask: int, distances: tuple) -> dict:
    """`ask`: where the size is loaded, and behind it what kind of memory and where; `distances`: where each distance is."""
    out = {ask: (LUI | 0x8, LUI | (0x8B000 + MORE) >> 16), ask + 8: (0x3445B000, 0x34450000 | (0x8B000 + MORE) & 0xFFFF),
           ask + 4: (0x00002021, 0x24040002),  # AllocSysMemory: li a0, 0, the first place where it fits -> li a0, 2, at an address
           ask + 16: (0x00003021, 0x3C060020)}  # li a2, 0 -> lui a2, 0x20: that address, 0x200000
    for (high, low), distance in zip(distances, BEFORE):
        out[high] = (LUI | distance >> 16, LUI | (distance + MORE) >> 16)
        out[low] = (ORI | distance & 0xFFFF, ORI | (distance + MORE) & 0xFFFF)
    return out


# module: {address: (what is there, what goes there)}. The addresses of the calls are those of the module's own table of imports, and the
# loader moves them all with it.
CHANGES = {
    "AUDVAG.IRX": {
        **places(0x9320, ((0x93B4, 0x93BC), (0x93CC, 0x93D0), (0x93E0, 0x93E4), (0x93F4, 0x93F8))),
        **places(0x94FC, ((0x9590, 0x9598), (0x95A8, 0x95AC), (0x95BC, 0x95C0), (0x95D0, 0x95D4))),
        # the size from which a bank waits for the voices to end
        0x7C34: (0x3C010002, 0x3C010000 | (0x2B000 + MORE) >> 16),
        0x7C38: (0x3421B001, 0x34210001 | (0x2B000 + MORE) & 0xFFFF),
        # before it asks for the bank, and after; what follows waits for the reading to end by itself
        0x7EE8: (0x0C0000BB, 0x0C000088),  # WaitVblankEnd -> DelayThread
        0x7EEC: (0x00000000, NAP),
        0x7F04: (0x0C0000BB, 0x0C00007E),  # WaitVblankEnd -> GetThreadId, that does nothing
    },
    "SCREAM.IRX": {
        0x82E0: (0x340480E8, NAP),  # the way into the memory of the sounds is taken: 33000 microseconds
    },
}


def patched(name: str, data: bytes) -> bytes:
    out = bytearray(data)
    for address, (before, after) in CHANGES[name].items():
        word, = struct.unpack_from("<I", out, CODE + address)
        if word != before:
            raise SystemExit(f"{name}: at {address:#x} there is {word:#010x}, not {before:#010x}; another edition of the game?")
        struct.pack_into("<I", out, CODE + address, after)
    return bytes(out)


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    disc, fixes = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    copies = {name: patched(name, (disc / "SYSTEM" / name).read_bytes()) for name in CHANGES}
    folder = fixes / "modules" / "SYSTEM"
    folder.mkdir(parents=True, exist_ok=True)
    for name, data in copies.items():
        (folder / name).write_bytes(data)
    print(f"{len(copies)} modules in {folder}")


if __name__ == "__main__":
    main()
