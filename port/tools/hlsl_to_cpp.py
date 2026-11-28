#!/usr/bin/env python3
"""Nebula's generated programs (runtime/src/render/programs/{v,p}*.hlsl) as C++ against host/shader_rt.h.

    hlsl_to_cpp.py <programs folder> <out.cpp> --vertex | --pixel

Vertex programs run on the CPU on every target (render_core.c); pixel programs here serve the software backend.
Each program keeps its own VertexIn / Varyings structs (exact types) inside a namespace; a wrapper copies between them
and the generic sh::In / sh::Out. Syntax that differs from C++: swizzles (read: sw_rgb(x); written: set_rgb(x, e)),
(Varyings)0, TEX(n).Sample(SAMP(n), uv), PROGRAM_RETURN, NATIVE_STAGE. Everything else is the same text.
"""
import os
import re
import sys

SW = re.compile(r'^[rgbaxyzw]{1,4}$')
IDX = {'r': 0, 'g': 1, 'b': 2, 'a': 3, 'x': 0, 'y': 1, 'z': 2, 'w': 3}
used_swizzles = set()


def operand_start(s, end):
    """Index where the operand ending at s[end-1] starts (identifier chains, calls, indexing, parentheses)."""
    i = end
    while True:
        if i > 0 and s[i - 1] in ')]':
            close, open_ = s[i - 1], '(' if s[i - 1] == ')' else '['
            depth = 0
            j = i - 1
            while j >= 0:
                if s[j] == close:
                    depth += 1
                elif s[j] == open_:
                    depth -= 1
                    if depth == 0:
                        break
                j -= 1
            i = j
            # a call or an index applies to what is before
            k = i
            while k > 0 and (s[k - 1].isalnum() or s[k - 1] == '_'):
                k -= 1
            if k < i:
                i = k
                if i > 0 and s[i - 1] == '.':  # a member chain: v.uv0 or f().x
                    i -= 1
                    continue
            elif open_ == '[':
                continue
            return i
        k = i
        while k > 0 and (s[k - 1].isalnum() or s[k - 1] == '_'):
            k -= 1
        if k == i:
            return i
        i = k
        if i > 0 and s[i - 1] == '.':
            i -= 1
            continue
        return i


def rewrite_swizzles(s):
    """expr.rgb -> sw_rgb(expr), innermost first."""
    pos = 0
    while True:
        m = re.compile(r'\.([A-Za-z_]\w*)').search(s, pos)
        if not m:
            return s
        name = m.group(1)
        before = s[m.start() - 1] if m.start() > 0 else ' '
        if not SW.match(name) or not (before.isalnum() or before in '_)]'):
            pos = m.end()
            continue
        # a number like 1.0 has digits before the dot: skip it
        k = m.start() - 1
        while k >= 0 and (s[k].isalnum() or s[k] == '_'):
            k -= 1
        token = s[k + 1:m.start()]
        if token and token[0].isdigit():
            pos = m.end()
            continue
        start = operand_start(s, m.start())
        used_swizzles.add(name)
        s = s[:start] + 'sw_%s(%s)' % (name, s[start:m.start()]) + s[m.end():]
        pos = 0


def rewrite_statement_lhs(line):
    """`x.rgb = e;` / `x.a += e;` -> set_rgb(x, e); (the left side of an assignment that writes a swizzle)."""
    m = re.match(r'^(\s*)([A-Za-z_][\w\.\[\]]*?)\.([rgbaxyzw]{1,4})\s*([+\-*/]?=)(?!=)\s*(.*);\s*$', line)
    if not m:
        return line
    indent, target, sw, op, expr = m.groups()
    used_swizzles.add(sw)
    if op != '=':
        expr = 'sw_%s(%s) %s (%s)' % (sw, target, op[0], expr)
    return '%sset_%s(%s, %s);' % (indent, sw, target, expr)


def translate_body(body):
    out = []
    for line in body.split('\n'):
        line = rewrite_statement_lhs(line)
        if line.lstrip().startswith('set_'):
            head, rest = line.split('(', 1)
            target, expr = rest.split(',', 1)
            line = head + '(' + target + ',' + rewrite_swizzles(expr)
        else:
            line = rewrite_swizzles(line)
        out.append(line)
    return '\n'.join(out)


def parse(text):
    text = '\n'.join(l for l in text.split('\n') if not l.startswith('#include') and not l.startswith('#define NEBULA_MOTION'))
    m = re.search(r'float4 m\[(\d+)\]', text)
    count = int(m.group(1)) if m else 0
    structs = dict(re.findall(r'struct (\w+) \{(.*?)\};', text, re.S))
    func = re.search(r'(Varyings program_vs\(VertexIn v, uint instance : SV_InstanceID\)|NativeOut program_ps\(Varyings i\))\s*\{(.*)\}\s*$', text, re.S)
    return count, structs, func.group(1), func.group(2)


def fields(decl):
    decl = re.sub(r'\b(PER_SAMPLE|nointerpolation)\s+', '', decl).replace('VARYINGS_MOTION', '')
    return re.findall(r'(float\d?|uint)\s+(\w+)\s*:\s*\w+', decl)


def struct_cpp(name, flds):
    return 'struct %s {\n%s\n};' % (name, '\n'.join('    %s %s;' % (t, n) for t, n in flds))


def out_slot(n):
    if n in ('pos', 'color', 'color1', 'lit_eye', 'lit_nrm', 'lit_light'):
        return n
    m = re.match(r'uv(\d)$', n)
    return 'uv[%s]' % m.group(1) if m else None


def program_cpp(name, text):
    count, structs, sig, body = parse(text)
    vary = fields(structs['Varyings'])
    body = body.replace('(Varyings)0', 'Varyings{}')
    body = re.sub(r'TEX\((\d+)\)\.Sample\(SAMP\(\1\),\s*', r'gRows.sample(\1, ', body)
    body = re.sub(r'NATIVE_STAGE\([^\n]*\)\n', '\n', body)
    body = re.sub(r'PROGRAM_RETURN\((.*)\);', r'return \1;', body)
    body = re.sub(r'\bdiscard;', 'return discarded();', body)
    body = translate_body(body)
    lines = ['namespace %s {' % name, 'using namespace sh;', struct_cpp('Varyings', vary)]
    if sig.startswith('Varyings program_vs'):
        vin = fields(structs['VertexIn'])
        lines.append(struct_cpp('VertexIn', vin))
        lines.append('static Varyings body(const VertexIn& v, uint instance, const float4* m) {%s}' % body)
        load = []
        for t, n in vin:
            src = {'pos': 'in.pos', 'nrm': 'in.nrm', 'draw_matrix': 'in.draw_matrix', 'color0': 'in.color0', 'color1': 'in.color1'}.get(n)
            if src is None and re.match(r'uv\d$', n):
                src = 'in.uv[%s]' % n[2:]
            if src is None:
                raise ValueError('vertex input ' + n)
            load.append('    v.%s = %s;' % (n, src))
        store = ['    out.%s = to4(o.%s);' % (out_slot(n), n) if n != 'lit_light' else '    out.lit_light = (float)o.lit_light;' for t, n in vary if out_slot(n)]
        lines.append('static void run(const In& in, const float4* m, Out& out) {\n    VertexIn v;\n%s\n    const Varyings o = body(v, 0, m);\n%s\n}' % ('\n'.join(load), '\n'.join(store)))
    else:
        body = body.replace('g_enh = enh_begin(', 'EnhShade g_enh = enh_begin(')
        if 'g_enh' in body and 'EnhShade g_enh' not in body:
            body = '    EnhShade g_enh = enh_begin(float3(0.0f), float3(0.0f, 0.0f, 1.0f));' + body
        lines.append('static float4 body(Varyings i, const float4* m) {%s}' % body)
        load = ['    from4(i.%s, in.%s);' % (n, out_slot(n)) if n != 'lit_light' else '    i.lit_light = (uint)in.lit_light;' for t, n in vary if out_slot(n)]
        lines.append('static float4 run(const Out& in, const float4* m) {\n    Varyings i;\n%s\n    return body(i, m);\n}' % '\n'.join(load))
    lines.append('}  // namespace %s' % name)
    return '\n'.join(lines)


def swizzle_defs():
    out = []
    for sw in sorted(used_swizzles):
        n = len(sw)
        args = ', '.join('comp(v, %d)' % IDX[c] for c in sw)
        out.append('template <class V> inline auto sw_%s(const V& v) -> decltype(make(%s)) { return make(%s); }' % (sw, ', '.join(['0.0f'] * n), args))
        sets = ' '.join('v[%d] = part(e, %d);' % (IDX[c], k) for k, c in enumerate(sw))
        out.append('template <class V, class E> inline void set_%s(V& v, const E& e) { %s }' % (sw, sets))
    return '\n'.join(out)


def main():
    src, out_path = sys.argv[1], sys.argv[2]
    want = 'v' if '--vertex' in sys.argv else 'p' 
    parts, vtab, ptab, failed = [], [], [], []
    for f in sorted(os.listdir(src)):
        if not f.endswith('.hlsl') or f[0] != want:
            continue
        name = f[:-5]
        try:
            parts.append(program_cpp(name, open(os.path.join(src, f)).read()))
        except (ValueError, KeyError, AttributeError) as e:
            failed.append('%s: %s' % (name, e))
            continue
        (vtab if f[0] == 'v' else ptab).append(name)
    head = ['// Generated by tools/hlsl_to_cpp.py from Nebula\'s runtime/src/render/programs. Do not edit.',
            '#include "shader_rt.h"', 'namespace sh {', swizzle_defs(), '}  // namespace sh']
    # Aliases from Nebula's table.tsv: ids whose program text deduplicated to another file run that file's code.
    aliases = []
    tpath = os.path.join(src, 'table.tsv')
    if os.path.exists(tpath):
        have = set(vtab) | set(ptab)
        for line in open(tpath):
            cols = line.rstrip('\n').split('\t')
            if len(cols) == 3 and cols[0] + cols[1] != cols[2] and cols[2] in have and cols[0] + cols[1] not in have:
                aliases.append((cols[0] + cols[1], cols[2]))
    alias_of = dict(aliases)
    vtab = vtab + [a for a, t in aliases if a[0] == 'v']
    ptab = ptab + [a for a, t in aliases if a[0] == 'p']
    table = []
    for kind, names, typ in ((('vertex', vtab, 'VertexProgram'),) if want == 'v' else (('pixel', ptab, 'PixelProgram'),)):
        table.append('static const struct { uint64_t id; sh::%s run; } k_%s[] = {\n%s\n};' % (
            typ, kind, ',\n'.join('    {0x%sull, %s::run}' % (n[1:], alias_of.get(n, n)) for n in sorted(names, key=lambda n: int(n[1:], 16))) or '    {0, 0}'))
        table.append('''extern "C" sh::%s shader_%s_program(uint64_t id) {
    size_t lo = 0, hi = sizeof(k_%s) / sizeof(k_%s[0]);
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (k_%s[mid].id < id) lo = mid + 1; else hi = mid; }
    return lo < sizeof(k_%s) / sizeof(k_%s[0]) && k_%s[lo].id == id ? k_%s[lo].run : 0;
}''' % (typ, kind, kind, kind, kind, kind, kind, kind, kind))
    open(out_path, 'w').write('\n'.join(head + parts + table) + '\n')
    print('vertex', len(vtab), 'pixel', len(ptab), 'failed', len(failed))
    for f in failed[:10]:
        print('  ', f)


if __name__ == '__main__':
    main()
