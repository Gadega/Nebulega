#!/usr/bin/env python3
"""fp_slim.py <in cg dir> <out cg dir>: the pixel programs with work the RSX did per pixel on constants alone moved to the
PPU (2026-12-21: at 1080p a fragment instruction is ~1 cycle a pixel; KoopaBattleVs1's near planets, 31 instructions,
cost 5 ms). Exact rewrites:
  floor(indN / 1.0)              -> indN                        (indN is already round()ed: a second FLR)
  x / m[k].zw                    -> x * mr[k].zw                (mr[k]: 1 / m[k] per component, by the host: two RCPs)
  (not by default: proj, tex2D(t, (q != 0 ? xy / q : xy)) -> tex2Dproj; cgcomp TXP reads differ on hardware: crystals
   turned bright, 2026-12-21; proj2, the same divide without condition codes, matches the old look)
  fog_amount(z, m[k].x, m[k].y)  -> saturate(z * mf[k].x + mf[k].y)
                                    (mf[k] = (1 / max(m[k].y - m[k].x, 1e-6), -m[k].x * that): ADD MAX RCP ADD MUL -> one MAD)
The host fills mr[] and mf[] (render_rsx.c load_program_blob, fp_cache.h): programs2.bin, used when present."""
import os, re, sys
src, dst = sys.argv[1], sys.argv[2]
only = set((os.environ.get('FP_SLIM') or 'floor,div,fog').split(','))  # a subset, to tell the rewrites apart
os.makedirs(dst, exist_ok=True)
counts = {'floor': 0, 'div': 0, 'fog': 0, 'proj': 0}
for name in sorted(os.listdir(src)):
    if not name.endswith('.fcg'):
        continue
    s = open(os.path.join(src, name)).read()
    if 'floor' in only: s, n = re.subn(r'floor\((ind\d) / 1\.0\)', r'\1', s); counts['floor'] += n
    if 'proj' in only: s, n = re.subn(r'tex2D\((tex\d), \((i\.uv\d)\.z != 0\.0 \? \2\.xy / \2\.z : \2\.xy\)( / float2\(1\.0, 1\.0\))?\)',
                   r'tex2Dproj(\1, float3(\2.xy, \2.z + (\2.z == 0.0 ? 1.0 : 0.0)))', s); counts['proj'] += n
    if 'proj2' in only: s, n = re.subn(r'\((i\.uv\d)\.z != 0\.0 \? \1\.xy / \1\.z : \1\.xy\)',
                   r'(\1.xy / (\1.z + (\1.z == 0.0 ? 1.0 : 0.0)))', s); counts['proj2'] = counts.get('proj2', 0) + n
    if 'div' in only: s, n = re.subn(r'/ m\[(\d+)\]\.zw', r'* mr[\1].zw', s); counts['div'] += n
    if 'fog' in only: s, n = re.subn(r'fog_amount\(i\.pos\.w, m\[(\d+)\]\.x, m\[\1\]\.y\)', r'saturate(i.pos.w * mf[\1].x + mf[\1].y)', s); counts['fog'] += n
    if 'mr[' in s or 'mf[' in s:
        m = re.search(r'uniform float4 m\[(\d+)\];', s)
        if not m:
            sys.exit('%s: no m[] declaration' % name)
        s = s.replace(m.group(0), m.group(0) + '\nuniform float4 mr[%s];\nuniform float4 mf[%s];' % (m.group(1), m.group(1)), 1)
    open(os.path.join(dst, name), 'w').write(s)
print(counts)
