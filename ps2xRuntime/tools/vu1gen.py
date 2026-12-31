#!/usr/bin/env python3
"""Generates C++ for VU1 microprograms of a game (ahead-of-time translation).

The input is the executable of the game, which carries them (see read_executable), or a capture written by the VU1 capture hook of the runtime (layout documented in ps2xTest/src/ps2_vu1_tests.cpp,
"VU1CAP01"): the micro memory images the game used and the addresses its runs started at. The output is one source file per
distinct program plus vu1_programs_register.cpp, which defines vu1RegisterGeneratedPrograms(). Compile them into the runtime
(CMake: -DPS2X_VU1_PROGRAM_SOURCES=<file;file;...>).

A program becomes one C++ function. Every register lives in a local, and the pipeline timing (stalls, visibility of Q, of the
flags and of the operands of branches) is resolved here, for each way of reaching a block, so nothing of it is left to be done
at run time. A block is therefore translated once per distinguishable pipeline state at its entry; states no later instruction
can tell apart are merged. What the translation does not handle (an instruction, a jump whose target is not known, the end of
the cycle budget) leaves the function with the complete interpreter state, and the interpreter goes on from there.

ps2_vu1_program.h has the run-time side.

Usage: vu1gen.py EXECUTABLE [--ends PC,PC...] OUTDIR
       vu1gen.py CAPTURE [CAPTURE...] OUTDIR
       vu1gen.py --random SEED COUNT OUTFILE    (programs for the tests, see ps2xTest/CMakeLists.txt)
"""
import argparse
import collections
import heapq
import os
import random
import struct
import sys

# ------------------------------------------------------------------------------------------------------------ decoder
# The same decoding as decodePair() in ps2_vu1_ops.h. Boards are integers: bit reg * 4 + component for VF lanes (component 0
# is x) and bit 128 + reg for VI registers, the layout of DecodedInstructionPair::readLanes / writeLanes.
CODE_SIZE = 0x4000
MASK64 = (1 << 64) - 1
STATE_PC_OFFSET = 608  # offsetof(VU1State, pc): vf[32][4] 512, vi[16] 64, acc 16, q p i r 16
VI_BASE = 128
FMAC_LATENCY = 4

NONE, FMAC, LSU, FDIV, EFU, IALU, BRANCH, XGKICK = 'none fmac lsu fdiv efu ialu branch xgkick'.split()
COND_BRANCHES = (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F)
CLIP_READERS = (0x10, 0x12, 0x13, 0x1C)
MAC_READERS = (0x18, 0x1A, 0x1B)
FMAC_SOURCES = {0x1C: ('MUL', 'q'), 0x1E: ('MUL', 'i'), 0x20: ('ADD', 'q'), 0x21: ('MADD', 'q'), 0x22: ('ADD', 'i'),
                0x23: ('MADD', 'i'), 0x24: ('SUB', 'q'), 0x25: ('MSUB', 'q'), 0x26: ('SUB', 'i'), 0x27: ('MSUB', 'i'),
                0x28: ('ADD', 'v'), 0x29: ('MADD', 'v'), 0x2A: ('MUL', 'v'), 0x2C: ('SUB', 'v'), 0x2D: ('MSUB', 'v')}


def sext(value, bits):
    value &= (1 << bits) - 1
    return value - (1 << bits) if value >> (bits - 1) else value


def comps(lanes):
    """DEST style nibble (x in bit 3) -> component mask (x in bit 0), which is also the blend immediate."""
    return ((lanes >> 3) & 1) | ((lanes >> 1) & 2) | ((lanes << 1) & 4) | ((lanes << 3) & 8)


def lane(component):
    return 8 >> component


def vf_board(reg, lanes):
    return 0 if reg == 0 else comps(lanes & 15) << (reg * 4)


class Upper:
    """kind: nop, fmac, minmax, abs, itof, ftoi, clip, cross, reserved."""

    def __init__(self, w):
        self.word = w
        self.dest = (w >> 21) & 15
        self.ft, self.fs, self.fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        self.op = self.src = None
        self.bc = w & 3
        self.to_acc = False
        self.reads = {}
        self.write = 0          # VF register written (0: none or VF00)
        self.write_lanes = 0
        self.kind = 'reserved'
        op = w & 63
        special = (w & 3) | ((w >> 4) & 0x7C)
        d = self.dest
        if op < 0x3C:
            if op == 0x2E:
                self.kind, self.op = 'cross', 'OPMSUB'
                self._read(self.fs, 15)
                self._read(self.ft, 15)
                self._write(self.fd, d)
            elif op <= 0x2F:
                if op < 0x1C:
                    name = ('ADD', 'SUB', 'MADD', 'MSUB', 'MAX', 'MINI', 'MUL')[op >> 2]
                    self.src = 'bc'
                elif op in FMAC_SOURCES:
                    name, self.src = FMAC_SOURCES[op]
                else:
                    name, self.src = {0x1D: ('MAX', 'i'), 0x1F: ('MINI', 'i'), 0x2B: ('MAX', 'v'), 0x2F: ('MINI', 'v')}[op]
                self.op = name
                self.kind = 'minmax' if name in ('MAX', 'MINI') else 'fmac'
                self._operands(d)
                self._write(self.fd, d)
        elif special in (0x2F, 0x30):
            self.kind = 'nop'
        elif special <= 0x0F or 0x18 <= special <= 0x1B or special in FMAC_SOURCES:
            self.kind, self.to_acc = 'fmac', True
            if special <= 0x0F:
                self.op, self.src = ('ADD', 'SUB', 'MADD', 'MSUB')[special >> 2], 'bc'
            elif special <= 0x1B:
                self.op, self.src = 'MUL', 'bc'
            else:
                self.op, self.src = FMAC_SOURCES[special]
            self._operands(d)
        elif special <= 0x17:
            self.kind = 'itof' if special < 0x14 else 'ftoi'
            self.bc = special & 3
            self._read(self.fs, d)
            self._write(self.ft, d)
        elif special == 0x1D:
            self.kind = 'abs'
            self._read(self.fs, d)
            self._write(self.ft, d)
        elif special == 0x1F:
            self.kind = 'clip'
            self._read(self.fs, 14)
            self._read(self.ft, 1)
        elif special == 0x2E:
            self.kind, self.op, self.to_acc = 'cross', 'OPMULA', True
            self._read(self.fs, 15)
            self._read(self.ft, 15)
        self.accumulates = self.op in ('MADD', 'MSUB', 'OPMSUB')
        # MAC/status events are produced by every FMAC with a non-empty DEST.
        self.flags = self.kind in ('fmac', 'cross') and d != 0

    def _read(self, reg, lanes):
        if lanes:
            self.reads[reg] = self.reads.get(reg, 0) | lanes

    def _write(self, reg, lanes):
        if reg and lanes:
            self.write, self.write_lanes = reg, lanes

    def _operands(self, d):
        self._read(self.fs, d)
        if self.src == 'bc':
            self._read(self.ft, lane(self.bc))
        elif self.src == 'v':
            self._read(self.ft, d)


LOWER_NAMES = {0x00: 'LQ', 0x01: 'SQ', 0x04: 'ILW', 0x05: 'ISW', 0x08: 'IADDIU', 0x09: 'ISUBIU', 0x10: 'FCEQ', 0x11: 'FCSET',
               0x12: 'FCAND', 0x13: 'FCOR', 0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND', 0x17: 'FSOR', 0x18: 'FMEQ', 0x1A: 'FMAND',
               0x1B: 'FMOR', 0x1C: 'FCGET', 0x20: 'B', 0x21: 'BAL', 0x24: 'JR', 0x25: 'JALR', 0x28: 'IBEQ', 0x29: 'IBNE',
               0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ', 0x2F: 'IBGEZ'}
DIRECT_NAMES = {0x30: 'IADD', 0x31: 'ISUB', 0x32: 'IADDI', 0x34: 'IAND', 0x35: 'IOR'}
SPECIAL_NAMES = {0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD', 0x38: 'DIV', 0x39: 'SQRT',
                 0x3A: 'RSQRT', 0x3B: 'WAITQ', 0x3C: 'MTIR', 0x3D: 'MFIR', 0x3E: 'ILWR', 0x3F: 'ISWR', 0x40: 'RNEXT',
                 0x41: 'RGET', 0x42: 'RINIT', 0x43: 'RXOR', 0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP', 0x6C: 'XGKICK',
                 0x7A: 'ERCPR', 0x7B: 'WAITP'}


class Lower:
    def __init__(self, w):
        self.word = w
        self.dest = (w >> 21) & 15
        self.ft, self.fs = (w >> 16) & 31, (w >> 11) & 31
        self.vit, self.vis, self.vid = self.ft & 15, self.fs & 15, (w >> 6) & 15
        self.fsf, self.ftf = (w >> 21) & 3, (w >> 23) & 3
        self.imm11 = sext(w, 11)
        self.imm15 = ((w >> 10) & 0x7800) | (w & 0x7FF)
        self.reads = {}
        self.write = self.write_lanes = 0
        self.vi_reads = set()
        self.vi_write = 0
        self.vi_latency = 0
        self.latency = 0
        self.pipeline = NONE
        self.wait_q = self.wait_p = False
        self.delays_branch = False
        self.name = 'NOP'
        self.op = op = (w >> 25) & 0x7F
        if w in (0, 0x8000033C):
            self.op = None
            return
        vit, vis, vid, d = self.vit, self.vis, self.vid, self.dest
        if op != 0x40:
            self.name = LOWER_NAMES.get(op, 'RESERVED')
            if op == 0x00:
                self._set(LSU, 4, [vis], vf_write=(self.ft, d))
            elif op == 0x01:
                self._set(LSU, 1, [vit], vf_read=(self.fs, d))
            elif op == 0x04:
                self._set(LSU, 4, [vis], vit)
            elif op == 0x05:
                self._set(LSU, 1, [vis, vit])
            elif op in (0x08, 0x09):
                self._set(IALU, 1, [vis], vit, delays=True)
            elif op in (0x10, 0x12, 0x13):
                self._set(IALU, 1, [], 1)
            elif op in (0x11, 0x15):
                self._set(FMAC, 4, [])
            elif op in (0x14, 0x16, 0x17, 0x1C):
                self._set(IALU, 1, [], vit)
            elif op in (0x18, 0x1A, 0x1B):
                self._set(IALU, 1, [vis], vit)
            elif op == 0x20:
                self._set(BRANCH, 0, [])
            elif op == 0x21:
                self._set(BRANCH, 1, [], vit)
            elif op == 0x24:
                self._set(BRANCH, 0, [vis])
            elif op == 0x25:
                self._set(BRANCH, 1, [vis], vit)
            elif op in (0x28, 0x29):
                self._set(BRANCH, 0, [vis, vit])
            elif op in (0x2C, 0x2D, 0x2E, 0x2F):
                self._set(BRANCH, 0, [vis])
            return
        direct = w & 63
        if direct in DIRECT_NAMES:
            self.name = DIRECT_NAMES[direct]
            if direct == 0x32:
                self._set(IALU, 1, [vis], vit, delays=True)
            else:
                self._set(IALU, 1, [vis, vit], vid, delays=True)
            return
        if direct < 0x3C:
            self.name = 'RESERVED'
            return
        special = (w & 3) | ((w >> 4) & 0x7C)
        self.special = special
        self.name = SPECIAL_NAMES.get(special, 'EFU' if special >= 0x70 else 'RESERVED')
        if special in (0x30, 0x31):
            self._set(FMAC, 4, [], vf_read=(self.fs, 15 if special == 0x31 else d), vf_write=(self.ft, d))
        elif special in (0x34, 0x36):
            self._set(LSU, 4, [vis], vis, delays=True, vf_write=(self.ft, d))
            self.vi_latency = 1
        elif special in (0x35, 0x37):
            self._set(LSU, 1, [vit], vit, delays=True, vf_read=(self.fs, d))
        elif special in (0x38, 0x3A):
            self._set(FDIV, 7 if special == 0x38 else 13, [], vf_read=(self.fs, lane(self.fsf)))
            self.reads[self.ft] = self.reads.get(self.ft, 0) | lane(self.ftf)
        elif special == 0x39:
            self._set(FDIV, 7, [], vf_read=(self.ft, lane(self.ftf)))
        elif special == 0x3B:
            self._set(FDIV, 0, [])
            self.wait_q = True
        elif special == 0x3C:
            self._set(IALU, 1, [], vit, delays=True, vf_read=(self.fs, lane(self.fsf)))
        elif special == 0x3D:
            self._set(FMAC, 4, [vis], vf_write=(self.ft, d))
        elif special == 0x3E:
            self._set(LSU, 4, [vis], vit)
        elif special == 0x3F:
            self._set(LSU, 1, [vis, vit])
        elif special in (0x40, 0x41, 0x64):
            self._set(FMAC, 4, [], vf_write=(self.ft, d))
        elif special in (0x42, 0x43):
            self._set(IALU, 1, [], vf_read=(self.fs, lane(self.fsf)))
        elif special in (0x68, 0x69):
            self._set(IALU, 1, [], vit)
        elif special == 0x6C:
            self._set(XGKICK, 2, [vis])
        elif special == 0x7A:
            self._set(EFU, 12, [], vf_read=(self.fs, lane(self.fsf)))
        elif special >= 0x70:
            self.pipeline = EFU
            self.wait_p = special == 0x7B

    def _set(self, pipeline, latency, vi_reads, vi_write=0, delays=False, vf_read=None, vf_write=None):
        self.pipeline, self.latency, self.delays_branch = pipeline, latency, delays
        self.vi_reads = {r for r in vi_reads if r}
        self.vi_write = vi_write
        self.vi_latency = latency
        if vf_read and vf_read[1]:
            self.reads[vf_read[0]] = vf_read[1]
        if vf_write and vf_write[0] and vf_write[1]:
            self.write, self.write_lanes = vf_write


class Pair:
    def __init__(self, pc, upper, lower):
        self.pc = pc
        self.upper, self.lower = upper, lower
        self.i_bit = bool(upper >> 31)
        self.e_bit = bool(upper & 0x40000000)
        self.halt_bits = bool(upper & 0x18000000)
        self.u = Upper(upper)
        self.l = Lower(0 if self.i_bit else lower)
        self.lower_dropped = self.u.write != 0 and self.l.write == self.u.write
        self.read_board = 0
        for usage in (self.u, self.l):
            for reg, lanes in usage.reads.items():
                self.read_board |= vf_board(reg, lanes)
        for reg in self.l.vi_reads:
            self.read_board |= 1 << (VI_BASE + reg)
        self.write_board = vf_board(self.u.write, self.u.write_lanes)
        if self.l.write and not self.lower_dropped:
            self.write_board |= vf_board(self.l.write, self.l.write_lanes)
        self.vi_clear = 0
        if self.l.vi_write:
            if self.l.vi_latency > 1:
                self.write_board |= 1 << (VI_BASE + self.l.vi_write)
            else:
                self.vi_clear = 1 << (VI_BASE + self.l.vi_write)
        self.is_branch = self.l.pipeline == BRANCH
        self.reserved = self.u.kind == 'reserved' or self.l.name == 'RESERVED'

    @property
    def target(self):
        """Static branch target, or None (JR/JALR or no branch)."""
        if self.is_branch and self.l.op not in (0x24, 0x25):
            return (self.pc + 8 + self.l.imm11 * 8) & 0x3FFF
        return None


def read_pairs(code):
    out = {}
    for pc in range(0, CODE_SIZE, 8):
        lower, upper = struct.unpack_from('<II', code, pc)
        if (lower, upper) != (0, 0):
            out[pc] = Pair(pc, upper, lower)
    return out


# ----------------------------------------------------------------------------------------------------------- analysis
# cl: bits 0-2 say which of the last three cycles issued a CLIP or an FCSET, bits 3-5 which of them were FCSETs. The clip flags are
# kept as a history: a CLIP adds its six bits at the bottom, an FCSET a whole value of 24.
State = collections.namedtuple('State', 'w1 w2 w3 fdiv efu fl cl hz bk')
CLIP_BITS, FCSET_BITS = 6, 24
CLEAN = State(0, 0, 0, 0, 0, 0, 0, 0, 0)
Key = collections.namedtuple('Key', 'pc state pend ka')
EVENTS = ('mv', 'm1', 'm2', 'm3')
VI_ALL = (1 << 144) - (1 << 128)

LOWER_OK = set('''NOP LQ SQ ILW ISW IADDIU ISUBIU FCEQ FCSET FCAND FCOR FCGET FMEQ FMAND FMOR B BAL JR JALR IBEQ IBNE IBLTZ IBGTZ IBLEZ
IBGEZ IADD ISUB IADDI IAND IOR MOVE MR32 LQI SQI LQD SQD DIV SQRT RSQRT WAITQ ERCPR WAITP MFP MTIR MFIR ILWR ISWR XTOP XITOP XGKICK'''.split())
DIVIDES = ('DIV', 'SQRT', 'RSQRT')
UNKNOWN = frozenset([None])


class TooClose(Exception):
    """Two FCSETs in flight at once: their values and the one before do not fit in the history. No program of a game does that."""


class Info:
    """What the schedule decided about one pair."""
    __slots__ = ('t', 'commit', 'commit_p', 'mac', 'k', 'old')

    def __init__(self, t):
        self.t = t
        self.commit = False   # the pending divide becomes visible before this pair
        self.commit_p = False # same for P, the result of the EFU
        self.mac = None       # event a MAC reader sees
        self.k = 0            # bits of the clip history not visible yet
        self.old = ()         # VI registers a branch reads as they were before the previous pair

    def signature(self):
        return self.t, self.commit, self.commit_p, self.mac, self.k, self.old


class Node:
    def __init__(self, key, pairs, end):
        self.key, self.pairs, self.end = key, pairs, end
        self.info = []
        self.succ = []            # (label, node key): label in 'taken', 'fall', 'jr:<pc>', 'poll', 'wait'
        self.total = 0
        self.commit_end = self.commit_p_end = False
        self.xmap = {}
        self.final_src = None
        self.final = 0
        self.exit_state = None
        self.last_vi = 0          # VI register whose old value the first pair of the next block may read


class Program:
    """The program that starts at `entries` in a micro memory image, as a graph of blocks with a known pipeline state."""

    def __init__(self, code, entries):
        self.pairs = read_pairs(code)
        self.entries = sorted(e for e in entries if e in self.pairs)
        self.looked = set(self.entries)     # addresses the translation depends on
        self.leaders = set()
        self.jr_targets = {}
        self.walk()
        self.nodes = {}

    # ---- control flow
    def walk(self):
        """Finds the code that can run, the places a run can resume at (after an E bit) and the targets of JR/JALR. Those are the
        constants the register can hold, followed through the integer instructions and from the end of a run to the start of the
        next. When the register comes from data memory (the game selects a routine), any place that starts a routine will do. A
        target this misses only costs time: the interpreter takes over."""
        self.values = {}   # (pc, branch target if pc is a delay slot) -> what each VI register can hold (see result)
        targets = collections.defaultdict(set)
        entries, computed, work = set(self.entries), set(), []

        def flow(pc, pend, vi):
            key = (pc & (CODE_SIZE - 1), pend)
            old = self.values.get(key)
            new = vi if old is None else tuple(UNKNOWN if len(a | b) > 32 or a >= UNKNOWN else a | b for a, b in zip(old, vi))
            if new != old:
                self.values[key] = new
                work.append(key)

        def spread():
            while work:
                pc, pend = work.pop()
                p = self.pairs.get(pc)
                if p is None:
                    continue
                before = self.values[pc, pend]
                after = tuple(self.result(p, before) if r and r == p.l.vi_write else v for r, v in enumerate(before))
                if pend == 'end':
                    entries.add((pc + 8) & (CODE_SIZE - 1))
                    flow(pc + 8, None, after)
                elif pend is not None:
                    flow(pend, None, after)
                elif p.e_bit:
                    flow(pc + 8, 'end', after)
                elif p.is_branch and p.target is None:
                    if before[p.l.vis] >= UNKNOWN:
                        computed.add(pc)
                    targets[pc] |= {v * 8 & (CODE_SIZE - 1) for v in before[p.l.vis] - UNKNOWN}
                    for target in targets[pc]:
                        flow(pc + 8, target, after)
                elif p.is_branch:
                    flow(pc + 8, p.target, after)
                    if p.l.op in COND_BRANCHES:
                        flow(pc + 8, None, after)
                else:
                    flow(pc + 8, None, after)
        for pc in self.entries:
            flow(pc, None, (frozenset([0]),) + (UNKNOWN,) * 15)
        spread()
        # Code that follows an unconditional jump and is not the target of any other can only be reached by a computed one.
        while computed:
            reached = {pc for pc, _ in self.values}
            routines = {pc + 16 for pc, p in self.pairs.items()
                        if p.e_bit or (p.is_branch and p.l.op not in COND_BRANCHES)} & (set(self.pairs) - reached)
            if not routines:
                break
            target = min(routines)  # one at a time: it may lead to others
            for pc in computed:
                targets[pc].add(target)
                flow(pc + 8, target, self.values[pc, None])
            spread()
        self.entries = sorted(e for e in entries if e in self.pairs)
        self.leaders.update(self.entries)
        for pc in {pc for pc, _ in self.values if pc in self.pairs}:
            p = self.pairs[pc]
            if p.is_branch:
                self.leaders.add(pc + 16)
                if p.target is None:
                    self.jr_targets[pc] = sorted(t for t in targets[pc] if t in self.pairs)
                    self.leaders.update(self.jr_targets[pc])
                else:
                    self.leaders.add(p.target)

    @staticmethod
    def result(p, vi):
        """The values the VI register written by `p` can hold afterwards (UNKNOWN stands for the ones not known)."""
        l = p.l
        a, b = vi[l.vis], vi[l.vit]
        if l.name in ('BAL', 'JALR'):
            return frozenset([(p.pc + 16) // 8])
        if l.name in ('IADDIU', 'ISUBIU', 'IADDI'):
            step = {'IADDIU': l.imm15, 'ISUBIU': -l.imm15, 'IADDI': sext(l.word >> 6, 5)}[l.name]
            return frozenset(None if x is None else (x + step) & 0xFFFF for x in a)
        if l.name in ('IADD', 'ISUB', 'IAND', 'IOR') and len(a) * len(b) <= 32:
            op = {'IADD': lambda x, y: x + y, 'ISUB': lambda x, y: x - y, 'IAND': lambda x, y: x & y, 'IOR': lambda x, y: x | y}[l.name]
            return frozenset(None if x is None or y is None else op(x, y) & 0xFFFF for x in a for y in b)
        return UNKNOWN

    def look(self, pc):
        self.looked.add(pc & (CODE_SIZE - 1))
        return self.pairs.get(pc)

    def ok(self, p):
        return (p is not None and not p.reserved and not p.halt_bits and p.l.name in LOWER_OK and
                not (p.u.kind == 'cross' and p.u.dest & 1))

    def trace(self, pc, pend):
        if pend is not None:
            p = self.look(pc)
            if not self.ok(p) or p.is_branch or p.e_bit:
                return [], ('bail',)
            return [p], ('goto', pend)
        out, at = [], pc

        def stop():
            return (out, ('fall', at)) if out else ([], ('bail',))
        while True:
            p = self.look(at)
            if not self.ok(p):
                return stop()
            if out and (at in self.leaders or p.l.name == 'XGKICK'):
                return stop()
            if p.e_bit:
                q = self.look(at + 8)
                if p.is_branch or not self.ok(q) or q.is_branch or q.e_bit or q.l.name == 'XGKICK':
                    return stop()
                return out + [p, q], ('end', (at + 16) & (CODE_SIZE - 1))
            if p.is_branch:
                q = self.look(at + 8)
                if not self.ok(q) or q.is_branch or q.e_bit:
                    return stop()
                if q.l.name == 'XGKICK':
                    return out + [p], ('split', at)
                return out + [p, q], ('branch', at)
            out.append(p)
            at += 8

    # ---- schedule
    def simulate(self, node):
        s = node.key.state
        w = {-1: s.w1, -2: s.w2, -3: s.w3}
        events = [(-a, 'm%d' % a) for a in (3, 2, 1) if s.fl >> (a - 1) & 1]
        clips = [(-a, FCSET_BITS if s.cl >> (a + 2) & 1 else CLIP_BITS) for a in (3, 2, 1) if s.cl >> (a - 1) & 1]
        slow = [-a for a in (3, 2, 1) if s.hz >> (a - 1) & 1]
        divide, power = s.fdiv or None, s.efu or None
        t, prev = 0, None

        def visible(at):
            seen = 'mv'
            for when, src in events:
                if when + 4 <= at:
                    seen = src
            return seen
        for i, p in enumerate(node.pairs):
            need = max([4 - back for back in (1, 2, 3) if p.read_board & w.get(t - back, 0)] or [0])
            t += need
            if p.l.pipeline == FDIV and divide is not None and divide > t:
                t = divide
            if p.l.pipeline == EFU and power is not None:
                t = max(t, power if p.l.wait_p else power - 1)  # the unit is free one cycle before its result is visible
            x = Info(t)
            if divide is not None and divide <= t:
                x.commit, divide = True, None
            if power is not None and (power <= t or p.l.pipeline == EFU):  # nothing can read P in the cycle of an EFU operation
                x.commit_p, power = True, None
            if p.l.op in MAC_READERS:
                x.mac = visible(t)
            if p.l.op in CLIP_READERS:
                x.k = sum(bits for when, bits in clips if when + 4 > t)
            if p.is_branch:
                late = s.bk if i == 0 else (prev.l.vi_write if prev.l.delays_branch else 0)
                if late and late in p.l.vi_reads:
                    x.old = (late,)
            if p.l.name in DIVIDES:
                divide = t + p.l.latency
            if p.l.name == 'ERCPR':
                power = t + p.l.latency
            if p.u.flags:
                events.append((t, 'e%d' % i))
            if p.l.name == 'FCSET':
                clips.append((t, FCSET_BITS))  # instead of what a CLIP in the same pair gives
            elif p.u.kind == 'clip':
                clips.append((t, CLIP_BITS))
            if sum(bits for when, bits in clips if when + 3 > t) > 40:
                raise TooClose('%04X' % p.pc)
            if p.vi_clear:
                for back in (1, 2, 3):
                    if t - back in w:
                        w[t - back] &= ~p.vi_clear
            w[t] = p.write_board
            if p.write_board:
                slow.append(t)
            node.info.append(x)
            prev = p
            t += 1
        node.total = t
        node.commit_end = divide is not None and divide <= t
        if node.commit_end:
            divide = None
        node.commit_p_end = power is not None and power <= t
        if node.commit_p_end:
            power = None
        node.xmap = {'mv': visible(t)}
        for when, src in events:
            if t - when <= 3:
                node.xmap['m%d' % (t - when)] = src
        node.final_src = events[-1][1] if events else 'mv'
        node.final = max([t] + [when + 4 for when, _ in events] + [when + 4 for when, _ in clips] + [when + 4 for when in slow] +
                         ([divide] if divide is not None else []) + ([power] if power is not None else []))

        def ages(times):
            return sum(1 << (t - when - 1) for when in times if 1 <= t - when <= 3)
        node.last_vi = prev.l.vi_write if prev is not None and prev.l.delays_branch else 0
        node.exit_state = State(w.get(t - 1, 0), w.get(t - 2, 0), w.get(t - 3, 0), divide - t if divide is not None else 0,
                                power - t if power is not None else 0,
                                ages([when for when, _ in events]),
                                ages([when for when, _ in clips]) | ages([when for when, bits in clips if bits == FCSET_BITS]) << 3, ages(slow), 0)

    def arrive(self, node, pc, pend, ka):
        """Key of the block at pc entered from the end of `node`."""
        first = self.look(pc)
        bk = node.last_vi if first is not None and first.is_branch and node.last_vi in first.l.vi_reads else 0
        return Key(pc, node.exit_state._replace(bk=bk), pend, ka)

    def explore(self):
        work = [Key(pc, CLEAN, None, 0) for pc in self.entries]
        while work:
            key = work.pop()
            if key in self.nodes:
                continue
            pairs, end = self.trace(key.pc, key.pend)
            node = self.nodes[key] = Node(key, pairs, end)
            if end[0] == 'bail':
                continue
            self.simulate(node)
            ka = 1 if key.ka or any(p.l.name == 'XGKICK' for p in pairs) else 0
            if key.ka:
                node.succ.append(('poll', key._replace(ka=0)))
                if pairs[0].l.name == 'XGKICK':
                    node.succ.append(('wait', Key(key.pc, CLEAN, key.pend, 0)))
            kind = end[0]
            if kind == 'fall':
                node.succ.append(('fall', self.arrive(node, end[1], None, ka)))
            elif kind == 'goto':
                if isinstance(end[1], tuple):
                    for target in self.jr_targets[end[1][1]]:
                        node.succ.append(('jr:%d' % target, self.arrive(node, target, None, ka)))
                else:
                    node.succ.append(('fall', self.arrive(node, end[1], None, ka)))
            elif kind in ('branch', 'split'):
                at = end[1]
                branch = self.pairs[at]
                if branch.target is None:
                    if kind == 'split':
                        node.succ.append(('fall', self.arrive(node, at + 8, ('jr', at), ka)))
                    else:
                        for target in self.jr_targets[at]:
                            node.succ.append(('jr:%d' % target, self.arrive(node, target, None, ka)))
                else:
                    taken = (at + 8, branch.target) if kind == 'split' else (branch.target, None)
                    node.succ.append(('taken', self.arrive(node, taken[0], taken[1], ka)))
                    if branch.l.op in COND_BRANCHES:
                        fall = at + 8 if kind == 'split' else at + 16
                        node.succ.append(('fall', self.arrive(node, fall, None, ka)))
            work.extend(k for _, k in node.succ)

    def leaves_unknown(self, node):
        """The node may leave the function towards code this analysis has not seen."""
        if node.end[0] == 'bail':
            return True
        if node.end[0] == 'goto':
            return isinstance(node.end[1], tuple)
        return node.end[0] == 'branch' and self.pairs[node.end[1]].target is None

    # ---- which MAC/status events matter, and how much of them ('s' sign, 'z' zero, 'f' everything). The flags a program
    # leaves behind are those of its last FMAC, which is recorded apart (see last_operation). After a computed jump to a place
    # the walk did not find, a MAC reader sees the signs and zeros of the operations before the jump, not their underflows
    # and overflows.
    def flag_liveness(self, nodes, reader_kinds):
        live = {k: set() for k in nodes}
        preds = collections.defaultdict(set)
        for k, n in nodes.items():
            for _, s in n.succ:
                preds[s].add(k)
        work = collections.deque(nodes)
        queued = set(nodes)
        while work:
            k = work.popleft()
            queued.discard(k)
            n = nodes[k]
            now = set()
            for label, s in n.succ:
                for var, kind in live[s]:
                    if label == 'poll':
                        src = var
                    elif label == 'wait':
                        # When the transfer ends in a cycle or two the interpreter takes over (see kick_exit), and what a reader
                        # finds then may be any of the operations in flight, not only the newest one.
                        if var == 'mv':
                            now |= {('m%d' % a, kind) for a in (1, 2, 3) if k.state.fl >> (a - 1) & 1} | {('mv', kind)}
                        src = None
                    else:
                        src = n.xmap.get(var)
                    if src in EVENTS:
                        now.add((src, kind))
            if self.leaves_unknown(n):
                if n.end[0] == 'bail':
                    now |= {(v, 'f') for v in EVENTS}
                else:
                    now |= {(v, kind) for v in n.xmap.values() if v in EVENTS for kind in 'sz'}
            for i, x in enumerate(n.info):
                if x.mac in EVENTS:
                    now |= {(x.mac, kind) for kind in reader_kinds(k, i)}
            if now != live[k]:
                live[k] = now
                for p in preds[k]:
                    if p not in queued:
                        queued.add(p)
                        work.append(p)
        return live

    @staticmethod
    def newest(key):
        for a in (1, 2, 3):
            if key.state.fl >> (a - 1) & 1:
                return 'm%d' % a
        return 'mv'

    def event_needs(self, nodes, live, reader_kinds):
        """{node key: {pair index: kinds}} for the events produced inside each block."""
        needs = {}
        for k, n in nodes.items():
            out = collections.defaultdict(set)
            for label, s in n.succ:
                if label in ('poll', 'wait'):
                    continue
                for var, kind in live[s]:
                    src = n.xmap.get(var)
                    if src and src[0] == 'e':
                        out[int(src[1:])].add(kind)
            if self.leaves_unknown(n) and n.end[0] != 'bail':
                for src in n.xmap.values():
                    if src[0] == 'e':
                        out[int(src[1:])] |= {'s', 'z'}
            for i, x in enumerate(n.info):
                if x.mac and x.mac[0] == 'e':
                    out[int(x.mac[1:])] |= set(reader_kinds(k, i))
            needs[k] = out
        return needs

    def last_operation(self):
        """Blocks at whose entry (last_in) or end (last_out) the latest FMAC may turn out to be the last one of the program."""
        self.last_in = {}
        self.last_out = {}
        preds = collections.defaultdict(set)
        for k, n in self.merged.items():
            for _, s in n.succ:
                preds[s].add(k)
        work = collections.deque(self.merged)
        while work:
            k = work.popleft()
            n = self.merged[k]
            out = n.end[0] == 'end' or self.leaves_unknown(n)
            through = n.end[0] == 'bail'
            for label, s in n.succ:
                if label in ('poll', 'wait'):
                    through = through or self.last_in.get(s, False)
                else:
                    out = out or self.last_in.get(s, False)
            now = through or (out and not any(p.u.flags for p in n.pairs))
            if (now, out) != (self.last_in.get(k), self.last_out.get(k)):
                self.last_in[k], self.last_out[k] = now, out
                work.extend(preds[k])
        self.last_pair = {}
        for k, n in self.merged.items():
            flagged = [i for i, p in enumerate(n.pairs) if p.u.flags]
            self.last_pair[k] = flagged[-1] if flagged and self.last_out[k] else -1

    # ---- merging of the states nothing can tell apart
    def minimize(self):
        live = self.flag_liveness(self.nodes, lambda k, i: ('f',))
        needs = self.event_needs(self.nodes, live, lambda k, i: ('f',))
        sig = {}
        for k, n in self.nodes.items():
            if n.end[0] == 'bail':
                sig[k] = k
                continue
            exits = set()
            for label, s in n.succ:
                if label not in ('poll', 'wait'):
                    exits |= {(var, n.xmap.get(var)) for var, _ in live[s]}
            sig[k] = (k.pc, k.pend, k.ka, tuple(x.signature() for x in n.info), n.total, n.commit_end, n.commit_p_end, tuple(sorted(exits, key=str)),
                      n.final if n.end[0] == 'end' else None, tuple(sorted(live[k])), tuple(sorted(needs[k])),
                      n.exit_state if self.leaves_unknown(n) else None, bool(k.state.fdiv), bool(k.state.efu), k.state.bk,
                      k.state if k.ka and n.pairs[0].l.name == 'XGKICK' else None)
        ids = {}
        cls = {k: ids.setdefault(v, len(ids)) for k, v in sig.items()}
        while True:
            ids, new = {}, {}
            for k, n in self.nodes.items():
                v = (cls[k], tuple((label, cls[s]) for label, s in n.succ))
                new[k] = ids.setdefault(v, len(ids))
            if len(ids) == len(set(cls.values())):
                break
            cls = new
        self.cls = new
        self.merged = {}
        chosen = {}
        for k in self.nodes:
            chosen.setdefault(new[k], k)
        self.rep = {k: chosen[new[k]] for k in self.nodes}
        for k in chosen.values():
            n = self.nodes[k]
            n.succ = [(label, self.rep[s]) for label, s in n.succ]
            self.merged[k] = n
        self.entry_keys = {pc: self.rep[Key(pc, CLEAN, None, 0)] for pc in self.entries}

    # ---- forward facts: VF lanes known to hold a normal number or zero, and the bits each VI may have
    def facts(self):
        vf0 = (15,) + (0,) * 31
        vi0 = (0,) + (0xFFFF,) * 15
        self.vf_in, self.vi_in = {}, {}
        work = []
        for k in self.entry_keys.values():
            self.vf_in[k], self.vi_in[k] = vf0, vi0
            work.append(k)
        while work:
            k = work.pop()
            n = self.merged[k]
            vf, vi = list(self.vf_in[k]), list(self.vi_in[k])
            for p in n.pairs:
                self.step_facts(p, vf, vi)
            for label, s in n.succ:
                a, b = (self.vf_in[k], self.vi_in[k]) if label in ('poll', 'wait') else (tuple(vf), tuple(vi))
                old = self.vf_in.get(s)
                if old is None:
                    self.vf_in[s], self.vi_in[s] = a, b
                    work.append(s)
                    continue
                a = tuple(x & y for x, y in zip(old, a))
                b = tuple(x | y for x, y in zip(self.vi_in[s], b))
                if a != old or b != self.vi_in[s]:
                    self.vf_in[s], self.vi_in[s] = a, b
                    work.append(s)

    @staticmethod
    def step_facts(p, vf, vi):
        u, l = p.u, p.l
        before = list(vf)
        if l.write and not p.lower_dropped:
            m = comps(l.write_lanes)
            known = 0
            if l.name == 'MOVE':
                known = before[l.fs]
            elif l.name == 'MR32':
                known = ((before[l.fs] >> 1) | (before[l.fs] << 3)) & 15
            vf[l.write] = (vf[l.write] & ~m) | (known & m)
        if u.write:
            m = comps(u.write_lanes)
            vf[u.write] = (vf[u.write] & ~m) | (0 if u.kind == 'ftoi' else m)
        if l.vi_write:
            r, bits = l.vi_write, 0xFFFF
            a, b = vi[l.vis], vi[l.vit]
            if l.name == 'IADDIU':
                bits = l.imm15 if l.vis == 0 else (a if l.imm15 == 0 else 0xFFFF)
            elif l.name == 'IADDI':
                bits = sext(l.word >> 6, 5) & 0xFFFF if l.vis == 0 else 0xFFFF
            elif l.name == 'IOR':
                bits = a | b
            elif l.name == 'IADD':
                bits = b if l.vis == 0 else (a if l.vit == 0 else 0xFFFF)
            elif l.name in ('IAND', 'FMAND'):
                bits = a & b if l.name == 'IAND' else a
            elif l.name in ('FCEQ', 'FCAND', 'FCOR', 'FMEQ'):
                bits = 1
            vi[r] = bits

    def reader_kinds(self, k, i):
        """What a MAC reader needs of the event it sees."""
        n = self.merged[k]
        p = n.pairs[i]
        if p.l.name != 'FMAND':
            return ('f',)
        vf, vi = list(self.vf_in[k]), list(self.vi_in[k])
        for q in n.pairs[:i]:
            self.step_facts(q, vf, vi)
        bits = vi[p.l.vis]
        return tuple(kind for kind, mask in (('f', 0xFF00), ('s', 0xF0), ('z', 0x0F)) if bits & mask)

    def analyse(self):
        self.explore()
        self.minimize()
        self.facts()
        self.live = self.flag_liveness(self.merged, self.reader_kinds)
        self.needs = self.event_needs(self.merged, self.live, self.reader_kinds)
        self.last_operation()
        # Loop headers: targets of the edges that close a cycle in a depth-first walk. The budget is checked there.
        self.headers = set()
        color, finished = {}, []
        for start in self.entry_keys.values():
            if start in color:
                continue
            stack = [(start, iter(self.merged[start].succ))]
            color[start] = 1
            while stack:
                k, it = stack[-1]
                for _, s in it:
                    if color.get(s) == 1:
                        self.headers.add(s)
                    elif s not in color:
                        color[s] = 1
                        stack.append((s, iter(self.merged[s].succ)))
                        break
                else:
                    color[k] = 2
                    finished.append(k)
                    stack.pop()
        self.order = finished[::-1]
        # The most cycles that can pass between two looks at the budget.
        longest = {}
        for k in finished:
            n = self.merged[k]
            longest[k] = n.total
            for label, s in n.succ:
                if label != 'wait':
                    longest[k] = max(longest[k], (0 if label == 'poll' else n.total) + (0 if s in self.headers else longest[s]))
        self.reach = max(longest.values())

    def ranges(self):
        """The micro memory the translation depends on, as [begin, end) addresses."""
        out = []
        for pc in sorted(self.looked):
            if out and out[-1][1] == pc:
                out[-1][1] = pc + 8
            else:
                out.append([pc, pc + 8])
        return out


# ----------------------------------------------------------------------------------------------------------- emission
class Emitter:
    def __init__(self, program):
        self.g = program
        self.lines = []
        self.exits = []
        self.exit_ids = {}
        self.imms = []

    def exit_id(self, state, ka, end=False, pend=False, last=False):
        key = (state, ka, end, pend, last)
        if key not in self.exit_ids:
            self.exit_ids[key] = len(self.exits)
            self.exits.append(key)
        return self.exit_ids[key]

    def out(self, text):
        self.lines.append('        ' + text)

    # ---- operands
    def whole(self, r, need):
        if r == 0 or (need & ~self.vf[r]) == 0:
            return 'v%d' % r
        if r not in self.clamped:
            name = 'c%d_%d' % (r, self.serial)
            self.serial += 1
            self.out('const __m128 %s = VU1_CLAMP(v%d);' % (name, r))
            self.clamped[r] = name
        return self.clamped[r]

    def lane(self, r, c):
        if r == 0:
            return 'one' if c == 3 else 'zero'
        return 'VU1_BC(%s, %d)' % (self.whole(r, 1 << c), c)

    def norm(self, r, need, c=None):
        """Operand of an instruction that would keep a denormal: MAX, MINI, ABS."""
        x = self.whole(r, need)
        if r and need & ~self.vf[r]:
            x = 'VU1_FLUSH(%s)' % x
        return x if c is None else 'VU1_BC(%s, %d)' % (x, c)

    def write_vf(self, r, expr, m, normal):
        if r == 0 or m == 0:
            return
        self.clamped.pop(r, None)
        self.vf[r] = (self.vf[r] & ~m) | (normal & m)
        if m == 15:
            self.out('v%d = %s;' % (r, expr))
        else:
            self.out('v%d = _mm_blend_ps(v%d, %s, %d);' % (r, r, expr, m))

    @staticmethod
    def vi(r):
        return 'i%d' % r if r else '0'

    @staticmethod
    def addr(base, imm):
        if base == 0:
            return '0x%04Xu' % ((imm & 0x3FF) << 4)
        if imm == 0:
            return '((static_cast<uint32_t>(i%d) << 4) & 0x3FF0u)' % base
        return '(((static_cast<uint32_t>(i%d) << 4) + 0x%Xu) & 0x3FF0u)' % (base, (imm * 16) & 0xFFFFFFFF)

    # ---- upper half: returns the closure that writes the result
    def upper(self, i, p):
        u = p.u
        d = comps(u.dest)
        r = 'r%d' % i
        if u.kind == 'nop':
            return None
        if u.kind in ('fmac', 'cross'):
            if d == 0:
                return None
            if u.kind == 'cross':
                a = '_mm_blend_ps(VU1_YZXW(%s), _mm_setzero_ps(), 8)' % self.whole(u.fs, 15)
                b = '_mm_blend_ps(VU1_ZXYW(%s), _mm_setzero_ps(), 8)' % self.whole(u.ft, 15)
            else:
                a = self.whole(u.fs, d)
                b = {'bc': lambda: self.lane(u.ft, u.bc), 'v': lambda: self.whole(u.ft, d), 'q': lambda: 'q', 'i': lambda: 'iv'}[u.src]()
            needs = self.needs.get(i, ())
            last = self.g.last_pair[self.node.key] == i
            if not (u.to_acc or u.write or needs or last):
                return None
            full = 'f' in needs
            op = {'OPMULA': 'MUL', 'OPMSUB': 'MSUB'}.get(u.op, u.op)
            if full or last:
                self.out('const __m128 a%d = %s, b%d = %s, k%d = %s;' % (i, a, i, b, i, '_mm_blend_ps(acc, _mm_setzero_ps(), 8)' if u.kind == 'cross' else 'acc'))
                a, b = 'a%d' % i, 'b%d' % i
            expr = {'ADD': '_mm_add_ps(%s, %s)', 'SUB': '_mm_sub_ps(%s, %s)', 'MUL': '_mm_mul_ps(%s, %s)', 'OPMULA': '_mm_mul_ps(%s, %s)',
                    'MADD': '_mm_add_ps(acc, _mm_mul_ps(%s, %s))', 'MSUB': '_mm_sub_ps(acc, _mm_mul_ps(%s, %s))',
                    'OPMSUB': '_mm_sub_ps(_mm_blend_ps(acc, _mm_setzero_ps(), 8), _mm_mul_ps(%s, %s))'}[u.op] % (a, b)
            self.out('const __m128 %s = %s;' % (r, expr))
            if last:
                self.out('la = a%d; lb = b%d;%s lo = Program::k%s + 1u + 0x%Xu;' % (
                    i, i, ' lk = k%d;' % i if u.accumulates else '', op.capitalize(), u.dest << 4))
            if full:
                self.out('const uint32_t e%d = Program::fullEvent(Program::k%s, a%d, b%d, k%d, 0x%Xu);' % (i, op.capitalize(), i, i, i, u.dest))
            elif 'z' in needs:
                self.out('const uint32_t e%d = Program::signZeroEvent(%s, 0x%Xu);' % (i, r, u.dest))
            elif 's' in needs:
                self.out('const uint32_t e%d = Program::signEvent(%s, 0x%Xu);' % (i, r, u.dest))
            if u.to_acc:
                return lambda: self.out('acc = %s;' % r if d == 15 else 'acc = _mm_blend_ps(acc, %s, %d);' % (r, d))
            return lambda: self.write_vf(u.write, r, d, 15)
        if u.kind == 'clip':
            if p.l.name == 'FCSET':
                return None
            if u.fs == 0:
                return lambda: self.out('clip <<= 6;')
            self.out('const uint32_t h%d = Program::clipBits(v%d, v%d);' % (i, u.fs, u.ft))
            return lambda: self.out('clip = (clip << 6) | h%d;' % i)
        if u.write == 0:
            return None
        if u.kind == 'minmax':
            a = self.norm(u.fs, d)
            if u.src == 'bc':
                b = self.norm(u.ft, 1 << u.bc, u.bc)
            elif u.src == 'v':
                b = self.norm(u.ft, d)
            else:
                b = 'iv'
            expr = '%s(%s, %s)' % ('_mm_max_ps' if u.op == 'MAX' else '_mm_min_ps', a, b)
            normal = 15
        elif u.kind == 'abs':
            expr, normal = 'VU1_ABS(%s)' % self.norm(u.fs, d), 15
        elif u.kind == 'itof':
            expr, normal = 'Program::itof%d(v%d)' % ((0, 4, 12, 15)[u.bc], u.fs), 15
        else:
            expr, normal = 'Program::ftoi%d(%s)' % ((0, 4, 12, 15)[u.bc], self.whole(u.fs, d)), 0
        self.out('const __m128 %s = %s;' % (r, expr))
        return lambda: self.write_vf(u.write, r, d, normal)

    # ---- lower half
    def store_qword(self, where, value, m, at):
        if self.ka:
            self.out('const uint32_t s%d = %s;' % (at[0], where))
            where = 's%d' % at[0]
            self.out('Program::touch(vu, kick, mem, %s, cyc + %du);' % (where, at[1]))
        if m == 15:
            self.out('VU1_SQ(%s, %s);' % (where, value))
        elif m:
            self.out('VU1_SQ(%s, _mm_blend_ps(VU1_LQ(%s), %s, %d));' % (where, where, value, m))

    def load_qword(self, p, where):
        l = p.l
        if l.write and not p.lower_dropped:
            m = comps(l.write_lanes)
            self.write_vf(l.write, 'VU1_LQ(%s)' % where, m, 0)

    def lower(self, i, p, x):
        l = p.l
        name = l.name
        if name in ('NOP', 'WAITQ', 'WAITP', 'B'):
            return
        d = comps(l.dest)
        s, t = self.vi(l.vis), self.vi(l.vit)
        at = (i, x.t)

        def set_vi(r, expr, narrow=True):
            if r:
                self.out(('i%d = static_cast<int16_t>(%s);' if narrow else 'i%d = %s;') % (r, expr))
        if name == 'LQ':
            self.load_qword(p, self.addr(l.vis, l.imm11))
        elif name == 'SQ':
            self.store_qword(self.addr(l.vit, l.imm11), 'v%d' % l.fs, d, at)
        elif name in ('LQI', 'LQD', 'SQI', 'SQD'):
            base = l.vis if name[0] == 'L' else l.vit
            if name[2] == 'D':
                set_vi(base, 'i%d - 1' % base)
            if name[0] == 'L':
                self.load_qword(p, self.addr(base, 0))
            else:
                self.store_qword(self.addr(base, 0), 'v%d' % l.fs, d, at)
            if name[2] == 'I':
                set_vi(base, 'i%d + 1' % base)
        elif name in ('ILW', 'ILWR'):
            c = next((c for c in range(4) if d >> c & 1), 3)
            if l.vit:
                self.out('i%d = Program::loadWord(mem + %s + %d);' % (l.vit, self.addr(l.vis, l.imm11 if name == 'ILW' else 0), c * 4))
        elif name in ('ISW', 'ISWR'):
            self.store_qword(self.addr(l.vis, l.imm11 if name == 'ISW' else 0),
                             '_mm_castsi128_ps(_mm_set1_epi32(%s & 0xFFFF))' % t, d, at)
        elif name in ('IADDIU', 'ISUBIU'):
            sign = '+' if name == 'IADDIU' else '-'
            if l.vis == 0:
                value = l.imm15 if name == 'IADDIU' else -l.imm15
                set_vi(l.vit, '%d' % sext(value, 16), False)
            elif l.imm15 == 0:
                set_vi(l.vit, s, False)
            else:
                set_vi(l.vit, '%s %s %d' % (s, sign, l.imm15))
        elif name == 'IADDI':
            set_vi(l.vit, '%s + %d' % (s, sext(l.word >> 6, 5)))
        elif name in ('IADD', 'ISUB'):
            if name == 'IADD' and 0 in (l.vis, l.vit):
                set_vi(l.vid, t if l.vis == 0 else s, False)
            else:
                set_vi(l.vid, '%s %s %s' % (s, '+' if name == 'IADD' else '-', t))
        elif name in ('IAND', 'IOR'):
            set_vi(l.vid, '%s %s %s' % (s, '&' if name == 'IAND' else '|', t), False)
        elif name in ('FCEQ', 'FCAND', 'FCOR', 'FCGET'):
            seen = 'static_cast<uint32_t>(clip%s)' % (' >> %d' % x.k if x.k else '')
            imm = l.word & 0xFFFFFF
            if name == 'FCEQ':
                set_vi(1, '(%s & 0xFFFFFFu) == 0x%06Xu' % (seen, imm), False)
            elif name == 'FCAND':
                set_vi(1, '(%s & 0x%06Xu) != 0u' % (seen, imm), False)
            elif name == 'FCOR':
                rest = ~imm & 0xFFFFFF
                set_vi(1, '(%s & 0x%06Xu) == 0x%06Xu' % (seen, rest, rest), False)
            else:
                set_vi(l.vit, 'static_cast<int32_t>(%s & 0xFFFu)' % seen, False)
        elif name == 'FCSET':
            self.out('clip = (clip << %d) | 0x%06Xu;' % (FCSET_BITS, l.word & 0xFFFFFF))
        elif name in ('FMAND', 'FMOR', 'FMEQ'):
            if name == 'FMAND':
                if self.g.reader_kinds(self.node.key, i):
                    set_vi(l.vit, '%s & static_cast<uint16_t>(%s)' % (x.mac, s))
                else:
                    set_vi(l.vit, '0', False)  # nothing in the mask: the event was not worked out
            elif name == 'FMOR':
                set_vi(l.vit, '%s | static_cast<uint16_t>(%s)' % (x.mac, s))
            else:
                set_vi(l.vit, '%s == static_cast<uint16_t>(%s)' % (x.mac, s), False)
        elif name in ('MOVE', 'MR32'):
            if l.write and not p.lower_dropped:
                known = self.vf[l.fs]
                if name == 'MR32':
                    known = ((known >> 1) | (known << 3)) & 15
                m = comps(l.write_lanes)
                keep = self.clamped.get(l.fs) if name == 'MOVE' and m == 15 else None
                self.write_vf(l.write, 'v%d' % l.fs if name == 'MOVE' else 'VU1_YZWX(v%d)' % l.fs, m, known)
                if keep:
                    self.clamped[l.write] = keep
        elif name in DIVIDES:
            num = self.lane(l.fs, l.fsf) if name != 'SQRT' else None
            den = self.lane(l.ft, l.ftf)
            args = ', '.join(([num] if num else []) + [den, 'dp'])
            self.out('qp = Program::%s(%s);' % ({'DIV': 'divide', 'SQRT': 'squareRoot', 'RSQRT': 'divideByRoot'}[name], args))
        elif name == 'ERCPR':
            self.out('pp = Program::reciprocal(%s);' % self.lane(l.fs, l.fsf))
        elif name == 'MFP':
            if l.write and not p.lower_dropped:
                self.write_vf(l.write, 'pv', comps(l.write_lanes), 0)
        elif name == 'MTIR':
            if l.vit:
                self.out('i%d = Program::laneWord<%d>(v%d);' % (l.vit, l.fsf, l.fs))
        elif name == 'MFIR':
            if l.write and not p.lower_dropped:
                self.write_vf(l.write, '_mm_castsi128_ps(_mm_set1_epi32(%s))' % s, comps(l.write_lanes), 0)
        elif name in ('XTOP', 'XITOP'):
            set_vi(l.vit, 'xtop' if name == 'XTOP' else 'xitop', False)
        elif name in ('BAL', 'JALR', 'JR'):
            if name != 'BAL':
                self.out('jt = (static_cast<uint32_t>(static_cast<uint16_t>(%s)) << 3) & 0x3FFFu;' % self.branch_vi(l.vis, x))
            if name != 'JR':
                set_vi(l.vit, '%d' % ((p.pc + 16) // 8), False)
        elif l.op in COND_BRANCHES:
            a = self.branch_vi(l.vis, x)
            if name in ('IBEQ', 'IBNE'):
                cond = '%s %s %s' % (a, '==' if name == 'IBEQ' else '!=', self.branch_vi(l.vit, x))
            else:
                cond = '%s %s 0' % (a, {'IBLTZ': '<', 'IBGTZ': '>', 'IBLEZ': '<=', 'IBGEZ': '>='}[name])
            self.out('const bool tk = %s;' % cond)
        elif name == 'XGKICK':
            self.ka = 1
        else:
            raise SystemExit('sin traducir: ' + name)

    def branch_vi(self, r, x):
        if r and r in x.old:
            return 'bkv' if self.at == 0 else 'o%d' % (self.at - 1)
        return self.vi(r)

    def leave(self, ident, pc, indent=''):
        self.out(indent + '{ x = %d; xpc = %s; goto leave; }' % (ident, pc if isinstance(pc, str) else '0x%04Xu' % pc))

    def commit_q(self):
        self.out('q = qp; di = dp; st |= dp;')

    def jump(self, key, following):
        if key != following:
            self.out('goto N%d;' % self.ids[key])

    def node_code(self, k, following):
        g, n = self.g, self.g.merged[k]
        self.node, self.needs = n, g.needs[k]
        self.vf = list(g.vf_in[k])
        self.clamped, self.serial, self.ka = {}, 0, k.ka
        self.lines.append('    N%d: // %04X%s%s' % (self.ids[k], k.pc, ' (delay slot)' if k.pend is not None else '',
                                                   ' during a transfer' if k.ka else ''))
        self.out('{')
        succ = dict(n.succ)
        pend = k.pend is not None
        if pend and not isinstance(k.pend, tuple):
            pend_pc = '0x%04Xu' % k.pend
        else:
            pend_pc = 'jt'
        if n.end[0] == 'bail':
            if pend:
                self.out('jt = %s;' % pend_pc)
            self.leave(self.exit_id(k.state, k.ka, pend=pend, last=True), k.pc)
            self.out('}')
            return
        if k in g.headers:  # before anything that leads to another block, or `reach` would not hold
            self.out('if (cyc >= limit)')
            if pend:
                self.out('{')
                self.out('    jt = %s;' % pend_pc)
                self.leave(self.exit_id(k.state, k.ka, pend=True, last=g.last_in[k]), k.pc, '    ')
                self.out('}')
            else:
                self.leave(self.exit_id(k.state, k.ka, last=g.last_in[k]), k.pc, '    ')
        if k.ka:
            self.out('if (cyc >= kick.check && Program::poll(vu, kick, mem, cyc))')
            self.out('    goto N%d;' % self.ids[succ['poll']])
        if n.pairs[0].l.name == 'XGKICK':
            self.kick_exit = self.exit_id(k.state, k.ka, pend=pend, last=g.last_in[k])
            if pend:
                self.out('jt = %s;' % pend_pc)
            if k.ka:
                # PATH1 is busy: the pair issues when the transfer ends. Everything in flight has landed by then, or
                # else the interpreter takes over.
                rest = max(3, k.state.fdiv, k.state.efu)
                self.out('if (kick.end > cyc + %du || kick.live)' % n.info[0].t)
                self.out('{')
                self.out('    if (kick.live || kick.end < cyc + %du || kick.end >= limit)' % rest)
                self.leave(self.kick_exit, k.pc, '        ')
                self.out('    cyc = kick.end;')
                self.out('    Program::finish(vu, kick, mem);')
                newest = g.newest(k)
                if newest != 'mv':
                    self.out('    mv = %s;' % newest)
                if k.state.fdiv:
                    self.out('    q = qp; di = dp; st |= dp;')
                if k.state.efu:
                    self.out('    pv = pp;')
                self.out('    goto N%d;' % self.ids[succ['wait']])
                self.out('}')
                self.out('Program::finish(vu, kick, mem);')
            self.out('if (!Program::start(vu, kick, mem, %s, cyc + %du))' % (self.addr(n.pairs[0].l.vis, 0), n.info[0].t))
            self.leave(self.exit_id(k.state, 0, pend=pend, last=g.last_in[k]), k.pc, '    ')
        kind = n.end[0]
        exits_unknown = g.leaves_unknown(n)
        for i, (p, x) in enumerate(zip(n.pairs, n.info)):
            self.at = i
            self.out('// %04X' % p.pc + (' +%d' % (x.t - (n.info[i - 1].t + 1 if i else 0)) if x.t != (n.info[i - 1].t + 1 if i else 0) else ''))
            if x.commit:
                self.commit_q()
            if x.commit_p:
                self.out('pv = pp;')
            commit = self.upper(i, p)
            # The value a branch in the next pair reads is the one from before this pair's write.
            r = p.l.vi_write if p.l.delays_branch else 0
            if r:
                if i + 1 < len(n.pairs):
                    if r in n.info[i + 1].old:
                        self.out('const int32_t o%d = i%d;' % (i, r))
                elif exits_unknown or any(label not in ('poll', 'wait') and s.state.bk for label, s in n.succ):
                    self.out('bkv = i%d;' % r)
            if p.i_bit:
                self.out('iv = _mm_set1_ps(kImm[%d]);' % len(self.imms))
                self.imms.append(p.lower)
            else:
                self.lower(i, p, x)
            if commit:
                commit()
        if n.commit_end:
            self.commit_q()
        if n.commit_p_end:
            self.out('pv = pp;')
        if kind == 'end':
            if n.exit_state.fdiv:
                self.commit_q()
            if n.exit_state.efu:
                self.out('pv = pp;')
            self.out('cyc += %du;' % n.final)
            self.leave(self.exit_id(CLEAN, self.ka, end=True, last=True), n.end[1])
            self.out('}')
            return
        # MAC/status events that live on, renamed to their age in the next block
        wanted = set()
        for label, s in n.succ:
            if label not in ('poll', 'wait'):
                wanted |= {var for var, _ in g.live[s]}
        if exits_unknown:
            wanted |= set(n.xmap)
        moves = [(var, n.xmap[var]) for var in EVENTS if var in wanted and n.xmap.get(var) not in (None, var)]
        written = {var for var, _ in moves}
        for var, src in moves:
            if src in written:
                self.out('const uint32_t t_%s = %s;' % (src, src))
        for var, src in moves:
            self.out('%s = %s;' % (var, 't_' + src if src in written else src))
        self.out('cyc += %du;' % n.total)
        targets = sorted(int(label[3:]) for label in succ if label.startswith('jr:'))
        if targets or exits_unknown:
            for target in targets:
                self.out('if (jt == 0x%04Xu)' % target)
                self.out('    goto N%d;' % self.ids[succ['jr:%d' % target]])
            self.leave(self.exit_id(n.exit_state._replace(bk=n.last_vi), self.ka, last=True), 'jt')
        elif 'taken' in succ and 'fall' in succ:
            if succ['taken'] == following:
                self.out('if (!tk)')
                self.out('    goto N%d;' % self.ids[succ['fall']])
            else:
                self.out('if (tk)')
                self.out('    goto N%d;' % self.ids[succ['taken']])
                self.jump(succ['fall'], following)
        else:
            self.jump(succ.get('taken', succ.get('fall')), following)
        self.out('}')

    def function(self):
        g = self.g
        order = g.order
        self.ids = {k: i for i, k in enumerate(order)}
        for i, k in enumerate(order):
            self.node_code(k, order[i + 1] if i + 1 < len(order) else None)
        head = ['namespace', '{', 'using Program = VU1Program;', '',
                '// Not constants to the compiler: it would drop a product by one, which flushes a denormal.',
                'static volatile float kImm[] = {%s};' % (', '.join(self.immediate(w) for w in self.imms) or '0.0f'), '',
                'const Program::Exit kExits[] = {']
        for state, ka, end, pend, last in self.exits:
            words = []
            for board in (state.w1, state.w2, state.w3):
                words.append('{0x%Xull, 0x%Xull, 0x%Xull}' % (board & MASK64, (board >> 64) & MASK64, board >> 128))
            head.append('    {{%s}, %d, %d, 0x%X, 0x%X, 0x%X, %d, %s, %s, %s},' % (
                ', '.join(words), state.fdiv, state.efu, state.fl, state.cl, state.hz, state.bk, *('true' if x else 'false' for x in (end, pend, last))))
        head += ['};', '', 'bool run(VU1Interpreter &vu, uint8_t *mem, uint32_t limit)', '{',
                 '    VU1State &s = Program::state(vu);', '    Program::Kick kick;', '    const __m128 v0 = _mm_loadu_ps(s.vf[0]);']
        head += ['    __m128 v%d = _mm_loadu_ps(s.vf[%d]);' % (r, r) for r in range(1, 32)]
        head += ['    int32_t i%d = static_cast<int16_t>(s.vi[%d]);' % (r, r) for r in range(1, 16)]
        head += ['    __m128 acc = _mm_loadu_ps(s.acc);', '    __m128 q = _mm_set1_ps(s.q), qp = q, pv = _mm_set1_ps(s.p), pp = pv, iv = _mm_set1_ps(s.i);',
                 '    uint64_t clip = Program::clipHistory(vu);',
                 '    uint32_t cyc = 0u, di = s.status & 0x30u, dp = 0u, st = 0u;',
                 '    uint32_t mv = s.mac & 0xFFFFu, m1 = 0u, m2 = 0u, m3 = 0u, lo = 0u;',
                 '    __m128 la = v0, lb = v0, lk = v0;', '    // Not constants to the compiler, which would drop an addition of zero (it matters for -0) or a product by one.',
                 '    const __m128 zero = VU1_BC(v0, 0), one = VU1_BC(v0, 3);',
                 '    uint32_t x = 0u, xpc = 0u, jt = 0u;', '    int32_t bkv = 0;',
                 '    const int32_t xtop = static_cast<int32_t>(s.top & 0x3FFu), xitop = static_cast<int32_t>(s.itop & 0x3FFu);',
                 '    static_cast<void>(xtop); static_cast<void>(xitop);',
                 '    switch (s.pc)', '    {']
        for pc, k in sorted(g.entry_keys.items()):
            head.append('    case 0x%04Xu: goto N%d;' % (pc, self.ids[k]))
        head += ['    default: return false;', '    }', '']
        tail = ['', 'leave:']
        tail += ['    _mm_storeu_ps(s.vf[%d], v%d);' % (r, r) for r in range(1, 32)]
        tail += ['    s.vi[%d] = i%d;' % (r, r) for r in range(1, 16)]
        tail += ['    _mm_storeu_ps(s.acc, acc);', '    s.q = _mm_cvtss_f32(q);', '    s.p = _mm_cvtss_f32(pv);', '    s.i = _mm_cvtss_f32(iv);',
                 '    const Program::Live live{la, lb, lk, clip, cyc, di, dp, st, {mv, m1, m2, m3}, lo, _mm_cvtss_f32(qp), _mm_cvtss_f32(pp), bkv, xpc, jt};',
                 '    return Program::leave(vu, kExits[x], live, kick, mem);', '}', '}']
        return '\n'.join(head + self.lines + tail)

    @staticmethod
    def immediate(word):
        if word & 0x7F800000 == 0:
            word &= 0x80000000
        elif word & 0x7F800000 == 0x7F800000:
            word = (word & 0x80000000) | 0x7F7FFFFF
        value = struct.unpack('<f', struct.pack('<I', word))[0]
        return '%s /* %08X */' % (float(value).hex() + 'f', word)


# -------------------------------------------------------------------------------------------------------------- files
def read_capture(path):
    """The micro memory images of a capture, with the addresses their runs started and resumed at: [(code, {pc}, {pc})]."""
    codes, entries, resumes = {}, {}, {}
    with open(path, 'rb') as f:
        if f.read(8) != b'VU1CAP01':
            sys.exit('%s: not a VU1 capture' % path)
        state_size, code_size, data_size = struct.unpack('<III', f.read(12))
        if code_size != CODE_SIZE:
            sys.exit('%s: unexpected micro memory size %d' % (path, code_size))
        while True:
            raw = f.read(4)
            if len(raw) < 4:
                break
            (tag,), (h,) = struct.unpack('<I', raw), struct.unpack('<Q', f.read(8))
            if tag == 1:
                codes[h] = f.read(code_size)
                continue
            pc = struct.unpack('<IIII', f.read(16))[0]
            state = f.read(state_size)
            f.seek(data_size + state_size + 24, os.SEEK_CUR)
            if tag == 3:  # the run resumed where the previous one ended
                (pc,) = struct.unpack_from('<I', state, STATE_PC_OFFSET)
            (resumes if tag == 3 else entries).setdefault(h, set()).add(pc & (CODE_SIZE - 1))
    return [(code, entries.get(h, set()), resumes.get(h, set())) for h, code in codes.items()]


def read_executable(path):
    """The microprograms that an executable carries inside the VIF1 codes that upload them: [(code, {0}, {pc after each end})].

    Better than a capture: every program is there, also those the game uses now and then, and nothing else is in their micro
    memory. What another program left behind the end of one ends up in the ranges that identify its translation (a JR whose
    target is not known may go there), which is then not recognised after any other program."""
    data = open(path, 'rb').read()
    (table,), (count,) = struct.unpack_from('<I', data, 28), struct.unpack_from('<H', data, 44)
    programs = []
    for i in range(count):
        kind, offset, address, _, size = struct.unpack_from('<IIIII', data, table + 32 * i)
        if kind != 1:
            continue
        at, end = offset, offset + size - 8
        while at < end:
            code, upto, pos = bytearray(CODE_SIZE), 0, at
            while pos < end:
                (word,) = struct.unpack_from('<I', data, pos)
                command = word >> 24 & 0x7F
                if command == 0x4A:  # MPG
                    first, length = (word & 0xFFFF) * 8, ((word >> 16 & 0xFF) or 256) * 8
                    if first != upto or first + length > CODE_SIZE or pos + 4 + length > offset + size:
                        break
                    code[first:first + length] = data[pos + 4:pos + 4 + length]
                    upto, pos = first + length, pos + 4 + length
                elif upto and (word == 0 or command in (0x10, 0x11, 0x13)):  # NOP, FLUSHE, FLUSH, FLUSHA
                    pos += 4
                else:
                    break
            ends = {pc + 16 for pc in range(0, upto, 8) if struct.unpack_from('<I', code, pc + 4)[0] >> 30 & 1}
            if ends and max(ends) <= upto:
                programs.append((bytes(code), {0}, {pc for pc in ends if pc < upto}))
                at = pos
            else:
                at += 4
    return programs


def code_hash(code, ranges):
    """vu1CodeHash() in ps2_vu1_core.cpp."""
    h = 0x9E3779B97F4A7C15
    for begin, end in ranges:
        for (word,) in struct.iter_unpack('<Q', code[begin:end]):
            h = ((h ^ word) * 0xFF51AFD7ED558CCD) & MASK64
            h ^= h >> 32
    return h


def translate(code, entries, resumes=()):
    """(name, source text, summary) of the program that starts at `entries`. The places it resumes at follow from its code; the
    ones seen (`resumes`) only matter when they do not."""
    g = Program(code, entries)
    if not set(resumes) <= set(g.entries):
        g = Program(code, set(entries) | set(resumes))
    g.analyse()
    ranges = g.ranges()
    h = code_hash(code, ranges)
    name = 'vu1_%016x' % h
    body = Emitter(g).function()
    text = ['// Generated by tools/vu1gen.py. Do not edit.', '#include "ps2_vu1_program.h"', '', '#if defined(PS2X_VU1_TRANSLATED)', body, '',
            'static const VU1TranslatedProgram::Range kCode[] = {%s};' % ', '.join('{0x%04X, 0x%04X}' % tuple(r) for r in ranges),
            'static const uint16_t kEntries[] = {%s};' % ', '.join('0x%04X' % e for e in sorted(g.entry_keys)), '',
            'extern const VU1TranslatedProgram %s;' % name,
            'const VU1TranslatedProgram %s = {"%s", kCode, %du, 0x%016Xull, kEntries, %du, %du, run};' % (
                name, name, len(ranges), h, len(g.entry_keys), g.reach), '#endif', '']
    stops = sorted({k.pc for k in g.order if g.merged[k].end[0] == 'bail'})
    summary = '%s: %d pairs from %s, %d blocks for %d states%s' % (
        name, len(g.looked), ' '.join('%04X' % e for e in sorted(g.entry_keys)), len(g.order), len(g.nodes),
        '; not translated: ' + ' '.join('%04X' % pc for pc in stops) if stops else '')
    return name, '\n'.join(text), summary


def write(path, text):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)
    print(path)


def write_programs(programs, outdir):
    os.makedirs(outdir, exist_ok=True)
    names = {}
    for program in programs:
        name, text, summary = translate(*program)
        if name in names:
            continue  # the same program, with something else in the rest of the micro memory
        names[name] = summary
        print(summary)
        write(os.path.join(outdir, name + '.cpp'), text)
    write(os.path.join(outdir, 'vu1_programs_register.cpp'), '\n'.join(
        ['// Generated by tools/vu1gen.py. Do not edit.', '#include "ps2_vu1_program.h"', '', '#if defined(PS2X_VU1_TRANSLATED)'] +
        ['extern const VU1TranslatedProgram %s;' % name for name in names] +
        ['#endif', '', 'extern "C" void vu1RegisterGeneratedPrograms()', '{', '#if defined(PS2X_VU1_TRANSLATED)'] +
        ['    vu1RegisterTranslatedProgram(%s);' % name for name in names] + ['#endif', '}', '']))


# ---------------------------------------------------------------------------------------------------- random programs
class RandomProgram:
    """A microprogram made of random instructions, for the tests: every instruction the translator knows, close together so that
    they collide in the pipelines, in loops, skips and calls. It always ends, and never writes over the tag of a GIF packet.

    VI registers: 1 result of the clip tests, 2-3 and 13 pointers to data, 4-9 scratch, 10-11 loop counters, 12 packet,
    14 pointer into a packet, 15 return address."""
    PACKETS = (0x300, 0x340, 0x3FC)  # qword addresses; the test puts the packets there (see ps2_vu1_tests.cpp)
    FMACS = list(range(0x10)) + list(range(0x18, 0x1D)) + [0x1E] + list(range(0x20, 0x2B)) + [0x2C, 0x2D]
    NOP_UPPER, NOP_LOWER = 0x000002FF, 0x8000033C

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.items = []   # [upper, lower, label a branch goes to]
        self.labels = {}
        self.times = 1    # iterations of the loops around the instruction being written
        self.moves = 0    # of the data pointers
        self.routines = []
        self.stray = self.r.random() < 0.2  # an instruction the translator leaves to the interpreter
        for part in range(self.r.randint(1, 2)):
            if part:
                self.label('resume')
            self.start()
            self.body(0)
            if part == 0:
                self.constant(15, 'resume')
            self.filler(1, 4)
            self.pair(lower=self.lower(), end=True)
            self.pair(lower=self.lower())
        self.label('resume') if 'resume' not in self.labels else None
        self.pair(lower=self.NOP_LOWER, end=True)
        self.pair(lower=self.NOP_LOWER)
        for name in self.routines:
            self.label(name)
            self.filler(1, 8)
            self.pair(lower=self.op(0x24, vis=15))
            self.pair(lower=self.slot())

    # ---- encodings
    @staticmethod
    def op(op, dest=0, vit=0, vis=0, imm=0):
        return (op << 25) | (dest << 21) | (vit << 16) | (vis << 11) | (imm & 0x7FF)

    @staticmethod
    def immediate(op, vit, vis, imm):
        return (op << 25) | ((imm >> 11 & 15) << 21) | (vit << 16) | (vis << 11) | (imm & 0x7FF)

    @staticmethod
    def special(number, dest=0, ft=0, fs=0):
        return (0x40 << 25) | (dest << 21) | (ft << 16) | (fs << 11) | (number >> 2 << 6) | 0x3C | (number & 3)

    def vf(self):
        return self.r.randrange(10)

    def dest(self):
        return 15 if self.r.random() < 0.4 else self.r.randrange(16)

    def scratch(self):
        return self.r.randrange(4, 10)

    def source(self):
        return self.r.choice((1, 4, 5, 6, 7, 8, 9))

    def base(self):
        return self.r.choice((2, 3, 13))

    # ---- program
    def label(self, name):
        self.labels[name] = len(self.items)

    def pair(self, lower=None, end=False, target=None):
        upper = self.upper()
        if lower is None:
            if self.r.random() < 0.06:
                upper |= 1 << 31  # I bit: the lower word is a constant
                lower = self.r.choice((0x3F800000, 0x437F0000, 0xBF000000, 0x7F800000, 0x00000001, 0x80000000, 0x7F7FFFFF, 0x41400000))
            else:
                lower = self.lower()
        self.items.append([upper | (end << 30), lower, target])

    def constant(self, reg, value):
        self.pair(lower=self.immediate(0x08, reg, 0, value if isinstance(value, int) else 0), target=None if isinstance(value, int) else value)

    def start(self):
        self.moves = 0
        for reg, value in ((13, 0x100), (2, 0x140), (3, 0x180), (12, self.r.choice(self.PACKETS)), (14, 0x302)):
            self.constant(reg, value)

    def filler(self, low, high):
        for _ in range(self.r.randint(low, high)):
            self.pair()

    def slot(self):
        """A delay slot."""
        return self.special(0x6C, fs=12) if self.r.random() < 0.15 else self.lower()

    def body(self, depth):
        for _ in range(self.r.randint(2, 4) if depth == 0 else self.r.randint(1, 2)):
            kind = self.r.choice(('loop', 'loop', 'skip', 'skip', 'call', 'kick', 'kick') if depth < 2 else ('skip', 'kick', 'plain'))
            self.filler(0, 4)
            here = len(self.items)
            if kind == 'loop':
                count, counter = self.r.randint(1, 4), 10 + depth
                self.constant(counter, count)
                self.label('L%d' % here)
                self.times *= count + 1
                self.filler(1, 5)
                self.body(depth + 1)
                self.pair(lower=self.immediate(0x09, counter, counter, 1))
                self.filler(0, 2)
                self.pair(lower=self.op(0x29, vit=counter), target='L%d' % here)
                self.pair(lower=self.slot())
                self.times //= count + 1
            elif kind == 'skip':
                op = self.r.choice(COND_BRANCHES)
                self.pair(lower=self.op(op, vit=self.source() if op < 0x2C else 0, vis=self.source()), target='S%d' % here)
                self.pair(lower=self.slot())
                self.filler(1, 6)
                if self.r.random() < 0.3:
                    self.pair(lower=self.op(0x20), target='E%d' % here)
                    self.pair(lower=self.slot())
                    self.label('S%d' % here)
                    self.filler(1, 4)
                    self.label('E%d' % here)
                else:
                    self.label('S%d' % here)
            elif kind == 'call':
                if not self.routines or self.r.random() < 0.5:
                    self.routines.append('R%d' % here)
                self.pair(lower=self.op(0x21, vit=15), target=self.r.choice(self.routines))
                self.pair(lower=self.slot())
            elif kind == 'kick':
                if self.r.random() < 0.5:
                    self.constant(12, self.r.choice(self.PACKETS))
                self.pair(lower=self.special(0x6C, fs=12))
                self.filler(0, 6)
            else:
                self.filler(2, 6)

    def upper(self):
        r = self.r.random()
        dest, ft, fs, fd = self.dest(), self.vf(), self.vf(), self.vf()

        def direct(op):
            return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | op

        def special(number):
            return (dest << 21) | (ft << 16) | (fs << 11) | (number >> 2 << 6) | 0x3C | (number & 3)
        if r < 0.45:
            return direct(self.r.choice(self.FMACS))
        if r < 0.62:
            return special(self.r.choice(self.FMACS))
        if r < 0.70:
            return direct(self.r.choice((0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D, 0x1F, 0x2B, 0x2F)))
        if r < 0.76:
            return special(self.r.choice((0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D)))
        if r < 0.82:
            dest = 14
            return special(0x1F)
        if r < 0.86:
            dest = 14
            return self.r.choice((special(0x2E), direct(0x2E)))
        return self.NOP_UPPER

    def lower(self):
        kind = self.r.choice(('nop',) * 9 + ('lq',) * 9 + ('sq',) * 7 + ('move',) * 7 + ('step',) * 7 + ('int',) * 14 + ('mem',) * 7 + ('div',) * 5 +
                             ('mix',) * 6 + ('clip',) * 7 + ('mac',) * 6 + ('packet',) * 3 + ('top',) * 2 + ('power',) * 4)
        near = self.r.randint(-8, 8)
        if self.stray and self.r.random() < 0.01:
            self.stray = False
            return self.r.choice((self.op(0x16, vit=self.scratch(), imm=0x3F), self.op(0x15, imm=0x155), self.special(0x42, fs=self.vf())))
        if kind == 'step' and self.moves + self.times > 0x60:
            kind = 'lq'
        if kind == 'lq':
            return self.op(0x00, self.dest(), self.vf(), self.base(), near)
        if kind == 'sq':
            return self.op(0x01, self.dest(), self.base(), self.vf(), near)
        if kind == 'move':
            return self.special(self.r.choice((0x30, 0x31)), self.dest(), self.vf(), self.vf())
        if kind == 'step':
            self.moves += self.times
            number = self.r.randrange(0x34, 0x38)
            return self.special(number, self.dest(), *((self.vf(), self.base()) if number in (0x34, 0x36) else (self.base(), self.vf())))
        if kind == 'int':
            number = self.r.choice((0x08, 0x09, 0x30, 0x31, 0x32, 0x34, 0x35))
            if number < 0x10:
                return self.immediate(number, self.scratch(), self.r.choice((0, self.source())), self.r.choice((0, 1, 0x7FFF, 0x40, 0xC0, self.r.randrange(0x8000))))
            return (0x40 << 25) | ((self.scratch() if number == 0x32 else self.source()) << 16) | (self.r.choice((0, self.source())) << 11) | (self.scratch() << 6) | number
        if kind == 'mem':
            number = self.r.choice((0x04, 0x05, 0x3E, 0x3F))
            if number < 0x10:
                return self.op(number, 1 << self.r.randrange(4) if number == 4 else self.dest(), self.scratch(), self.base(), near)
            return self.special(number, 1 << self.r.randrange(4) if number == 0x3E else self.dest(), self.scratch(), self.base())
        if kind == 'div':
            return self.special(self.r.choice((0x38, 0x38, 0x38, 0x39, 0x3A, 0x3B)), self.r.randrange(16), self.vf(), self.vf())
        if kind == 'power':
            number = self.r.choice((0x7A, 0x7A, 0x64, 0x64, 0x7B))
            return self.special(number, self.dest() if number == 0x64 else self.r.randrange(4), self.vf(), self.vf())
        if kind == 'mix':
            if self.r.random() < 0.5:
                return self.special(0x3C, self.r.randrange(4), self.scratch(), self.vf())
            return self.special(0x3D, self.dest(), self.vf(), self.scratch())
        if kind == 'clip':
            if self.r.random() < 0.3:
                return self.op(0x1C, vit=self.scratch())
            if self.r.random() < 0.2:
                return (0x11 << 25) | self.r.choice((0, 0xFFF, 0xFFFFFF, self.r.randrange(1 << 24)))
            return (self.r.choice((0x10, 0x12, 0x13)) << 25) | self.r.choice((0, 0x3F, 0x820820, 0xFFFFFF, 0xFFFFC0, self.r.randrange(1 << 24)))
        if kind == 'mac':
            return self.op(self.r.choice((0x1A, 0x1A, 0x1A, 0x18, 0x1B)), vit=self.scratch(), vis=self.scratch())
        if kind == 'packet':
            return self.op(0x01, self.dest(), 14, self.vf(), self.r.randrange(4))
        if kind == 'top':
            return self.special(self.r.choice((0x68, 0x69)), ft=self.scratch())
        return self.NOP_LOWER

    def code(self):
        out = bytearray(CODE_SIZE)
        for i, (upper, lower, target) in enumerate(self.items):
            if target is not None:
                to = self.labels[target]
                lower = lower | (to & 0x7FF) if lower >> 25 == 0x08 else lower | (to - i - 1) & 0x7FF
            struct.pack_into('<II', out, i * 8, lower, upper)
        return bytes(out)


class ShortWaits(RandomProgram):
    """Kicks that wait for the previous one a cycle more each time, with three FMACs in flight: the one whose flags are read
    right after the kick depends on the wait. Random programs hardly ever get there."""
    def __init__(self):
        self.items, self.labels = [], {}

        def add(upper=self.NOP_UPPER, lower=self.NOP_LOWER):
            self.items.append([upper, lower, None])
        add(lower=self.immediate(0x08, 12, 0, 0x300))
        for fill in reversed(range(26)):  # the first one that waits, waits for a single cycle
            add(lower=self.special(0x6C, fs=12))
            for _ in range(fill):
                add()
            add(15 << 21 | 10 << 6 | 0x2C)  # SUB.xyzw vf10, vf0, vf0: four zeros
            add(15 << 21 | 11 << 6 | 0x28)  # ADD.xyzw vf11, vf0, vf0: three zeros
            add(4 << 21 | 12 << 6 | 0x07)   # SUBw.y vf12, vf0, vf0w: negative
            add(lower=self.special(0x6C, fs=12))
            add(lower=self.op(0x1B, vit=4))  # FMOR
            add(lower=0x40 << 25 | 4 << 16 | 5 << 11 | 5 << 6 | 0x30)  # IADD vi5, vi5, vi4: the sum tells, however often it runs
        add(self.NOP_UPPER | 1 << 30)
        add()


def write_random(seed, count, path):
    """One source file with `count` random programs, their translation and a table of both (see ps2_vu1_tests.cpp)."""
    text = ['// Generated by tools/vu1gen.py --random %d %d. Do not edit.' % (seed, count), '#include "ps2_vu1_program.h"', '',
            '#if defined(PS2X_VU1_TRANSLATED)']
    rows = []
    attempt = -1
    for i in range(count + 1):
        while True:
            attempt += 1
            program = RandomProgram(seed * 1000 + attempt) if i < count else ShortWaits()
            code = program.code()
            try:
                name, body, summary = translate(code, {0})
                break
            except TooClose:
                continue
        print(summary)
        words = struct.unpack('<%dI' % (len(program.items) * 2), code[:len(program.items) * 8])
        text += ['namespace random%d' % i, '{'] + [line for line in body.split('\n') if line and not line.startswith(('#', '//'))]
        text += ['const uint32_t kImage[] = {%s};' % ', '.join('0x%08X' % w for w in words), '}', '']
        rows.append('    {random%d::kImage, %du, &random%d::%s},' % (i, len(words), i, name))
    text += ['struct VU1RandomProgram', '{', '    const uint32_t *words;', '    uint32_t wordCount;', '    const VU1TranslatedProgram *program;', '};',
             'extern const VU1RandomProgram vu1RandomPrograms[] = {'] + rows + ['};', 'extern const uint32_t vu1RandomProgramCount = %du;' % len(rows), '#endif', '']
    write(path, '\n'.join(text))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('paths', nargs='+', metavar='EXECUTABLE|CAPTURE... OUTDIR')
    parser.add_argument('--ends', metavar='PC,...', help='only the programs of an executable whose last end is one of these (hexadecimal)')
    parser.add_argument('--random', nargs=2, type=int, metavar=('SEED', 'COUNT'), help='write random programs to the file OUTDIR instead')
    args = parser.parse_args()
    if args.random:
        write_random(*args.random, args.paths[0])
        return
    if len(args.paths) < 2:
        parser.error('a capture and an output directory are needed')
    programs = []
    for path in args.paths[:-1]:
        with open(path, 'rb') as f:
            executable = f.read(4) == b'\x7fELF'
        if executable:
            wanted = {int(pc, 16) for pc in args.ends.split(',')} if args.ends else None
            programs += [p for p in read_executable(path) if wanted is None or max(p[2]) in wanted]
        else:
            programs += read_capture(path)
    write_programs(programs, args.paths[-1])


if __name__ == '__main__':
    main()
