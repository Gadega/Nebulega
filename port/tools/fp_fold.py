#!/usr/bin/env python3
"""Constant folding for the RSX's pixel programs, on cgcomp's assembly.

    fp_fold.py <in dir of .fpo.dump> <out dir> [--check N] [--only id,...]

The game's programs compute much from their constants alone (an alpha test's bounds round(m[k] * 255), a TEV stage's
lerp(k, r, x) as r - k, low8() of a konst): cgc emits those as instructions every pixel runs. Here each instruction whose
inputs are constants only (m[k], mr[k], mf[k], lights[k], literals, or registers holding such values) leaves the program;
what the rest read of them becomes a new constant k<j>, computed on the PPU when the host patches the program's constants
(host/fp_fold.h, once per cached variant). The folded instructions travel as text in the first new constant's name
("k0!" + program), so programs.bin's format is unchanged.

The RSX takes one inline constant per instruction: where an instruction would read two, the second register stays and is
loaded by one MOV from its constant (what cgc itself emits for two constants).

--check N: each folded program is run against its original by an emulator on N random inputs (constants, varyings,
texture samples); a program that differs anywhere is left unfolded and reported.
"""
import math
import os
import random
import re
import struct
import subprocess
import sys

FOLDABLE = {'MOV', 'ADD', 'MUL', 'MAD', 'MIN', 'MAX', 'FLR', 'FRC', 'RCP', 'RSQ', 'DP3', 'DP4', 'DP2', 'NRM',
            'SEQ', 'SNE', 'SLT', 'SLE', 'SGT', 'SGE', 'EX2', 'LG2'}
SCALAR = {'RCP', 'RSQ', 'EX2', 'LG2'}
NSRC = {'MOV': 1, 'FLR': 1, 'FRC': 1, 'RCP': 1, 'RSQ': 1, 'EX2': 1, 'LG2': 1, 'NRM': 1, 'ADD': 2, 'MUL': 2, 'MIN': 2,
        'MAX': 2, 'DP3': 2, 'DP4': 2, 'DP2': 2, 'SEQ': 2, 'SNE': 2, 'SLT': 2, 'SLE': 2, 'SGT': 2, 'SGE': 2, 'MAD': 3,
        'TEX': 1, 'KIL': 0}
OPRX = re.compile(r'^(MOV|ADD|MUL|MAD|MIN|MAX|FLR|FRC|RCP|RSQ|DP3|DP4|DP2|NRM|SEQ|SNE|SLT|SLE|SGT|SGE|EX2|LG2|TEX|KIL)'
                  r'([RHX]?)(C?)(_SAT)?$')
COMP = 'xyzw'


def swz(s):
    if not s:
        return [0, 1, 2, 3]
    idx = [COMP.index(ch) for ch in s]
    while len(idx) < 4:
        idx.append(idx[-1])
    return idx


class Src:
    def __init__(self, text):
        self.text = text.strip()
        t = self.text
        self.neg = t.startswith('-')
        if self.neg:
            t = t[1:]
        self.abs = t.startswith('|')
        if self.abs:
            t = t.strip('|')
        m = re.match(r'^(c\[(\d+)\]|[RH]\d+|fragment\.[a-z]+(?:\.[a-z]+)?(?:\[\d+\])?|texture\[\d+\]|2D|3D|CUBE|RECT)(?:\.([xyzw]+))?$', t)
        if not m:
            raise ValueError('source ' + text)
        self.reg = m.group(1)
        self.cidx = int(m.group(2)) if m.group(2) else None
        self.swz = m.group(3) or ''
        # fragment.color.primary: the regex took ".primary" into the name; a swizzle after it lands in group 3
        if self.reg.startswith('fragment.') and self.reg.count('.') == 2 and self.reg.split('.')[2] in ('x', 'y', 'z', 'w'):
            raise ValueError('ambiguous source ' + text)

    def temp(self):
        return re.match(r'^[RH]\d+$', self.reg) is not None

    def render(self, reg=None, sw=None):
        r = reg or self.reg
        s = self.swz if sw is None else sw
        body = r + ('.' + s if s else '')
        if self.abs:
            body = '|' + body + '|'
        return ('-' if self.neg else '') + body


class Ins:
    def __init__(self, line):
        self.line = line
        body = line.strip().rstrip(';')
        op, _, rest = body.partition(' ')
        m = OPRX.match(op.strip())
        if not m:
            raise ValueError('opcode ' + op)
        self.op, self.prec, self.cc, self.sat = m.group(1), m.group(2), m.group(3) == 'C', bool(m.group(4))
        self.opname = op.strip()
        args = [a.strip() for a in rest.split(',')] if rest.strip() else []
        self.cond = None
        if self.op == 'KIL':
            self.dst = None
            self.cond = args[0] if args else 'TR'
            self.srcs = []
            return
        d = args[0]
        mc = re.match(r'^(.*?)\((\w+)(?:\.([xyzw]+))?\)$', d)
        if mc:
            d = mc.group(1)
            self.cond = (mc.group(2), mc.group(3) or '')
        md = re.match(r'^([RH]\d+|[RH]C|oCol|oDepth|o\[\w+\])(?:\.([xyzw]+))?$', d)
        if not md:
            raise ValueError('dest ' + d)
        self.dst = md.group(1)
        self.mask = [COMP.index(ch) for ch in (md.group(2) or 'xyzw')]
        if self.op == 'TEX':
            self.srcs = [Src(args[1])]
            self.texarg = ', '.join(args[2:])
        else:
            self.srcs = [Src(a) for a in args[1:]]
        if len(self.srcs) != NSRC[self.op]:
            raise ValueError('source count ' + line)

    def dst_temp(self):
        return self.dst is not None and re.match(r'^[RH]\d+$', self.dst) is not None

    def reads(self, k):
        """components of source k this instruction reads"""
        s = swz(self.srcs[k].swz)
        if self.op == 'TEX':
            dims = 2 if self.texarg.strip().endswith('2D') else 3
            return set(s[:dims])
        if self.op in SCALAR:
            return {s[0]}
        if self.op == 'DP3' or self.op == 'NRM':
            return {s[0], s[1], s[2]}
        if self.op == 'DP4':
            return set(s)
        if self.op == 'DP2':
            return {s[0], s[1]}
        return {s[c] for c in self.mask}

    def render(self, srcs=None, op=None):
        if self.op == 'KIL':
            return self.line.strip()
        srcs = srcs if srcs is not None else [s.render() for s in self.srcs]
        d = self.dst + ('.' + ''.join(COMP[c] for c in self.mask) if self.mask != [0, 1, 2, 3] else '')
        if self.cond:
            d += '(%s%s)' % (self.cond[0], '.' + self.cond[1] if self.cond[1] else '')
        if self.op == 'TEX':
            return '%-5s %s, %s, %s;' % (op or self.opname, d, srcs[0], self.texarg)
        return '%-5s %s;' % (op or self.opname, ', '.join([d] + srcs))


def parse(path):
    lines = open(path).read().split('\n')
    head, body, tail = [], [], []
    consts = {}       # c index -> ('lit', [4 floats]) | ('param', name)
    state = 0
    for l in lines:
        if state == 0:
            head.append(l)
            if l.startswith('OUTPUT'):
                state = 1
            m = re.match(r'^#var \S+ (\S+) :\s*:\s*c\[(\d+)\](?:,\s*(\d+))?\s*:\s*-?\d+\s*:\s*1', l)
            if m:
                name, ci, n = m.group(1), int(m.group(2)), int(m.group(3) or 1)
                base = re.match(r'^(\w+)\[(\d+)\]$', name)
                for j in range(n):
                    nm = '%s[%d]' % (base.group(1), int(base.group(2)) + j) if base and n > 1 else name
                    consts[ci + j] = ('param', nm)
            m = re.match(r'^#const c\[(\d+)\] = (.*)$', l)
            if m:
                vals = [float(x) for x in m.group(2).split()]
                consts[int(m.group(1))] = ('lit', (vals + [0.0] * 4)[:4])
        elif state == 1:
            if l.strip() == 'END':
                state = 2
                tail.append(l)
            elif l.startswith('OUTPUT'):
                head.append(l)
            elif l.strip():
                body.append(Ins(l))
        else:
            tail.append(l)
    return head, body, tail, consts


def foldable_const(consts, ci):
    kind = consts.get(ci)
    if not kind:
        return False
    if kind[0] == 'lit':
        return True
    return re.match(r'^(m|mr|mf|lights)\[\d+\]$', kind[1]) is not None


def const_ref(consts, ci):
    kind = consts[ci]
    if kind[0] == 'lit':
        return '#' + '~'.join('%.9g' % v for v in kind[1])
    m = re.match(r'^(m|mr|mf|lights)\[(\d+)\]$', kind[1])
    return {'m': 'm', 'mr': 'n', 'mf': 'f', 'lights': 'l'}[m.group(1)] + m.group(2)


OPCHAR = {'MOV': 'M', 'ADD': 'A', 'MUL': 'U', 'MAD': 'D', 'MIN': 'N', 'MAX': 'X', 'FLR': 'F', 'FRC': 'C', 'RCP': 'P',
          'RSQ': 'R', 'EX2': 'E', 'LG2': 'L', 'DP3': '3', 'DP4': '4', 'DP2': '2', 'NRM': 'Z', 'SEQ': '=', 'SNE': '!',
          'SLT': '<', 'SLE': '{', 'SGT': '>', 'SGE': '}'}
CHAROP = {v: k for k, v in OPCHAR.items()}


def short_float(v):
    for p in range(1, 10):
        t = '%.*g' % (p, v)
        if f32(float(t)) == f32(v):
            break
    if t.startswith('0.'):
        t = t[1:]
    elif t.startswith('-0.'):
        t = '-' + t[2:]
    return t


def short_swz(sw):
    while len(sw) > 1 and sw[-1] == sw[-2]:
        sw = sw[:-1]
    return '' if sw == 'xyzw' else '.' + sw


def compact(text):
    """the fold program as it travels: literal vectors once (Q(..), then q<i>), swizzles shortened (the last letter
    repeats; none is xyzw), captures K<j>=t<a>"""
    lits = []
    out = []
    for opx in text.split(';'):
        m = re.match(r'^(\w+)\((.*)\)$', opx)
        head, args = m.group(1), m.group(2)
        if head == 'CAP':
            k, reg = args.split('=')
            out.append('K%s=%s' % (k[1:], reg))
            continue
        dst, srcs = args.split('=')
        parts = []
        for src in srcs.split('&'):
            mm = re.match(r'^(-?a?)(#[^.]*(?:\.[0-9][^.]*)*|[a-z]\d+)\.([xyzw]{4})$', src)
            pre, ref, sw = mm.group(1), mm.group(2), mm.group(3)
            if ref.startswith('#'):
                vals = tuple(float(x) for x in ref[1:].split('~'))
                if vals not in lits:
                    lits.append(vals)
                ref = 'q%d' % lits.index(vals)
            parts.append(pre + ref + short_swz(sw))
        out.append('%s%s%s(%s=%s)' % (OPCHAR[head[:3]], head[3].lower(), 's' if head[4:] == 'S' else '', dst[1:], '&'.join(parts)))
    defs = ['Q(%s)' % '~'.join(short_float(v) for v in vals) for vals in lits]
    return '/'.join(defs + out)


def fold(head, body, tail, consts):
    """the folded assembly text and its fold program, or None when nothing folds"""
    const = {}          # (reg, comp) -> bool
    version = {}        # reg -> write count
    isconst = []
    for ins in body:
        ok = ins.op in FOLDABLE and not ins.cc and ins.cond is None and ins.dst is not None and \
            (ins.dst_temp() or ins.dst == 'oCol')
        if ok:
            for k, s in enumerate(ins.srcs):
                if s.cidx is not None:
                    ok &= foldable_const(consts, s.cidx)
                elif s.temp():
                    ok &= all(const.get((s.reg, c), False) for c in ins.reads(k))
                else:
                    ok = False
        isconst.append(ok)
        if ins.dst is not None and ins.dst_temp():
            for c in ins.mask:
                const[(ins.dst, c)] = ok
            version[ins.dst] = version.get(ins.dst, 0) + 1
    if not any(isconst):
        return None
    # second pass: rebuild, replacing constant reads
    const = {}
    version = {}
    phys = {}           # (reg, comp) -> True when the register physically holds its value now
    maxc = max(consts) if consts else -1
    nextc = maxc + 1
    caps = {}           # (reg, version) -> (c index, k number)
    prog = []           # fold program ops (text)
    out = []
    temps = {}

    def tslot(reg):
        if reg not in temps:
            temps[reg] = len(temps)
        return 't%d' % temps[reg]

    def fold_src(s):
        if s.cidx is not None:
            return (s.neg and '-' or '') + (s.abs and 'a' or '') + const_ref(consts, s.cidx) + '.' + ''.join(COMP[i] for i in swz(s.swz))
        return (s.neg and '-' or '') + (s.abs and 'a' or '') + tslot(s.reg) + '.' + ''.join(COMP[i] for i in swz(s.swz))

    def capture(reg):
        nonlocal nextc
        key = (reg, version.get(reg, 0))
        if key not in caps:
            caps[key] = (nextc, len(caps))
            prog.append('CAP(k%d=%s)' % (len(caps) - 1, tslot(reg)))
            nextc += 1
        return caps[key][0]

    for ins, ok in zip(body, isconst):
        if ok and ins.dst_temp():
            prec = ins.prec or 'R'
            prog.append('%s%s%s(%s.%s=%s)' % (ins.op, prec, 'S' if ins.sat else '', tslot(ins.dst),
                                             ''.join(COMP[c] for c in ins.mask), '&'.join(fold_src(s) for s in ins.srcs)))
            for c in ins.mask:
                const[(ins.dst, c)] = True
                phys[(ins.dst, c)] = False
            version[ins.dst] = version.get(ins.dst, 0) + 1
            continue
        if ok and ins.dst == 'oCol':
            # an output computed from constants: the value is captured, the instruction a move from it
            scratch = '__o%d' % len(out)
            prec = ins.prec or 'R'
            prog.append('%s%s%s(%s.%s=%s)' % (ins.op, prec, 'S' if ins.sat else '', tslot(scratch),
                                             ''.join(COMP[c] for c in ins.mask), '&'.join(fold_src(s) for s in ins.srcs)))
            ci = capture(scratch)
            out.append('%-5s %s;' % ('MOV' + (ins.prec or 'R'),
                                     ', '.join([ins.dst + ('.' + ''.join(COMP[c] for c in ins.mask) if ins.mask != [0, 1, 2, 3] else ''),
                                                'c[%d]' % ci])))
            continue
        # a remaining instruction: its constant register reads become constants (one inline constant at most)
        existing = {s.cidx for s in ins.srcs if s.cidx is not None}
        srcs = []
        pre = []
        for k, s in enumerate(ins.srcs):
            if not s.temp():
                srcs.append(s.render())
                continue
            rd = ins.reads(k)
            cr = [c for c in rd if const.get((s.reg, c), False) and not phys.get((s.reg, c), False)]
            if not cr:
                srcs.append(s.render())
                continue
            full = len(cr) == len(rd) and all(const.get((s.reg, c), False) for c in rd)
            if full and len(existing) == 0 and ins.op != 'TEX':
                ci = capture(s.reg)
                existing.add(ci)
                srcs.append(s.render(reg='c[%d]' % ci))
                continue
            # load it: the constant components this read needs, into the register itself (same value)
            ci = capture(s.reg)
            want = sorted({c for c in range(4) if const.get((s.reg, c), False) and not phys.get((s.reg, c), False)} & set(rd) | set(cr))
            pre.append('%-5s %s.%s, c[%d];' % ('MOV' + ('H' if s.reg.startswith('H') else 'R'), s.reg,
                                               ''.join(COMP[c] for c in want), ci))
            for c in want:
                phys[(s.reg, c)] = True
            srcs.append(s.render())
        if ins.cond is not None and ins.dst_temp():
            # a conditional write keeps the old value where its condition fails: the register must hold it
            keep = [c for c in ins.mask if const.get((ins.dst, c), False) and not phys.get((ins.dst, c), False)]
            if keep:
                ci = capture(ins.dst)
                pre.append('%-5s %s.%s, c[%d];' % ('MOV' + ('H' if ins.dst.startswith('H') else 'R'), ins.dst,
                                                   ''.join(COMP[c] for c in keep), ci))
                for c in keep:
                    phys[(ins.dst, c)] = True
        out.extend(pre)
        out.append(ins.render(srcs))
        if ins.dst is not None and ins.dst_temp():
            for c in ins.mask:
                const[(ins.dst, c)] = False
                phys[(ins.dst, c)] = True
            version[ins.dst] = version.get(ins.dst, 0) + 1
    if not caps or len(caps) > 32 or len(temps) > 48:
        return None
    text = ';'.join(prog)
    decl = []
    for (reg, ver), (ci, kn) in sorted(caps.items(), key=lambda x: x[1][1]):
        name = 'k%d' % kn + ('!' + compact(text) if kn == 0 else '')
        decl.append('#var float4 %s :  : c[%d] : -1 : 1' % (name, ci))
    h = []
    for l in head:
        h.append(l)
        if l.startswith('#var float4 outColor') or (l.startswith('#var') and 'outColor' in l):
            h.extend(decl)
    if not any(x in h for x in decl):
        # place the declarations before the first #const or PARAM line
        at = next(i for i, l in enumerate(h) if l.startswith('#const') or l.startswith('PARAM'))
        h[at:at] = decl
    return '\n'.join(h + out + tail), compact(text), len(out)


# ---- an emulator for checking: fp32 throughout, the same for both programs ----
def f32(x):
    try:
        return struct.unpack('f', struct.pack('f', x))[0]
    except OverflowError:
        return math.copysign(float('inf'), x)


def apply_op(op, prec, sat, vals, mask):
    """vals: list of source vectors (already swizzled, negated, abs'd); result vector (4)"""
    a = vals[0] if vals else None
    r = [0.0] * 4
    if op == 'MOV':
        r = list(a)
    elif op == 'ADD':
        r = [a[i] + vals[1][i] for i in range(4)]
    elif op == 'MUL':
        r = [a[i] * vals[1][i] for i in range(4)]
    elif op == 'MAD':
        r = [a[i] * vals[1][i] + vals[2][i] for i in range(4)]
    elif op == 'MIN':
        r = [min(a[i], vals[1][i]) for i in range(4)]
    elif op == 'MAX':
        r = [max(a[i], vals[1][i]) for i in range(4)]
    elif op == 'FLR':
        r = [math.floor(v) if math.isfinite(v) else v for v in a]
    elif op == 'FRC':
        r = [v - math.floor(v) if math.isfinite(v) else 0.0 for v in a]
    elif op == 'RCP':
        r = [1.0 / a[0] if a[0] != 0 else math.copysign(float('inf'), a[0])] * 4
    elif op == 'RSQ':
        r = [1.0 / math.sqrt(abs(a[0])) if a[0] != 0 else float('inf')] * 4
    elif op == 'EX2':
        r = [2.0 ** a[0] if a[0] < 128 else float('inf')] * 4
    elif op == 'LG2':
        r = [math.log2(abs(a[0])) if a[0] != 0 else float('-inf')] * 4
    elif op == 'DP3':
        r = [a[0] * vals[1][0] + a[1] * vals[1][1] + a[2] * vals[1][2]] * 4
    elif op == 'DP4':
        r = [sum(a[i] * vals[1][i] for i in range(4))] * 4
    elif op == 'DP2':
        r = [a[0] * vals[1][0] + a[1] * vals[1][1]] * 4
    elif op == 'NRM':
        n = math.sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2])
        r = [a[0] / n, a[1] / n, a[2] / n, 0.0] if n else [float('nan')] * 3 + [0.0]
    elif op in ('SEQ', 'SNE', 'SLT', 'SLE', 'SGT', 'SGE'):
        f = {'SEQ': lambda x, y: x == y, 'SNE': lambda x, y: x != y, 'SLT': lambda x, y: x < y,
             'SLE': lambda x, y: x <= y, 'SGT': lambda x, y: x > y, 'SGE': lambda x, y: x >= y}[op]
        r = [1.0 if f(a[i], vals[1][i]) else 0.0 for i in range(4)]
    if prec == 'X':
        r = [min(max(v, -2.0), 2047.0 / 1024.0) if not math.isnan(v) else v for v in r]
    if sat:
        r = [min(max(v, 0.0), 1.0) if not math.isnan(v) else 0.0 for v in r]
    return [f32(v) for v in r]


def run(body_lines, consts_vals, inputs, tex):
    """emulate assembly lines; consts_vals: c index -> vec4; inputs: name -> vec4; tex(unit, coord) -> vec4"""
    regs = {}
    cc = [0.0] * 4
    out = [0.0] * 4
    killed = False

    def get(s):
        if s.cidx is not None:
            v = consts_vals.get(s.cidx, [0.0] * 4)
        elif s.temp():
            v = regs.get(s.reg, [0.0] * 4)
        else:
            v = inputs[s.reg]
        v = [v[i] for i in swz(s.swz)]
        if s.abs:
            v = [abs(x) for x in v]
        if s.neg:
            v = [-x for x in v]
        return v

    def cond_true(cond, sw, comp):
        v = cc[swz(sw)[comp]]
        return {'EQ': v == 0, 'NE': v != 0, 'LT': v < 0, 'GT': v > 0, 'LE': v <= 0, 'GE': v >= 0, 'TR': True,
                'FL': False}[cond]

    for line in body_lines:
        ins = Ins(line)
        if ins.op == 'KIL':
            m = re.match(r'^(\w\w)(?:\.([xyzw]+))?$', ins.cond)
            if any(cond_true(m.group(1), m.group(2) or '', c) for c in range(4)):
                killed = True
            continue
        if ins.op == 'TEX':
            unit = int(re.search(r'texture\[(\d+)\]', ins.texarg).group(1))
            coord = get(ins.srcs[0])
            res = tex(unit, coord[:2] if ins.texarg.strip().endswith('2D') else coord[:3])
            if ins.prec == 'H':
                res = [f32(x) for x in res]
        else:
            res = apply_op(ins.op, ins.prec, ins.sat, [get(s) for s in ins.srcs], ins.mask)
        dst = ins.dst
        for c in ins.mask:
            if ins.cond and not cond_true(ins.cond[0], ins.cond[1], c):
                continue
            if dst in ('HC', 'RC'):
                cc[c] = res[c]
                continue
            if dst == 'oCol':
                out[c] = res[c]
            else:
                regs.setdefault(dst, [0.0] * 4)[c] = res[c]
            if ins.cc:
                cc[c] = res[c]
    return killed, out


def fold_program_eval(text, cvals):
    """the host's evaluation of a (compact) fold program: k index -> vec4 (cvals: 'm3'/'n3'/'f3'/'l3' -> vec4)"""
    t = {}
    ks = {}
    lits = []
    for opx in text.split('/'):
        if opx.startswith('K'):
            k, reg = opx[1:].split('=')
            ks[int(k)] = list(t.get(reg, [0.0] * 4))
            continue
        m = re.match(r'^(.[a-z]*)\((.*)\)$', opx)
        head, args = m.group(1), m.group(2)
        if head == 'Q':
            lits.append([f32(float(x)) for x in args.split('~')])
            continue
        op, prec, sat = CHAROP[head[0]], head[1].upper(), head[2:] == 's'
        dst, srcs = args.split('=', 1)
        dreg, dmask = dst.split('.')
        dreg = 't' + dreg
        vals = []
        for src in srcs.split('&'):
            mm = re.match(r'^(-?)(a?)([a-z])(\d+)(?:\.([xyzw]{1,4}))?$', src)
            neg, ab, kind, idx, sw = mm.group(1) == '-', mm.group(2) == 'a', mm.group(3), mm.group(4), mm.group(5) or 'xyzw'
            if kind == 'q':
                v = lits[int(idx)]
            elif kind == 't':
                v = t.get('t' + idx, [0.0] * 4)
            else:
                v = cvals[kind + idx]
            sw = sw + sw[-1] * (4 - len(sw))
            v = [v[COMP.index(ch)] for ch in sw]
            if ab:
                v = [abs(x) for x in v]
            if neg:
                v = [-x for x in v]
            vals.append(v)
        mask = [COMP.index(ch) for ch in dmask]
        res = apply_op(op, prec, sat, vals, mask)
        reg = t.setdefault(dreg, [0.0] * 4)
        for c in mask:
            reg[c] = res[c]
    return ks


def check(orig_body, folded_text, prog, consts, n, rng):
    """compare the original and folded programs on n random inputs: '' when equal, else a description"""
    new_lines = folded_text.split('\n')
    start = next(i for i, l in enumerate(new_lines) if l.startswith('OUTPUT')) + 1
    while new_lines[start].startswith('OUTPUT'):
        start += 1
    end = next(i for i, l in enumerate(new_lines) if l.strip() == 'END')
    new_body = [l for l in new_lines[start:end] if l.strip()]
    kmap = {}
    for l in new_lines:
        m = re.match(r'^#var float4 k(\d+)\S* :\s*:\s*c\[(\d+)\]', l)
        if m:
            kmap[int(m.group(1))] = int(m.group(2))
    for trial in range(n):
        cv = {}
        refs = {}
        for ci, kind in consts.items():
            if kind[0] == 'lit':
                cv[ci] = kind[1]
            else:
                pick = rng.random()
                if pick < 0.3:
                    v = [rng.choice([0.0, 1.0, 0.5, 128 / 255.0, 255 / 255.0]) for _ in range(4)]
                else:
                    v = [f32(rng.uniform(-1.5, 2.0)) for _ in range(4)]
                cv[ci] = v
                m = re.match(r'^(m|mr|mf|lights)\[(\d+)\]$', kind[1])
                if m:
                    refs[{'m': 'm', 'mr': 'n', 'mf': 'f', 'lights': 'l'}[m.group(1)] + m.group(2)] = v
        cv2 = dict(cv)
        if prog:
            for k, v in fold_program_eval(prog, refs).items():
                cv2[kmap[k]] = v
        inputs = {}
        for name in ('fragment.color.primary', 'fragment.color.secondary', 'fragment.position', 'fragment.fogcoord'):
            inputs[name] = [f32(rng.uniform(0.0, 1.0)) for _ in range(4)]
        for i in range(10):
            inputs['fragment.texcoord[%d]' % i] = [f32(rng.uniform(-1.0, 2.0)) for _ in range(4)]
        seed = rng.random()

        def tex(unit, coord, seed=seed):
            h = hash((unit, tuple(round(c, 4) for c in coord), seed))
            r2 = random.Random(h)
            return [f32(r2.random()) for _ in range(4)]
        a = run([i.line for i in orig_body], cv, inputs, tex)
        b = run(new_body, cv2, inputs, tex)
        if a[0] != b[0]:
            return 'kill differs (trial %d)' % trial
        if not a[0]:
            for x, y in zip(a[1], b[1]):
                if math.isnan(x) and math.isnan(y):
                    continue
                if not (abs(x - y) <= 1e-4 * max(1.0, abs(x)) or (math.isinf(x) and x == y)):
                    return 'colour differs (trial %d): %s vs %s' % (trial, a[1], b[1])
    return ''


def main():
    src, dst = sys.argv[1], sys.argv[2]
    nchk = 0
    only = None
    if '--check' in sys.argv:
        nchk = int(sys.argv[sys.argv.index('--check') + 1])
    if '--only' in sys.argv:
        only = set(sys.argv[sys.argv.index('--only') + 1].split(','))
    os.makedirs(dst, exist_ok=True)
    rng = random.Random(7)
    tot_before = tot_after = folded = failed = bad = 0
    report = []
    for f in sorted(os.listdir(src)):
        if not f.endswith('.fpo.dump'):
            continue
        name = f[:-len('.fpo.dump')]
        if only and name[1:] not in only:
            continue
        head, body, tail, consts = parse(os.path.join(src, f))
        before = len(body)
        tot_before += before
        try:
            r = fold(head, body, tail, consts)
        except Exception as e:  # a construct this tool does not know: left as it is
            r = None
            report.append('%s: not folded (%s)' % (name, e))
        after = before
        if r:
            text, prog, after = r
            if after >= before:
                r = None
                after = before
        if r and nchk:
            why = check(body, text, prog, consts, nchk, rng)
            if why:
                report.append('%s: CHECK FAILED, left unfolded: %s' % (name, why))
                bad += 1
                r = None
                after = before
        if r:
            open(os.path.join(dst, name + '.asm'), 'w').write(text + '\n')
            folded += 1
        tot_after += after
        report.append('%s %d -> %d' % (name, before, after))
    open(os.path.join(dst, 'fold_report.txt'), 'w').write('\n'.join(report) + '\n')
    print('programs folded %d, check failures %d; instructions %d -> %d (%.1f%% fewer)' %
          (folded, bad, tot_before, tot_after, 100.0 * (tot_before - tot_after) / max(tot_before, 1)))


if __name__ == '__main__':
    main()
