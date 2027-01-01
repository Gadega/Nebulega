// The HLSL that Nebula's generated programs use, in C++ (tools/hlsl_to_cpp.py translates them against this): vector
// types and their arithmetic, the intrinsics, swizzles as functions (sw_rgb(x), set_rgb(x, v)), and program.hlsli's
// helpers over the draw's rows. The vertex programs run on the CPU on every target; the pixel programs here are for
// the software backend (the RSX runs their Cg form).
#pragma once
#include <math.h>
#include <stdint.h>

namespace sh {

typedef uint32_t uint;

struct float2 {
    float x, y;
    float2() : x(0), y(0) {}
    float2(float s) : x(s), y(s) {}
    float2(float a, float b) : x(a), y(b) {}
    float& operator[](int i) { return (&x)[i]; }
    float operator[](int i) const { return (&x)[i]; }
};
struct float3 {
    float x, y, z;
    float3() : x(0), y(0), z(0) {}
    float3(float s) : x(s), y(s), z(s) {}
    float3(float a, float b, float c) : x(a), y(b), z(c) {}
    float3(float2 a, float c) : x(a.x), y(a.y), z(c) {}
    float& operator[](int i) { return (&x)[i]; }
    float operator[](int i) const { return (&x)[i]; }
};
struct float4 {
    float x, y, z, w;
    float4() : x(0), y(0), z(0), w(0) {}
    float4(float s) : x(s), y(s), z(s), w(s) {}
    float4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
    float4(float3 a, float d) : x(a.x), y(a.y), z(a.z), w(d) {}
    float4(float2 a, float c, float d) : x(a.x), y(a.y), z(c), w(d) {}
    float4(float2 a, float2 b) : x(a.x), y(a.y), z(b.x), w(b.y) {}
    float4(float a, float b, float2 c) : x(a), y(b), z(c.x), w(c.y) {}
    float4(float a, float2 b, float c) : x(a), y(b.x), z(b.y), w(c) {}
    float& operator[](int i) { return (&x)[i]; }
    float operator[](int i) const { return (&x)[i]; }
};

template <class V> struct Dim;
template <> struct Dim<float2> { enum { n = 2 }; };
template <> struct Dim<float3> { enum { n = 3 }; };
template <> struct Dim<float4> { enum { n = 4 }; };

#define SH_BINOP(OP)                                                                                                 \
    template <class V, int N = Dim<V>::n> inline V operator OP(V a, const V& b) { for (int i = 0; i < N; i++) a[i] = a[i] OP b[i]; return a; } \
    template <class V, int N = Dim<V>::n> inline V operator OP(V a, float b) { for (int i = 0; i < N; i++) a[i] = a[i] OP b; return a; }     \
    template <class V, int N = Dim<V>::n> inline V operator OP(float a, V b) { for (int i = 0; i < N; i++) b[i] = a OP b[i]; return b; }
SH_BINOP(+)
SH_BINOP(-)
SH_BINOP(*)
SH_BINOP(/)
#undef SH_BINOP
template <class V, int N = Dim<V>::n> inline V operator-(V a) { for (int i = 0; i < N; i++) a[i] = -a[i]; return a; }
template <class V, int N = Dim<V>::n> inline V& operator+=(V& a, const V& b) { return a = a + b; }
template <class V, int N = Dim<V>::n> inline V& operator-=(V& a, const V& b) { return a = a - b; }
template <class V, int N = Dim<V>::n> inline V& operator*=(V& a, const V& b) { return a = a * b; }
template <class V, int N = Dim<V>::n> inline V& operator+=(V& a, float b) { return a = a + b; }
template <class V, int N = Dim<V>::n> inline V& operator*=(V& a, float b) { return a = a * b; }

// Intrinsics: scalars, then component-wise for vectors.
inline float saturate(float x) { return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float max(float a, float b) { return a > b ? a : b; }
inline float min(float a, float b) { return a < b ? a : b; }
inline float clamp(float x, float a, float b) { return min(max(x, a), b); }
inline float rsqrt(float x) { return 1.0f / sqrtf(x); }
inline float sqrt_(float x) { return sqrtf(x); }
inline float round(float x) { return roundf(x); }
inline float floor(float x) { return floorf(x); }
inline float exp2(float x) { return exp2f(x); }
inline float pow(float a, float b) { return powf(a, b); }
inline float abs(float x) { return fabsf(x); }
inline float frac(float x) { return x - floorf(x); }
#define SH_MAP1(F)                                                                                                   \
    template <class V, int N = Dim<V>::n> inline V F(V a) { for (int i = 0; i < N; i++) a[i] = F(a[i]); return a; }
SH_MAP1(saturate)
SH_MAP1(round)
SH_MAP1(floor)
SH_MAP1(exp2)
SH_MAP1(abs)
SH_MAP1(frac)
#undef SH_MAP1
template <class V, int N = Dim<V>::n> inline V lerp(V a, const V& b, const V& t) { for (int i = 0; i < N; i++) a[i] = lerp(a[i], b[i], t[i]); return a; }
template <class V, int N = Dim<V>::n> inline V lerp(V a, const V& b, float t) { for (int i = 0; i < N; i++) a[i] = lerp(a[i], b[i], t); return a; }
template <class V, int N = Dim<V>::n> inline V max(V a, const V& b) { for (int i = 0; i < N; i++) a[i] = max(a[i], b[i]); return a; }
template <class V, int N = Dim<V>::n> inline V max(V a, float b) { for (int i = 0; i < N; i++) a[i] = max(a[i], b); return a; }
template <class V, int N = Dim<V>::n> inline V min(V a, const V& b) { for (int i = 0; i < N; i++) a[i] = min(a[i], b[i]); return a; }
template <class V, int N = Dim<V>::n> inline V min(V a, float b) { for (int i = 0; i < N; i++) a[i] = min(a[i], b); return a; }
template <class V, int N = Dim<V>::n> inline V clamp(V a, float lo, float hi) { for (int i = 0; i < N; i++) a[i] = clamp(a[i], lo, hi); return a; }
template <class V, int N = Dim<V>::n> inline V pow(V a, float b) { for (int i = 0; i < N; i++) a[i] = powf(a[i], b); return a; }
template <class V, int N = Dim<V>::n> inline float dot(const V& a, const V& b) { float s = 0; for (int i = 0; i < N; i++) s += a[i] * b[i]; return s; }
template <class V, int N = Dim<V>::n> inline V normalize(const V& a) { return a * rsqrt(dot(a, a)); }

// Swizzles: read sw_xyz(v) and write set_xyz(v, e), generated per pattern by the translator (SH_SWIZZLE_*).
inline float comp(float v, int) { return v; }
template <class V> inline float comp(const V& v, int i) { return v[i]; }
inline float make(float a) { return a; }
inline float2 make(float a, float b) { return float2(a, b); }
inline float3 make(float a, float b, float c) { return float3(a, b, c); }
inline float4 make(float a, float b, float c, float d) { return float4(a, b, c, d); }
inline float part(float e, int) { return e; }
inline float part(double e, int) { return (float)e; }
template <class V> inline float part(const V& e, int i) { return e[i]; }

// program.hlsli over the draw's rows (render_core.c fills them per draw).
struct Rows {
    const float4* rows;
    uint matrix_base, world_base, light_base;
    float4 projection[4];
    float4 eye_to_world[3]; // with world_fix: world space from eye space (Nebula's world rows remove the view)
    uint world_fix;
    float4 (*sample)(int map, float2 uv); // pixel programs on the CPU (software backend)
};
extern Rows gRows;

#define PLACE_OUT(o, p) o.pos = p.clip

struct Place {
    uint row, world_row, light;
    float3 eye;
    float4 clip;
};
inline float3 row_times_point(uint r, float4 p) { return float3(dot(gRows.rows[r], p), dot(gRows.rows[r + 1], p), dot(gRows.rows[r + 2], p)); }
inline float3 xyz_(const float4& v) { return float3(v.x, v.y, v.z); }
inline float3 row_times_direction(uint r, float3 n) { return float3(dot(xyz_(gRows.rows[r]), n), dot(xyz_(gRows.rows[r + 1]), n), dot(xyz_(gRows.rows[r + 2]), n)); }
inline Place native_place(float3 pos, uint draw_matrix, uint instance) {
    (void)instance;
    Place p;
    p.row = gRows.matrix_base + draw_matrix * 6u;
    p.world_row = gRows.world_base + draw_matrix * 6u;
    p.light = gRows.light_base;
    p.eye = row_times_point(p.row, float4(pos, 1.0f));
    const float4 e(p.eye, 1.0f);
    p.clip = float4(dot(gRows.projection[0], e), dot(gRows.projection[1], e), dot(gRows.projection[2], e), dot(gRows.projection[3], e));
    return p;
}
inline float3 lit_normal(Place p, float3 nrm) { const float3 n = row_times_direction(p.row + 3u, nrm); return dot(n, n) > 0.0f ? normalize(n) : n; }
inline float3 eye_normal_rigid(Place p, float3 nrm) { return row_times_direction(p.row, nrm); }
inline float3 eye_normal_skinned(Place p, float3 nrm) { return row_times_direction(p.row + 3u, nrm); }
inline float3 eye_to_world_point(float3 e) { const float4 h(e, 1.0f); return float3(dot(gRows.eye_to_world[0], h), dot(gRows.eye_to_world[1], h), dot(gRows.eye_to_world[2], h)); }
inline float3 eye_to_world_direction(float3 n) { return float3(dot(xyz_(gRows.eye_to_world[0]), n), dot(xyz_(gRows.eye_to_world[1]), n), dot(xyz_(gRows.eye_to_world[2]), n)); }
inline float3 world_position(Place p, float3 pos) { return gRows.world_fix ? eye_to_world_point(p.eye) : row_times_point(p.world_row, float4(pos, 1.0f)); }
inline float3 world_normal_rigid(Place p, float3 nrm) { return gRows.world_fix ? eye_to_world_direction(row_times_direction(p.row, nrm)) : row_times_direction(p.world_row, nrm); }
inline float3 world_normal_skinned(Place p, float3 nrm) { return gRows.world_fix ? eye_to_world_direction(row_times_direction(p.row + 3u, nrm)) : row_times_direction(p.world_row + 3u, nrm); }
inline uint light_count(uint base) { return (uint)gRows.rows[base].x; }
inline uint light_row(uint base, uint n) { return base + 1u + 4u * n; }
// Generated shaders pass constant attenuation/diffuse modes. Keep this helper
// inline so those modes specialize away and PPU calls do not spill the vectors.
inline __attribute__((always_inline)) float4 light_term(uint base, uint n, uint atten, uint diffuse, float3 pos, float3 nrm) {
    if (n >= light_count(base)) return float4(0.0f);
    const uint at = light_row(base, n);
    const float4 lcol = gRows.rows[at], le1 = gRows.rows[at + 1], le2 = gRows.rows[at + 2], le3 = gRows.rows[at + 3];
    const float3 lpos(le2.z, le2.w, le3.x), ldvec(le3.y, le3.z, le3.w), cos_a(le1.x, le1.y, le1.z), dist_a(le1.w, le2.x, le2.y);
    const float3 delta = lpos - pos;
    const float dd = dot(delta, delta);
    float3 ldir = dd > 0.0f ? delta * rsqrt(dd) : nrm;
    float attn = 1.0f;
    if (atten == 1u) {
        attn = dot(nrm, ldir) >= 0.0f ? min(max(0.0f, dot(nrm, ldvec)), 1.0e18f) : 0.0f;
        const float dad = dot(dist_a, dist_a);
        const float3 dist_attn = diffuse == 0u ? dist_a : (dad > 0.0f ? dist_a * rsqrt(dad) : dist_a);
        const float denom = dot(dist_attn, float3(1.0f, attn, attn * attn));
        attn = denom != 0.0f ? max(0.0f, dot(cos_a, float3(1.0f, attn, attn * attn))) / denom : 0.0f;
    } else if (atten == 3u) {
        const float dist = min(sqrtf(dd), 1.0e18f), dist2 = min(dd, 1.0e36f);
        ldir = dist > 0.0f ? delta / dist : nrm;
        attn = min(max(0.0f, dot(ldir, ldvec)), 1.0e18f);
        const float denom = dot(dist_a, float3(1.0f, dist, dist2));
        attn = denom != 0.0f ? max(0.0f, cos_a.x + cos_a.y * attn + cos_a.z * attn * attn) / denom : 0.0f;
    }
    const float facing = diffuse == 1u ? dot(ldir, nrm) : diffuse == 2u ? max(0.0f, dot(ldir, nrm)) : 1.0f;
    return lcol * (attn * facing);
}
inline float low8(float x) { return x - floorf(x * 255.0f / 256.0f) * 256.0f / 255.0f; }
template <class V, int N = Dim<V>::n> inline V low8(V a) { for (int i = 0; i < N; i++) a[i] = low8(a[i]); return a; }
inline float fog_amount(float ze, float start, float end) { return saturate((ze - start) / max(end - start, 1.0e-6f)); }
inline float fog_exp(float f) { return 1.0f - exp2f(-8.0f * f); }
inline float fog_exp2(float f) { return 1.0f - exp2f(-8.0f * f * f); }
inline float fog_rev_exp(float f) { return exp2f(-8.0f * (1.0f - f)); }
inline float fog_rev_exp2(float f) { const float g = 1.0f - f; return exp2f(-8.0f * g * g); }

// Enhanced shading: off (as with enh_on() false).
struct EnhShade { float3 N, V, spec; float occl; };
inline bool enh_on() { return false; }
inline float3 enh_lin(float3 c) { return c; }
inline float3 enh_srgb(float3 c) { return c; }
inline float3 enh_shoulder(float3 x) { return x; }
inline EnhShade enh_begin(float3 P, float3 n) { EnhShade e; e.N = dot(n, n) > 0.0f ? normalize(n) : float3(0, 0, 1); e.V = float3(0, 0, 1); e.occl = 1.0f; (void)P; return e; }
inline float enh_sky(EnhShade) { return 0.0f; }
inline float enh_sky_reflection(EnhShade&, float3) { return 0.0f; }
inline void enh_add_light(uint, uint, bool, uint, bool, bool, float3, float3, float3, float3&) {}
inline void enh_key_highlight(uint, EnhShade&, float3) {}
inline float3 enh_finish(float3 frag, EnhShade) { return frag; }
inline float4 enh_env(float4 t) { return t; }

// Every program's outputs in one shape: what render_core.c reads after a vertex program and fills before a pixel one.
struct Out {
    float4 pos, color, color1;
    float4 uv[8];
    float4 lit_eye, lit_nrm;
    float lit_light;
};
inline float4 to4(float v) { return float4(v, 0, 0, 0); }
inline float4 to4(float2 v) { return float4(v.x, v.y, 0, 0); }
inline float4 to4(float3 v) { return float4(v.x, v.y, v.z, 0); }
inline float4 to4(float4 v) { return v; }
inline void from4(float& d, const float4& s) { d = s.x; }
inline void from4(float2& d, const float4& s) { d = float2(s.x, s.y); }
inline void from4(float3& d, const float4& s) { d = float3(s.x, s.y, s.z); }
inline void from4(float4& d, const float4& s) { d = s; }
inline void from4(uint& d, const float4& s) { d = (uint)s.x; }

// The inputs a vertex program may read, as render_core.c gathers them from the layout.
struct In {
    float3 pos, nrm;
    uint draw_matrix;
    float4 color0, color1;
    float2 uv[8];
};

typedef void (*VertexProgram)(const In& in, const float4* m, Out& out);
typedef float4 (*PixelProgram)(const Out& in, const float4* m);

// HLSL's discard in a pixel program on the CPU: this colour, which the software backend leaves undrawn.
inline float4 discarded() { return float4(0.0f, 0.0f, 0.0f, -1.0e30f); }

} // namespace sh

// The generated table (programs_cpu.cpp): found by the program's id; NULL when absent.
extern "C" {
sh::VertexProgram shader_vertex_program(uint64_t id);
sh::PixelProgram shader_pixel_program(uint64_t id);
}
