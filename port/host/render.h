/* The renderer: Nebula's frame list (nebula_frame_list.h) into triangles, for a backend that draws them.
 *
 * render_core.c keeps what the game registers (pipelines, textures, texture tables) and walks each submitted list:
 * per draw, its vertices through the block's draw matrix and the view's projection to the target's pixels, its colour
 * and texture coordinates, its first texture and its blend. A backend (render_soft.c: a software rasterizer for the
 * test harness; render_rsx.c: the PS3's GPU) clears, draws and shows. Written in C: the host must not use the game's
 * operator new.
 *
 * Materials: each draw's vertex program (Nebula's generated programs, translated to C++ by tools/hlsl_to_cpp.py) runs on
 * the CPU; its pixel program runs on the backend (C++ in the software backend, Cg on the RSX).
 *
 * Draws so far: vertices in the frame's ring (the 2D layouts, sky quads) and the registered models' meshes. */
#ifndef SMG_RENDER_H
#define SMG_RENDER_H

#include <stddef.h>
#include <stdint.h>
#include "nebula_game_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A texture as the backends take it: level 0 as RGBA8 bytes, rows from the top. */
typedef struct RTexture {
    uint32_t width, height;
    uint8_t* rgba;       /* decoded at the first draw that samples it */
    uint8_t* source;     /* the bytes as registered (the renderer keeps a copy) */
    uint32_t source_size;
    uint8_t source_format;
    void* backend; /* the backend's own copy (GPU memory) */
    uint32_t retry_frame; /* the frame its upload last failed (0 none): tried again a second later, not every draw */
    uint8_t channels;     /* a target's NebulaTargetChannels: what its samplers read (1 alpha everywhere, 2 red, 3 alpha one) */
    uint8_t screen_copy;  /* a target holding a copy of the frame (its readers take the pixel's screen place: scrmaps) */
    uint8_t copy_skipped; /* a target whose last frame copy was left out (nothing read it): made late if something does */
    uint16_t skip_w, skip_h;
} RTexture;

/* What a vertex program hands its pixel program (mirrors sh::Out in shader_rt.h). */
typedef struct RVarying {
    float pos[4], color[4], color1[4];
    float uv[8][4];
    float lit_eye[4], lit_nrm[4];
    float lit_light;
} RVarying;

/* One vertex, ready to rasterize: pixels (x right, y down), depth 0 near .. 1 far, and its varyings. */
typedef struct RVertex {
    float x, y, z, w; /* w: 1 / clip w, for perspective-correct varyings */
    RVarying v;
} RVertex;

/* A texture map of the draw and how it is sampled. */
typedef struct RMap {
    const RTexture* texture; /* NULL: white */
    uint8_t wrap_s, wrap_t, linear;
    uint8_t filter_valid, min_linear, mip_filter, anisotropy;
    float min_lod, max_lod, lod_bias;
} RMap;

/* How a draw's colour meets the target (nebula_game_api.h NEBULA_BLEND_*, NEBULA_FACTOR_*). */
typedef struct RBlend {
    uint8_t op, src, dst;
    uint8_t color_write, alpha_write;
} RBlend;

/* One draw's triangles. */
typedef struct RDraw {
    uint32_t mesh_key;
    float depth_near, depth_far; /* the view's depth range (the game's setZScaleOffset): 0 and 1 normally */
    uint64_t source_vertex, source_pixel;
    const RVertex* vertices; /* three per triangle; with `indices`, each vertex once */
    uint32_t vertex_count;
    const uint32_t* indices; /* NULL, or three a triangle into `vertices` (a backend with draw_indexed) */
    const struct RGpuMesh* gpu; /* set: the backend transforms this mesh (vertices unused) */
    uint32_t index_count;
    RMap maps[8];
    uint32_t map_count;
    uint64_t pixel_program;           /* Nebula's program id; 0: the colour times map 0 */
    const float (*pixel_rows)[4];     /* the pixel program's constants (m[]) */
    uint32_t pixel_row_count;
    const float (*light_rows)[4];     /* the draw's light set: header row, then four rows a light (program.hlsli) */
    uint32_t light_row_count;
    RBlend blend;
    uint8_t depth_test, depth_func, depth_write; /* depth_func: NEBULA_COMPARE_*, depth 0 near .. 1 far */
    uint8_t cull;                                /* NEBULA_CULL_*: which way the game's triangles face is the backend's */
    uint8_t site_pixel; /* a written pixel shader's NebulaShaderId (NEBULA_SHADER_FONT_TEXT, ...), 0xFF none */
    uint8_t stencil_test, stencil_op; /* NEBULA_STENCIL_OFF/ALWAYS/IF_ZERO/IF_SET, and KEEP/ADD/TAKE/ZERO where it passes */
    int scissor[4]; /* left, top, right, bottom in pixels */
    void* memo; /* NULL, or RENDER_MEMO_BYTES of the backend's own, kept with the core's copy of this draw (render_core.c
                   ItemMemo): what it resolved for the draw last time, zeroed when the draw is first kept */
    const struct RParticles* particles; /* set: instanced particles the backend expands itself (vertices unused) */
} RDraw;
/* particle_instances.hlsl for a backend that expands the particles itself (render_rsx.c, particle_rsx.vcg): the game's
   rows (ten a particle: matrix, last frame's matrix, coordinate rows, words), the corner table shared by every particle
   of the draw, the projection times the draw's matrix, and the view's place on the screen. */
typedef struct RParticles {
    const float (*rows)[4];
    uint32_t count, per, verts, mode; /* mode: the coordinate mode every particle of the draw has (0, 1, 2) */
    float clip[4][4];                 /* clip = clip * (the particle's place, 1) */
    float vx, vy, vw, vh;
    float pp[48][4], st[48][2];
} RParticles;
#define RENDER_MEMO_BYTES 64

/* A mesh the backend transforms itself (the RSX runs the game's vertex program, vprograms.bin): the draw's data instead
   of its vertices. The backend keeps each (key, pipeline) mesh's vertices, put together once by `fetch` in its own form
   (GPU_VERTEX_FLOATS floats: position, draw matrix, normal, colour 0 and 1, coordinates 0-2), and the indices. */
#define GPU_VERTEX_FLOATS 22
#define GPU_ROWS 460 /* the vertex programs' rc[] (tools/hlsl_to_cg_vertex.py) */
/* Where a kept draw's rows lie, for a backend that stages them elsewhere (render_rsx.c: on an SPU). */
typedef struct RRowSources {
    const float (*view)[4];   /* five rows: the projection, then the view's place on the screen */
    const float (*vrows)[4];  /* the material's vertex rows */
    const float (*prows)[4];  /* its pixel rows (a flat site's colour, a written material's rows) */
    const float (*matrix)[4]; /* the draw's matrix: six rows */
    const float (*lights)[4];
    uint16_t vrow_count, pcount, light_rows, light_at;
    uint8_t flat, written;
} RRowSources;
/* The rows of the kept draw being sent, staged now (render_core.c: the draw came with `sources` and no `rows`). */
const float (*render_memo_stage(void))[4];
int render_rsx_enc_active(void) __attribute__((weak));

typedef struct RGpuMesh {
    uint32_t prepare_id;
    uint32_t key, pipeline;          /* the cache's: the mesh (with bit 31 for a rigid draw) and the pipeline */
    uint64_t vertex_program;
    uint32_t vertex_count;
    const uint8_t* indices;
    uint32_t index_count, index_bytes; /* 2 or 4 */
    void (*fetch)(const void* ctx, uint32_t vertex, float* out);
    /* fetch and gpu_input_pack at once, in 32-bit words (no float registers): vertices first.. into out, `floats` words a
       vertex at the plan's offsets (gpu_input.h). NULL: fetch per vertex. */
    void (*fetch_words)(const void* ctx, uint32_t first, uint32_t count, const uint8_t offset[8], uint32_t floats, uint32_t* out);
    int (*fetch_plan)(const void* ctx, const uint8_t offset[8], uint32_t floats, void* plan); /* skin_job.h MeshWordsPlan: 1 if the SPU may run it */
    const void* ctx;
    const float (*rows)[4];          /* rc[0 .. row_count) */
    uint32_t row_count;
    const float (*pose_rows)[4];
    uint32_t pose_matrices;
    int dynamic; /* CPU places animated inputs each draw; RSX runs lighting and projection. */
    void (*place)(const void* ctx, const float* input, float* out); /* dynamic inputs: word 3 stores raw u32 matrix index */
    void (*place_batch)(const void* ctx, const float* input, uint32_t count, float* out);
    int ring; /* a ring draw: its vertices change every frame (no input cache, no SPU skinning) */
    /* A ring draw the RSX reads as the game wrote it (render_rsx.c): `raw_count` records of `raw_stride` bytes copied in
       bulk, attributes bound by the layout (`raw_inputs`, NebulaLayoutInput), its indices (or none: in order). */
    const uint8_t* raw;
    uint32_t raw_stride, raw_count, raw_input_count;
    const void* raw_inputs;
    const uint32_t* raw_indices;
    int site; /* a registered site mesh's vertices (they never change): render_core.c draw_item */
    const RRowSources* sources; /* a kept draw whose rows are not staged yet (`rows` NULL): render_memo_stage() stages them */
    /* opt nearclip 2 (render_core.c): this frame's own list of the mesh's triangles (32-bit, the ones wholly in front of
       the near plane), drawn in place of `indices`; the cut ones go in a second, CPU-shaded draw. NULL: `indices`. */
    const uint32_t* frame_indices;
    uint32_t frame_index_count;
} RGpuMesh;

/* What a backend provides. */
struct ParticleContext;
typedef struct RBackend {
    int (*wants)(uint32_t frame); /* NULL: every frame; else only the frames it returns 1 for are walked */
    void (*frame_begin)(void);
    void (*clear)(uint32_t rgba, int color, int depth);
    void (*draw)(const RDraw* draw);
    void (*texture_made)(RTexture* texture); /* a texture's first use: copy it to the GPU */
    void (*show)(uint32_t frame);
    void (*texture_dropped)(RTexture* texture); /* the game freed or replaced it: release the GPU copy (may be NULL) */
    int indexed; /* 1: draw takes `indices` (else the core sends each triangle's vertices) */
    /* 1 when the backend can draw a mesh with this vertex program for this pixel program (0: the basic one) itself. */
    int (*gpu_ready)(uint64_t vertex_program, uint64_t pixel_program);
    void (*meshes_dropped)(uint32_t first, uint32_t count); /* a model's meshes went: their copies go (may be NULL) */
    /* Texture targets (may be NULL: their passes are dropped). target_begin: draw into `target`'s picture, made `w` x `h`
       (1, or 0 when it cannot); target_end: back to the frame; copy_frame: the frame so far becomes the target's picture. */
    int (*target_begin)(RTexture* target, uint32_t w, uint32_t h);
    void (*target_end)(void);
    void (*copy_frame)(RTexture* target, uint32_t w, uint32_t h);
    int (*resize)(uint32_t* w, uint32_t* h); /* before a frame: 1 and the new size when the frame's size changed (may be NULL) */
    void (*prepare_begin)(void);
    void (*prepare_gpu)(const RGpuMesh*);
    void (*prepare_end)(void);
    void (*probe)(uint32_t channel, const NebulaScreenProbe*, uint32_t count);
    uint32_t (*probe_results)(uint32_t channel, NebulaScreenProbe*, uint32_t capacity);
    void (*prepare_particles)(uint32_t id,const struct ParticleContext*,const float (*)[4],uint32_t count,uint32_t per);
    const RVertex *(*prepared_particles)(uint32_t id,uint32_t first,uint32_t count);
    void (*prepare_reset)(void); /* supports one-window lookahead; reset at each draw pass */
    int particles; /* 1: draw takes `particles` (RParticles) */
} RBackend;

void render_init(const RBackend* backend, uint32_t width, uint32_t height);
uint32_t render_probe_results(uint32_t, NebulaScreenProbe*, uint32_t);

/* The host services the renderer implements (NebulaHostServices). */
uint32_t render_texture_register(void* user, const NebulaTextureImage* image);
void render_texture_update(void* user, uint32_t texture, const void* bytes, uint32_t size);
void render_texture_free(void* user, uint32_t texture);
uint32_t render_texture_target(void* user);
uint32_t render_texture_table(void* user, const NebulaFrameTexture* list, uint32_t count);
uint32_t render_pipeline_register(void* user, const NebulaPipelineDesc* desc, const NebulaLayoutInput* inputs);
uint32_t render_material_register(void* user, const float (*rows)[4], uint32_t vertex_rows, uint32_t pixel_rows);
/* The id already registered for the same content, or 0 (the game thread only; no render lock needed). */
uint32_t render_texture_table_find(const NebulaFrameTexture* list, uint32_t count);
uint32_t render_material_find(const float (*rows)[4], uint32_t vertex_rows, uint32_t pixel_rows);
uint32_t render_pipeline_find(const NebulaPipelineDesc* desc, const NebulaLayoutInput* inputs);
extern uint32_t gDedupHits, gDedupNew;
uint32_t render_mesh_register(void* user, const NebulaFrameMesh* mesh);
void render_mesh_free(void* user, uint32_t mesh);
uint32_t render_model_register(void* user, const void* file, uint32_t* first_mesh);
void render_model_free(void* user, uint32_t model);
void render_submit(void* user, NebulaFrameList* list);

/* The software backend (render_soft.c): SMG_SHOT=<frame> writes that frame as shot_<frame>.png. */
const RBackend* render_soft_backend(void);

/* The RSX backend (render_rsx.c, PS3): sets up video at the console's resolution; 0 on failure. */
int render_rsx_init(uint32_t* width, uint32_t* height);
int render_rsx_load_programs(const char* path); /* programs.bin: how many, 0 when missing */
int render_rsx_shutdown(void);                   /* bounded GPU drain after stopping command production */
void render_rsx_stats(char* out, unsigned size);
const RBackend* render_rsx_backend(void);

/* A line in the host's log (host.c), for backends: printf-style, end it with \n. */
void smg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t smg_now_ns(void);
/* host.c: blocks of 256 KB and more on pages given back when freed (128-byte aligned at least); smg_big_free takes any heap block too. */
void* smg_big_alloc(size_t size);
void smg_big_free(void* p);
void render_rsx_debug_cycle(void); /* render_rsx.c: R3 */
void render_mem_report(char* out, unsigned size);
int render_rsx_load_vprograms(const char* path);
void render_rsx_own_ring(void);
void render_forget_cpu_copies(RTexture* t);
int render_texture_block4(const RTexture* t); /* a BLOCK4 (DXT1) record the backend may take compressed */
int render_texture_ready(RTexture* t);        /* its level 0 decoded to RGBA8 (t->rgba) */
void render_warm_all(void);                   /* a stage started: every queued texture to the backend at the next frame */
extern int gDxtOff, gDxtMipsOff;
uint8_t* render_texture_decode_level(const RTexture*, uint32_t level);
/* Why draws run without their pixel program (render_rsx.c counts, the frame stats print): 0 site vertex program, 1 no CPU
   vertex program, 2 site pixel program, 3 not in programs.bin, 4 load failed; 5 loaded. */
void render_program_note(int why, uint64_t id);
/* Where the renderer is (the watchdog prints it when a frame never ends): a step name and two numbers. */
extern const char* volatile gRenderWhere;
extern volatile uint32_t gRenderWhereA, gRenderWhereB;
/* The last 32 steps are kept too (render_where_history), and every step counts (gRenderSteps): a watchdog that sees the
   count move knows the renderer is slow, not stuck. */
extern volatile uint32_t gRenderSteps;
typedef struct RenderStep { const char* what; uint32_t a, b; } RenderStep;
extern RenderStep gRenderHistory[32];
#define RENDER_AT(what, a, b) \
    (gRenderWhere = (what), gRenderWhereA = (uint32_t)(a), gRenderWhereB = (uint32_t)(b), \
     gRenderHistory[gRenderSteps & 31u] = (RenderStep){(what), (uint32_t)(a), (uint32_t)(b)}, gRenderSteps++)
void render_where_history(char* out, unsigned size);

/* The generated programs (shader_bridge.cpp). */
typedef struct ShIn {
    float pos[3], nrm[3];
    uint32_t draw_matrix;
    float color0[4], color1[4];
    float uv[8][2];
} ShIn;
typedef struct ShRows {
    const float (*rows)[4];
    uint32_t matrix_base, world_base, light_base;
    float projection[4][4];
    const float (*eye_to_world)[4]; /* world space from eye space for this draw (render_core.c gItemEyeToWorld), NULL: world rows = eye rows */
    void (*sample)(void* user, int map, float s, float t, float out[4]); /* pixel programs on the CPU */
    void* user;
} ShRows;
void sh_bind(const ShRows* rows);
int sh_has_vertex(uint64_t id);
int sh_vertex(uint64_t id, const ShIn* in, const float (*m)[4], RVarying* out);
int sh_has_pixel(uint64_t id);
int sh_pixel(uint64_t id, const RVarying* in, const float (*m)[4], float* out);

#ifdef __cplusplus
}
#endif

/* The flip waits for the display's refresh (1, the default) or not (render_rsx.c; the harness ignores it). */
void render_rsx_set_vsync(int on);
/* The debug menu's resolution: 0 480p, 1 720p, 2 1080p (render_rsx.c; the harness ignores it). */
void render_rsx_want_resolution(int index);
int render_rsx_resolution(void);
/* Waits for the last frame's flip (render_rsx.c): the render thread, outside the render lock. */
void render_rsx_wait_flip(void);
#endif
