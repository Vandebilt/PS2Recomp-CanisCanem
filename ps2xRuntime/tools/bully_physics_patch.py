"""Lets the recompiled Bully sources (SLUS-21269) move things alike whatever the pictures per second.

The game measures how long every picture lasts, and almost everything it moves takes that into account. Some of it does not: it
does a fixed amount in every picture, which on the console, with 30 of them, was fine. With 144 a mower stops in no time, a ball
that rolls slowly brakes five times as hard, and whatever is aimed with the stick turns five times as fast. Each of these amounts
now goes through ps2_picture_step.h, which leaves it as it was at 30 pictures per second. And the click of the pause, which lasted
until the next picture, is heard whole: ps2_pause_click.h.

The rest is the same, though nothing falls or rolls: the weather that lasts so many pictures, the drops and the dust thrown in each
of them, the textures and the clouds that move a little every time, the horn that sounds for 45 of them, the trails that get a
point in each (ps2_trails.h), the wait for something to be loaded, that gives up after 200.

And two things that have nothing to do with the pictures: a camera that goes nowhere does not stop the game (ps2_lost_camera.h), and
whoever runs turns with the camera (ps2_free_look.h). And a translated game opens with subtitles
(ps2_subtitles.h), and the menu of the pause has two more rows, to save and to close the game (ps2_pause_rows.h). And the mouse turns
the view by itself (ps2_aim.h).

usage: python -I bully_physics_patch.py <dir> [<dir>...] [--twins <dir>]
       <dir>: where the translated functions are (the runner, and any others apart); --twins: what eefast.py wrote from them, to
       change those as well instead of writing them all again. After bully_60fps_patch.py; once is enough, twice does no harm.
"""
import argparse
import bisect
import os
import re
import sys

STEP = "READ32(0x5E57B4u)"  # how long the picture lasts, in fiftieths of a second
# After the instruction at an address, a register of the FPU becomes what it comes to in this picture; or something else is done.
FACTOR, SHARE, BLEND, MOVE, EASE, PUSH = "factorFor", "shareFor", "blendFor", "moveFor", "easeFor", "pushFor"
ONCE = "ctx->f[13] = 1.0f;"  # the exponent of a power whose base has already been made what it comes to
# How many pictures of the console end in this one, by the clock of the game: the thousandths of a second now and in the one before.
NOW = "READ32(0x5E57A4u)"
BEFORE = "READ32(0x5E57ACu)"
TURNS = "ps2_host::turnsFor(%s, %s, %s)" % (NOW, BEFORE, STEP)
WHOLE = "ctx->f[1] = ps2_host::wholeFor(ctx->f[1], %s, %s, %s);" % (NOW, BEFORE, STEP)


# How wide the view is, and how wide it is when he walks.
WIDE = "READ32(0x686DC0u), READ32(ADD32(READ32(0x5E6AE4u), 0x6Cu))"


def looks(register, numbers):
    """What the mouse adds to how high he looks when he aims; the numbers of that view are where `register` says, at `numbers`."""
    at = "READ32(ADD32(GPR_U32(ctx, %d), 0x%x))" % (register, numbers)
    return "ctx->f[12] += ps2_host::aimMousePitch(READ32(ADD32(%s, 0x20)), READ32(ADD32(%s, 0x24)), %s, READ8(0x6C7056u));" % (at, at, WIDE)


def counted(register, amount=-1):
    """What has been counted in every picture is counted once for each of the console's."""
    return "SET_GPR_S32(ctx, %d, (int32_t)ADD32(GPR_U32(ctx, %d), (uint32_t)(%s * (%s - 1))));" % (register, register, amount, TURNS)


def grows(register, amount):
    """What gets so much more, or less, in every picture."""
    return "SET_GPR_S32(ctx, %d, (int32_t)ADD32(GPR_U32(ctx, %d), (uint32_t)(%s(%s, %d) - %d))));" % (
        register, register, "" if amount > 0 else "-", TURNS[:-1], abs(amount), abs(amount))


def chance(result, register, below):
    """What happens in a picture if a number at random is less than `below`."""
    return "SET_GPR_U64(ctx, %d, ((int64_t)GPR_S64(ctx, %d) < (int64_t)ps2_host::chanceFor(%d, %s)) ? 1 : 0);" % (result, register, below, STEP)


def sometimes(register, otherwise="0.0f"):
    """A number that is compared to know whether to throw something: not in all of the pictures."""
    return "ctx->f[%d] = %s != 0 ? ctx->f[%d] : %s;" % (register, TURNS, register, otherwise)


def between(register, speed):
    """What moves in steps moves in every picture: a texture, whose data are where register 17 says."""
    return ("ctx->f[%d] += ps2_host::betweenFor(%s, %s, READ8(ADD32(GPR_U32(ctx, 17), 43)), READ8(ADD32(GPR_U32(ctx, 17), 46))) * "
            "(float)(int8_t)READ8(ADD32(GPR_U32(ctx, 17), %d)) / 128.0f;" % (register, NOW, STEP, speed))


SITES = {
    # things thrown that roll: what is left of their speed and their turning, fast and slow
    0x291968: (2, FACTOR), 0x291978: (2, FACTOR),
    # the turning of whatever has almost no resistance to the air
    0x28db2c: (1, FACTOR),
    # wheels when nobody accelerates: cars, the mower, karts (light, heavy, two wheels); then bicycles
    0x1d112c: (13, SHARE), 0x1d1168: (13, SHARE), 0x1d1184: (13, SHARE), 0x1beebc: (25, SHARE),
    # how fast the wheels of a bicycle follow the ground
    0x1c6c80: (1, BLEND), 0x1c6ccc: (1, BLEND),
    # looking around or aiming with the stick: its smoothing, then the two angles; and what a stick moves little by little
    0x38567c: (1, BLEND), 0x385698: (1, SHARE), 0x385714: (1, BLEND), 0x385730: (1, SHARE), 0x36be3c: (3, SHARE),
    # the handlebars of a bicycle, and what they take off its speed
    0x3c7db0: (12, EASE), 0x3c7da4: ONCE, 0x3c7c5c: (12, EASE), 0x3c7c54: ONCE, 0x3c7c50: (12, EASE), 0x3c7c6c: ONCE,
    # moving by leaning, as he runs or rides: where he turns to, how fast he goes, how much he leans, and the push of a turn
    0x3676b8: (12, EASE), 0x3676c0: ONCE, 0x367820: (12, EASE), 0x367818: ONCE,
    0x3679d8: (4, BLEND), 0x3679f4: (2, BLEND), 0x367a3c: "ctx->f[2] = ps2_host::blendFor(ctx->f[2], %s);" % STEP, 0x367a50: (2, BLEND),
    0x367a88: (4, BLEND), 0x367aa4: (2, BLEND), 0x367ac0: (4, BLEND), 0x367adc: (2, BLEND),
    0x367fe0: (12, PUSH), 0x367fe4: ONCE, 0x3681f8: (12, PUSH), 0x3681fc: ONCE,
    # the wheel of the weapons
    0x2fd444: (12, EASE), 0x2fd43c: ONCE,
    # shaking the stick: how much it has moved, and for how long that counts
    0x36badc: (3, MOVE), 0x36baec: (0, BLEND), 0x36baf8: (1, FACTOR),
    # moving along a line, and getting up to speed on it
    0x3aa328: (1, SHARE), 0x36291c: (2, SHARE), 0x362960: (2, SHARE),
    # the camera that goes from one place to another: its speed, how far it is, how it follows
    0x384510: (1, SHARE), 0x384534: (1, SHARE), 0x38453c: (1, SHARE), 0x384490: (6, BLEND),
    # the camera that follows him. It is moved three times in every picture, and how long that is counts for some of it only: how closely it
    # follows, to the sides and up and down; from how far he has to go to be moving; how it gets behind him by itself, and to its height; how
    # it goes up when someone is near, or for whoever is being looked at; how it moves away when it is too near; how it changes places;
    # and how its numbers go from those of walking to those of running
    0x4711f4: (6, BLEND), 0x4711fc: (5, BLEND), 0x473554: (0, SHARE),
    0x473ce4: "ctx->f[21] = ps2_host::blendFor(ctx->f[21], %s);" % STEP, 0x473fb4: (20, BLEND), 0x473eb4: (2, SHARE), 0x473e68: (21, SHARE),
    0x474214: (1, SHARE), 0x474818: (1, BLEND), 0x47483c: (1, BLEND),
    0x46cb54: (13, BLEND),
    # aiming, over his shoulder and through a sight: what the view keeps of its speed, and what the stick adds; how little it can turn; how
    # smoothly it does; how he gets up and crouches; and from when the stick has been let go. And the mouse, that turns it by itself
    0x1d3ef0: "ctx->f[0] = ps2_host::aimKeeps(ctx->f[0], %s);" % STEP, 0x1d3f14: "ctx->f[3] = ps2_host::aimGains(ctx->f[3]);",
    0x49d754: (0, SHARE), 0x49dad0: (0, SHARE), 0x49daf8: (2, BLEND), 0x49d8cc: (0, BLEND), 0x49cd04: (1, BLEND),
    0x49d358: (1, SHARE), 0x49d37c: (1, SHARE),
    0x286444: (0, SHARE), 0x28647c: (1, BLEND), 0x2862f4: (0, BLEND), 0x286138: (1, SHARE), 0x28615c: (1, SHARE),
    0x49db20: "ctx->f[2] += ps2_host::aimMouseYaw(%s);" % WIDE, 0x49d338: looks(19, 0x110), 0x49d8d8: "ctx->f[0] += ps2_host::aimMouseNow();",
    0x2864e4: "ctx->f[12] += ps2_host::aimMouseYaw(%s);" % WIDE, 0x286118: looks(16, 0x28), 0x286300: "ctx->f[0] += ps2_host::aimMouseNow();",
    # and the camera that follows him, with the mouse
    0x46c284: "ctx->f[0] += ps2_host::walkMouseYaw(rdram);", 0x46c2ac: "ctx->f[0] += ps2_host::walkMouseUp(rdram);",
    # and a wall behind him: for how long it counts once it is not there, and how much it has to push the camera
    0x47237c: counted(2, -1), 0x472398: (0, SHARE), 0x472710: (1, SHARE),
    # jets of drops, sparks and smoke: how far they go, how much they stray, how they slow down
    0x409b2c: (4, SHARE), 0x409b98: (0, SHARE), 0x409c0c: (0, FACTOR),
    # the nine lights that float around: their pull, and their way
    0x392190: (3, SHARE), 0x3921f4: (0, SHARE), 0x392204: (0, SHARE), 0x392214: (0, SHARE),
    # things that shine on and off, turn, or appear little by little
    0x1feee0: (2, SHARE), 0x1feef0: (2, SHARE), 0x37b5b0: (2, SHARE), 0x3386e0: (2, SHARE), 0x3041ec: (1, SHARE), 0x1d4e28: (1, SHARE),
    0x4c7ecc: (1, SHARE), 0x4c824c: (1, SHARE), 0x4c8630: (1, SHARE),
    # how people, vehicles, things and buildings come into view and go, less and less transparent
    0x199278: grows(6, 16), 0x19928c: grows(6, 16), 0x199254: grows(6, -8), 0x199258: grows(6, -6),
    0x1a59a4: grows(5, 16), 0x1d04ac: grows(5, -16), 0x1d04d8: grows(5, 16),
    0x2093dc: grows(2, 16), 0x209530: grows(2, 16), 0x20a1a4: grows(2, 16), 0x20a37c: grows(2, 16),
    # things to pick up, that shine; and what floats up from someone, from side to side
    0x30ee5c: (2, SHARE), 0x3fd940: (3, SHARE),
    # the weather: how long each kind of it lasts; whether a lightning begins, and whether it ends; the drops that splash on the ground
    0x1456fc: counted(3), 0x145990: chance(1, 2, 200), 0x14591c: chance(1, 2, 32), 0x145cdc: sometimes(0, "ctx->f[1]"),
    # the clouds: with the wind, and by themselves
    0x14fe6c: (1, SHARE), 0x14febc: (1, SHARE),
    # textures that move: to and fro, two that go round, and the steps of each model
    0x17e8fc: (8, FACTOR), 0x17e904: (9, FACTOR), 0x17e940: (2, SHARE), 0x17e918: (3, SHARE), 0x17e91c: (4, SHARE),
    0x17ff88: counted(2, 1), 0x17ffa0: "SET_GPR_U64(ctx, 5, %s != 0 ? GPR_U64(ctx, 5) : 0);" % TURNS,
    0x180018: between(0, 41), 0x18002c: between(0, 42),
    # the dust and the smoke of the wheels of cars and bicycles, and the water that they throw
    0x1adcf4: sometimes(1), 0x1add84: sometimes(1), 0x1c22d4: sometimes(1),
    0x1b7dc4: "SET_GPR_U64(ctx, 18, %s != 0 ? GPR_U64(ctx, 18) : 0);" % TURNS,
    # the horn: how long it sounds, and how long until the next time
    0x1b69bc: counted(3), 0x1c950c: counted(3),
    0x1abd74: "SET_GPR_S32(ctx, 3, (int32_t)ADD32(GPR_U32(ctx, 3), %s != 0 ? 0u : 1u));" % TURNS,
    0x1c009c: "SET_GPR_S32(ctx, 3, (int32_t)ADD32(GPR_U32(ctx, 3), %s != 0 ? 0u : 1u));" % TURNS,
    # the zoom of the camera; the arrow of the menus, to and fro; moving the picture on the television, in the options
    0x3ccaf8: (2, SHARE), 0x3d7814: "ctx->f[0] += ps2_host::shareFor(ctx->f[2], %s) - ctx->f[2];" % STEP,
    0x4a7f30: (1, SHARE), 0x4a7f9c: (0, SHARE), 0x4a8004: (1, SHARE), 0x4a8070: (0, SHARE),
    # timers that take from themselves the whole milliseconds of each picture; the last one, for drops and dust, three for every four
    **{at: WHOLE for at in (0x178630, 0x202874, 0x202940, 0x2029c0, 0x202aec, 0x202be0, 0x202c60, 0x202d8c, 0x202ea0, 0x202f20, 0x203048, 0x2031a8,
                            0x2032d0, 0x287fec, 0x2c7fd8, 0x3216b0, 0x3947d4, 0x3af0cc, 0x3b0918, 0x3b1138, 0x3b1268, 0x4c4634)},
    0x13feb0: "SET_GPR_S32(ctx, 19, (int32_t)ps2_host::wholeFor((float)GPR_S32(ctx, 19), %s, %s, %s, 3u, 4u));" % (NOW, BEFORE, STEP),
    # the trails of wheels, blows and things in the air: getting older, and how many points they have
    0x3e775c: "SET_GPR_ZE32(ctx, 3, ps2_host::trailRests(rdram, GPR_U32(ctx, 19), GPR_U32(ctx, 3), %s));" % TURNS,
    0x3e78cc: "SET_GPR_S32(ctx, 4, ps2_host::trailPoints(rdram, GPR_U32(ctx, 2), GPR_S32(ctx, 4), %s));" % TURNS,
    0x3e7a28: "SET_GPR_S32(ctx, 4, ps2_host::trailOldest(GPR_S32(ctx, 4), %s));" % TURNS,
    # whether something is being loaded, that the missions wait for: until six pictures after the last thing, and no more than two hundred
    0x14d440: counted(4), 0x14d45c: counted(3, 1),
    # other waits that give up: for a piece of the town, an animation, and what somebody says (a hundred pictures, or five hundred)
    0x148d08: counted(2, 1), 0x34b70c: counted(2, 1), 0x34b7dc: counted(2, 1), 0x34b86c: counted(2, 1),
    # for how long the player has been under the ground before being taken out of there
    0x194a64: counted(2, 1), 0x194abc: counted(2, 1),
    # how fast whoever follows someone goes: what it came to in the last thirty pictures. In between, the last one is written again
    0x3aaf78: "SET_GPR_S32(ctx, 2, %s != 0 ? GPR_S32(ctx, 2) : (GPR_S32(ctx, 2) + 29) %% 30);" % TURNS,
    # running with the stick still while the camera is turned: whether the way he runs is kept
    0x3c0df8: "WRITE8(ADD32(GPR_U32(ctx, 17), 0x24), ps2_host::keepsHisWay());",
    # the menu of the pause, with two more rows: where they are and how many, for the list and when one is chosen; what it opens; what it says
    0x4b2550: "SET_GPR_ZE32(ctx, 5, ps2_host::pauseRows(rdram, GPR_U32(ctx, 5), GPR_U32(ctx, 16) != 0u, GPR_U32(ctx, 6) != 0u));",
    0x4b2598: "SET_GPR_ZE32(ctx, 25, ps2_host::pauseRowPlace(GPR_U32(ctx, 25)));",
    0x4b405c: "SET_GPR_ZE32(ctx, 2, ps2_host::pauseRowAt(GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 2)));",
    0x4b406c: "SET_GPR_ZE32(ctx, 2, ps2_host::pauseRowAt(GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 2)));",
    0x4b25d0: "SET_GPR_U64(ctx, 24, GPR_S32(ctx, 7) < ps2_host::pauseRowCount() ? 1 : 0);",
    0x4b2f34: "SET_GPR_ZE32(ctx, 3, ps2_host::pauseRowsNow(GPR_U32(ctx, 3)));",
    0x4b2f14: "SET_GPR_ZE32(ctx, 2, ps2_host::pauseRowOpens(rdram));",
    0x4af3b4: "SET_GPR_ZE32(ctx, 4, ps2_host::pauseRowName(GPR_U32(ctx, 16), GPR_U32(ctx, 4)));",
    0x4af488: "SET_GPR_ZE32(ctx, 5, ps2_host::pauseRowName(READ32(ADD32(GPR_U32(ctx, 17), 8)), GPR_U32(ctx, 5)));",
    # waiting for a bank of sounds to come or to go: until the next refresh, and how many times; one of them asks again every hundred
    0x1f5a84: "SET_GPR_ZE32(ctx, 3, ps2_host::bankRefresh(runtime->eeScheduler().eeCycle(), GPR_U32(ctx, 31), GPR_U32(ctx, 3)));",
    0x3ed708: "SET_GPR_U64(ctx, 2, ps2_host::bankLooksAgain(GPR_S32(ctx, 16)) ? 1 : 0);",
    0x3eec38: "SET_GPR_U64(ctx, 2, ps2_host::bankLooksAgain(GPR_S32(ctx, 18)) ? 1 : 0);",
    0x3ed7cc: "SET_GPR_U64(ctx, 2, ps2_host::bankLooksAgain(GPR_S32(ctx, 16)) ? 1 : 0);",
    0x3eefe8: "SET_GPR_S32(ctx, 17, ps2_host::bankLooks(GPR_S32(ctx, 17)));",
    0x3ef000: "SET_GPR_S32(ctx, 5, ps2_host::bankLooks(GPR_S32(ctx, 5)));",
    0x3efdb4: "SET_GPR_S32(ctx, 19, ps2_host::bankLooks(GPR_S32(ctx, 19)));",
    0x3efe68: "SET_GPR_S32(ctx, 19, ps2_host::bankLooks(GPR_S32(ctx, 19)));",
    # the options that the game opens with: the subtitles
    0x20c074: "WRITE8(ADD32(GPR_U32(ctx, 4), 12), ps2_host::subtitlesAtFirst());",
    # the place of the camera, to load the ground around it
    0x14d8a0: "ctx->f[1] = ps2_host::withinTown(ctx->f[1]);", 0x14d8a4: "ctx->f[0] = ps2_host::withinTown(ctx->f[0]);",
    # whether the voices have stopped, before the game stops them because the menu is open
    0x313514: "SET_GPR_ZE32(ctx, 2, ps2_host::voicesStopped(rdram, GPR_U32(ctx, 16), GPR_U32(ctx, 17)));",
}
INCLUDES = {"aim": '#include "runtime/ps2_aim.h"', "walkMouse": '#include "runtime/ps2_aim.h"', "bank": '#include "runtime/ps2_bank_wait.h"', "pauseRow": '#include "runtime/ps2_pause_rows.h"', "subtitlesAtFirst": '#include "runtime/ps2_subtitles.h"', "keepsHisWay": '#include "runtime/ps2_free_look.h"', "voicesStopped": '#include "runtime/ps2_pause_click.h"', "trail": '#include "runtime/ps2_trails.h"', "withinTown": '#include "runtime/ps2_lost_camera.h"', "For(": '#include "runtime/ps2_picture_step.h"'}
MARK = " // the same in a second"


def change(site):
    if isinstance(site, str):
        return site + MARK
    register, how = site
    return "ctx->f[%d] = ps2_host::%s(ctx->f[%d], %s);%s" % (register, how, register, STEP, MARK)


def included(text):
    """The text with the headers that it needs."""
    for name, line in INCLUDES.items():
        if re.search(r"ps2_host::\w*" + re.escape(name), text) and line not in text:
            text = text.replace("#include", line + "\n#include", 1)
    return text


def written(text):
    """The registers that a statement writes: ("f", 21), ("r", 5)."""
    found = re.findall(r"ctx->f\[(\d+)\] = |memcpy\(&ctx->f\[(\d+)\]|SET_GPR_\w+\(ctx, (\d+),", text)
    return {("r", int(r)) if r else ("f", int(f or bits)) for f, bits, r in found}


def kept(statement, site):
    """What a twin has to add after the change of a register that the instruction does not write itself. The twin keeps the registers to
    itself and puts them back before a call only if it has written them since the last one; and it does not know of this change."""
    others = sorted(written(change(site)) - written(statement))
    return "".join(" ctx->f[%d] = f%d;" % (n, n) if kind == "f" else " eeStore64(ctx, %d, 0, r%d);" % (n, n) for kind, n in others)


def same(text, statement):
    """The addresses of the instructions that say the same, in order."""
    found, address = set(), 0
    for line in text.split("\n"):
        m = re.match(r"\s*// 0x([0-9a-f]+): ", line)
        if m:
            address = int(m.group(1), 16)
        elif line.strip() == statement:
            found.add(address)
    return sorted(found)


def patch(text, sites):
    """The text with the sites in it changed, and for each one the statement that it follows. Several copies of an instruction (one
    that comes after a branch may have two) are all changed."""
    lines, done = text.split("\n"), {}
    for address, site in sites.items():
        at = [n for n, line in enumerate(lines) if re.match(r"\s*// 0x%x: " % address, line)]
        for n in reversed(at):
            k = n + 1
            while not lines[k].strip() or re.match(r"\s*ctx->(pc|in_delay_slot|branch_pc) = ", lines[k]):
                k += 1
            assert re.match(r"\s*(\{|ctx->f\[|do |SET_GPR_|WRITE8)", lines[k]), "%x: %s" % (address, lines[k])
            done[address] = lines[k].strip()
            if MARK not in lines[k + 1]:
                lines.insert(k + 1, re.match(r"\s*", lines[k]).group() + change(site))
    return "\n".join(lines), done


def read(path):
    with open(path, encoding="utf-8", newline="") as f:
        text = f.read()
    return text.replace("\r\n", "\n"), "\r\n" in text


def write(path, text, crlf):
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text.replace("\n", "\r\n") if crlf else text)


def sources(folders):
    """(path, first address) of the files that may have one of the sites: the function it is in, and the pieces of that function."""
    whole, pieces = {}, {}
    for folder in folders:
        for entry in os.scandir(folder):
            m = re.search(r"_0x([0-9a-f]+)\.cpp$", entry.name)
            if m:
                (pieces if entry.name.startswith(("entry_", "caseD_")) else whole)[int(m.group(1), 16)] = entry.path
    starts, found = sorted(whole), set()
    for site in SITES:
        start = starts[bisect.bisect_right(starts, site) - 1]
        found |= {(whole[start], start)} | {(path, at) for at, path in pieces.items() if start <= at <= site}
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dirs", nargs="+")
    parser.add_argument("--twins")
    args = parser.parse_args()
    left, functions = set(SITES), {}
    for path, start in sorted(sources(args.dirs)):
        text, crlf = read(path)
        m = re.search(r"^// Address: 0x([0-9a-f]+) - 0x([0-9a-f]+)", text, re.M)
        mine = {a: s for a, s in SITES.items() if m and int(m.group(1), 16) <= a < int(m.group(2), 16)}
        if not mine:
            continue
        new, done = patch(text, mine)
        left -= set(done)
        functions[start] = {a: (done[a], SITES[a], same(text, done[a])) for a in done}
        if new != text:
            write(path, included(new), crlf)
            print("changed", os.path.basename(path), " ".join("%x" % a for a in sorted(done)))
    if left:
        sys.exit("not found: " + " ".join("%x" % a for a in sorted(left)))
    if args.twins:
        twins(args.twins, functions)


def twins(folder, functions):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import eefast
    rewriter = eefast.Rewriter(0x5E77F0)

    def twin(statement):
        return rewriter.statement(statement, 0, None)[0].text

    found = set()
    for name in sorted(os.listdir(folder)):
        if not re.match(r"ee_fast_\w+\.cpp$", name):
            continue
        path = os.path.join(folder, name)
        text, crlf = read(path)
        pieces = re.split(r"(?m)^(?=void eefast_[0-9a-f]+\()", text)
        changed = []
        for n, piece in enumerate(pieces):
            m = re.match(r"void eefast_([0-9a-f]+)\(", piece)
            start = int(m.group(1), 16) if m else 0
            if "\n{" not in piece[:200] or not functions.get(start):
                continue
            for address, (statement, site, alike) in functions[start].items():
                old, short = twin(statement), twin(change(site))
                new = short + kept(statement, site)
                # what goes from the label before it to the next one: there it is in the same order, and none of them is left out
                labels = [(start, 0)] + [(int(k.group(1), 16), k.start()) for k in re.finditer(r"(?m)^L([0-9a-f]+):", piece)] + [(1 << 32, len(piece))]
                n_label = max(i for i in range(len(labels) - 1) if labels[i][0] <= address)
                (first, begins), (last, ends) = labels[n_label], labels[n_label + 1]
                at = [k.end() for k in re.finditer(r"(?m)^ *" + re.escape(old) + "$", piece) if begins <= k.start() < ends]
                alike = [k for k in alike if first <= k < last]
                assert len(at) == len(alike), "%s, twin of %x: %x is there %d times, not %d: %s" % (name, start, address, len(at), len(alike), old)
                k = at[alike.index(address)]
                rest = piece[k:].lstrip()
                if not rest.startswith(new):
                    piece = piece[:k] + "\n    " + new + (piece[k:] if not rest.startswith(short) else "\n" + rest[len(short):].lstrip("\n"))
                found.add((start, address))
            changed.append("%x" % start)
            pieces[n] = piece
        if changed:
            new = included("".join(pieces))
            if new != text:
                write(path, new, crlf)
                print("changed", name, " ".join(changed))
    print(len({a for _, a in found}), "of", len(SITES), "in twins")


if __name__ == "__main__":
    main()
