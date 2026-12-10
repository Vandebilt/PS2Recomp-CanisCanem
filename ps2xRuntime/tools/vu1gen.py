#!/usr/bin/env python3
"""Generates C++ for VU1 microprograms captured from a game run (ahead-of-time translation).

The input is a capture written by the BULLY_VU1CAP hook of the runtime (layout documented in
ps2xTest/src/ps2_vu1_tests.cpp, "VU1CAP01"). For every distinct 16 KB micro memory image the tool finds the pairs
that can execute (a walk of the static control flow from the recorded entry points), cuts them into blocks and writes
one source file per image plus vu1_programs_register.cpp, which defines vu1RegisterGeneratedPrograms().

The generated code contains no semantics: each pair is a call VU1FmacOps::pair<Pc, Upper, Lower>, and the compiler
evaluates the decoder (constexpr) and folds it into the shared pair-issue body of the interpreter, so a translated
program behaves exactly like the interpreter running the same code. Straight runs are first tried as a whole with
VU1FmacOps::fastBlock (ps2_vu1_fast.inc), whose schedule the compiler computes from the words. Compile the generated files into the runtime
(CMake: -DPS2X_VU1_PROGRAM_SOURCES=<file;file;...>).

Usage: vu1gen.py CAPTURE OUTDIR [--only HASH[,HASH...]]
"""
import argparse
import os
import struct
import sys

CODE_SIZE = 0x4000
MASK64 = (1 << 64) - 1
STATE_PC_OFFSET = 608  # offsetof(VU1State, pc): vf[32][4] 512, vi[16] 64, acc 16, q p i r 16

BRANCH_B, BRANCH_BAL, BRANCH_JR, BRANCH_JALR = 0x20, 0x21, 0x24, 0x25
BRANCH_COND = (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F)


def code_hash(code):
    """Same function as vu1CodeHash in ps2_vu1_core.cpp."""
    h = (0x9E3779B97F4A7C15 ^ len(code)) & MASK64
    for (word,) in struct.iter_unpack('<Q', code):
        h = ((h ^ word) * 0xFF51AFD7ED558CCD) & MASK64
        h ^= h >> 32
    return h


def read_capture(path):
    codes = {}   # capture hash -> bytes
    entries = {}  # capture hash -> set of entry pcs
    cycles = {}
    with open(path, 'rb') as f:
        magic = f.read(8)
        if magic != b'VU1CAP01':
            sys.exit('not a VU1 capture: %r' % magic)
        state_size, code_size, data_size = struct.unpack('<III', f.read(12))
        if code_size != CODE_SIZE:
            sys.exit('unexpected micro memory size %d' % code_size)
        while True:
            raw = f.read(4)
            if len(raw) < 4:
                break
            (tag,) = struct.unpack('<I', raw)
            if tag == 1:
                (h,) = struct.unpack('<Q', f.read(8))
                codes[h] = f.read(code_size)
            elif tag in (2, 3):
                (h,) = struct.unpack('<Q', f.read(8))
                start_pc, top, itop, max_cycles = struct.unpack('<IIII', f.read(16))
                pre = f.read(state_size)
                f.seek(data_size, os.SEEK_CUR)
                post = f.read(state_size)
                f.seek(24, os.SEEK_CUR)  # data hash, packet hash, packet count
                pc = start_pc
                if tag == 3:
                    (pc,) = struct.unpack_from('<I', pre, STATE_PC_OFFSET)
                entries.setdefault(h, set()).add(pc & 0x3FFF)
                (cyc_pre,) = struct.unpack_from('<Q', pre, STATE_PC_OFFSET + 16)
                (cyc_post,) = struct.unpack_from('<Q', post, STATE_PC_OFFSET + 16)
                cycles[h] = cycles.get(h, 0) + max(0, cyc_post - cyc_pre)
            else:
                sys.exit('unknown record tag %d' % tag)
    return codes, entries, cycles


def pair_words(code, pc):
    lower, upper = struct.unpack_from('<II', code, pc)
    return upper, lower


def sext11(value):
    value &= 0x7FF
    return value - 0x800 if value & 0x400 else value


def branch_info(upper, lower, pc):
    """(kind, static target or None, links) of the lower half of the pair at pc, or None when it is no branch."""
    if upper & 0x80000000:  # I bit: the lower word is a float immediate
        return None
    op = (lower >> 25) & 0x7F
    if op in (BRANCH_B, BRANCH_BAL) or op in BRANCH_COND:
        target = (pc + 8 + sext11(lower) * 8) & 0x3FFF
        return op, target
    if op in (BRANCH_JR, BRANCH_JALR):
        return op, None
    return None


def find_blocks(code, entry_pcs):
    """Returns (leaders, blocks) where blocks maps a leader to the list of pc of its pairs."""
    leaders = set(entry_pcs)
    work = list(entry_pcs)
    seen = set()

    def add(pc):
        if pc not in leaders:
            leaders.add(pc)
        work.append(pc)

    # pass 1: discover leaders by walking straight lines until a block end
    while work:
        pc = work.pop()
        if pc in seen or pc + 8 > CODE_SIZE:
            continue
        seen.add(pc)
        cur = pc
        while cur + 8 <= CODE_SIZE:
            upper, lower = pair_words(code, cur)
            br = branch_info(upper, lower, cur)
            ends = bool(upper & 0x40000000)
            if br is not None:
                op, target = br
                if target is not None:
                    add(target)
                # the delay slot executes, and may itself branch
                slot = cur + 8
                if slot + 8 <= CODE_SIZE:
                    u2, l2 = pair_words(code, slot)
                    br2 = branch_info(u2, l2, slot)
                    if br2 is not None and br2[1] is not None:
                        add(br2[1])
                    if br2 is not None and br2[0] in (BRANCH_BAL, BRANCH_JALR):
                        add((slot + 16) & 0x3FFF)
                if op != BRANCH_B and op != BRANCH_JR:
                    add((cur + 16) & 0x3FFF)  # the fall-through (conditional branch) or the return point (link)
                break
            if ends:
                break
            cur += 8
            if cur in leaders and cur not in seen:
                work.append(cur)
                break
            if cur in seen:
                break
    # pass 2: cut the chains
    blocks = {}
    for leader in sorted(leaders):
        if leader + 8 > CODE_SIZE:
            continue
        chain = []
        cur = leader
        while cur + 8 <= CODE_SIZE:
            upper, lower = pair_words(code, cur)
            chain.append(cur)
            br = branch_info(upper, lower, cur)
            if br is not None or (upper & 0x40000000):
                if cur + 8 + 8 <= CODE_SIZE:
                    chain.append(cur + 8)  # the delay slot belongs to the block
                break
            cur += 8
            if cur in leaders:
                break
        blocks[leader] = chain
    return leaders, blocks


def emit_program(h, code, blocks, entry_pcs, out_dir):
    name = '%016x' % h
    path = os.path.join(out_dir, 'vu1_prog_%s.cpp' % name)
    pair_total = sum(len(c) for c in blocks.values())
    lines = []
    w = lines.append
    w('// Generated by ps2xRuntime/tools/vu1gen.py - do not edit.')
    w('// Microprogram image %s: %d pairs in %d blocks, entry points %s' % (
        name, pair_total, len(blocks), ' '.join('0x%04X' % pc for pc in sorted(entry_pcs))))
    w('#include "ps2_vu1_ops.h"')
    w('')
    w('#if defined(PS2X_VU1_FAST_FMAC)')
    w('extern const VU1CompiledProgram kVu1Program_%s;' % name)
    w('')
    w('namespace')
    w('{')
    w('using O = VU1FmacOps;')
    w('using Status = O::PairStatus;')
    w('using Ctx = O::BlockCtx;')
    w('')
    w('#define VU1_PAIR(pc, upper, lower) \\')
    w('    if (const Status s = O::pair<pc, upper, lower>(vu, c); s != Status::Issued) \\')
    w('        return s;')
    w('')
    for leader in sorted(blocks):
        w('Status block_%04x(VU1Interpreter &vu, const Ctx &c)' % leader)
        w('{')
        for pc in blocks[leader]:
            upper, lower = pair_words(code, pc)
            w('    VU1_PAIR(0x%04Xu, 0x%08Xu, 0x%08Xu)' % (pc, upper, lower))
        w('    return Status::Boundary;')
        w('}')
        w('')
    w('#undef VU1_PAIR')
    w('}')
    w('')
    w('const VU1CompiledProgram kVu1Program_%s = {' % name)
    w('    0x%016Xull,' % h)
    w('    "%s",' % name)
    w('    {')
    row = []
    for index in range(CODE_SIZE // 8):
        pc = index * 8
        row.append('block_%04x' % pc if pc in blocks else 'nullptr')
        if len(row) == 8:
            w('        ' + ', '.join(row) + ',')
            row = []
    if row:
        w('        ' + ', '.join(row) + ',')
    w('    }};')
    w('#endif')
    with open(path, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    return path, pair_total


MAX_CHAIN_PAIRS = 32   # longest straight run one function holds (the compiler slows down on huge functions)
PAIRS_PER_PART = 160   # pairs per generated source file, so the files compile in parallel


def nonempty_pair(code, pc):
    return pair_words(code, pc) != (0, 0)


def find_chains(code):
    """Cuts every non-empty pair of the image into chains: straight runs of at most MAX_CHAIN_PAIRS pairs that end after a
    branch or the E bit (and the delay slot that follows, whatever it holds) or before an empty pair. Targets of computed
    jumps (JR vi15) are not known statically, so every pair of a chain is an entry point of its function."""
    chains = []
    pc = 0
    while pc + 8 <= CODE_SIZE:
        if not nonempty_pair(code, pc):
            pc += 8
            continue
        chain = []
        cur = pc
        while cur + 8 <= CODE_SIZE and len(chain) < MAX_CHAIN_PAIRS:
            upper, lower = pair_words(code, cur)
            chain.append(cur)
            ends = branch_info(upper, lower, cur) is not None or bool(upper & 0x40000000)
            cur += 8
            if ends:
                if cur + 8 <= CODE_SIZE:
                    chain.append(cur)
                    cur += 8
                break
            if cur + 8 > CODE_SIZE or not nonempty_pair(code, cur):
                break
        chains.append(chain)
        pc = cur
    return chains


def goes_pair_by_pair(upper, lower):
    """Pairs VU1FmacOps::fastBlock does not cover: E/D/T bits, FSSET, FCSET, XGKICK and the EFU."""
    if upper & 0x58000000:
        return True
    if upper & 0x80000000:
        return False
    op = (lower >> 25) & 0x7F
    if op in (0x11, 0x15):
        return True
    if op == 0x40 and (lower & 0x3F) >= 0x3C:
        special = (lower & 3) | ((lower >> 4) & 0x7C)
        return special == 0x6C or special >= 0x70
    return False


def find_leaders(code, chains, entry_pcs):
    leaders = set(entry_pcs)
    for chain in chains:
        leaders.add(chain[0])
        for pc in chain:
            upper, lower = pair_words(code, pc)
            br = branch_info(upper, lower, pc)
            if br is not None and br[1] is not None:
                leaders.add(br[1])
    return leaders


def fast_segments(code, chain, leaders):
    """Maps the first pc of every run of a chain that can go on a fixed schedule to the pcs of the run. A run ends before
    a branch target or a pair that goes pair by pair, and a branch takes its delay slot along."""
    segments = {}
    current = []

    def close():
        if len(current) >= 2:
            segments[current[0]] = list(current)
        current.clear()

    index = 0
    while index < len(chain):
        pc = chain[index]
        upper, lower = pair_words(code, pc)
        if pc in leaders:
            close()
        if goes_pair_by_pair(upper, lower):
            close()
            index += 1
            continue
        if branch_info(upper, lower, pc) is not None:
            if index + 1 < len(chain):
                u2, l2 = pair_words(code, chain[index + 1])
                if not goes_pair_by_pair(u2, l2) and branch_info(u2, l2, chain[index + 1]) is None:
                    current.extend((pc, chain[index + 1]))
            close()
            index += 2
            continue
        current.append(pc)
        index += 1
    close()
    return segments


def emit_chain_program(h, code, chains, leaders, out_dir):
    """One function per chain (entered at any of its pairs through a switch on the PC), spread over several source files,
    and one table file mapping every pair address to the function that holds it."""
    name = '%016x' % h
    parts, current, current_pairs = [], [], 0
    for chain in chains:
        if current and current_pairs + len(chain) > PAIRS_PER_PART:
            parts.append(current)
            current, current_pairs = [], 0
        current.append(chain)
        current_pairs += len(chain)
    if current:
        parts.append(current)

    def function_name(chain):
        return 'vu1chain_%s_%04x' % (name, chain[0])

    signature = 'VU1FmacOps::PairStatus %s(VU1Interpreter &vu, const VU1FmacOps::BlockCtx &c)'
    paths = []
    for index, part in enumerate(parts):
        path = os.path.join(out_dir, 'vu1_prog_%s_p%02d.cpp' % (name, index))
        lines = ['// Generated by ps2xRuntime/tools/vu1gen.py - do not edit.',
                 '// Microprogram image %s, part %d: %d chains, %d pairs' % (
                     name, index, len(part), sum(len(c) for c in part)),
                 '#include "ps2_vu1_ops.h"', '', '#if defined(PS2X_VU1_FAST_FMAC)', '',
                 '#define VU1_PAIR(pc, upper, lower) \\',
                 '    if (const VU1FmacOps::PairStatus s = VU1FmacOps::pair<pc, upper, lower>(vu, c); \\',
                 '        s != VU1FmacOps::PairStatus::Issued) \\',
                 '        return s;', '']
        for chain in part:
            lines.append(signature % function_name(chain))
            lines.append('{')
            lines.append('    switch ((vu.state().pc - 0x%04Xu) >> 3)' % chain[0])
            lines.append('    {')
            lines.append('    default:')
            lines.append('        return VU1FmacOps::PairStatus::NotIssued;')
            segments = fast_segments(code, chain, leaders) if leaders is not None else {}
            for k, pc in enumerate(chain):
                upper, lower = pair_words(code, pc)
                if pc in segments:
                    words = []
                    for member in segments[pc]:
                        u, l = pair_words(code, member)
                        words.append('0x%016Xull' % ((u << 32) | l))
                    lines.append('    case %du:' % k)
                    lines.append('        if (VU1FmacOps::fastBlock<0x%04Xu, %s>(vu, c))' % (pc, ', '.join(words)))
                    lines.append('            return VU1FmacOps::PairStatus::Boundary;')
                    lines.append('        VU1_PAIR(0x%04Xu, 0x%08Xu, 0x%08Xu)' % (pc, upper, lower))
                else:
                    lines.append('    case %du: VU1_PAIR(0x%04Xu, 0x%08Xu, 0x%08Xu)' % (k, pc, upper, lower))
            lines.append('    }')
            lines.append('    return VU1FmacOps::PairStatus::Boundary;')
            lines.append('}')
            lines.append('')
        lines += ['#undef VU1_PAIR', '#endif']
        with open(path, 'w', newline='\n') as f:
            f.write('\n'.join(lines) + '\n')
        paths.append(path)

    owner = {}
    for chain in chains:
        for pc in chain:
            owner[pc] = chain
    table = os.path.join(out_dir, 'vu1_prog_%s.cpp' % name)
    lines = ['// Generated by ps2xRuntime/tools/vu1gen.py - do not edit.',
             '// Microprogram image %s: %d chains, %d pairs in %d source files' % (
                 name, len(chains), sum(len(c) for c in chains), len(parts)),
             '#include "ps2_vu1_ops.h"', '', '#if defined(PS2X_VU1_FAST_FMAC)', '',
             'extern const VU1CompiledProgram kVu1Program_%s;' % name]
    for chain in chains:
        lines.append('VU1FmacOps::PairStatus %s(VU1Interpreter &, const VU1FmacOps::BlockCtx &);' % function_name(chain))
    lines += ['', 'const VU1CompiledProgram kVu1Program_%s = {' % name, '    0x%016Xull,' % h, '    "%s",' % name, '    {']
    row = []
    for index in range(CODE_SIZE // 8):
        chain = owner.get(index * 8)
        row.append(function_name(chain) if chain is not None else 'nullptr')
        if len(row) == 6:
            lines.append('        ' + ', '.join(row) + ',')
            row = []
    if row:
        lines.append('        ' + ', '.join(row) + ',')
    lines += ['    }};', '#endif']
    with open(table, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    paths.append(table)
    return paths, sum(len(c) for c in chains), len(parts)


def emit_register(programs, out_dir):
    path = os.path.join(out_dir, 'vu1_programs_register.cpp')
    lines = ['// Generated by ps2xRuntime/tools/vu1gen.py - do not edit.', '#include "ps2_vu1_ops.h"', '',
             '#if defined(PS2X_VU1_FAST_FMAC)']
    for h in programs:
        lines.append('extern const VU1CompiledProgram kVu1Program_%016x;' % h)
    lines += ['', 'extern "C" void vu1RegisterGeneratedPrograms()', '{']
    for h in programs:
        lines.append('    vu1RegisterCompiledProgram(&kVu1Program_%016x);' % h)
    lines += ['}', '#else', 'extern "C" void vu1RegisterGeneratedPrograms() {}', '#endif']
    with open(path, 'w', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    return path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('capture')
    ap.add_argument('outdir')
    ap.add_argument('--only', default='', help='comma separated runtime hashes (vu1CodeHash) to generate')
    ap.add_argument('--mode', choices=('chains', 'blocks'), default='chains',
                    help='chains: every non-empty pair is compiled and enterable (computed jumps work); '
                         'blocks: only what the static control flow reaches from the recorded entry points')
    ap.add_argument('--no-fast', action='store_true', help='chains mode: do not emit fixed-schedule blocks')
    args = ap.parse_args()
    os.makedirs(args.outdir, exist_ok=True)
    codes, entries, cycles = read_capture(args.capture)
    only = {int(x, 16) for x in args.only.split(',') if x}
    generated = []
    paths = []
    total_cycles = sum(cycles.values()) or 1
    for cap_hash in sorted(codes, key=lambda k: -cycles.get(k, 0)):
        code = codes[cap_hash]
        h = code_hash(code)
        if only and h not in only:
            continue
        share = 100.0 * cycles.get(cap_hash, 0) / total_cycles
        if args.mode == 'chains':
            chains = find_chains(code)
            leaders = find_leaders(code, chains, entries.get(cap_hash, set())) if not args.no_fast else None
            program_paths, pairs, parts = emit_chain_program(h, code, chains, leaders, args.outdir)
            paths.extend(program_paths)
            print('program %016x (capture %016x): %5.1f%% of the cycles, %4d pairs in %3d chains, %d source files' % (
                h, cap_hash, share, pairs, len(chains), parts))
        else:
            leaders, blocks = find_blocks(code, entries.get(cap_hash, {0}))
            path, pairs = emit_program(h, code, blocks, entries.get(cap_hash, {0}), args.outdir)
            paths.append(path)
            print('program %016x (capture %016x): %5.1f%% of the cycles, %4d pairs, %3d blocks -> %s' % (
                h, cap_hash, share, pairs, len(blocks), os.path.basename(path)))
        generated.append(h)
    paths.append(emit_register(generated, args.outdir))
    print(';'.join(p.replace('\\', '/') for p in paths))


if __name__ == '__main__':
    main()
