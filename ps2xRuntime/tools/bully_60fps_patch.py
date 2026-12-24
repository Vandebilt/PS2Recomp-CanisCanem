"""Lets the recompiled Bully sources (SLUS-21269) draw 60 pictures per second.

The main loop waits until two vertical blanks have passed since the last picture (0x1F3AC4: `lw $v0, -0x287C($gp)`,
`slti $v0, $v0, 2`). The 2 becomes a question to the host: see ps2_host::vblanksToWait. The game measures its own time
step, so everything keeps its speed.

Its clock needs a second change (FUN_00210300): it rounds the time of every picture down to whole milliseconds, which is 1% at
30 pictures per second and 4% at 60. What it cuts off is carried over to the next picture: see ps2_host::carryFraction.

While it waits for the vertical blank it goes round doing nothing, and every turn counts as a few cycles of the console: hundreds
of thousands of turns, some milliseconds of the host, that a picture which is late already does not have. Each counts as 8192.

And above 100 pictures it needs a third: the same function never lets the step be shorter than 0.5, 10 ms, so that the game would
go faster than real time. It becomes 0.05.

usage: python -I bully_60fps_patch.py <runner source dir>   (the folder with FUN_001f32e0_0x1f32e0.cpp ...)
Set PS2X_FPS=30 at run time for the original pace, or switch with F3.
"""
import os
import sys

OLD = "SET_GPR_U64(ctx, 2, ((int64_t)GPR_S64(ctx, 2) < (int64_t)(int32_t)2) ? 1 : 0);"
NEW = "SET_GPR_U64(ctx, 2, ((int64_t)GPR_S64(ctx, 2) < (int64_t)ps2_host::vblanksToWait(*runtime)) ? 1 : 0); // bully 60 fps"
TURN, WAITING_TURN = "if (runtime->eeCheckpointDue()) {", "if (runtime->eeCheckpointDue(8192u)) { // it only waits"
INCLUDE = '#include "runtime/ps2_host_options.h"'

for name in ("FUN_001f32e0_0x1f32e0.cpp", "entry_001f3ac4_0x1f3ac4.cpp"):
    path = os.path.join(sys.argv[1], name)
    with open(path, encoding="utf-8", newline="") as f:
        text = f.read()
    if NEW in text:
        print("already patched", name)
        continue
    nl = "\r\n" if "\r\n" in text else "\n"
    at = text.index(OLD, text.index("// 0x1f3ac8:"))
    assert at - text.index("// 0x1f3ac8:") < 200, name
    text = text[:at] + NEW + text[at + len(OLD):]
    at = text.index(TURN, text.index("// 0x1f3ad8:"))
    assert at - text.index("// 0x1f3ad8:") < 700, name
    text = text[:at] + WAITING_TURN + text[at + len(TURN):]
    text = text.replace("#include <stdexcept>" + nl, "#include <stdexcept>" + nl + INCLUDE + nl, 1)
    assert INCLUDE in text, name
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    print("patched", name)

CLOCK = {  # instruction: (what the translation says, what it should say)
    0x210360: ("(GPR_U32(ctx, 2) / divisor)", "ps2_host::carryQuotient(GPR_U32(ctx, 2), divisor)"),
    0x2103f4: ("FPU_CVT_W_S(ctx->f[3])", "FPU_CVT_W_S(ps2_host::carryFraction(0, ctx->f[3]))"),
    0x210460: ("FPU_CVT_W_S(ctx->f[0])", "FPU_CVT_W_S(ps2_host::carryFraction(1, ctx->f[0]))"),
    0x2104d0: ("(int32_t)((uint32_t)16128 << 16)", "(int32_t)((uint32_t)15692 << 16)"),  # 0.5 -> 0.05
}
for entry in os.scandir(sys.argv[1]):
    address = entry.name.rsplit("_0x", 1)[-1][:-4]
    if not entry.name.endswith(".cpp") or not address.startswith("210") or not 0x210300 <= int(address, 16) < 0x210600:
        continue
    with open(entry.path, encoding="utf-8", newline="") as f:
        text = f.read()
    changed = 0
    for pc, (old, new) in CLOCK.items():
        mark = "// 0x%x:" % pc
        if mark not in text or new in text:
            continue
        at = text.index(old, text.index(mark))
        assert at - text.index(mark) < 400, (entry.name, hex(pc))
        text = text[:at] + new + text[at + len(old):]
        changed += 1
    if changed:
        nl = "\r\n" if "\r\n" in text else "\n"
        if INCLUDE not in text:
            text = text.replace("#include <stdexcept>" + nl, "#include <stdexcept>" + nl + INCLUDE + nl, 1)
        with open(entry.path, "w", encoding="utf-8", newline="") as f:
            f.write(text)
        print("clock: %d changes in %s" % (changed, entry.name))
