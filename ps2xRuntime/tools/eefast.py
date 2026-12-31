"""Writes a fast twin of some recompiled functions.

The recompiler translates one instruction at a time: every register lives in the context, every instruction stores the program
counter, every access carries its slow path. This reads those same translations and puts them together again as one function
per guest function whose registers are local variables. The original stays: it takes over when a twin cannot go on (a thread
switch in the middle, a stack outside RDRAM).

usage: python -I eefast.py --runner DIR --gp ADDRESS --functions FILE --out DIR [--files N]
       DIR (runner): the .cpp files of the recompiler; FILE: one hexadecimal address per line (anything after it is ignored);
       ADDRESS: the value of $gp, which never changes. Pass what it writes as -DPS2X_EE_FAST_SOURCES=... (ps2xRuntime).
Once compiled with MSVC, let check_fast_objects.py look at the .obj: its optimizer gets one of these functions wrong now and then.
"""
import argparse
import collections
import multiprocessing
import os
import re
import sys

RAM = 0x2000000
MASK = 0x5FFFFFFF            # folds the views of RDRAM onto it
TICK_CALL, TICK_LOOP = 8, 32  # cycles the scheduler charges for a call and for a backward jump


class Unsupported(Exception):
    pass


# ------------------------------------------------------------------------------------------------ reading the translation
class Ins:
    def __init__(self, pc, raw):
        self.pc, self.raw, self.lines = pc, raw, []


def parse(text):
    """(start, end, [Ins], resume addresses) of a generated file."""
    m = re.search(r'^// Address: 0x([0-9a-f]+) - 0x([0-9a-f]+)', text, re.M)
    if not m:
        raise Unsupported('no address')
    start, end = int(m.group(1), 16), int(m.group(2), 16)
    out, resumes = [], set()
    for line in text[m.end():].split('\n'):
        c = re.match(r'    // 0x([0-9a-f]+): 0x([0-9a-f]+)', line)
        if c and '(Delay Slot)' not in line:
            out.append(Ins(int(c.group(1), 16), int(c.group(2), 16)))
        elif not out:
            resumes |= {int(a, 16) for a in re.findall(r'case 0x([0-9a-f]+)u: goto label_', line)}
        elif not re.match(r'label_[0-9a-f]+:', line) and line.strip():
            out[-1].lines.append(line.strip())
    if not out or out[0].pc != start:
        raise Unsupported('does not begin at its address')
    # bc0f and the like ask whether the DMA is done, which here it always is: the translation knows that the branch is not taken
    for n in range(len(out) - 1, -1, -1):
        i = out[n]
        if i.raw >> 26 == 0x10 and i.raw >> 21 & 31 == 8 and re.search(r' = \(false\);', ' '.join(i.lines)) and '(Delay Slot)' not in ' '.join(i.lines):
            i.raw, i.lines = 0, []
            if n + 1 < len(out) and out[n + 1].pc == i.pc + 8:
                out.insert(n + 1, Ins(i.pc + 4, 0))  # a nop, or the translation would have it
    if out[-1].lines and out[-1].lines[-1] == '}':
        out[-1].lines.pop()  # that one closes the C++ function
    return start, end, out, resumes


# ---------------------------------------------------------------------------------------- one statement, in terms of locals
# rN / qN: lower and upper half of a general register; fN, facc, cc: FPU; vN, vacc: VU0; rhi, rlo.
TOKEN = re.compile(r'\b([rqfv]\d+|cc|facc|vacc|rhi|rlo)\b')
DEFINED = re.compile(r'\b([rqfv]\d+|cc|facc|vacc|rhi|rlo)\s*=(?!=)')
READS = {'U32': 'uint32_t(r%s)', 'S32': 'int32_t(r%s)', 'U64': 'r%s', 'S64': 'int64_t(r%s)', 'VEC': 'EE_VEC(r%s, q%s)'}
ZEROS = {'U32': '0u', 'S32': '0', 'U64': '0ull', 'S64': '0ll', 'VEC': '_mm_setzero_si128()'}
WRITES = {'S32': 'r%s = EE_SEXT(', 'U32': 'r%s = EE_SEXT(', 'ZE32': 'r%s = EE_ZEXT(', 'U64': 'r%s = uint64_t(', 'S64': 'r%s = uint64_t('}


class Stmt:
    def __init__(self, text, pc):
        self.text, self.pc = text, pc
        self.defs = set(DEFINED.findall(text))
        for lo, hi in re.findall(r'EE_LQ(?:_STACK|_FIXED)?\((r\d+), (q\d+)', text):
            self.defs |= {lo, hi}
        plain = DEFINED.sub('', text)
        plain = re.sub(r'(EE_LQ(?:_STACK|_FIXED)?\()r\d+, q\d+', r'\1', plain)
        self.uses = set(TOKEN.findall(plain))
        if re.search(r'\bif \(', text):  # it may leave them as they were
            self.uses |= self.defs


def lane_mask(text):
    m = re.search(r'_mm_set_epi32\((-?[01]), (-?[01]), (-?[01]), (-?[01])\)', text)
    if not m:
        raise Unsupported('vector operation without a mask: ' + text[:80])
    return sum(1 << (3 - i) for i in range(4) if m.group(i + 1) == '-1')


class Rewriter:
    def __init__(self, gp):
        self.gp = gp

    def statement(self, text, pc, sp):
        """Rewrites the translation of one instruction. `sp` is $sp relative to its value on entry, None when unknown."""
        t = re.sub(r'\s*//.*$', '', text).strip()
        if not t:
            return []
        # after a division by zero, which no game survives: whatever the registers hold by then
        if t == 'runtime->handleBreak(rdram, ctx);':
            return [Stmt('ctx->pc = 0x%Xu; runtime->handleBreak(rdram, ctx);' % pc, pc)]
        # additions that raise an exception when they overflow: nobody waits for it, and assemblers use them to move a register to another
        t = re.sub(r'^\{ uint32_t tmp; bool ov; ADD32_OV\(GPR_U32\(ctx, (\d+)\), \(int32_t\)(-?\d+), tmp, ov\); if \(ov\) runtime->SignalException\(ctx, EXCEPTION_INTEGER_OVERFLOW\); else SET_GPR_S32\(ctx, (\d+), \(int32_t\)tmp\); \}$',
                   lambda m: 'SET_GPR_S32(ctx, %s, (int32_t)ADD32(GPR_U32(ctx, %s), %d));' % (m.group(3), m.group(1), int(m.group(2)) & 0xFFFFFFFF), t)
        t = re.sub(r'^\{\s*int32_t rs_val = GPR_S32\(ctx, (\d+)\);\s*int32_t rt_val = GPR_S32\(ctx, (\d+)\);\s*int64_t result = \(int64_t\)rs_val ([+-]) \(int64_t\)rt_val;\s*if \(result > INT32_MAX \|\| result < INT32_MIN\) \{'
                   r'\s*runtime->SignalException\(ctx, EXCEPTION_INTEGER_OVERFLOW\);\s*\} else \{\s*SET_GPR_S32\(ctx, (\d+), \(int32_t\)result\);\s*\}\s*\}$',
                   lambda m: 'SET_GPR_S32(ctx, %s, (int32_t)%s(GPR_U32(ctx, %s), GPR_U32(ctx, %s)));' % (m.group(4), 'ADD32' if m.group(3) == '+' else 'SUB32', m.group(1), m.group(2)), t)
        rest = re.sub(r'runtime->(?:Load|Store)\d+\(rdram, ctx, 0x7000[0-3][0-9A-Fa-f]{3}u', '', t)  # the scratchpad is only memory
        devices = re.search(r'// MMIO: 0x1000[0-9a-f]{4}\b', text)  # registers of the DMA and the timers, which know nothing of the context
        if devices:
            rest = re.sub(r'runtime->(?:Load|Store)\d+\(rdram, ctx, ', '(', rest)
        rest = rest.replace('runtime->eeScheduler().eeCycle()', '')  # nor does the clock
        for bad in ('handleSyscall', 'handleBreak', 'ps2_syscalls::', 'ps2_stubs::', 'getRegU32', 'getenv', 'runtime->', 'goto ', 'return'):
            if bad in rest:
                raise Unsupported(bad + ' at %x' % pc)
        t = re.sub(r'\bctx,(\d)', r'ctx, \1', t)
        if re.match(r'(if \(GPR_U64\(ctx, \d+\) [!=]= 0\) )?SET_GPR_(\w+)\(ctx, 0, ', t):
            return []
        # moves between the register files, without taking the address of a variable
        def bits(pattern, new):
            nonlocal t
            t = re.sub(pattern, new, t)
        bits(r'^\{ uint32_t bits = (.*); float f; std::memcpy\(&f, &bits, sizeof\(f\)\); ctx->f\[(\d+)\] = f; \}$', r'ctx->f[\2] = EE_FLOAT(\1);')
        bits(r'^\{ float f = ctx->f\[(\d+)\]; uint32_t bits; std::memcpy\(&bits, &f, sizeof\(bits\)\); WRITE32\((.*), bits\); \}$', r'WRITE32(\2, EE_BITS(ctx->f[\1]));')
        bits(r'^\{ uint32_t bits = (GPR_U32\(ctx, \d+\)); std::memcpy\(&ctx->f\[(\d+)\], &bits, sizeof\(bits\)\); \}$', r'ctx->f[\2] = EE_FLOAT(\1);')
        bits(r'^\{ int32_t tmp; std::memcpy\(&tmp, &ctx->f\[(\d+)\], sizeof\(tmp\)\); ctx->f\[(\d+)\] = FPU_CVT_S_W\(tmp\); \}$', r'ctx->f[\2] = float(int32_t(EE_BITS(ctx->f[\1])));')
        bits(r'^\{ uint32_t bits; std::memcpy\(&bits, &ctx->f\[(\d+)\], sizeof\(bits\)\); SET_GPR_U32\(ctx, (\d+), bits\); \}$', r'SET_GPR_U32(ctx, \2, EE_BITS(ctx->f[\1]));')
        bits(r'^\{ int32_t tmp = FPU_CVT_W_S\(ctx->f\[(\d+)\]\); std::memcpy\(&ctx->f\[(\d+)\], &tmp, sizeof\(tmp\)\); \}$', r'ctx->f[\2] = EE_FLOAT(uint32_t(FPU_CVT_W_S(ctx->f[\1])));')
        bits(r'^\{ float f = ctx->f\[(\d+)\]; uint32_t bits; std::memcpy\(&bits, &f, sizeof\(bits\)\); do \{ uint32_t _value = static_cast<uint32_t>\(bits\); .*? FAST_WRITE32\((0x[0-9A-F]+)u, _value\); \} while \(0\); \}$',
             r'FAST_WRITE32(\2u, EE_BITS(ctx->f[\1]));')
        bits(r'^do \{ uint(\d+)_t _value = static_cast<uint\d+_t>\((.*?)\); ps2TraceGuestWrite\(.*?\); FAST_WRITE\d+\((0x[0-9A-F]+)u, _value\); \} while \(0\);$', r'FAST_WRITE\1(\3u, \2);')
        bits(r'^do \{ __m128i _value = \((.*?)\); const uint64_t _lo = .*? FAST_WRITE128\((0x[0-9A-F]+)u, _value\); \} while \(0\);$', r'FAST_WRITE128(\2u, \1);')
        bits(r'^ctx->fcr31 = \((FPU_C_\w+\(.*\))\) \? \(ctx->fcr31 \| 0x800000\) : \(ctx->fcr31 & ~0x800000\);$', r'cc = \1;')
        # 128-bit moves as two halves
        bits(r'^SET_GPR_VEC\(ctx, (\d+), READ128\((.*)\)\);$', r'EE_LQ(r\1, q\1, \2);')
        bits(r'^SET_GPR_VEC\(ctx, (\d+), GPR_VEC\(ctx, (\d+)\)\);$', lambda m: '{ r%s = %s; q%s = %s; }' % (
            m.group(1), 'r' + m.group(2) if m.group(2) != '0' else '0ull', m.group(1), 'q' + m.group(2) if m.group(2) != '0' else '0ull'))
        bits(r'^(if \(GPR_U64\(ctx, \d+\) [!=]= 0\)) SET_GPR_VEC\(ctx, (\d+), GPR_VEC\(ctx, (\d+)\)\);$', lambda m: '%s { r%s = %s; q%s = %s; }' % (
            m.group(1), m.group(2), 'r' + m.group(3) if m.group(3) != '0' else '0ull', m.group(2), 'q' + m.group(3) if m.group(3) != '0' else '0ull'))
        bits(r'^WRITE128\((.*), GPR_VEC\(ctx, (\d+)\)\);$', lambda m: 'EE_SQ(%s, %s);' % (m.group(1), 'r%s, q%s' % (m.group(2), m.group(2)) if m.group(2) != '0' else '0ull, 0ull'))
        bits(r'^(ctx->vu0_vf\[\d+\]) = _mm_castsi128_ps\(READ128\((.*)\)\);$', r'\1 = EE_LQV(\2);')
        bits(r'^WRITE128\((.*), _mm_castps_si128\((ctx->vu0_vf\[\d+\])\)\);$', r'EE_SQV(\1, \2);')
        # vector operations: only the lanes that are kept matter
        if '_mm_blendv_ps(' in t or 'PS2_VBLEND(' in t:
            m = lane_mask(t)
            t = re.sub(r'__m128i mask = _mm_set_epi32\([^)]*\); ', '', t)
            t = re.sub(r'PS2_V(ADD|SUB|MUL)(_FLAGS)?\(', r'EE_V\1\2<%d>(' % m, t)
            t = re.sub(r'(?:_mm_blendv_ps|PS2_VBLEND)\((ctx->\w+(?:\[\d+\])?), (ctx->\w+(?:\[\d+\])?|res), _mm_castsi128_ps\((?:mask|_mm_set_epi32\([^)]*\))\)\)',
                       (lambda k: k.group(2)) if m == 15 else (lambda k: '_mm_blend_ps(%s, %s, %d)' % (k.group(1), k.group(2), m)), t)
            if 'blendv' in t or 'VBLEND' in t:
                raise Unsupported('vector statement: ' + t[:120])
        # registers
        t = re.sub(r'FPU_SET_ACC\(ctx, (.*)\);$', r'facc = \1;', t)
        t = re.sub(r'\bGPR_(U32|S32|U64|S64|VEC)\(ctx, (\d+)\)', lambda k: ZEROS[k.group(1)] if k.group(2) == '0' else
                   READS[k.group(1)] % ((k.group(2),) * READS[k.group(1)].count('%s')), t)
        t = re.sub(r'\bSET_GPR_(S32|U32|ZE32|U64|S64)\(ctx, (\d+), ', lambda k: WRITES[k.group(1)] % k.group(2), t)
        t = re.sub(r'^SET_GPR_VEC\(ctx, (\d+), (.*)\);$', r'{ const __m128i _v = \2; r\1 = EE_LOWER(_v); q\1 = EE_UPPER(_v); }', t)
        t = re.sub(r'ctx->f\[(\d+)\]', r'f\1', t)
        t = re.sub(r'ctx->vu0_vf\[(\d+)\]', r'v\1', t)
        t = t.replace('ctx->f_acc', 'facc').replace('ctx->vu0_acc', 'vacc')
        t = re.sub(r'ctx->(hi|lo)\b', r'r\1', t)
        t = t.replace('ctx->fcr31 |= 0x100000;', 'ctx->xfcr31 |= 0x100000;')
        # these read the HI and LO of the context themselves
        t = re.sub(r'\b(PS2_PMFHL_\w+\(ctx\))', r'(ctx->shi = rhi, ctx->slo = rlo, \1)', t)
        whole = [w for w in re.findall(r'\b(\w+)(?:<\d+>)?\(ctx\s*[,)]', t) if not re.match(r'PS2_PMFHL_|PS2_VU0_WRITE_STATUS|EE_V(ADD|SUB|MUL)_FLAGS', w)]
        if whole:  # anything else that is given the whole context may look for registers that are not there
            raise Unsupported('%s takes the context at %x' % (whole[0], pc))
        if re.search(r'GPR_|ctx->r\[|ctx->fcr31|&[rqfv]\d', t):
            raise Unsupported('statement at %x: %s' % (pc, t[:140]))
        t = t.replace('ctx->xfcr31', 'ctx->fcr31').replace('ctx->shi', 'ctx->hi').replace('ctx->slo', 'ctx->lo')
        # memory: the stack is checked once per function, $gp never changes
        def near(m):
            what, base, offset = m.group(1), int(m.group(2)), int(m.group(3))
            offset = offset - (1 << 32) if offset >= 1 << 31 else offset
            if base == 29:
                if sp is None:
                    return m.group(0)
                self.touch(sp + offset, int(re.search(r'\d+', what + '128').group()) // 8 if 'Q' not in what else 16)
                return '%s_STACK(%s%d' % (what.split('(')[0], '' if '(' not in what else what.split('(')[1], sp + offset)
            address = (self.gp + offset) & MASK
            if self.gp is None or address > RAM - 16:
                return m.group(0)
            return '%s_FIXED(%s0x%Xu' % (what.split('(')[0], '' if '(' not in what else what.split('(')[1], address)
        t = re.sub(r'(?<!FAST_)\bREAD(8|16|32|64)\(', r'EE_R\1(', t)
        t = re.sub(r'(?<!FAST_)\bWRITE(8|16|32|64)\(', r'EE_W\1(', t)
        t = re.sub(r'\b(EE_[RW]\d+|EE_SQV?|EE_LQV|EE_LQ\(r\d+, q\d+, |)\(?ADD32\(uint32_t\(r(29|28)\), (\d+)\)', lambda m: near(m) if m.group(1) else m.group(0), t)
        return [Stmt('ctx->pc = 0x%Xu; ' % pc + t if devices else t, pc)]

    def touch(self, offset, size):
        self.low, self.high = min(self.low, offset), max(self.high, offset + size)


# ------------------------------------------------------------------------------------------------------------- one function
LIKELY = {0x14, 0x15, 0x16, 0x17}
ALL = frozenset(['r%d' % i for i in range(1, 32)] + ['q%d' % i for i in range(1, 32)] + ['f%d' % i for i in range(32)] +
                ['v%d' % i for i in range(32)] + ['cc', 'facc', 'vacc', 'rhi', 'rlo'])


class Block:
    def __init__(self, pc):
        self.pc, self.stmts, self.term, self.next = pc, [], None, None
        self.label = False
        self.tick = TICK_LOOP


class Function:
    def __init__(self, name, text, gp, more=(), start=None):
        """`more`: the generated files that follow, when the recompiler cut the function into pieces (see `whole`). `start`: where it begins,
        when it is inside of the one that this file has."""
        self.name = name
        self.rw = Rewriter(gp)
        self.rw.low, self.rw.high = 0, 0
        self.start, self.end, self.code, self.resumes = parse(text)
        if start is not None:
            self.start = start
        if more:
            code = {i.pc: i for i in self.code}
            for piece in more:
                _, self.end, extra, _ = parse(piece)
                for i in extra:
                    code.setdefault(i.pc, i)
            self.code = [code[pc] for pc in sorted(code)]
        self.includes = set(re.findall(r'^#include "runtime/[^"]+"', text, re.M))  # what hand-made patches need
        self.blocks = {}
        self.build()

    # ---- control flow
    @staticmethod
    def kind(raw):
        op = raw >> 26
        if op in (2, 3):
            return ('j', 'jal')[op - 2]
        if 4 <= op <= 7 or op in LIKELY:
            return 'likely' if op in LIKELY else 'branch'
        if op == 1:
            rt = raw >> 16 & 31
            if rt in (0, 1, 2, 3):
                return 'likely' if rt >= 2 else 'branch'
            if rt < 8 or rt >= 16 and rt < 20:
                raise Unsupported('branch and link')
        if op == 0x11 and raw >> 21 & 31 == 8:
            return 'likely' if raw >> 16 & 2 else 'branch'
        if op in (0x10, 0x12) and raw >> 21 & 31 == 8:
            raise Unsupported('coprocessor branch')
        if op == 0 and raw & 63 in (8, 9):
            return 'jr' if raw & 63 == 8 else 'jalr'
        if raw == 0x42000018:
            raise Unsupported('eret')
        return None

    def build(self):
        kinds = [self.kind(i.raw) for i in self.code]
        at = {i.pc: n for n, i in enumerate(self.code)}
        targets = {}
        leaders = {self.start}
        for i, k in zip(self.code, kinds):
            if k is None:
                continue
            if k in ('branch', 'likely'):
                offset = i.raw & 0xFFFF
                target = i.pc + 4 + ((offset - 0x10000 if offset & 0x8000 else offset) << 2)
            elif k in ('j', 'jal'):
                target = (i.pc & 0xF0000000) | (i.raw & 0x3FFFFFF) << 2
            else:
                target = None
            targets[i.pc] = target
            leaders.add(i.pc + 8)
            if k in ('branch', 'likely', 'j') and target is not None:
                leaders.add(target)
            if k == 'jr' and i.raw >> 21 & 31 != 31:
                leaders |= {int(a, 16) for l in i.lines for a in re.findall(r'case 0x([0-9A-Fa-f]+)u:', l)}
        inside = {i.pc for i in self.code}
        # $sp is tracked block by block, from the entry on
        sp_in = {self.start: 0}
        order = [self.start]
        done = set()
        while order:
            pc = order.pop()
            if pc in done:
                continue
            done.add(pc)
            block = self.blocks[pc] = Block(pc)
            sp = sp_in[pc]
            n = at[pc]
            while True:
                i = self.code[n]
                if kinds[n] is None:
                    for s in self.rw.statement(' '.join(l for l in i.lines if not re.match(r'ctx->pc = 0x[0-9a-fA-F]+u;$', l)), i.pc, sp):
                        sp = self.track(sp, s, i)
                        block.stmts.append(s)
                    n += 1
                    if n >= len(self.code) or self.code[n].pc != i.pc + 4:
                        raise Missing('runs off its end')
                    if self.code[n].pc in leaders:
                        block.term = ('fall', self.code[n].pc)
                        break
                    continue
                sp = self.branch(block, i, kinds[n], targets[i.pc], sp, inside)
                break
            for succ in self.successors(block):
                if succ not in inside:
                    raise Missing('jump into a delay slot')
                known = sp_in.setdefault(succ, sp)
                if known != sp:
                    raise Unsupported('$sp differs at %x' % succ)
                order.append(succ)
        for b in self.blocks.values():
            for s in self.successors(b):
                self.blocks[s].label = True

    @staticmethod
    def track(sp, s, i):
        if 'r29' in s.defs:
            if i.raw >> 16 == 0x27BD and sp is not None:  # addiu $sp, $sp, n
                n = i.raw & 0xFFFF
                return sp + (n - 0x10000 if n & 0x8000 else n)
            raise Unsupported('$sp computed at %x' % i.pc)
        return sp

    def branch(self, block, i, kind, target, sp, inside):
        lines = i.lines
        delay = []
        for n, l in enumerate(lines):
            m = re.match(r'// 0x[0-9a-f]+: 0x([0-9a-f]+).*\(Delay Slot\)', l)
            if m:
                body = []
                for t in lines[n + 1:]:
                    if t == 'ctx->in_delay_slot = false;':
                        break
                    body.append(t)
                delay = self.rw.statement(' '.join(body), i.pc + 4, sp)
                slot = Ins(i.pc + 4, int(m.group(1), 16))
                break
        after = sp
        for s in delay:
            after = self.track(sp, s, slot)
        text = ' '.join(lines)
        m = re.search(r'eeCheckpointDue\((\d+)u?\)', text)  # a loop that waits says by hand that each turn takes longer
        block.tick = int(m.group(1)) if m else TICK_LOOP
        if kind in ('branch', 'likely'):
            m = re.search(r'const bool branch_taken_0x[0-9a-f]+ = \((.*?)\);(?: |$)', text)
            if not m:
                raise Unsupported('branch at %x' % i.pc)
            if target not in inside:
                raise Missing('branch out of it at %x' % i.pc)
            if after != sp and kind == 'likely':
                raise Unsupported('$sp moves in a likely delay slot')
            cond = m.group(1)
            if cond == 'GPR_U64(ctx, 0) == GPR_U64(ctx, 0)':
                block.stmts += delay
                block.term = ('jump', target, i.pc)
                return after
            cond = cond.replace('(ctx->fcr31 & 0x800000)', 'cc')
            cond = self.rw.statement('cond(' + cond + ');', i.pc, sp)[0]
            cond.text = cond.text[5:-2]
            block.term = (kind, target, i.pc, cond, delay)
            return after
        if kind == 'j':
            block.stmts += delay
            if target in inside:
                block.term = ('jump', target, i.pc)
            else:
                m = re.search(r'\b(\w+_0x[0-9a-f]+\(rdram, ctx, runtime\)); return;', text) or re.search(r'if \(!(runtime->dispatchGuestBranch\(rdram, ctx, 0x[0-9A-F]+u, .*?DirectJump, "J"\))\)', text)
                if not m:
                    raise Unsupported('jump at %x' % i.pc)
                block.term = ('leave', target, i.pc, m.group(1))
            return after
        if kind == 'jal':
            # the recompiler writes a function that calls itself as a jump to its beginning
            itself = target == self.start and 'goto label_%x;' % target in text
            if not itself and not re.search(r'dispatchGuestBranch\(rdram, ctx, 0x%Xu, .*DirectCall' % target, text):
                raise Unsupported('call at %x' % i.pc)
            block.stmts.append(Stmt('r31 = 0x%Xull;' % (i.pc + 8), i.pc))
            block.stmts += delay
            block.term = ('call', i.pc + 8, i.pc, target)
            return after
        rs = i.raw >> 21 & 31
        where = Stmt('jt = uint32_t(r%d);' % rs, i.pc)
        if kind == 'jalr':
            if 'IndirectCall' not in text or 'switch (jumpTarget)' in text:
                raise Unsupported('jalr at %x' % i.pc)
            block.stmts.append(where)
            rd = i.raw >> 11 & 31
            if rd:
                block.stmts.append(Stmt('r%d = 0x%Xull;' % (rd, i.pc + 8), i.pc))
            block.stmts += delay
            block.term = ('call', i.pc + 8, i.pc, None)
            return after
        block.stmts.append(where)
        block.stmts += delay
        if rs == 31:
            block.term = ('return', i.pc)
            return after
        cases = sorted({int(a, 16) for l in lines for a in re.findall(r'case 0x([0-9A-Fa-f]+)u:', l)})
        if any(c not in inside for c in cases):
            raise Unsupported('jump table at %x' % i.pc)
        block.term = ('switch', cases, i.pc)
        return after

    @staticmethod
    def successors(b):
        k = b.term[0]
        if k in ('fall', 'jump'):
            return [b.term[1]]
        if k in ('branch', 'likely'):
            return [b.term[1], b.term[2] + 8]
        if k == 'call':
            return [b.term[1]]
        if k == 'switch':
            return list(b.term[1])
        return []

    # ---- what other functions may do to the registers
    def summarize(self, others):
        """touched: registers that have to be in the context during a call to this; changed: those that may differ after it;
        quiet: it always comes back (nothing in it can switch threads)."""
        defs, uses, quiet = set(), set(), True
        if self.rw.high > self.rw.low:
            uses.add('r29')  # where the stack is; a function that only reads the arguments there does not mention it otherwise
        for b in self.blocks.values():
            for s in b.stmts + (list(b.term[4]) + [b.term[3]] if b.term[0] in ('branch', 'likely') else []):
                defs |= s.defs
                uses |= s.uses
            k = b.term[0]
            if k == 'call':
                callee = others.get(b.term[3])
                if callee is None or not callee.ready:
                    return ALL, ALL, False
                defs |= callee.changed_inside
                uses |= callee.touched
                quiet = quiet and callee.quiet
            elif k == 'leave' or k == 'switch' and not b.term[1]:  # it goes on as another function, which may do anything
                return ALL, ALL, False
            elif k == 'switch' or k in ('jump', 'branch', 'likely') and b.term[1] <= b.term[2]:
                quiet = False
        return frozenset(defs | uses), frozenset(defs), quiet

    def preserved(self):
        """Registers saved to the frame before anything else and loaded back from the same place before every return."""
        keep = set()
        entry = self.blocks[self.start]
        saves = {}
        written = collections.Counter()
        seen = set()
        for b in self.blocks.values():
            for s in b.stmts + (list(b.term[4]) if b.term[0] in ('branch', 'likely') else []):
                for m in re.finditer(r'EE_(?:W\d+|SQV?)_STACK\((-?\d+)', s.text):
                    written[int(m.group(1))] += 1
        for s in entry.stmts:
            m = re.match(r'EE_SQ_STACK\((-?\d+), (r\d+), (q\d+)\);$', s.text) or re.match(r'EE_W64_STACK\((-?\d+), (r\d+)\);$', s.text) or \
                re.match(r'EE_W32_STACK\((-?\d+), EE_BITS\((f\d+)\)\);$', s.text)
            if m:
                for r in m.groups()[1:]:
                    if r not in seen:
                        saves[r] = int(m.group(1))
            seen |= s.defs
        returns = [b for b in self.blocks.values() if b.term[0] == 'return']
        for r, slot in saves.items():
            if written[slot] != 1:
                continue
            good = bool(returns)
            for b in returns:
                last = None
                for s in b.stmts:
                    if r in s.defs:
                        last = s.text
                if last is None or not (re.match(r'EE_LQ_STACK\((r\d+), (q\d+), %d\);$' % slot, last) or
                                        last in ('%s = uint64_t(EE_R64_STACK(%d));' % (r, slot), '%s = EE_FLOAT(EE_R32_STACK(%d));' % (r, slot))):
                    good = False
            if good:
                keep.add(r)
        return keep

    # ---- data flow
    def analyse(self, others):
        self.dirty_in = {pc: frozenset() for pc in self.blocks}
        preds = collections.defaultdict(set)
        for b in self.blocks.values():
            for s in self.successors(b):
                preds[s].add(b.pc)
        work = list(self.blocks)
        while work:
            pc = work.pop()
            b = self.blocks[pc]
            dirty = set(self.dirty_in[pc])
            for s in b.stmts:
                dirty |= s.defs
            outs = {}
            k = b.term[0]
            if k in ('branch', 'likely'):
                late = set().union(*(s.defs for s in b.term[4])) if b.term[4] else set()
                outs[b.term[1]] = dirty | late
                outs[b.term[2] + 8] = dirty | (late if k == 'branch' else set())
            elif k == 'call':
                outs[b.term[1]] = dirty - self.callee(b, others)[0]
            else:
                for s in self.successors(b):
                    outs[s] = dirty
            for s, d in outs.items():
                if not d <= self.dirty_in[s]:
                    self.dirty_in[s] = self.dirty_in[s] | d
                    work.append(s)
        self.live_in = {pc: frozenset() for pc in self.blocks}
        work = list(self.blocks)
        while work:
            pc = work.pop()
            live = self.flow(self.blocks[pc], others)
            if not live <= self.live_in[pc]:
                self.live_in[pc] = self.live_in[pc] | live
                work += preds[pc]

    def callee(self, b, others):
        """(registers that have to be in the context, registers to load afterwards, callee) of a call."""
        c = others.get(b.term[3]) if b.term[3] is not None else None
        if c is None or not c.ready:
            return ALL, ALL, None
        return c.touched, c.changed, c

    def exits(self, b, others):
        """Registers written since they were last in the context, at the end of the block."""
        dirty = set(self.dirty_in[b.pc])
        for s in b.stmts:
            dirty |= s.defs
        return dirty

    def flow(self, b, others):
        dirty = self.exits(b, others)
        k = b.term[0]
        if k in ('return', 'leave'):
            live = set(dirty)
        elif k == 'call':
            touched, changed, _ = self.callee(b, others)
            live = set(dirty) | (set(self.live_in[b.term[1]]) - changed)
        elif k in ('branch', 'likely'):
            cond, delay = b.term[3], b.term[4]
            late = set().union(*(s.defs for s in delay)) if delay else set()
            taken = set(self.live_in[b.term[1]])
            other = set(self.live_in[b.term[2] + 8])
            if b.term[1] <= b.term[2]:
                taken |= dirty | late
            for s in reversed(delay):
                taken = (taken - s.defs) | s.uses
                if k == 'branch':
                    other = (other - s.defs) | s.uses
            live = taken | other | cond.uses
        else:
            live = set()
            for s in self.successors(b):
                live |= self.live_in[s]
            if k == 'jump' and b.term[1] <= b.term[2] or k == 'switch':
                live |= dirty
        for s in reversed(b.stmts):
            live = (live - s.defs) | s.uses
        return frozenset(live)

    # ---- writing it
    @staticmethod
    def load(regs):
        return ' '.join(SPILL[r][0] for r in sorted(regs, key=order_of))

    @staticmethod
    def store(regs):
        return ' '.join(SPILL[r][1] for r in sorted(regs, key=order_of))

    def emit(self, others):
        out = []
        used = set()
        for b in self.blocks.values():
            for s in b.stmts + (list(b.term[4]) + [b.term[3]] if b.term[0] in ('branch', 'likely') else []):
                used |= s.defs | s.uses
            used |= self.live_in[b.pc]
        self.moves_sp = any('r29' in s.defs for b in self.blocks.values() for s in b.stmts)
        w = out.append
        w('// %s' % self.name)
        w('static void fast_%x(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)' % self.start)
        w('{')
        fits = []
        if self.rw.high > self.rw.low:
            w('    const uint32_t spo = eeLow32(ctx->r[29]) & 0x%Xu;' % MASK)
            fits.append('spo + 0x%Xu > 0x%Xu' % (self.rw.low & 0xFFFFFFFF, RAM - (self.rw.high - self.rw.low)))
        if any('_FIXED(' in s.text for b in self.blocks.values() for s in b.stmts + (list(b.term[4]) if b.term[0] in ('branch', 'likely') else [])):
            fits.append('eeLow32(ctx->r[28]) != 0x%Xu' % self.rw.gp)
        self.guard = ' || '.join(fits)
        if fits:
            w('    if (%s) [[unlikely]]' % self.guard)
            w('    {')
            w('        ctx->pc = 0x%Xu;' % self.start)
            w('        return %s;' % ('eeRunUninterrupted(%s, rdram, ctx, runtime)' if self.quiet else '%s(rdram, ctx, runtime)') % self.name)
            w('    }')
        if self.rw.high > self.rw.low:
            w('    uint8_t *const stk = rdram + spo;')
        for c, t in (('r', 'uint64_t'), ('q', 'uint64_t'), ('f', 'float')):
            names = sorted((r for r in used if re.match(c + r'\d+$', r)), key=order_of)
            if names:
                w('    %s %s;' % (t, ', '.join(n + ' = 0' for n in names)))
        names = sorted((r for r in used if re.match(r'v(\d+|acc)$', r)), key=order_of)
        if names:
            w('    __m128 %s;' % ', '.join(n + ' = _mm_setzero_ps()' for n in names))
        for r, t in (('rhi', 'uint64_t'), ('rlo', 'uint64_t'), ('facc', 'float'), ('cc', 'bool')):
            if r in used:
                w('    %s %s = 0;' % (t, r))
        if any(s.text.startswith('jt = ') for b in self.blocks.values() for s in b.stmts):
            w('    uint32_t jt = 0u;')
        if self.live_in[self.start]:
            w('    ' + self.load(self.live_in[self.start]))
        blocks = [self.blocks[pc] for pc in sorted(self.blocks)]
        if blocks[0].pc != self.start:
            self.blocks[self.start].label = True
            w('    goto L%x;' % self.start)
        for n, b in enumerate(blocks):
            following = blocks[n + 1].pc if n + 1 < len(blocks) else None
            if b.label:
                w('L%x:;' % b.pc)
            for s in b.stmts:
                w('    ' + s.text)
            self.emit_term(w, b, following, others)
        w('}')
        return '\n'.join(out)

    def go(self, w, pc, following, indent='    '):
        if pc != following:
            w(indent + 'goto L%x;' % pc)

    def back(self, w, b, target, dirty, indent):
        """A backward jump is a point where the scheduler may take over."""
        w(indent + 'if (eeTick(runtime, ctx, %du)) [[unlikely]]' % b.tick)
        w(indent + '{')
        if dirty:
            w(indent + '    ' + self.store(dirty))
        w(indent + '    ctx->pc = 0x%Xu;' % target)
        w(indent + '    return;')
        w(indent + '}')

    def emit_term(self, w, b, following, others):
        t = b.term
        k = t[0]
        dirty = self.exits(b, others)
        if k == 'fall':
            self.go(w, t[1], following)
        elif k == 'jump':
            if t[1] <= t[2]:
                self.back(w, b, t[1], dirty, '    ')
            self.go(w, t[1], following)
        elif k in ('branch', 'likely'):
            cond, delay = t[3], t[4]
            late = set().union(*(s.defs for s in delay)) if delay else set()
            simple = not (late & cond.uses) and k == 'branch'
            back = t[1] <= t[2]
            name = cond.text
            if k == 'branch' and delay:
                if not simple:
                    w('    {')
                    w('    const bool tk = %s;' % name)
                    name = 'tk'
                for s in delay:
                    w('    ' + s.text)
            w('    if (%s)' % name)
            w('    {')
            if k == 'likely':
                for s in delay:
                    w('        ' + s.text)
            if back:
                self.back(w, b, t[1], dirty | late, '        ')
            w('        goto L%x;' % t[1])
            w('    }')
            if k == 'branch' and delay and not simple:
                w('    }')
            self.go(w, t[2] + 8, following)
        elif k == 'return':
            if dirty:
                w('    ' + self.store(dirty))
            w('    ctx->pc = jt;')
            w('    return;')
        elif k == 'leave':
            if dirty:
                w('    ' + self.store(dirty))
            if t[1] in others:
                w('    ctx->pc = 0x%Xu;' % t[1])
                w('    fast_%x(rdram, ctx, runtime);' % t[1])
            else:
                w('    if (!runtime->dispatchGuestBranch(rdram, ctx, 0x%Xu, 0x%Xu, eeLow32(ctx->r[31]), PS2Runtime::GuestBranchKind::DirectCall, "J"))' % (t[1], t[2]))
                w('        ee_hold::g_left = true;')
            w('    return;')
        elif k == 'switch':
            if t[1]:
                w('    switch (jt)')
                w('    {')
            for c in t[1]:
                if c <= t[2]:
                    w('    case 0x%Xu:' % c)
                    self.back(w, b, c, dirty, '        ')
                    w('        goto L%x;' % c)
                else:
                    w('    case 0x%Xu: goto L%x;' % (c, c))
            if t[1]:
                w('    default: break;')
                w('    }')
            if dirty:
                w('    ' + self.store(dirty))
            # When it goes on as another function, that one returns for it: a call that comes back to where this one would. A label
            # that the recompiler did not know is left to the scheduler.
            if t[1]:  # a jump table, and a label that is not in it
                w('    (void)runtime->dispatchGuestBranch(rdram, ctx, jt, 0x%Xu, 0u, PS2Runtime::GuestBranchKind::IndirectJump, "JR");' % t[2])
                w('    return;')
                return
            w('    if (!eeTwinBeginsAt(jt))')
            w('        (void)runtime->dispatchGuestBranch(rdram, ctx, jt, 0x%Xu, 0u, PS2Runtime::GuestBranchKind::IndirectJump, "JR");' % t[2])
            w('    else if (!runtime->dispatchGuestBranch(rdram, ctx, jt, 0x%Xu, eeLow32(ctx->r[31]), PS2Runtime::GuestBranchKind::IndirectCall, "JR"))' % t[2])
            w('        ee_hold::g_left = true;')
            w('    return;')
        elif k == 'call':
            touched, changed, callee = self.callee(b, others)
            before = dirty & touched
            rest = dirty - touched
            if before:
                w('    ' + self.store(before))
            leave = '{ %s%sreturn; }' % (self.store(rest), ' ' if rest else '')
            if callee is None:
                target = 'jt' if t[3] is None else '0x%Xu' % t[3]
                w('    if (!runtime->dispatchGuestBranch(rdram, ctx, %s, 0x%Xu, 0x%Xu, PS2Runtime::GuestBranchKind::%s, "%s")) [[unlikely]]' % (
                    target, t[2], t[1], 'IndirectCall' if t[3] is None else 'DirectCall', 'JALR' if t[3] is None else 'JAL'))
                w('        ' + leave)
                checks = []
                if self.rw.high > self.rw.low:
                    checks.append('eeLow32(ctx->r[29]) != uint32_t(r29)' if 'r29' in dirty | self.live_in[b.term[1]] | {'r29'} & touched and self.knows_sp(b) else None)
                if '!= 0x' in self.guard:
                    checks.append('eeLow32(ctx->r[28]) != 0x%Xu' % self.rw.gp)
                checks = [c for c in checks if c]
                if checks:
                    w('    if (%s) [[unlikely]]' % ' || '.join(checks))
                    w('        return %s(rdram, ctx, runtime);' % self.name)
            else:
                if callee.quiet:
                    w('    ctx->insn_count += %du;' % TICK_CALL)
                    w('    fast_%x(rdram, ctx, runtime);' % callee.start)
                else:
                    w('    ctx->pc = 0x%Xu;' % callee.start)
                    w('    if (eeTick(runtime, ctx, %du)) [[unlikely]]' % TICK_CALL)
                    w('        ' + leave)
                    w('    fast_%x(rdram, ctx, runtime);' % callee.start)
                    # When functions call each other in circles, the scheduler may have taken over an inner one at this very address.
                    # One that does not touch the stack calls nobody, and has not been given $sp.
                    inner = ' || eeLow32(ctx->r[29]) != uint32_t(r29)' if self.moves_sp and 'r29' in touched else ''
                    tail = 'eeTailLeft() || ' if callee.tails else ''
                    w('    if (%sctx->pc != 0x%Xu%s) [[unlikely]]' % (tail, t[1], inner))
                    w('        ' + leave)
            need = self.live_in[t[1]] & changed
            if need:
                w('    ' + self.load(need))
            self.go(w, t[1], following)

    def knows_sp(self, b):
        return True


def order_of(r):
    m = re.match(r'([a-z]+)(\d*)$', r)
    return ('rqfv'.find(m.group(1)) if m.group(2) else 9, int(m.group(2) or 0), r)


SPILL = {}
for n in range(32):
    SPILL['r%d' % n] = ('r%d = eeLoad64(ctx, %d, 0);' % (n, n), 'eeStore64(ctx, %d, 0, r%d);' % (n, n))
    SPILL['q%d' % n] = ('q%d = eeLoad64(ctx, %d, 8);' % (n, n), 'eeStore64(ctx, %d, 8, q%d);' % (n, n))
    SPILL['f%d' % n] = ('f%d = ctx->f[%d];' % (n, n), 'ctx->f[%d] = f%d;' % (n, n))
    SPILL['v%d' % n] = ('v%d = ctx->vu0_vf[%d];' % (n, n), 'ctx->vu0_vf[%d] = v%d;' % (n, n))
SPILL['facc'] = ('facc = ctx->f_acc;', 'ctx->f_acc = facc;')
SPILL['vacc'] = ('vacc = ctx->vu0_acc;', 'ctx->vu0_acc = vacc;')
SPILL['rhi'] = ('rhi = ctx->hi;', 'ctx->hi = rhi;')
SPILL['rlo'] = ('rlo = ctx->lo;', 'ctx->lo = rlo;')
SPILL['cc'] = ('cc = (ctx->fcr31 & 0x800000u) != 0u;', 'ctx->fcr31 = (ctx->fcr31 & ~0x800000u) | (uint32_t(cc) << 23);')


# ------------------------------------------------------------------------------------------------------------------- files
class Missing(Unsupported):
    """The function goes on where this piece ends."""


def complete(start, code):
    """Whether every way through the function that begins at `start` stays in `code` ({address: Ins})."""
    todo, seen = [start], set()
    while todo:
        pc = todo.pop()
        while pc not in seen:
            seen.add(pc)
            i = code.get(pc)
            if i is None:
                return False
            kind = Function.kind(i.raw)
            if kind is None:
                pc += 4
                continue
            if kind in ('branch', 'likely'):
                offset = i.raw & 0xFFFF
                todo.append(pc + 4 + ((offset - 0x10000 if offset & 0x8000 else offset) << 2))
            elif kind == 'j':
                target = (pc & 0xF0000000) | (i.raw & 0x3FFFFFF) << 2
                if target in code:
                    todo.append(target)
                break
            elif kind == 'jr':
                if i.raw >> 21 & 31 != 31:
                    todo += {int(a, 16) for l in i.lines for a in re.findall(r'case 0x([0-9A-Fa-f]+)u:', l)}
                break
            pc += 8
    return True


def whole(name, read, gp, following, pc=None):
    """The function that begins with the file `name`. One that is only called through a pointer may be unknown to the recompiler,
    which then has a file, entry_*, for each of its blocks: they are put together until every jump lands inside."""
    text = read(name)
    if not name.startswith('entry_'):
        return Function(name, text, gp, (), pc if pc is not None and pc != int(name.rsplit('_0x', 1)[1], 16) else None)
    start, end, code, _ = parse(text)
    code = {i.pc: i for i in code}
    more = []
    while not complete(start, code):
        if end not in following or len(more) > 150:
            raise Missing('it goes on where nothing follows' if end not in following else 'too many pieces')
        more.append(read(following[end]))
        _, end, extra, _ = parse(more[-1])
        for i in extra:
            code.setdefault(i.pc, i)
    return Function(name, text, gp, more)


# Host functions that only work on memory and registers.
PURE = {'memchr', 'memclr', 'memcmp', 'memcpy', 'memmove', 'memset', 'sprintf', 'strcat', 'strchr', 'strcmp', 'strcpy', 'strlen', 'strncat', 'strncmp', 'strncpy',
        '__ieee754_rem_pio2f', '__kernel_cosf', '__kernel_sinf'}


def repeatable(text):
    """Whether doing it again from the same memory and registers is the same as doing it once: nothing of the host remembers it."""
    calls = {name for _, name in re.findall(r'\b(ps2_stubs|ps2_syscalls)::(\w+)', text)}
    return calls <= PURE and not re.search(r'ps2_host::(?!(factor|share|blend|move|turns|chance|between|whole)For\b)', text) and 'handleSyscall' not in text  # those only work out a number


# What a process of the pool knows: see `understand`.
WORK = {}


def begin_work(runner, names, gp):
    WORK.update(runner=runner, names=names, gp=gp)


def read_file(name):
    with open(os.path.join(WORK['runner'], name + '.cpp'), encoding='utf-8', errors='replace') as f:
        return f.read()


def understand(pc):
    """(address, Function, None, None) or (address, None, why it could not be done, whether it is `repeatable`)."""
    if pc not in WORK['names']:
        return pc, None, 'no generated code', False
    try:
        return pc, whole(WORK['names'][pc], read_file, WORK['gp'], WORK['names'], pc), None, None
    except Unsupported as e:
        return pc, None, str(e), repeatable(read_file(WORK['names'][pc]))


def edges(name):
    """(where the code of this file ends, whether what comes after it begins a function: nothing falls from its last instruction
    to there)."""
    with open(os.path.join(WORK['runner'], name + '.cpp'), 'rb') as f:
        head = f.read(2000).decode('utf-8', 'replace')
        size = f.seek(0, 2)
        f.seek(max(0, size - 6000))
        tail = f.read().decode('utf-8', 'replace')
    m = re.search(r'^// Address: 0x[0-9a-f]+ - 0x([0-9a-f]+)', head, re.M)
    if not m:
        return None
    for line in reversed(tail.rstrip().split('\n')):
        k = re.match(r' *// 0x[0-9a-f]+: 0x([0-9a-f]+)', line)
        if k and '(Delay Slot)' not in line and int(k.group(1), 16) != 0:
            raw = int(k.group(1), 16)
            return int(m.group(1), 16), raw == 0x03E00008 or raw >> 26 == 2
    return int(m.group(1), 16), False


def translate(runner, addresses, gp, unknown=False, jobs=1, table=None):
    """{address: Function}, the reasons why some could not be done, and which of those are `repeatable`."""
    names = {}
    for e in os.scandir(runner):
        m = re.match(r'(.*)_0x([0-9a-f]+)\.cpp$', e.name)
        if m and not (int(m.group(2), 16) in names and e.name.startswith('entry_')):
            names[int(m.group(2), 16)] = e.name[:-4]
    if table:
        # A function that the recompiler knows of twice: a file that hands it over to the host, and its code inside of the function before.
        # What the game runs is what the table of functions says.
        inside = {int(pc, 16): name for name, pc in re.findall(r'^\s*g_ps2RecompiledFunctionTable\[\d+\] = (\w+); // 0x([0-9a-f]+)', open(table, encoding='utf-8').read(), re.M)}
        for pc in addresses:
            if pc in names and pc in inside and inside[pc] != names[pc] and os.path.getsize(os.path.join(runner, names[pc] + '.cpp')) < 1500:
                names[pc] = inside[pc]
    begin_work(runner, names, gp)
    pool = multiprocessing.Pool(jobs, begin_work, (runner, names, gp)) if jobs > 1 and len(addresses) > 500 else None

    def each(work, things, many):
        return pool.imap(work, things, many) if pool else map(work, things)

    if unknown:
        ends = {}
        order = sorted(names)
        for pc, edge in zip(order, each(edges, [names[pc] for pc in order], 500)):
            if edge:
                ends[edge[0]] = edge[1]
        known = set(addresses)
        for pc in order:
            if not names[pc].startswith('entry_') or pc in known:
                continue
            # functions begin at multiples of 16, and the padding before them is in no file
            if next((ends[pc - gap] for gap in ((0, 4, 8, 12) if pc % 16 == 0 else (0,)) if pc - gap in ends), False):
                addresses.append(pc)
    done, failed, plain = {}, {}, []
    for pc, f, why, again in each(understand, addresses, 40):
        if f is None:
            failed[pc] = why
            if again:
                plain.append(pc)
        else:
            f.ready = False
            done[pc] = f
    if pool:
        pool.close()
    # from the leaves up: what a caller has to know about each function (recursion stays unknown)
    pending = dict(done)
    while pending:
        progress = False
        for pc, f in list(pending.items()):
            calls = {b.term[3] for b in f.blocks.values() if b.term[0] == 'call'}
            if any(c in pending for c in calls if c is not None):
                continue
            touched, inside, quiet = f.summarize(done)
            keep = f.preserved()
            f.touched, f.changed_inside, f.changed, f.quiet = touched, inside, frozenset(inside - keep), quiet
            f.tails = any(b.term[0] == 'leave' or b.term[0] == 'switch' and not b.term[1] for b in f.blocks.values())
            f.ready = True
            del pending[pc]
            progress = True
        if not progress:
            for f in pending.values():
                f.touched = f.changed_inside = f.changed = ALL
                f.tails = any(b.term[0] == 'leave' or b.term[0] == 'switch' and not b.term[1] for b in f.blocks.values())
                f.quiet = False
                f.ready = True
            break
    for f in done.values():
        f.analyse(done)
    return done, failed, plain


def write(path, text):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--runner', required=True)
    a.add_argument('--gp', type=lambda x: int(x, 0), required=True)
    a.add_argument('--functions', required=True)
    a.add_argument('--out', required=True)
    a.add_argument('--files', type=int, default=4)
    a.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2), help='processes that read the functions')
    a.add_argument('--unknown', action='store_true', help='also the functions that the recompiler did not recognize as such')
    a.add_argument('--table', help='the register_functions.cpp of the recompiler, for functions whose code is inside of another')
    a.add_argument('--bench', action='store_true', help='calls between twins go through pointers, so that they can be turned on one by one')
    a = a.parse_args()
    addresses = []
    for line in open(a.functions, encoding='utf-8'):
        m = re.match(r'([0-9a-fA-F]+)\b', line)
        if m and int(m.group(1), 16) not in addresses:
            addresses.append(int(m.group(1), 16))
    done, failed, plain = translate(a.runner, addresses, a.gp, a.unknown, a.jobs, a.table)
    for pc, why in sorted(failed.items()):
        print('  %06x left as it is: %s' % (pc, why))
    code = {pc: f.emit(done) for pc, f in done.items()}
    head = '// Generated by tools/eefast.py. Do not edit.\n#include "ps2_ee_fast.h"\n#include "ee_fast_decls.h"\n\n'
    # the originals they hand over to, and the functions they end by jumping to
    called = {f.name for f in done.values()} | {b.term[3].split('(')[0] for f in done.values() for b in f.blocks.values()
                                                if b.term[0] == 'leave' and not b.term[3].startswith('runtime')}
    decls = ''.join('void %s(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);\n' % name for name in sorted(called))
    write(os.path.join(a.out, 'ee_fast_decls.h'), '#pragma once\n#include "ps2_runtime.h"\n' + decls +
          ''.join('void eefast_%x(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);\n' % pc for pc in done) +
          (''.join('extern PS2Runtime::RecompiledFunction g_twin_%x;\n' % pc for pc in done) if a.bench else ''))
    groups = [[] for _ in range(a.files)]
    size = [0] * a.files
    for pc in sorted(code, key=lambda p: -len(code[p])):
        g = size.index(min(size))
        groups[g].append(pc)
        size[g] += len(code[pc])
    for g, pcs in enumerate(groups):
        body = '\n\n'.join(code[pc] for pc in sorted(pcs))
        body = re.sub(r'static void fast_([0-9a-f]+)\(', r'void eefast_\1(', body)
        body = re.sub(r'\bfast_([0-9a-f]+)\(', r'g_twin_\1(' if a.bench else r'eefast_\1(', body)
        extra = ''.join(i + '\n' for i in sorted(set().union(*(done[pc].includes for pc in pcs))))
        write(os.path.join(a.out, 'ee_fast_%d.cpp' % g), head.replace('#include "ee_fast_decls.h"\n', '#include "ee_fast_decls.h"\n' + extra) + body + '\n')
    rows = ''.join('    {0x%Xu, %s, eefast_%x%s},\n' % (pc, done[pc].name, pc, ', true' if done[pc].name.startswith('entry_') else '') for pc in sorted(done))
    write(os.path.join(a.out, 'ee_fast_register.cpp'), '// Generated by tools/eefast.py. Do not edit.\n#include "ee_fast_decls.h"\n#include "runtime/ee_fast_registry.h"\n\n'
          'namespace\n{\nconst EeFastFunction kFunctions[] = {\n' + rows + '};\n// Without a twin, but nothing of the host in them.\nconst uint32_t kPlain[] = {' +
          ', '.join('0x%Xu' % pc for pc in sorted(plain) or [0]) + '};\n}\n\n' +
          (''.join('PS2Runtime::RecompiledFunction g_twin_%x = eefast_%x;\n' % (pc, pc) for pc in sorted(done)) +
           'extern PS2Runtime::RecompiledFunction *const g_twins[] = {' + ', '.join('&g_twin_%x' % pc for pc in sorted(done)) + '};\n\n' if a.bench else '') +
          '#if defined(PS2X_EE_FAST_TEST)\nextern const EeFastFunction *const eeFastTable = kFunctions;\nextern const uint32_t eeFastTableCount = %du;\n' % len(done) +
          '#else\nnamespace\n{\nconst bool registered = (eeRegisterFastFunctions(kFunctions, %du, kPlain, %du), true);\n}\n#endif\n' % (len(done), len(plain) or 1))
    quiet = sum(f.quiet for f in done.values())
    print('%d functions, %d left as they are; %d cannot switch threads; %d KB' % (len(done), len(failed), quiet, sum(map(len, code.values())) // 1024))


if __name__ == '__main__':
    sys.exit(main())
