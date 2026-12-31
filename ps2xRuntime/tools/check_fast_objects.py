"""Finds the recompiled functions, above all the fast twins of eefast.py, that the compiler got wrong.

The optimizer of MSVC (seen with 19.44.35217, /O2) sometimes takes a register that holds a host pointer for one that holds zero. In
Bully it happened to one of 17,936 twins: the camera collisions at 0x4718C0 began to count at the address of the stack instead of
0 and, depending on where Windows had put the memory of the console, never finished: the game froze.

The pointers of such a function (RDRAM, context, runtime, stack) are only good for reaching memory. Nobody adds, compares or copies their
lower 32 bits. This follows every register of the compiled code through all the paths of each function, and says where that rule
does not hold. What it finds, compile again without that optimizer: /d2SSAOptimizer-.

usage: python -I check_fast_objects.py --dumpbin DUMPBIN.EXE FOLDER   (the folder with the .obj)
It ends with 1 when it finds something.
"""
import argparse
import glob
import heapq
import multiprocessing
import os
import re
import struct
import subprocess
import sys

NAMES64 = "rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15".split()
WIDE = {name: i for i, name in enumerate(NAMES64)}
NARROW = {}
for names in ("eax ecx edx ebx esp ebp esi edi r8d r9d r10d r11d r12d r13d r14d r15d", "ax cx dx bx sp bp si di r8w r9w r10w r11w r12w r13w r14w r15w",
              "al cl dl bl spl bpl sil dil r8b r9b r10b r11b r12b r13b r14b r15b"):
    NARROW.update({name: i for i, name in enumerate(names.split())})
RSP = 4
# A name(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
RECOMPILED = re.compile(r"\?(\w+)@@YAXPEAEPEAUR5900Context@@PEAVPS2Runtime@@@Z$")
UNKNOWN, POINTER, NUMBER, EITHER = range(4)  # EITHER: it depends on the path
LOST_IN_CALLS = (0, 1, 2, 8, 9, 10, 11)
LARGEST = 60000  # instructions: beyond this it takes minutes, and only a few originals with a jump table to every one of theirs do
ONLY_READS = {"cmp", "test", "bt", "push", "comiss", "ucomiss", "prefetcht0"}
CHANGES_ITSELF = {"inc", "dec", "neg", "not", "shl", "shr", "sar", "rol", "ror", "btr", "bts"}


def functions_of(path):
    """The names of the functions of an object file, one per section of code and in the same order."""
    with open(path, "rb") as file:
        data = file.read()
    big = struct.unpack_from("<HH", data, 0) == (0, 0xFFFF)
    if big:
        sections, symbols, count = struct.unpack_from("<III", data, 44)
        headers, size = 56, 20
    else:
        sections, = struct.unpack_from("<H", data, 2)
        symbols, count = struct.unpack_from("<II", data, 8)
        headers, size = 20, 18
    strings = symbols + count * size
    code = [i + 1 for i in range(sections) if struct.unpack_from("<I", data, headers + 40 * i + 36)[0] & 0x20 and struct.unpack_from("<I", data, headers + 40 * i + 16)[0]]
    names, i = {}, 0
    while i < count:
        at = symbols + i * size
        value, = struct.unpack_from("<I", data, at + 8)
        section, = struct.unpack_from("<i" if big else "<h", data, at + 12)
        if section > 0 and value == 0 and data[at + size - 2] == 2:
            short = data[at:at + 8]
            if short[:4] == b"\0\0\0\0":
                begin = strings + struct.unpack_from("<I", short, 4)[0]
                short = data[begin:data.index(b"\0", begin)]
            names.setdefault(section, short.rstrip(b"\0").decode("latin1"))
        i += 1 + data[at + size - 1]
    return [names.get(section, "?") for section in code]


def decode(text):
    """(operation, operands): ("r", register, 64 or 32), ("m", [(register, scaled)], slot of the stack or None, constant?), ("i",), ("x",)."""
    parts = text.split(None, 1)
    if parts[0] in ("rep", "lock", "repne", "bnd") and len(parts) > 1:
        parts = parts[1].split(None, 1)
    if len(parts) < 2:
        return parts[0], []
    operands = []
    for operand in re.split(r",(?![^\[]*\])", parts[1]):
        operand = operand.strip()
        if operand in WIDE:
            operands.append(("r", WIDE[operand], 64))
        elif operand in NARROW:
            operands.append(("r", NARROW[operand], 32))
        elif "[" in operand:
            registers, offset, plain = [], 0, True
            for term in re.split(r"(?=[+-])", re.search(r"\[([^\]]*)\]", operand).group(1)):
                term = term.lstrip("+")
                factors = term.split("*")
                if factors[0] in WIDE:
                    registers.append((WIDE[factors[0]], len(factors) > 1 and factors[1] != "1"))
                elif factors[0] in NARROW:
                    registers.append((NARROW[factors[0]], True))
                elif re.fullmatch(r"-?[0-9A-F]+h?", term):
                    offset += int(term.rstrip("h"), 16) if term.endswith("h") or not term.lstrip("-").isdigit() else int(term)
                else:
                    plain = False
            offset -= 1 << 64 if offset >= 1 << 63 else 0
            slot = offset if plain and registers == [(RSP, False)] else None
            operands.append(("m", registers, slot, plain or bool(registers)))
        else:
            operands.append(("i",) if re.fullmatch(r"-?[0-9A-F]+h?", operand) else ("x",))
    return parts[0], operands


def join(a, b):
    return a if a == b or b == UNKNOWN else b if a == UNKNOWN else EITHER


def check(code):
    """[(offset, text)] of a function -> [(offset, text, what is wrong)]."""
    if len(code) > LARGEST:
        return []
    index = {offset: i for i, (offset, _) in enumerate(code)}
    decoded = [decode(text) for _, text in code]
    # The slots of the stack that a 64-bit register comes back from; the others, thousands in the largest functions, do not matter.
    spilled = {operands[1][2] for _, operands in decoded if len(operands) > 1 and operands[0][0] == "r" and operands[0][2] == 64 and operands[1][0] == "m"}
    decoded = [(operation, [operand if operand[0] != "m" or operand[2] in spilled else operand[:2] + (None,) + operand[3:] for operand in operands])
               if any(operand[0] == "m" and operand[2] is not None and operand[2] not in spilled for operand in operands) else (operation, operands)
               for operation, operands in decoded]
    starts, jumps = {0}, {}
    for i, (operation, _) in enumerate(decoded):
        if operation[0] == "j":
            target = re.search(r"\b([0-9A-F]{16})$", code[i][1])
            jumps[i] = index.get(int(target.group(1), 16)) if target else None
            starts |= {i + 1} | ({jumps[i]} if jumps[i] is not None else set())
        elif operation in ("ret", "int"):
            starts.add(i + 1)
    blocks = sorted(start for start in starts if start < len(code))
    ends = dict(zip(blocks, blocks[1:] + [len(code)]))
    # RDRAM, context and runtime are the three arguments.
    states = {0: ([UNKNOWN, POINTER, POINTER, UNKNOWN, POINTER, UNKNOWN, UNKNOWN, UNKNOWN, POINTER] + [UNKNOWN] * 7, {})}
    pending, waiting, wrong = [0], {0}, {}
    for _ in range(60 * len(blocks) + 100):
        if not pending:
            break
        block = heapq.heappop(pending)  # in the order of the code: hardly any block has to be looked at more than twice
        waiting.discard(block)
        registers, slots = list(states[block][0]), dict(states[block][1])
        for i in range(block, ends[block]):
            operation, operands = decoded[i]
            offset, text = code[i]

            def number(operand, what):
                """`operand` is used as a number: complain when it is the half of a pointer."""
                if operand[0] == "r" and operand[2] == 32 and registers[operand[1]] in (POINTER, EITHER):
                    wrong[offset] = (text, what + (", on some path" if registers[operand[1]] == EITHER else ""))

            def kind(operand):
                if operand[0] == "r":
                    return registers[operand[1]] if operand[2] == 64 else NUMBER
                if operand[0] == "m":
                    return slots.get(operand[2], UNKNOWN) if operand[2] is not None else UNKNOWN
                return NUMBER

            for operand in operands:
                if operand[0] == "m" and operand[1] and operand[2] is None and operand[1][0][0] != RSP and operation not in ("lea", "nop"):
                    bases = [registers[register] for register, _ in operand[1]]
                    if operand[3] and all(base == NUMBER for base in bases):
                        wrong[offset] = (text, "an address without a pointer")
                    if any(scaled and registers[register] in (POINTER, EITHER) for register, scaled in operand[1]):
                        wrong[offset] = (text, "a multiplied pointer")
            first = operands[0] if operands else ("x",)
            if operation == "mov" and len(operands) == 2:
                number(operands[1], "half a pointer")
                result = NUMBER if first[0] == "r" and first[2] == 32 else kind(operands[1])
                if first[0] == "r":
                    registers[first[1]] = result
                elif first[0] == "m" and first[2] is not None:
                    slots[first[2]] = result
            elif operation == "lea":
                bases = [registers[register] for register, _ in operands[1][1]] if operands[1][0] == "m" else []
                if first[2] == 32:
                    if POINTER in bases or EITHER in bases:
                        wrong[offset] = (text, "half a pointer" + ("" if POINTER in bases else ", on some path"))
                    registers[first[1]] = NUMBER
                else:
                    registers[first[1]] = POINTER if POINTER in bases else NUMBER if bases and all(base == NUMBER for base in bases) else UNKNOWN
            elif first[0] == "r" and len(operands) == 2 and (operation in ("xor", "sub", "sbb") and operands[0] == operands[1]
                                                             or operation == "or" and text.endswith(("0FFFFFFFFh", "0FFFFFFFFFFFFFFFFh"))):
                registers[first[1]] = NUMBER  # it does not matter what there was: 0 or -1, the shortest way
            elif operation == "call":
                for register in LOST_IN_CALLS:
                    registers[register] = UNKNOWN
            elif operation in ("mul", "div", "idiv") or operation == "imul" and len(operands) == 1:
                number(operands[-1], "half a pointer")
                registers[0] = registers[2] = NUMBER
            elif operation == "imul" and len(operands) == 3:
                number(operands[1], "half a pointer")
                registers[first[1]] = NUMBER
            elif operation in ("add", "sub", "and", "or", "xor", "imul", "cmp", "test", "adc", "sbb") and len(operands) == 2 and first[0] in "rm":
                for operand in operands:
                    number(operand, "half a pointer")
                kinds = [kind(operand) for operand in operands]
                if operation in ("cmp", "test"):
                    if first[0] == "r" and first[2] == 64 and first[1] != RSP and (POINTER in kinds and NUMBER in kinds or operation == "cmp" and EITHER in kinds):
                        wrong[offset] = (text, "a pointer compared with a number")
                else:
                    result = POINTER if POINTER in kinds and operation in ("add", "sub") else UNKNOWN if UNKNOWN in kinds or EITHER in kinds else NUMBER
                    if first[0] == "r":
                        registers[first[1]] = NUMBER if first[2] == 32 else result
                    elif first[2] is not None:
                        slots[first[2]] = result
            elif operation.startswith("cmov"):
                number(operands[1], "a pointer in the place of a number")
                registers[first[1]] = NUMBER if first[2] == 32 else join(registers[first[1]], kind(operands[1]))
            else:
                for k, operand in enumerate(operands):
                    if (k > 0 or operation in ONLY_READS or operation in CHANGES_ITSELF) and operation != "pop":
                        number(operand, "half a pointer")
                    if k == 1 and operand[0] == "r" and operand[2] == 64 and registers[operand[1]] in (POINTER, EITHER) and operation in ("movq", "movd", "cvtsi2ss"):
                        wrong[offset] = (text, "a pointer as a number")
                if first[0] == "r" and operation not in ONLY_READS:
                    registers[first[1]] = UNKNOWN if operation == "pop" else NUMBER
                elif first[0] == "m" and first[2] is not None and operation not in ONLY_READS:
                    slots[first[2]] = NUMBER
                if operation in ("cdq", "cqo"):
                    registers[2] = NUMBER
                elif operation == "cdqe":
                    registers[0] = NUMBER
        last = ends[block] - 1
        operation = decoded[last][0]
        following = [jumps[last]] if jumps.get(last) is not None else []
        if operation not in ("jmp", "ret", "int") and last + 1 < len(code):
            following.append(last + 1)
        for after in following:
            if after not in states:
                states[after] = (registers, slots)
                heapq.heappush(pending, after)
                waiting.add(after)
                continue
            old_registers, old_slots = states[after]
            merged = ([join(a, b) for a, b in zip(old_registers, registers)],
                      {slot: join(old_slots.get(slot, UNKNOWN), slots.get(slot, UNKNOWN)) for slot in {**old_slots, **slots}})
            if merged != states[after]:
                states[after] = merged
                if after not in waiting:
                    heapq.heappush(pending, after)
                    waiting.add(after)
    else:
        return [(code[0][0], code[0][1], "it was not possible to follow this function")]
    return [(offset, text, what) for offset, (text, what) in sorted(wrong.items())]


def check_object(job):
    dumpbin, path = job
    names = functions_of(path)
    listing = subprocess.run([dumpbin, "/nologo", "/disasm:nobytes", path], capture_output=True, text=True, errors="replace").stdout
    code = []
    for line in listing.splitlines():
        found = re.match(r"  ([0-9A-F]{16}): (.*)$", line)
        if found:
            offset = int(found.group(1), 16)
            if offset == 0:
                code.append([])  # every function has a section of its own
            code[-1].append((offset, found.group(2).split(";")[0].rstrip()))
    if len(code) != len(names):
        return 0, [(os.path.basename(path), "?", 0, "", "%d functions and %d names" % (len(code), len(names)))]
    functions = [(RECOMPILED.match(name), function) for name, function in zip(names, code)]
    functions = [(found.group(1), function) for found, function in functions if found]
    return len(functions), [(os.path.basename(path), name) + wrong for name, function in functions for wrong in check(function)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dumpbin", default="dumpbin.exe")
    parser.add_argument("folder")
    options = parser.parse_args()
    jobs = [(options.dumpbin, path) for path in sorted(glob.glob(os.path.join(options.folder, "*.obj")))]
    functions, wrong = 0, []
    with multiprocessing.Pool(max(1, (os.cpu_count() or 2) // 2)) as pool:
        for count, found in pool.imap_unordered(check_object, jobs):
            functions += count
            wrong += found
    for path, name, offset, text, what in sorted(wrong):
        print("%s %s+%x: %s (%s)" % (path, name, offset, " ".join(text.split()), what))
    print("%d functions, %d of them wrong" % (functions, len({entry[1] for entry in wrong})))
    sys.exit(1 if wrong or not functions else 0)


if __name__ == "__main__":
    main()
