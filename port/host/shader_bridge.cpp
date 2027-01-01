// C entry points to the generated programs (programs/programs_{vs,ps}.cpp, shader_rt.h) for the C renderer.
// SH_NO_PIXEL (the PS3): no CPU pixel programs; the RSX runs their Cg form.
#include <string.h>

#include "render.h"
#include "shader_rt.h"

namespace sh {
Rows gRows;
}

static_assert(sizeof(sh::Out) == sizeof(RVarying), "RVarying mirrors sh::Out");

static const ShRows* gBound;

static sh::float4 sample_bound(int map, sh::float2 uv) {
    float o[4] = {1, 1, 1, 1};
    if (gBound && gBound->sample) gBound->sample(gBound->user, map, uv.x, uv.y, o);
    return sh::float4(o[0], o[1], o[2], o[3]);
}

extern "C" void sh_bind(const ShRows* rows) {
    gBound = rows;
    sh::gRows.rows = reinterpret_cast<const sh::float4*>(rows->rows);
    sh::gRows.matrix_base = rows->matrix_base;
    sh::gRows.world_base = rows->world_base;
    sh::gRows.light_base = rows->light_base;
    sh::gRows.world_fix = rows->eye_to_world != nullptr;
    if (rows->eye_to_world)
        for (int r = 0; r < 3; r++) sh::gRows.eye_to_world[r] = sh::float4(rows->eye_to_world[r][0], rows->eye_to_world[r][1], rows->eye_to_world[r][2], rows->eye_to_world[r][3]);
    for (int r = 0; r < 4; r++) sh::gRows.projection[r] = sh::float4(rows->projection[r][0], rows->projection[r][1], rows->projection[r][2], rows->projection[r][3]);
    sh::gRows.sample = sample_bound;
}

// The renderer shades a draw's vertices consecutively on one thread (gRows is
// already draw-local global state). Resolve once per consecutive program, including
// missing programs; sh_has_vertex primes the same cache used by sh_vertex.
static sh::VertexProgram resolve_vertex(uint64_t id) {
    static uint64_t cached_id;
    static sh::VertexProgram cached;
    static bool valid;
    if (!valid || cached_id != id) {
        cached = shader_vertex_program(id);
        cached_id = id;
        valid = true;
    }
    return cached;
}

extern "C" int sh_has_vertex(uint64_t id) { return resolve_vertex(id) != nullptr; }

extern "C" int sh_vertex(uint64_t id, const ShIn* in, const float (*m)[4], RVarying* out) {
    sh::VertexProgram vp = resolve_vertex(id);
    if (!vp) return 0;
    sh::In v;
    v.pos = sh::float3(in->pos[0], in->pos[1], in->pos[2]);
    v.nrm = sh::float3(in->nrm[0], in->nrm[1], in->nrm[2]);
    v.draw_matrix = in->draw_matrix;
    v.color0 = sh::float4(in->color0[0], in->color0[1], in->color0[2], in->color0[3]);
    v.color1 = sh::float4(in->color1[0], in->color1[1], in->color1[2], in->color1[3]);
    for (int i = 0; i < 8; i++) v.uv[i] = sh::float2(in->uv[i][0], in->uv[i][1]);
    sh::Out o;
    vp(v, reinterpret_cast<const sh::float4*>(m), o);
    memcpy(out, &o, sizeof(o));
    return 1;
}

#if defined(SH_NO_PIXEL)
extern "C" int sh_has_pixel(uint64_t) { return 0; }
extern "C" int sh_pixel(uint64_t, const RVarying*, const float (*)[4], float*) { return 0; }
#else
extern "C" int sh_has_pixel(uint64_t id) { return shader_pixel_program(id) != nullptr; }
extern "C" int sh_pixel(uint64_t id, const RVarying* in, const float (*m)[4], float* out) {
    sh::PixelProgram pp = shader_pixel_program(id);
    if (!pp) return 0;
    sh::Out v;
    memcpy(&v, in, sizeof(v));
    const sh::float4 c = pp(v, reinterpret_cast<const sh::float4*>(m));
    out[0] = c.x, out[1] = c.y, out[2] = c.z, out[3] = c.w;
    return 1;
}
#endif
