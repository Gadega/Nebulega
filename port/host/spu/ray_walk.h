/* The shadow rays' walk (ray_job.h), for the two SPU programs that run it: the rays' own (ray_spu.c) and the pose
   sampler (pose_spu.c), which is idle when the rays are cast and takes a share of them. The includer provides
   rd(ea, out, bytes) and rd32(ea): reads of main memory. */
#ifndef SMG_RAY_WALK_H
#define SMG_RAY_WALK_H
#include "ray_job.h"
/* Through the vector intrinsics (a C expression of this shape the compiler may narrow back to single precision);
   the division through libgcc's double division, on operands the compiler cannot see through. */
static inline float ray_fadd(float a, float b) { return spu_extract(spu_roundtf(spu_add(spu_extend(spu_promote(a, 0)), spu_extend(spu_promote(b, 0)))), 0); }
static inline float ray_fsub(float a, float b) { return spu_extract(spu_roundtf(spu_sub(spu_extend(spu_promote(a, 0)), spu_extend(spu_promote(b, 0)))), 0); }
static inline float ray_fmul(float a, float b) { return spu_extract(spu_roundtf(spu_mul(spu_extend(spu_promote(a, 0)), spu_extend(spu_promote(b, 0)))), 0); }
static float ray_fdiv(float a, float b) {
    volatile double x = spu_extract(spu_extend(spu_promote(a, 0)), 0), y = spu_extract(spu_extend(spu_promote(b, 0)), 0);
    volatile double q = x / y;
    return spu_extract(spu_roundtf(spu_promote((double)q, 0)), 0);
}
static inline float dot3(const float* a, const float* b) { return ray_fadd(ray_fadd(ray_fmul(a[0], b[0]), ray_fmul(a[1], b[1])), ray_fmul(a[2], b[2])); }

/* KCLFile as the PPU lays it out (LP64: five pointers, then the scalars). */
typedef struct RayFile {
    uint32_t posHi, pos, normsHi, norms, prismsHi, prisms, octreeHi, octree, listsHi, lists;
    float thickness, min[3];
    int32_t xMask, yMask, zMask, blockWidthShift, blockXShift, blockXYShift, triangleNum;
} RayFile;
typedef struct RayPrism { float height; uint32_t position, normal, edge[3], attribute; } RayPrism;

static inline int ray_near_zero(float x) { if (x < 0.0f) x = -x; return x < 0.001f; }
static inline int ray_inside(const RayFile* f, const uint32_t* c) { return (c[0] & (uint32_t)f->xMask) == 0 && (c[1] & (uint32_t)f->yMask) == 0 && (c[2] & (uint32_t)f->zMask) == 0; }

/* KCHitArrow: 1 and *dist when the ray crosses the prism's face from its front, inside its three edge planes. */
static int ray_hit_arrow(const RayFile* f, const RayPrism* p, const float* origin, const float* rdir, float* dist) {
    float corner[3], face[3], n[3], rel[3], hit[3];
    rd(f->pos + p->position * 12u, corner, 12);
    rd(f->norms + p->normal * 12u, face, 12);
    rel[0] = ray_fsub(origin[0], corner[0]), rel[1] = ray_fsub(origin[1], corner[1]), rel[2] = ray_fsub(origin[2], corner[2]);
    float t = dot3(rel, face);
    if (t <= 0.0f) return 0;
    const float dirDotFace = dot3(face, rdir);
    if (0.0f < ray_fadd(t, dirDotFace)) return 0;
    t = ray_fdiv(t, -dirDotFace);
    hit[0] = ray_fadd(ray_fmul(rdir[0], t), rel[0]), hit[1] = ray_fadd(ray_fmul(rdir[1], t), rel[1]), hit[2] = ray_fadd(ray_fmul(rdir[2], t), rel[2]);
    rd(f->norms + p->edge[0] * 12u, n, 12);
    if (0.01f < dot3(hit, n)) return 0;
    rd(f->norms + p->edge[1] * 12u, n, 12);
    if (0.01f < dot3(hit, n)) return 0;
    rd(f->norms + p->edge[2] * 12u, n, 12);
    if (ray_fadd(0.01f, p->height) < dot3(hit, n)) return 0;
    *dist = t;
    return 1;
}

static void ray_walk(RayJob* j) {
    RayFile f;
    rd(j->file, &f, sizeof(f));
    uint32_t cell[3] = {j->cell[0], j->cell[1], j->cell[2]};
    float hitPoint[3] = {j->hit[0], j->hit[1], j->hit[2]};
    const float* dir = j->dir;
    const float length = j->length;
    float accumT = j->startT;
    const int32_t step[3] = {dir[0] < 0.0f ? -1 : 1, dir[1] < 0.0f ? -1 : 1, dir[2] < 0.0f ? -1 : 1};
    j->prism = 0, j->dist = 0.0f, j->depth = 0.0f, j->status = 0;
    int found = 0;
    uint32_t steps = 0;
    do {
        if (++steps > 4096u) { j->status = 1; break; }
        /* searchBlock */
        int32_t shift = f.blockWidthShift;
        uint32_t block = f.octree, slot = 0;
        if (f.blockXYShift >= 0 && f.blockXShift >= 0)
            slot = ((cell[2] >> shift) << f.blockXYShift) | ((cell[1] >> shift) << f.blockXShift) | (cell[0] >> shift);
        uint32_t word, depth = 0;
        while (((word = rd32(block + slot * 4u)) & 0x80000000u) == 0) {
            if (++depth > 32u || shift <= 0) { j->status = 1; break; }
            block += word * 4u;
            shift--;
            slot = (((cell[2] >> shift) & 1u) << 2) | (((cell[1] >> shift) & 1u) << 1) | ((cell[0] >> shift) & 1u);
        }
        if (j->status) break;
        uint32_t list = f.lists + (word & 0x7FFFFFFFu) * 4u;
        const uint32_t blockSize = 1u << shift, mask = blockSize - 1u;
        int32_t delta[3];
        for (int a = 0; a < 3; a++) {
            delta[a] = step[a] < 0 ? -(int32_t)(cell[a] & mask) : (int32_t)(blockSize - (cell[a] & mask));
            if (delta[a] == 0) delta[a] = step[a];
        }
        uint32_t index, tested = 0;
        while ((index = rd32(list += 4u)) != 0) {
            if (++tested > 4096u) { j->status = 1; break; }
            RayPrism p;
            rd(f.prisms + index * 28u, &p, 28);
            if (p.height <= 0.0f) continue;
            float dist = 1.0f;
            if (!ray_hit_arrow(&f, &p, j->origin, j->rdir, &dist)) continue;
            /* every hit is listed on the PPU and the nearest by depth (the first of equals) taken: kept so here */
            const float d = ray_fmul(j->worldLength, dist);
            if (!found || d < j->depth) found = 1, j->depth = d, j->dist = dist, j->prism = index;
        }
        if (j->status) break;
        const float tX = ray_near_zero(dir[0]) ? 1.0e9f : ray_fdiv((float)delta[0], dir[0]);
        const float tY = ray_near_zero(dir[1]) ? 1.0e9f : ray_fdiv((float)delta[1], dir[1]);
        const float tZ = ray_near_zero(dir[2]) ? 1.0e9f : ray_fdiv((float)delta[2], dir[2]);
        float tMin = tX;
        if (tY < tMin) tMin = tY;
        if (tZ < tMin) tMin = tZ;
        if (ray_fsub(length, accumT) <= tMin) break;
        hitPoint[0] = ray_fadd(hitPoint[0], ray_fmul(dir[0], tMin)), hitPoint[1] = ray_fadd(hitPoint[1], ray_fmul(dir[1], tMin)), hitPoint[2] = ray_fadd(hitPoint[2], ray_fmul(dir[2], tMin));
        accumT = ray_fadd(accumT, tMin);
        cell[0] = (uint32_t)(int32_t)hitPoint[0], cell[1] = (uint32_t)(int32_t)hitPoint[1], cell[2] = (uint32_t)(int32_t)hitPoint[2];
        if (!ray_inside(&f, cell)) break;
    } while (accumT < length);
    j->steps = steps;
}

#endif
