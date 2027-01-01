/* Dense CPU-generated vertices: unused RSX inputs are explicitly disabled. */
#ifndef SMG_VERTEX_STREAM_H
#define SMG_VERTEX_STREAM_H
/* debug (opt streamzraw 1, 2026-12-30): depth as the RSX vertex programs write it (w - 2z, unclamped) in place of the
   clamped screen depth, to see whether the clamp is what keeps CPU-shaded skies clean */
extern int gStreamZRaw;
typedef struct StreamPlan {uint8_t offset[10],field[10],floats;} StreamPlan;
static void make_stream_plan(const uint8_t layout[24],StreamPlan *p) {
    memset(p,0,sizeof(*p));p->floats=4;
    for(unsigned k=0;k+1<24 && layout[k]!=0xff;k+=2) {
        unsigned slot=layout[k+1];if(slot>=10)continue;
        if(!p->offset[slot]){p->offset[slot]=p->floats;p->floats+=4;}
        p->field[slot]=layout[k]; /* repeated slots use the final field */
    }
}
static void pack_stream_vertex(const RVertex *v,uint32_t width,uint32_t height,
 const StreamPlan *p,float *out) {
    const float cw=v->w!=0.0f?1.0f/v->w:1.0f;
    out[0]=(v->x/(float)width*2.0f-1.0f)*cw;
    out[1]=(1.0f-v->y/(float)height*2.0f)*cw;
    out[2]=gStreamZRaw?v->v.pos[3]-2.0f*v->v.pos[2]:(v->z*2.0f-1.0f)*cw;out[3]=cw;
    for(unsigned slot=0;slot<10;slot++)if(p->offset[slot])
        memcpy(out+p->offset[slot],varying_field(&v->v,p->field[slot]),16);
}
/* The same packing a draw at a time: the screen's scale once, each live slot's place in the varyings once, written straight
   into the stream (no per-vertex division by the screen, no field lookup, no second copy). */
typedef struct StreamFast { float sx, sy; uint8_t n, floats; uint8_t to[10]; int16_t from[10]; } StreamFast;
static void stream_fast_init(const StreamPlan* p, uint32_t width, uint32_t height, StreamFast* f) {
    f->sx = 2.0f / (float)width, f->sy = 2.0f / (float)height, f->n = 0, f->floats = p->floats;
    for (unsigned slot = 0; slot < 10; slot++) {
        if (!p->offset[slot]) continue;
        const uint8_t field = p->field[slot];
        int16_t from = -1; /* lit_light: a scalar */
        if (field == 0) from = (int16_t)offsetof(RVarying, pos);
        else if (field == 1) from = (int16_t)offsetof(RVarying, color);
        else if (field == 2) from = (int16_t)offsetof(RVarying, color1);
        else if (field >= 3 && field <= 10) from = (int16_t)(offsetof(RVarying, uv) + (field - 3) * 16);
        else if (field == 11) from = (int16_t)offsetof(RVarying, lit_eye);
        else if (field == 12) from = (int16_t)offsetof(RVarying, lit_nrm);
        f->to[f->n] = p->offset[slot], f->from[f->n] = from, f->n++;
    }
}
static inline void pack_stream_fast(const RVertex* v, const StreamFast* f, float* out) {
    const float cw = v->w != 0.0f ? 1.0f / v->w : 1.0f;
    out[0] = (v->x * f->sx - 1.0f) * cw;
    out[1] = (1.0f - v->y * f->sy) * cw;
    out[2] = gStreamZRaw ? v->v.pos[3] - 2.0f * v->v.pos[2] : (v->z * 2.0f - 1.0f) * cw;
    out[3] = cw;
    /* Behind the eye (the RSX clips: render_core gRsxClips), depth exactly from the clip position: the screen depth is
       clamped there, and the triangle's cut at the near plane would take it. */
    if (v->w < 0.0f && v->v.pos[3] < 0.0f) out[2] = v->v.pos[3] - 2.0f * v->v.pos[2];
    const uint8_t* base = (const uint8_t*)&v->v;
    for (unsigned k = 0; k < f->n; k++) {
        float* o = out + f->to[k];
        if (f->from[k] >= 0) memcpy(o, base + f->from[k], 16);
        else o[0] = v->v.lit_light, o[1] = o[2] = o[3] = 0.0f;
    }
}
#endif
