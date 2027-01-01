#!/usr/bin/env python3
"""Nebula's written materials (runtime/src/render/materials/*.hlsl) for the PS3: their vertex stage (material_vertex) as
C++ the CPU runs for each vertex, their pixel stage (material_color) as Cg for the RSX.

    written_materials.py <materials folder> <out dir: host/>

Writes host/written_vs.cpp (the vertex stages and written_vertex(), compiled with shader_rt.h) and
host/shaders/written/<name>.fcg (one pixel program each), host/shaders/written/list.tsv (name, shader number, rows,
coordinates, uses color1). A material this cannot translate is listed in written/skipped.txt with the reason, and
keeps the host's fallback (the colour times the first texture).

The materials' constants (struct MaterialConstants) are float4 rows: material.X becomes the row it starts at, in C++
m[row] and in Cg the uniform m[row] the backend fills from the draw's pixel rows (the game sends the whole block there).
Varyings: color COLOR0, color1 COLOR1, uv[k] TEXCOORDk (four components each, as render_core's RVarying has them).
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hlsl_to_cpp  # noqa: E402  (translate_body, swizzle_defs)

# NEBULA_SHADER_* numbers (nebula_game_api.h) by file name.
SHADERS = {
    'whirlpool': 1, 'ocean_bowl': 2, 'screen_blur': 3, 'flat_color': 4, 'clip_fill': 5, 'big_bubble': 6,
    'whirlpool_accelerator': 7, 'spin_driver_path': 8, 'spider_thread': 9, 'tex_modulate': 10, 'water_plant': 11,
    'ocean_ring_pipe_inside': 12, 'ocean_sphere': 13, 'ocean_sphere_env': 14, 'ocean_ring': 15, 'ocean_ring_bloom': 16,
    'water_road': 17, 'ocean_ring_pipe_outside': 18, 'color_tex_alpha': 19, 'vertex_color': 20, 'dd_texture': 21,
    'dd_texture_color': 22, 'tex_vertex_alpha': 23, 'tex_alpha_lerp': 24, 'trample_star': 25, 'tex_const_alpha': 26,
    'font_text': 27, 'j2d_picture': 28, 'fur': 29, 'particle': 30, 'ocean_bowl_bloom': 31, 'mii_face': 32,
    'mii_texture': 33, 'image_effect': 34, 'gaussian_blur': 35, 'dof_final': 36, 'normal_map': 37, 'movie': 38,
    'water_camera': 39, 'frame_ripple': 40, 'frame_depth': 41,
}
# The backend has its own for these (font, particles), or they are not drawn as written materials here.
OWN = {'font_text', 'particle', 'particle_instances', 'glyph_instances', 'flat_color'}


def function_body(text, signature):
    at = text.find(signature)
    if at < 0:
        return None
    start = text.index('{', at)
    depth = 0
    for k in range(start, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return text[start + 1:k]
    raise ValueError('unbalanced ' + signature)


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def constants(text):
    m = re.search(r'struct MaterialConstants\s*\{(.*?)\};', text, re.S)
    if not m:
        return {}, 0
    rows, at = {}, 0
    for decl in m.group(1).split(';'):
        decl = decl.strip()
        if not decl:
            continue
        d = re.match(r'float4\s+(\w+)(?:\[(\d+)\])?$', decl)
        if not d:
            raise ValueError('constant ' + decl)
        rows[d.group(1)] = at
        at += int(d.group(2) or 1)
    return rows, at


def material_refs(body, rows, fmt):
    """material.X[e] -> fmt(row + (e)); material.X -> fmt(row)."""
    def arr(m):
        return fmt('%d + (%s)' % (rows[m.group(1)], m.group(2)))
    body = re.sub(r'material\.(\w+)\[([^\]]+)\]', arr, body)
    return re.sub(r'material\.(\w+)', lambda m: fmt(str(rows[m.group(1)])), body)


def unsigned_literals(body):
    return re.sub(r'\b(\d+)u\b', r'\1', body)


CG_HELPERS = '''
float level_line(float value, float level) {
    return saturate((0.5 - abs(value - level)) / max(abs(ddx(value)) + abs(ddy(value)), 0.001) + 0.5);
}
float3 native_fog(float3 c, float4 pos, float4 fog, float4 fog_color) { return c; } /* fog: not yet on the RSX */
'''


def pixel_cg(name, text, rows, nrows, coords):
    body = function_body(text, 'float4 material_color(NativeVaryings i)')
    if body is None:
        raise ValueError('no material_color')
    for bad in ('switch', 'SampleCmp'):
        if bad in body:
            raise ValueError('pixel stage uses ' + bad)
    # A texture's size (GetDimensions): the backend's `sheet` constant, map 0's width and height (load_program_blob).
    for m in re.finditer(r'TEX\((\d+)\)\.GetDimensions', body):
        if m.group(1) != '0':
            raise ValueError('pixel stage asks the size of map ' + m.group(1))
    body = re.sub(r'TEX\(0\)\.GetDimensions\((\w+),\s*(\w+)\);', r'\1 = sheet.x; \2 = sheet.y;', body)
    # A texel loaded (Load): sampled at its centre, the same value with point or bilinear filtering.
    def load(m):
        start = m.end()
        depth, k = 1, start
        while depth:
            depth += {'(': 1, ')': -1}.get(body[k], 0)
            k += 1
        args = body[start:k - 1].rsplit(',', 1)[0]
        return 'tex2D_n(%s, (float2(%s) + 0.5) / sheet.xy' % (m.group(1), args), k
    out, at = '', 0
    for m in list(re.finditer(r'TEX\((\d+)\)\.Load\(int3\(', body)):
        if m.start() < at:
            continue
        rep, end = load(m)
        out += body[at:m.start()] + rep
        at = end  # the Load's own closing parenthesis stays
    body = out + body[at:]
    body = re.sub(r'\bint2\b', 'float2', body)
    body = re.sub(r'\bint3\b', 'float3', body)
    # A loop to a bound known only when drawing: fp40 wants a fixed count, so the most it can be and a break.
    body = re.sub(r'for \(int (\w+) = (\d+); \1 <= (\w+); \1 \+= (\d+)\) \{',
                  r'for (int \1 = \2; \1 <= 31; \1 += \4) { if (\1 > \3) break;', body)
    # Bit tests on a whole number (j2d_picture's alpha mask): fp40 has no integer bit operations.
    body = re.sub(r'\(\((\w+) >> (\w+)\) & 1u\) != 0u', r'(fmod(floor(\1 / exp2(\2)), 2.0) >= 1.0)', body)
    body = re.sub(r'\((\w+) & 1u\) != 0u', r'(fmod(\1, 2.0) >= 1.0)', body)
    if re.search(r'[^&]&[^&]|>>|<<', body):
        raise ValueError('pixel stage uses bit operations')
    body = re.sub(r'\[(unroll|loop|branch|flatten)\]', '', body)
    # The screen copy read where the pixel is (WPOS), as the Honeyhive water's fix (shaders/water_back_screen.fcg): the
    # projected coordinate the game computes for it does not match the RSX's copy of the frame. `wscreen` (backend):
    # 1/width, 1/height of the surface, z 1 when on; the copy these sample stands the other way up from the frame (the
    # Loopdeeswoop water showed the ray upside down above itself unflipped), (debug menu "Water screen reads": 0 keeps the projection).
    body = re.sub(r'(\bscreen\s*=\s*)\(?(i\.uv\[(\d)\]\.z != 0\.0 \? i\.uv\[\3\]\.xy / i\.uv\[\3\]\.z : i\.uv\[\3\]\.xy)\)?',
                  r'\1(wscreen.z > 0.5 ? float2(i.pos.x * wscreen.x, 1.0 - i.pos.y * wscreen.y) : (\2))', body)
    body = re.sub(r'TEX\((\w+)\)\.Sample\(SAMP\(\1\),\s*', r'tex2D_n(\1, ', body)
    body = re.sub(r'TEX\((\w+)\)\.SampleLevel\(SAMP\(\1\),\s*([^,]+),\s*([^)]+)\)', r'tex2Dlod_n(\1, float4(\2, 0.0, \3))', body)
    body = material_refs(body, rows, lambda r: 'm[%s]' % r)
    body = re.sub(r'\bi\.uv\[(\d+)\]', r'i.uv\1', body)
    body = re.sub(r'\bi\.pos\b', 'i.wpos', body)
    body = unsigned_literals(body)
    body = re.sub(r'\buint\b', 'float', body)
    body = re.sub(r'\bint\(', 'floor(', body)
    samplers = sorted(set(int(n) for n in re.findall(r'tex2D(?:lod)?_n\((\d+)', body)))
    # A sampler chosen at run time (j2d_picture's TEX(s)): every one it may be, by comparisons.
    dynamic = re.findall(r'tex2D_n\(([a-zA-Z_]\w*),', body)
    if dynamic:
        samplers = [0, 1, 2, 3]
        body = re.sub(r'tex2D_n\(([a-zA-Z_]\w*), ([^;]+?)\);',
                      r'(\1 < 1.5 ? tex2D(tex1, \2) : \1 < 2.5 ? tex2D(tex2, \2) : tex2D(tex3, \2));', body)
    body = re.sub(r'tex2D_n\((\d+), ', r'tex2D(tex\1, ', body)
    body = re.sub(r'tex2Dlod_n\((\d+), ', r'tex2Dlod(tex\1, ', body)
    uses_color1 = 'i.color1' in body
    vary = ['    float4 color : COLOR0;']
    if uses_color1:
        vary.append('    float4 color1 : COLOR1;')
    for k in range(coords):
        vary.append('    float4 uv%d : TEXCOORD%d;' % (k, k))
    if 'i.wpos' in body:
        vary.append('    float4 wpos : WPOS;')
    uniforms = ''.join(', uniform sampler2D tex%d : TEXUNIT%d' % (s, s) for s in samplers)
    src = ['/* %s.hlsl\'s pixel stage (tools/written_materials.py). */' % name,
           'struct NativeVaryings {', '\n'.join(vary), '};',
           'uniform float4 m[%d];' % max(nrows, 1)]
    if 'sheet' in body:
        src.append('uniform float4 sheet;')
    if 'wscreen' in body:
        src.append('uniform float4 wscreen;')
    src.append(CG_HELPERS)
    src.append('float4 material_color(NativeVaryings i%s) {%s}' % (uniforms, body))
    call_args = ''.join(', tex%d' % s for s in samplers)
    src.append('void main(NativeVaryings i%s, out float4 outColor : COLOR) { outColor = material_color(i%s); }' % (uniforms, call_args))
    return '\n'.join(src) + '\n', uses_color1


def vertex_cpp(name, text, rows):
    body = function_body(text, 'void material_vertex(NativeVertex v, inout NativeVaryings o)')
    if body is None:
        raise ValueError('no material_vertex')
    for bad in ('channel_light', 'native_light', 'native_normal_row', 'native_position_row', 'rows[', 'g_light_base'):
        if bad in body:
            raise ValueError('vertex stage uses ' + bad)
    body = re.sub(r'\[(unroll|loop|branch|flatten)\]', '', body)
    body = material_refs(body, rows, lambda r: 'm[%s]' % r)
    body = unsigned_literals(body)
    body = hlsl_to_cpp.translate_body(body)
    return ('namespace w_%s {\nusing namespace sh;\nstatic void vtx(const NativeVertex& v, NativeVaryings& o, const float4* m) {%s}\n}'
            % (name, body))


# The vertex stage as an RSX vertex program (the same rc[] as the generated mesh programs and flat.vcg: rc[0-3] the
# projection, rc[4] the screen, rc[18-20] the place, rc[21-23] the normals' turn; the material's rows from rc[24]).
# Inputs as the RSX mesh path packs them (render_core gpu_fetch): POSITION, NORMAL, COLOR0, COLOR1, TEXCOORD0-2.
WRITTEN_VP_ROWS = 24


def fixed_rows(body):
    """cgcomp's relative addressing does not run on the RSX: every rc[] index must be known when compiling. A row picked
    by a local chosen as `cond ? a : b` (water_road's proj and env) becomes both reads and a choice between them."""
    choices = dict((m.group(2), (m.group(3), m.group(4), m.group(5)))
                   for m in re.finditer(r'const\s+(float|int|uint)\s+(\w+)\s*=\s*(\w+)\s*\?\s*(\d+)\s*:\s*(\d+)\s*;', body))

    def index_of(text, at):
        depth, k = 0, at
        while k < len(text):
            if text[k] == '[':
                depth += 1
            elif text[k] == ']':
                depth -= 1
                if depth == 0:
                    return k
            k += 1
        raise ValueError('unbalanced rc[')

    def resolve(text):
        out, k = '', 0
        while True:
            at = text.find('rc[', k)
            if at < 0:
                return out + text[k:]
            end = index_of(text, at + 2)
            expr = text[at + 3:end]
            names = [n for n in re.findall(r'[A-Za-z_]\w*', expr)]
            if not names:
                out += text[k:end + 1]
            else:
                name = names[0]
                if name not in choices:
                    raise ValueError('row index uses ' + name)
                cond, a, b = choices[name]
                ea = re.sub(r'\b%s\b' % name, a, expr)
                eb = re.sub(r'\b%s\b' % name, b, expr)
                out += text[k:at] + '(%s ? %s : %s)' % (cond, resolve('rc[' + ea + ']'), resolve('rc[' + eb + ']'))
            k = end + 1
    return resolve(body)


def vertex_cg(name, text, rows, nrows):
    body = function_body(text, 'void material_vertex(NativeVertex v, inout NativeVaryings o)')
    if body is None:
        raise ValueError('no material_vertex')
    for bad in ('channel_light', 'native_', 'rows[', 'g_light_base', 'pn_row', 'for', 'tangent', 'binormal'):
        if re.search(r'\b' + re.escape(bad), body):
            raise ValueError('vertex stage uses ' + bad)
    body = re.sub(r'\[(unroll|loop|branch|flatten)\]', '', body)
    for k in re.findall(r'\bv\.uv\[([^\]]+)\]', body):
        # Coordinates 0-2 are bound on every RSX route; a fourth only where the RSX reads the game's own vertices (the raw
        # ring route: render_rsx.c binds TEXCOORD3 there, and leaves a draw out rather than place it without). Beach
        # Bowl's sea (ocean_bowl) reads four: its 3,456 vertices a frame were shaded by the PPU until 2026-12-20.
        if not k.strip().isdigit() or int(k) > 3:
            raise ValueError('vertex stage reads coordinate ' + k)
    for k in re.findall(r'\bo\.uv\[([^\]]+)\]', body):
        if not k.strip().isdigit() or int(k) > 3:
            raise ValueError('vertex stage writes coordinate ' + k)
    body = re.sub(r'\bv\.uv\[(\d+)\]', r'v.uv\1', body)
    body = re.sub(r'\bo\.uv\[(\d+)\]', r'o.uv\1', body)
    body = material_refs(body, rows, lambda r: 'rc[%d + (%s)]' % (WRITTEN_VP_ROWS, r))
    body = unsigned_literals(body)
    body = re.sub(r'\buint\b', 'float', body)
    if re.search(r'[^&]&[^&]|>>|<<|%', body):
        raise ValueError('vertex stage uses integer operations')
    body = fixed_rows(body)
    src = ['/* %s.hlsl\'s vertex stage for the RSX (tools/written_materials.py). */' % name,
           'uniform float4 rc[468];',
           'struct NativeVertex { float3 pos; float3 eye; float3 nrm; float3 eye_nrm; float4 color0; float4 color1; float2 uv0; float2 uv1; float2 uv2; float2 uv3; };',
           'struct NativeVaryings { float4 color; float4 color1; float4 uv0; float4 uv1; float4 uv2; float4 uv3; };',
           'void material_vertex(NativeVertex v, inout NativeVaryings o) {%s}' % body,
           '''void main(float3 pos : POSITION, float3 nrm : NORMAL, float4 c0 : COLOR0, float4 c1 : COLOR1,
          float2 t0 : TEXCOORD0, float2 t1 : TEXCOORD1, float2 t2 : TEXCOORD2, float2 t3 : TEXCOORD3,
          out float4 oPosition : POSITION, out float4 oColor : COLOR0, out float4 oColor1 : COLOR1,
          out float4 oT0 : TEXCOORD0, out float4 oT1 : TEXCOORD1, out float4 oT2 : TEXCOORD2, out float4 oT3 : TEXCOORD3) {
    float4 p = float4(pos, 1.0);
    float4 eye = float4(dot(rc[18], p), dot(rc[19], p), dot(rc[20], p), 1.0);
    float4 clip = float4(dot(rc[0], eye), dot(rc[1], eye), dot(rc[2], eye), dot(rc[3], eye));
    oPosition = float4(rc[4].x * clip.x + rc[4].z * clip.w, rc[4].y * clip.y + rc[4].w * clip.w, clip.w - 2.0 * clip.z, clip.w);
    NativeVertex v;
    v.pos = pos; v.eye = eye.xyz; v.nrm = nrm;
    float3 en = float3(dot(rc[21].xyz, nrm), dot(rc[22].xyz, nrm), dot(rc[23].xyz, nrm));
    v.eye_nrm = dot(en, en) > 0.0 ? normalize(en) : en;
    v.color0 = c0; v.color1 = c1; v.uv0 = t0; v.uv1 = t1; v.uv2 = t2; v.uv3 = t3;
    NativeVaryings o;
    o.color = float4(0.0, 0.0, 0.0, 0.0); o.color1 = o.color; o.uv0 = o.color; o.uv1 = o.color; o.uv2 = o.color; o.uv3 = o.color;
    material_vertex(v, o);
    oColor = o.color; oColor1 = o.color1; oT0 = o.uv0; oT1 = o.uv1; oT2 = o.uv2; oT3 = o.uv3;
}''']
    return '\n'.join(src) + '\n'


def main():
    src, out = sys.argv[1], sys.argv[2]
    cgdir = os.path.join(out, 'shaders', 'written')
    os.makedirs(cgdir, exist_ok=True)
    listing, skipped, vparts, vtable = [], [], [], []
    for f in sorted(os.listdir(src)):
        if not f.endswith('.hlsl'):
            continue
        name = f[:-5]
        if name in OWN or name not in SHADERS:
            continue
        text = strip_comments(open(os.path.join(src, f)).read())
        m = re.search(r'#define NATIVE_COORDS (\d+)', text)
        coords = int(m.group(1)) if m else 1
        try:
            rows, nrows = constants(text)
            cg, color1 = pixel_cg(name, text, rows, nrows, coords)
        except (ValueError, KeyError) as e:
            skipped.append('%s pixel: %s' % (name, e))
            continue
        open(os.path.join(cgdir, name + '.fcg'), 'w').write(cg)
        has_vertex = 0
        vp = 0
        try:
            open(os.path.join(cgdir, name + '.vcg'), 'w').write(vertex_cg(name, text, rows, nrows))
            vp = 1
        except (ValueError, KeyError) as e:
            skipped.append('%s RSX vertex: %s' % (name, e))
            if os.path.exists(os.path.join(cgdir, name + '.vcg')):
                os.remove(os.path.join(cgdir, name + '.vcg'))
        try:
            vparts.append(vertex_cpp(name, text, rows))
            vtable.append('    {%d, %d, w_%s::vtx},' % (SHADERS[name], nrows, name))
            has_vertex = 1
        except (ValueError, KeyError) as e:
            skipped.append('%s vertex: %s' % (name, e))
        listing.append('%s\t%d\t%d\t%d\t%d\t%d\t%d' % (name, SHADERS[name], nrows, coords, 1 if color1 else 0, has_vertex, vp))
    open(os.path.join(cgdir, 'list.tsv'), 'w').write('\n'.join(listing) + '\n')
    open(os.path.join(cgdir, 'skipped.txt'), 'w').write('\n'.join(skipped) + '\n')
    head = ['// Generated by tools/written_materials.py from Nebula\'s written materials. Do not edit.',
            '#include "shader_rt.h"', '#include "written_vs.h"',
            'namespace sh {', hlsl_to_cpp.swizzle_defs(), '}  // namespace sh',
            'struct NativeVertex { sh::float3 pos, eye, nrm, eye_nrm, tangent, binormal; sh::float4 color0, color1; sh::float2 uv[8]; sh::uint pn_row; };',
            'struct NativeVaryings { sh::float4 pos, color, color1; sh::float4 uv[4]; };']
    tail = ['typedef void (*WrittenVertex)(const NativeVertex&, NativeVaryings&, const sh::float4*);',
            'static const struct { uint32_t shader, rows; WrittenVertex run; } kWritten[] = {', '\n'.join(vtable), '};',
            '''extern "C" int written_vertex(uint32_t shader, const WrittenIn* in, const float (*rows)[4], uint32_t row_count, WrittenOut* out) {
    for (const auto& w : kWritten) {
        if (w.shader != shader) continue;
        if (row_count < w.rows) return 0; /* fewer constants than the material reads: the fallback */
        NativeVertex v;
        for (int k = 0; k < 3; k++) v.pos[k] = in->pos[k], v.eye[k] = in->eye[k], v.nrm[k] = in->nrm[k], v.eye_nrm[k] = in->eye_nrm[k];
        for (int k = 0; k < 4; k++) v.color0[k] = in->color0[k], v.color1[k] = in->color1[k];
        for (int u = 0; u < 8; u++) v.uv[u] = sh::float2(in->uv[u][0], in->uv[u][1]);
        v.pn_row = 0;
        NativeVaryings o;
        w.run(v, o, (const sh::float4*)rows);
        for (int k = 0; k < 4; k++) {
            out->color[k] = o.color[k], out->color1[k] = o.color1[k];
            for (int u = 0; u < 4; u++) out->uv[u][k] = o.uv[u][k];
        }
        return 1;
    }
    return 0;
}''']
    # hlsl_to_cpp collects swizzles while translating: the definitions go after every body was seen.
    head[4] = hlsl_to_cpp.swizzle_defs()
    open(os.path.join(out, 'written_vs.cpp'), 'w').write('\n'.join(head + vparts + tail) + '\n')
    print('%d written materials (%d with a vertex stage), %d parts skipped' % (len(listing), len(vtable), len(skipped)))


if __name__ == '__main__':
    main()
