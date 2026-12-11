"""Applies the code half of the PCSX2 "Widescreen 16:9" patch (SLUS-21269, nemesis2000) to the recompiled Bully sources.

The original patch rewrites game code at run time (a cave at 0x471640 stores the immediates of two `lui`
instructions at 0x22280C and 0x1D4CF4). Recompiled code has no self-modifying code, so the immediates are read
from guest RAM instead (where the ELF image keeps the original instruction word) and the cave becomes plain C++.
The data half of the patch (two floats refreshed every vsync) is in EeScheduler.cpp.

usage: python -I bully_widescreen_patch.py <runner source dir>   (the folder with FUN_00471260_0x471260.cpp ...)
Set PS2X_ASPECT=4:3 at run time to keep the original 4:3 constants.
"""
import os
import re
import sys

root = sys.argv[1]

MARK = "bully widescreen (PCSX2 patch)"

CAVE = """    // 0x471640: %s
    ctx->pc = 0x471640u;
    {
        static const bool wsOn = []
        {
            const char *mode = std::getenv("PS2X_ASPECT");
            return !(mode != nullptr && std::strcmp(mode, "4:3") == 0);
        }();
        const bool ws = wsOn && (GPR_U64(ctx, 3) == GPR_U64(ctx, 4));
        FAST_WRITE16(0x22280Cu, ws ? 0xBEC0u : 0xBF00u);
        FAST_WRITE16(0x1D4CF4u, ws ? 0x3FC0u : 0x4000u);
        SET_GPR_S32(ctx, 3, (int32_t)((uint32_t)0x1D << 16));
        SET_GPR_S32(ctx, 4, ws ? (int32_t)-16640 : (int32_t)0x4000);
    }
""" % MARK


def read(name):
    with open(os.path.join(root, name), encoding="utf-8", newline="") as f:
        return f.read()


def write(name, text):
    with open(os.path.join(root, name), "w", encoding="utf-8", newline="") as f:
        f.write(text)


def with_nl(text, nl):
    return text.replace("\n", nl)


def add_includes(s, nl):
    if "#include <cstdlib>" in s:
        return s
    return s.replace("#include <stdexcept>" + nl, "#include <stdexcept>" + nl + "#include <cstdlib>" + nl + "#include <cstring>" + nl, 1)


def patch_cave(name, tail_pattern):
    s = read(name)
    if MARK in s:
        print("already patched", name)
        return
    nl = "\r\n" if "\r\n" in s else "\n"
    start = s.index("    // 0x471640: 0x1464000e")
    m = re.compile(tail_pattern).search(s, start)
    assert m, name
    s = s[:start] + with_nl(CAVE, nl) + s[m.start():]
    write(name, add_includes(s, nl))
    print("patched", name)


# FUN_00471260 keeps going after the cave; the entry fragment ends with it.
patch_cave("FUN_00471260_0x471260.cpp", r"label_47167c:")
patch_cave("entry_00471634_0x471634.cpp", r"    ctx->pc = 0x47167cu;\r?\n\}")


def patch_lui(name, addr, original_imm, reg):
    s = read(name)
    nl = "\r\n" if "\r\n" in s else "\n"
    old = "SET_GPR_S32(ctx, %d, (int32_t)((uint32_t)%d << 16));" % (reg, original_imm)
    new = "SET_GPR_S32(ctx, %d, (int32_t)((uint32_t)FAST_READ16(0x%XU) << 16)); // %s" % (reg, addr, MARK)
    if MARK in s:
        print("already patched", name)
        return
    marker = "// 0x%x:" % addr
    i = s.index(marker)
    j = s.index(old, i)
    assert j - i < 200, name
    s = s[:j] + new + s[j + len(old):]
    write(name, s)
    print("patched", name)


patch_lui("FUN_00222808_0x222808.cpp", 0x22280C, 0xBF00, 1)
patch_lui("FUN_001d4cf0_0x1d4cf0.cpp", 0x1D4CF4, 0x4000, 2)
