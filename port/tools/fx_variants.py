#!/usr/bin/env python3
"""fx_variants.py <host dir>: the full-screen effect materials' pixel stages, one program per case.

Nebula's image_effect, gaussian_blur and frame_depth choose what they do from their constants, in the pixel stage. The
RSX has no branches there: a program computes every case for every pixel (image_effect: all six modes and five reads;
gaussian_blur: its loop unrolled to 16 pairs of reads with an exp() each), 5.8 ms a full-screen pass at 1080p. Here each
case is a program of its own, chosen on the PPU from the same constants (render_rsx.c fx_variant), with the blur's
weights and offsets computed there once a draw (rows m[2...]). The arithmetic of each case is the material's own.
Writes host/shaders/fx/*.fcg, compiles them with cgcomp and writes host/fx_shaders.h."""
import pathlib, subprocess, sys
host = pathlib.Path(sys.argv[1])
out = host / 'shaders' / 'fx'
out.mkdir(parents=True, exist_ok=True)
HEAD = '''/* %s (tools/fx_variants.py): one case of %s.hlsl's pixel stage. */
struct NativeVaryings {
    float4 color : COLOR0;
    float4 uv0 : TEXCOORD0;
};
uniform float4 m[%d];
uniform float4 sheet;
void main(NativeVaryings i, uniform sampler2D tex0 : TEXUNIT0, out float4 outColor : COLOR) {
%s}
'''
progs = []  # (shader number, variant, name, body, rows)
T = '    const float4 t = tex2D(tex0, i.uv0.xy);\n'
image = {
    0: T + '    outColor = saturate(t * m[0]);\n',
    1: T + '    const float on = round(t.r * 255.0) > round(m[0].r * 255.0) ? 1.0 : 0.0;\n    outColor = float4(on, on, on, 1.0);\n',
    4: T + '    outColor = float4(t.a, t.a, t.a, t.a);\n',
    5: T + '    outColor = float4(m[1].rgb, saturate(m[1].a * t.a));\n',
    6: T + '    const float y = saturate(dot(t.rgb, float3(66.0, 129.0, 25.0) / 256.0) + 16.0 / 255.0);\n    outColor = float4(y, y, y, 1.0);\n',
    7: '''    const float2 texel = 1.0 / sheet.xy;
    const float2 uv = i.uv0.xy;
    const float4 box = (tex2D(tex0, uv + float2(-texel.x, -texel.y)) + tex2D(tex0, uv + float2(texel.x, -texel.y)) +
                        tex2D(tex0, uv + float2(-texel.x, texel.y)) + tex2D(tex0, uv + float2(texel.x, texel.y))) * 0.25;
    outColor = saturate(box * m[0]);
''',
}
for v, body in image.items(): progs.append((34, v, 'image_effect_%d' % v, 'image_effect', body, 3))
DEPTH = '''    const float2 last = sheet.xy - 1;
    const float2 p = clamp(float2(floor(i.uv0.xy * sheet.xy - 0.5)), float2(0, 0), last);
    const float2 q = min(p + 1, last);
    const float4 texels = float4(tex2D(tex0, (float2(p) + 0.5) / sheet.xy).r, tex2D(tex0, (float2(q.x, p.y) + 0.5) / sheet.xy).r, tex2D(tex0, (float2(p.x, q.y) + 0.5) / sheet.xy).r,
                                 tex2D(tex0, (float2(q) + 0.5) / sheet.xy).r);
'''
depth = {
    0: DEPTH + '    const float depth = 1.0 - (texels.x + texels.y + texels.z + texels.w) * 0.25;\n    outColor = float4(depth, depth, depth, 1.0);\n',
    1: DEPTH + '    const float on = any(texels >= 1.0) ? 1.0 : 0.0;\n    outColor = float4(on, on, on, on);\n',
    2: DEPTH + '    const float on = all(texels >= 1.0) ? 1.0 : 0.0;\n    outColor = float4(on, on, on, on);\n',
}
for v, body in depth.items(): progs.append((41, v, 'frame_depth_%d' % v, 'frame_depth', body, 1))
# gaussian_blur: variant = pairs of reads (0-16) + 32 when it returns the blurred alpha in every channel.
# Rows from the PPU: m[1].x one over the weights' sum, m[1].y the alpha scale; m[2 + n] the n-th pair's offset (xy) and weight (z).
for alpha in (0, 1):
    for pairs in range(17):
        body = '    const float2 uv = i.uv0.xy;\n    float4 sum = tex2D(tex0, uv);\n'
        for n in range(pairs):
            body += '    sum += (tex2D(tex0, uv + m[%d].xy) + tex2D(tex0, uv - m[%d].xy)) * m[%d].z;\n' % (2 + n, 2 + n, 2 + n)
        body += '    sum *= m[1].x;\n'
        body += ('    const float a = saturate(sum.a * m[1].y);\n    outColor = float4(a, a, a, a);\n' if alpha else '    outColor = float4(sum.rgb, 1.0);\n')
        progs.append((35, pairs + 32 * alpha, 'gaussian_blur_%d%s' % (pairs, 'a' if alpha else ''), 'gaussian_blur', body, 18))
lines = ['/* The effect materials\' pixel stages by case (tools/fx_variants.py, build_ps3_host.sh). */', '#include <stdint.h>']
table = []
for shader, variant, name, src, body, rows in progs:
    f = out / (name + '.fcg')
    f.write_text(HEAD % (name, src, rows, body))
    fpo = out / (name + '.fpo')
    subprocess.run(['cgcomp', '-f', str(f), str(fpo)], check=True, stdout=subprocess.DEVNULL)
    b = fpo.read_bytes()
    lines.append('static const unsigned char smg_fx_%s[%d] __attribute__((aligned(64)))={%s};' % (name, len(b), ','.join(map(str, b))))
    table.append('    {%d, %d, smg_fx_%s, sizeof(smg_fx_%s)},' % (shader, variant, name, name))
lines.append('typedef struct FxFp { uint8_t shader, variant; const unsigned char* blob; uint32_t size; } FxFp;')
lines.append('static const FxFp kFxFp[] = {\n%s\n};' % '\n'.join(table))
(host / 'fx_shaders.h').write_text('\n'.join(lines) + '\n')
print(len(progs), 'effect programs')
