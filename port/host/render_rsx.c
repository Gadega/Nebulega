/* RSX backend (render.h): the core's triangles on the PS3's GPU.
 *
 * Screen setup and texture handling follow Ship of Gadeguion's (ps3_platform/source/rsx_screen.c and
 * fast3d_rsx_ps3.c, the same author's OoT port): video at the console's resolution, two display buffers flipped on
 * vsync, RGBA texels in an A8R8G8B8 texture with a channel remap, the texture cache invalidated on upload only.
 *
 * Vertices come from the core already in pixels; here they become clip space (x, y, z scaled by w for perspective-correct
 * interpolation) in a per-frame region of RSX memory, drawn by a pass-through vertex program and a texture-times-colour
 * fragment program (shaders/basic.*) or the draw's own pixel program from programs.bin with its material's constants
 * patched into a per-frame copy. */
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <lv2/systime.h>
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>

#include "render.h"
#include "spu_jobs.h"
#include "debug.h"
#include "dbg_font.h"
#include "texture_layout.h"
#include <sys/systime.h> /* sysUsleep: the staging ring waiting on the RSX */
#include <sys/memory.h> /* the staging overflow block */
#include "shaders/basic_shaders.h"
#include "shaders/particle_fast_shaders.h"
#include "shaders/particle_case_shaders.h"
#include "shaders/particle_slim_shaders.h"
#include "shaders/particle_band_shaders.h"
#include "shaders/material_fixes.h"
#include "shaders/written_shaders.h"
#include "nebula_frame_list.h" /* NebulaLayoutInput: raw ring draws */
#include "nebula_model.h"      /* NEBULA_INPUT_* */
#include "nebula_cooked_texture.h" /* BLOCK4 records uploaded as DXT1 */
#include "vram.h" /* RSX local memory: the renderer's own arena (vram.c) in place of PSL1GHT's heap */
#define rsxMemalign vram_memalign
#define rsxFree vram_free
static void queue_free(void* p);
static void target_pool_make(void);
static uint32_t gPlanEpoch; /* kept draws' plans (RsxPlan) */
#define TARGET_POOL 2
static uint8_t gPoolUsed[TARGET_POOL]; /* the tiled pool of frame-sized targets (target_pool_make) */
static struct GpuTexture* gPoolHolder[TARGET_POOL]; /* the target holding each (takeswap moves pictures between them and the frame) */
/* [spike] render-side: what a frame over 25 ms spent on first uses (textures made, meshes copied) */
int gMeshBudgetOff;          /* debug: every new mesh copied when first drawn, however long (as before) */
int gMeshUnlimitedFrames;    /* frames left with no copy budget (render_core.c sets it when a stage starts) */
uint32_t gMeshDeferred;
int gRenderSample;
static uint32_t gRawMainCursor; /* opt rawmain: this frame's fill of its main-memory buffer (below) */
static volatile uint32_t gSampleReset;
static void sampler_line(void);
static uint64_t gSpikeTexNs, gSpikeMeshNs, gSpikeFrameStart, gSpikeBatchNs, gSpikeEncNs, gSpikeFlipNs, gSpikeProgNs;
static uint32_t gSpikeProgCount;
static uint64_t gTexMadeNs, gTexAllocNs, gTexDropNs, gTexFreeNs, gTexDecodeNs, gTexPow2Ns; static uint32_t gTexMadeCount, gTexFrees; /* [upload]: textures made, their RSX allocations */
static uint32_t gSpikeTexCount, gSpikeMeshCount, gSpikeTexBig, gSpikeTexBigW, gSpikeTexBigH, gSpikeTexBigDec, gSpikeTexBigPow, gSpikeTexBigFmt;
static uint64_t gOneDecodeNs, gOnePow2Ns; /* the texture being made: its decoding and resizing */

static float gDepthNear = 0.0f, gDepthFar = 1.0f; /* the viewport's depth range now (apply_depth_range) */
int gCullMode = 1;        /* face culling: 1 as the game asks, 2 winding flipped, 0 off (as before 2026-11-28) */
int gSceneAlphaOld = 1;   /* the scene keeps and writes alpha (default again: the PC rule broke the waterfall and others, 2026-11-28); 0 the PC rule */
static int gDrawingTarget; /* a texture target is open */
extern int gWrittenOff;            /* render_core.c: debug menu "Written materials" */
extern uint32_t gWrittenVertices;  /* render_core.c */
static uint32_t gWrittenDraws;
#include "shaders/glare_test.h"
#include "shaders/sea_test.h"
static uint32_t gMaterialFixDraws[5];
static uint32_t gScreenPicks; /* draws whose projected reads took the screen place (scrmaps) */
extern int gRefractMode;
#include "particle_fast.h"
static uint32_t gParticleFast,gParticleFull;

#define HOST_SIZE (1u << 20) /* main memory the RSX reads: the command buffer (512 KB) */
#define COMMAND_BUFFER_SIZE (512u << 10)
#define MAX_VERTICES (128u << 10) /* per frame */
#define VERTEX_FLOATS 44          /* position, COLOR0, COLOR1, TEXCOORD0-7: four floats each */
#define FP_RING (2u << 20)        /* per frame: the draws' pixel programs with their constants */

static void flush_cpu_batch(void);
static int enc_start(void);   /* kept draws encoded by an SPU (enc_job.h) */
static void enc_finish(void);
static void enc_frame_begin(void);
static gcmContextData* ctx;
static void* gHost;
static uint32_t W, H;
/* [0..2] the colour buffers, [3..4] the frame-sized target pool's pictures as display buffers too (takeswap below) */
static uint32_t* gColorBuf[5];
static uint32_t gColorOffset[5];
/* takeswap: the five pictures are display buffers 0-4; gCurrent the one this frame draws into now; gLastFinal and
   gFinalBefore the last two frames' shown pictures; gPoolId each pool slot's picture */
int gTakeSwap = 1; /* on since lab285 (2026-12-31, same-build A/B on PS3 #2: Sea Slide 58.85 -> 59.01 with 15 -> 11 slow windows, Bonefin
   59.43 -> 59.58, RSX 12.8 -> 11.9 ms, Drip Drop even; pictures within 3 levels); opt takeswap 0 copies again */
static int gSwapReady;
static uint32_t gLastFinal, gFinalBefore, gSwapCount, gSwapFallback;
static uint8_t gPoolId[2];
static uint32_t* gSwapOrigBuf[5];
static uint32_t gSwapOrigOff[5];
/* Colour buffers drawn and shown in turn: 2, or 3 with USRDIR/fb3 (lab test switch, 2026-12-30) when the frame is the
   display (internal size = output size). With 2, the RSX waited after each flip until it was shown, so a frame of 17 ms
   left it idle to the next refresh: 30 pictures a second (Beach Bowl under water, RSX 17-18 ms). With 3 it waits, before
   each flip, only for the flip before (the Twilight Princess port's order): a frame is never drawn into a buffer on the
   screen or waiting to go there, and the RSX goes on with the next frame meanwhile. The game's clock is its own, so
   nothing runs faster; one buffer more of RSX memory (8 MB at 1080p). */
static int gNumBuf = 2;
int gFb3Frames; /* frames drawn with three buffers (the lab's report) */
static uint32_t prev_buf(void);
static uint32_t* gDepthBuf;
static uint32_t gDepthOffset, gDepthPitch;
static uint32_t gFramePitch, gOutPitch; /* the internal frame's rows, the display buffers' */

static int gCurrent; /* the buffer being drawn */
static void swap_reset(void);

static rsxVertexProgram* gVp;
static void* gVpCode;
static uint8_t* gFpRing[2];
static uint32_t gFpCursor;

/* programs.bin (tools/pack_programs.py): the game's pixel programs compiled for the RSX. */
typedef struct ProgramEntry {
    uint64_t id;
    uint32_t offset, size;
    uint8_t layout[24];
} ProgramEntry;
static uint8_t* gPack;
static const ProgramEntry* gEntries;
static uint32_t gEntryCount;
static rsxFragmentProgram* gFp;
static const rsxFragmentProgram* gHostFp; /* the renderer's own pass program for the next rsx_draw (bloom_pass) */
static uint32_t gHostFpSize;
int gBloomClearBox; /* opt bloomclearbox 1: the bloom picture's clear only over last frame's and this frame's glow boxes (glow sprites widened on the RSX reach past them: off) */
int gBloomBoxOff; /* opt bloomboxoff 1: the bloom's clear, down-sampling and add over the whole frame again */
extern float gGlowBox[4]; /* render_core.c glow_scan: where this frame's glowing models fall */
extern int gGlowState;
static int sGlowDirty[4], sGlowDirtyState = 2; /* where the bloom's picture may hold glow (last frame's models) */
static int sBloomPassBox[4], sBloomPassBoxOn, sBloomPassClear; /* bloom_pass: its scissor, and a clear of its target first */
uint32_t gBloomBoxUsed, gBloomBoxEmpty, gBloomBoxArea;
static int gBloomHeld, gBloomFillNext; /* the bloom (below): the glowing models go to its picture; the game's black fill comes next */
static void bloom_release(void);
static void bloom_service(void);
uint64_t gTexInfoPixel; int gTexInfoLeft;
static uint64_t gBloomPpuNs; static uint32_t gBloomPasses, gBloomFillsCleared;
static uint32_t gBloomHolds, gBloomNormals, gBloomSimples, gBloomRefused;

static uint32_t gFpOffset;

static float* gVerts[2]; /* one region per frame in flight */

/* vprograms.bin (tools/pack_vprograms.py): the game's vertex programs for the RSX, the varyings each writes. */
static uint8_t* gVPack;
static const ProgramEntry* gVEntries;
static uint32_t gVEntryCount;
static void upload_vertex_constants(const rsxVertexProgram*, const RGpuMesh*);
static void vp_bind(const rsxVertexProgram* vp, const void* ucode);
static void input_frees_step(int all);
/* skin_async.c: skinned meshes placed by their own SPU straight into the vertex ring; the RSX waits on a label. */
int skin_async_start(void);
int skin_async_ready(void);
int skin_async_submit(const float*, void*, const float*, uint32_t, uint32_t, volatile uint32_t*, uint32_t);
#include "skin_job.h"
/* Mesh copies by the skinning SPU (opt meshspu): queued, and every PUT move waits for them first (mesh_async_fence). */
int mesh_async_words(const MeshWordsPlan* plan, void* out);
int mesh_async_index(const MeshIndexJob* ij, void* out);
void mesh_async_fence(void);
int mesh_async_room(uint32_t cost);
/* On by default since lab185 (2026-12-29): bit-exact on hardware (fetchcheck: 158 SPU vertex/index checks, 0 differ),
   stage-start frames 44 -> 35 (Honeyhive), 47 -> 38 (Cosmos Garden), 38 -> 29 (Sand Clock) ms. opt meshspu 0: the PPU alone. */
int gMeshSpu = 1;
static uint32_t gMeshSpuVertJobs, gMeshSpuIndexJobs;
void skin_async_stats(void);
void skin_async_check(uint32_t);
uint32_t skin_async_tail(void);
int gSkinOff; /* debug menu: the PPU places skinned meshes (as before) */
enum { SKIN_ROWS_BYTES = 1u << 20, SKIN_LABELS = 90 }; /* a frame's: matrices staged, labels (90 a frame, by parity) */
/* Labels 64-191 and 202-253 (200 and 201 are the frame fence and the screen probes): the n-th of 180. */
static uint8_t skin_label(uint32_t n) { return (uint8_t)(n < 128 ? 64 + n : 202 + (n - 128)); }
static uint8_t* gSkinRows[2];
static uint32_t gSkinRowsUsed, gSkinLabels, gSkinTicket, gSkinTailAt[2], gSkinDraws, gSkinVertices;
static const void* gVpLoaded; /* the vertex program the RSX has now (gVp: the pass-through) */
static uint32_t gFlatDraws, gFlatVertices, gFlatAnimatedDraws, gFlatAnimatedVertices;
static uint32_t gHybridDraws, gHybridVertices;
static uint64_t gHybridNs;
static uint32_t gGpuVertices; /* vertices the RSX transformed this frame */
static int gDebugMode; /* debug.c's render mode (defined below) */
#define MAX_INDICES (768u << 10) /* per frame */
static uint32_t* gIndices[2];
static uint32_t gIndexCursor;
static uint32_t gVertCursor;

typedef struct GpuTexture {
    gcmTexture image;
    uint32_t* pixels;
    void* depth; /* Offscreen targets must not overwrite the main scene depth. */
    uint32_t depth_offset, depth_pitch;
    uint32_t alloc_bytes; /* normal uploaded texture allocation, including mip levels */
    uint32_t cap_w, cap_h; /* a target's allocation: the largest size its passes asked for (reused for smaller ones) */
    uint32_t pool;         /* a frame-sized target in the tiled pool: its slot + 1 (target_pool) */
    uint8_t generated;     /* its levels below the first are the cook's (opt enhmips 1), not the disc's */
} GpuTexture;
static GpuTexture gWhite;
static uint32_t gUploads, gUploadBytes;
typedef struct TextureBinding {
    gcmTexture image;
    uint32_t wrap_s, wrap_t, min_filter, mag_filter, min_lod, max_lod, lod_bias, anisotropy;
} TextureBinding;
static TextureBinding gTextureState[8];
static uint8_t gTextureValid[8];
static uint32_t gDrawKeys[3], gDrawValid;
static int gScissorValid, gLastScissor[4];
static const rsxVertexProgram* gConstProgram;
static uint32_t gVertexPlanCount,gVertexPlanBytes;
static uint8_t gConstValid[468];
static float gConstRegs[468][4];
static uint32_t gAuthoredMipLevels;
/* Debug menu (debug.c): mip sampling off (base level only, as before 2026-11-15), and the renderer's skip-if-unchanged
   caches off (state, textures, vertex bindings, constants, fragment variants): every draw sends everything. */
int gNoMips, gNoCaches;
/* [draw-cost]: sampled draws' PPU time by section (program, vertex data, of which constants, textures and scissor, submit). */
static uint64_t gDrawCostNs[8];
#define DRAW_MARK(slot) do { if (sampleStart) { const uint64_t now_ = smg_now_ns(); gDrawCostNs[slot] += now_ - mark_; mark_ = now_; } } while (0)
static uint32_t gStateSent, gStateSkipped, gTextureSent, gTextureSkipped, gConstSeen, gConstSent;
typedef struct VertexBinding {uint32_t frequency,offset,stride,size,type,location;} VertexBinding;
static VertexBinding gVertexBinding[16];
static uint32_t gVertexBindingValid,gVertexBindSent,gVertexBindSkipped;
static uint64_t gStreamOldBytes,gStreamNewBytes;
static const void *gFragmentBound;
static uint32_t gFragmentOffset,gFragmentBindSent,gFragmentBindAddress,gFragmentBindSkipped;
static void bind_vertex_attrib(gcmContextData *context,uint32_t index,uint32_t frequency,
 uint32_t offset,uint32_t stride,uint32_t size,uint32_t type,uint32_t location) {
    VertexBinding key={frequency,offset,stride,size,type,location};
    if(!gNoCaches && index<16 && (gVertexBindingValid&(1u<<index)) && !memcmp(&key,&gVertexBinding[index],sizeof(key))) {
        gVertexBindSkipped++;return;
    }
    rsxBindVertexArrayAttrib(context,index,frequency,offset,stride,size,type,location);
    if(index<16){gVertexBinding[index]=key;gVertexBindingValid|=1u<<index;}
    gVertexBindSent++;
}
static int gAlphaTestOn; /* the RSX's alpha test is on (alpha_skip) */
static void invalidate_draw_cache(void) {
    flush_cpu_batch();
    gFragmentBound = NULL;
    gVertexBindingValid = 0;
    gDrawValid = 0;
    gScissorValid = 0;
    memset(gTextureValid, 0, sizeof(gTextureValid));
    gConstProgram = NULL;
}


/* Textures freed while the GPU may still read them: released two frames later. */
#define FREE_QUEUE 1024
static struct { void* p; uint32_t frame, bytes; } gFreeQueue[FREE_QUEUE];
/* Texture memory kept for reuse: a dropped texture's block, once the RSX is past it (2 frames, as the free queue), waits
   here for the next texture of the same size instead of going back to the RSX heap. rsxMemalign took 0.6-1.3 ms a call
   with the heap full of textures; Freezy Flake's snow floors replace two 64 KB textures every frame (2026-12-29).
   Blocks not taken within 60 frames are freed. opt texrecycleoff 1: every block freed, every texture allocated. */
int gTexRecycleOff;
#define RECYCLE_SLOTS 16
static struct { void* p; uint32_t bytes, frame; } gRecycle[RECYCLE_SLOTS];
static uint32_t gRecycleCount, gRecycleHits;
static uint32_t gFreeCount, gFrames;

/* A flip is queued (rsx_show) and not yet known to be done. Waiting with none queued never ends: the first frame's
   wait hung the console before anything was drawn. */
static int gFlipPending;
static uint32_t gDrawsThisFrame; /* SMG_DRAW_LIMIT */
static uint32_t gFindIndex; /* the frame's draws in order, for the debug menu's draw finder (not the overlay's own) */
static int gInOverlay;
static int gTestDraw; /* the test pattern's draw passes the limit */

static void capture_step(void);
/* Frames are fenced, not waited on at the display. Each frame ends with a backend label holding its number (written once
   the RSX has drawn it); its flip follows, and gcmSetWaitFlip keeps the RSX from drawing the next frame into the buffer on
   screen. So the PPU need not wait for the flip: it waits only until the RSX is done with frame F - 2, whose half of the
   rings (vertices, indices, fragment programs) frame F writes. Waiting for each flip before encoding the next frame made the
   PPU and the RSX take turns: 11 ms of encoding plus the RSX's own time missed vsync, and the menu ran at exactly 30. */
#define FRAME_LABEL 200 /* labels below 64 are the system's */
static volatile uint32_t* gFrameLabel;
static uint64_t gGpuWaitUs; /* the render thread's waits on the fence (the RSX behind), for the log */
static uint32_t gGpuWaitFrames;

static uint32_t gTargetDepthOffset, gTargetDepthPitch;
enum { PROBE_SLOTS=16, PROBE_CAP=256, PROBE_CHANNELS=16 };
static uint32_t *gProbeMemory,gProbeOffset,gProbeTicket;
static struct ProbeFlight {uint32_t frame,channel,count;NebulaScreenProbe points[PROBE_CAP];} gProbeFlight[PROBE_SLOTS];
static struct ProbeAnswer {uint32_t used,channel,count,frame;NebulaScreenProbe points[PROBE_CAP];} gProbeAnswer[PROBE_CHANNELS];
static uint32_t gProbeQueued,gProbeCompleted,gProbeSkipped,gProbeAnswerLock;
static uint64_t gProbeEncodeNs;
static void probe_lock(void) {while(__sync_lock_test_and_set(&gProbeAnswerLock,1)) {}}
static void probe_unlock(void) {__sync_lock_release(&gProbeAnswerLock);}
static void poll_probes(void) {
 if(!gProbeMemory || !gFrameLabel)return;
 uint32_t completed=*gFrameLabel;__sync_synchronize();
 probe_lock();
 for(unsigned s=0;s<PROBE_SLOTS;s++) {
  struct ProbeFlight *q=&gProbeFlight[s];if(!q->count || (int32_t)(completed-q->frame)<0)continue;
  unsigned a=0;
  for(;a<PROBE_CHANNELS;a++)if(gProbeAnswer[a].used && gProbeAnswer[a].channel==q->channel)break;
  if(a==PROBE_CHANNELS)for(a=0;a<PROBE_CHANNELS;a++)if(!gProbeAnswer[a].used)break;
  if(a<PROBE_CHANNELS) {
   struct ProbeAnswer *r=&gProbeAnswer[a];
   if(!r->used || (int32_t)(q->frame-r->frame)>=0) {
    r->used=1;r->channel=q->channel;r->count=q->count;r->frame=q->frame;
    memcpy(r->points,q->points,q->count*sizeof(NebulaScreenProbe));
    volatile uint32_t *depth=gProbeMemory+s*PROBE_CAP;
    for(unsigned k=0;k<q->count;k++)if(q->points[k].x>=0 && q->points[k].y>=0)
     r->points[k].value=(float)(depth[k]>>8)*(1.0f/16777215.0f);
   }
  }
  q->count=0;gProbeCompleted++;
 }
 probe_unlock();
}
static void rsx_probe(uint32_t channel,const NebulaScreenProbe *points,uint32_t count) {
    flush_cpu_batch();
 if(!count || count>PROBE_CAP){gProbeSkipped++;return;}
 if(!gProbeMemory) {
  gProbeMemory=memalign(1u<<20,1u<<20);
  if(!gProbeMemory)return;
  memset(gProbeMemory,0xff,1u<<20);
  if(gcmMapMainMemory(gProbeMemory,1u<<20,&gProbeOffset)) {
   free(gProbeMemory);gProbeMemory=NULL;return;
  }
  smg_log("[screen-probe] async Z24S8 readback ready\n");
 }
 const uint64_t encodeStart=smg_now_ns();
 poll_probes();unsigned s=0;
 for(;s<PROBE_SLOTS;s++)if(!gProbeFlight[s].count)break;
 if(s==PROBE_SLOTS){gProbeSkipped++;return;}
 struct ProbeFlight *q=&gProbeFlight[s];q->frame=gFrames;q->channel=channel;q->count=count;
 memcpy(q->points,points,count*sizeof(*points));
 /* Order depth rendering before the transfer engine reads the linear surface. */
 if(!++gProbeTicket)++gProbeTicket;
 rsxSetWriteBackendLabel(ctx,201,gProbeTicket);rsxSetWaitLabel(ctx,201,gProbeTicket);
 const uint32_t depthOffset=gTargetDepthPitch?gTargetDepthOffset:gDepthOffset;
 const uint32_t pitch=gTargetDepthPitch?gTargetDepthPitch:gDepthPitch;
 for(uint32_t k=0;k<count;k++) {
  q->points[k].value=0;
  if(!isfinite(points[k].x)||!isfinite(points[k].y)||points[k].x<0||points[k].y<0) {
   q->points[k].x=q->points[k].y=-1;continue;
  }
  uint32_t x=(uint32_t)(points[k].x*(float)W/NEBULA_FRAME_UNITS);
  uint32_t y=(uint32_t)(points[k].y*(float)H/NEBULA_FRAME_UNITS);
  if(x>=W)x=W-1;
  if(y>=H)y=H-1;
  RENDER_AT("rsx: probe point transfer (ticket, point)", gProbeTicket, k);
  /* Avoid this SDK's rsxSetTransferData helper: its compiled chunk loop
     restarts after the byte count reaches zero, emitting commands forever.
     The explicit fixed-size primitives have no chunking loop. Offset kicks
     the copy and must follow mode and format (PSL1GHT commands_inc.h). */
  rsxSetTransferDataMode(ctx,GCM_TRANSFER_LOCAL_TO_MAIN);
  rsxSetTransferDataFormat(ctx,4,4,4,1,1,1);
  rsxSetTransferDataOffset(ctx,gProbeOffset+(s*PROBE_CAP+k)*4,depthOffset+y*pitch+x*4);
 }
 /* Completion is published by the existing end-of-frame fence, after transfers. */
 rsxSetWaitForIdle(ctx);gProbeQueued++;
 gProbeEncodeNs+=smg_now_ns()-encodeStart;
 RENDER_AT("rsx: probe queued (ticket, points)",gProbeTicket,count);
 if(gProbeTicket<=3)smg_log("[screen-probe] submitted ticket %u channel %u points %u frame %u using fixed-size DMA commands\n",gProbeTicket,channel,count,gFrames);
}
static uint32_t rsx_probe_results(uint32_t channel,NebulaScreenProbe *out,uint32_t cap) {
 probe_lock();
 for(unsigned a=0;a<PROBE_CHANNELS;a++)if(gProbeAnswer[a].used && gProbeAnswer[a].channel==channel) {
  uint32_t n=gProbeAnswer[a].count;if(n>cap){probe_unlock();return 0;} /* retain the trailing asker marker */
  if(n && out)memcpy(out,gProbeAnswer[a].points,n*sizeof(*out));
  probe_unlock();return n;
 }
 probe_unlock();return 0;
}


/* Timestamp reports stall this hardware at the first sampled frame (300).
   Keep diagnostic opt-in until report-memory configuration is verified. */
#ifndef SMG_GPU_TIMESTAMPS_UNUSED
#endif
/* The RSX's time by draw (lab command "gpudraws"): one frame with a stamp before and after every draw (no merging of
   small draws in it); once the RSX has finished it, the 24 slowest go to the log with what they are. */
enum { GPU_PROFILE_MAX=940, GPU_REPORT_BASE=128 };
static struct {uint64_t vertex,pixel,ns;uint32_t mesh,vertices,px,colour,part,area;uint16_t w,h,ins,refs,tw[4],th[4],ml[4];uint8_t blend,depth,target,maps,stencil,writes,tm[4],tf[4];} gGpuProfile[GPU_PROFILE_MAX];
static void gpu_profile_tex(int slot);
static uint16_t gpu_profile_ins(void); /* the bound pixel program's instructions (16-byte slots, constants included) */
static uint32_t gGpuProfileFrame,gGpuProfileCount;
static int gGpuProfileActive;
int gGpuDrawsWanted;
int gGpuDrawsAll;
int gGpuProfileSkip; /* the draws before the stamped ones (session.c sessionprobeskip: frames of more than 940 draws) */
static int gGpuSkipLeft, gGpuProfileSkipped;
static int gpu_profile_take(void) { if (gGpuSkipLeft > 0) { gGpuSkipLeft--; return 0; } return gGpuProfileCount < GPU_PROFILE_MAX; }
static void gpu_stamp(uint32_t index);
static void gpu_profile_poll(void) {
 if(!gGpuProfileFrame || !gFrameLabel || (int32_t)(*gFrameLabel-gGpuProfileFrame)<0)return;
 double all=0.0;
 for(uint32_t i=0;i<gGpuProfileCount;i++) {
  const uint64_t start=*(volatile uint64_t*)&gcmGetReportDataAddress(GPU_REPORT_BASE+i*2)->timer,end=*(volatile uint64_t*)&gcmGetReportDataAddress(GPU_REPORT_BASE+i*2+1)->timer;
  gGpuProfile[i].ns=end>=start && end-start<1000000000ull?end-start:0;
  all+=(double)gGpuProfile[i].ns;
  /* the pixels it left after the depth test (z-pass counting is on in a profiled frame) */
  gGpuProfile[i].px=gcmGetReportDataAddress(GPU_REPORT_BASE+i*2+1)->value-gcmGetReportDataAddress(GPU_REPORT_BASE+i*2)->value;
 }
 {double frame=0,pxAll=0;for(uint32_t i=0;i<gGpuProfileCount;i++){pxAll+=gGpuProfile[i].px;if(!(gGpuProfile[i].target&1))frame+=gGpuProfile[i].px;}
  double area=1;for(uint32_t i=0;i<gGpuProfileCount;i++)if(!(gGpuProfile[i].target&1)&&(double)gGpuProfile[i].w*gGpuProfile[i].h>area)area=(double)gGpuProfile[i].w*gGpuProfile[i].h;
  smg_log("[gpudraws] pixels past the depth test: %.0f in all, %.0f on the frame (%.2f times its %.0f pixels)\n",pxAll,frame,frame/area,area);}
 smg_log("[gpudraws] frame %u: %u draws stamped after the first %d, %.2f ms inside draws\n",gGpuProfileFrame,gGpuProfileCount,gGpuProfileSkipped,all/1e6);
 for(unsigned rank=0;rank<(gGpuDrawsAll?gGpuProfileCount:24u) && rank<gGpuProfileCount;rank++) {
  uint32_t best=rank;
  if(!gGpuDrawsAll) /* opt gpudrawsall 1: every draw, in drawing order (rank = its place in the frame) */
  for(uint32_t j=rank+1;j<gGpuProfileCount;j++)if(gGpuProfile[j].ns>gGpuProfile[best].ns)best=j;
  if(best!=rank){unsigned char temp[sizeof(gGpuProfile[0])];memcpy(temp,&gGpuProfile[rank],sizeof(temp));memcpy(&gGpuProfile[rank],&gGpuProfile[best],sizeof(temp));memcpy(&gGpuProfile[best],temp,sizeof(temp));}
  char tex[128]="";
  for(unsigned u=0,o=0;u<4&&u<gGpuProfile[rank].maps&&o<sizeof(tex);u++)o+=snprintf(tex+o,sizeof(tex)-o," t%u %ux%u/%u f%u l%.1f",u,gGpuProfile[rank].tw[u],gGpuProfile[rank].th[u],gGpuProfile[rank].tm[u],gGpuProfile[rank].tf[u],gGpuProfile[rank].ml[u]/256.0);
  if(gGpuProfile[rank].part)snprintf(tex+strlen(tex),sizeof(tex)-strlen(tex)," part %08x refs %04x area %u",gGpuProfile[rank].part,gGpuProfile[rank].refs,gGpuProfile[rank].area);
  smg_log("[gpudraws] %2u: %.3f ms px %u st %02x wr %02x c %08x p%016llx v%016llx mesh %08x vertices %u maps %u blend %u depth %x target %u %ux%u ins %u%s\n",
   rank+1,(double)gGpuProfile[rank].ns/1e6,gGpuProfile[rank].px,gGpuProfile[rank].stencil,gGpuProfile[rank].writes,gGpuProfile[rank].colour,(unsigned long long)gGpuProfile[rank].pixel,(unsigned long long)gGpuProfile[rank].vertex,
   gGpuProfile[rank].mesh,gGpuProfile[rank].vertices,gGpuProfile[rank].maps,gGpuProfile[rank].blend,gGpuProfile[rank].depth,gGpuProfile[rank].target,gGpuProfile[rank].w,gGpuProfile[rank].h,gGpuProfile[rank].ins,tex);
 }
 gGpuProfileFrame=gGpuProfileCount=0;
}

/* ---- the lab's numbers (host.c lab_tick): how long each picture stayed on the screen, and the RSX's own time a frame ---- */
/* Pictures on the screen for 1, 2, 3, 4 and more refreshes; [4] the longest since the last look (the flip handler runs
   in the system's interrupt thread: counters only). */
volatile uint32_t gShownFor[5];
static inline uint64_t lab_timebase(void) { uint64_t t; __asm__ volatile("mftb %0" : "=r"(t)); return t; }
static void on_flip(const u32 head) {
    (void)head;
    static uint64_t last;
    const uint64_t now = lab_timebase();
    const uint32_t n = (uint32_t)((now - last + 665000) / 1331332); /* 79.8 MHz timebase / 59.94 Hz */
    if (last) {
        gShownFor[n < 1 ? 0 : n > 4 ? 3 : n - 1]++;
        if (n > gShownFor[4]) gShownFor[4] = n;
    }
    last = now;
}
/* The RSX's clock when it reaches this point of the stream (NV4097_GET_REPORT type 1; rsxSetTimeStamp of this SDK sends
   type 0x10, which halts the RSX: found in the Twilight Princess port). Slots 16-31: frame & 7, its start and its end. */
#define LAB_STAMP_BASE 16
s32 rsxContextCallback(gcmContextData* context, u32 count); /* librsx: the context's callback, by its 32-bit descriptor */
static void lab_stamp(uint32_t slot) {
    if (ctx->current + 2 > ctx->end && ctx->callback != NULL) mesh_async_fence(), rsxContextCallback(ctx, 2);
    ctx->current[0] = (1u << 18) | 0x1800;
    ctx->current[1] = (1u << 24) | ((LAB_STAMP_BASE + slot) << 4);
    ctx->current += 2;
}
static void gpu_stamp(uint32_t index) { lab_stamp(index - LAB_STAMP_BASE); }
static uint64_t gLabRsxNs, gLabRsxMaxNs, gLabGpuWaitUs, gLabPeriodNs, gLabPeriodMaxNs;
static uint32_t gLabRsxFrames, gLabStampRead;
int gLabStamps; /* host.c: on in lab runs */
static void lab_stamps_poll(void) {
    if (!gLabStamps || !gFrameLabel) return;
    const uint32_t done = *gFrameLabel;
    static uint64_t lastEnd;
    while (gLabStampRead + 1 < done && gLabStampRead + 1 <= gFrames) {
        const uint32_t f = ++gLabStampRead;
        if (gFrames - f >= 7) continue; /* its slots were written again */
        const uint64_t a = *(volatile uint64_t*)&gcmGetReportDataAddress(LAB_STAMP_BASE + (f & 7) * 2)->timer;
        const uint64_t b = *(volatile uint64_t*)&gcmGetReportDataAddress(LAB_STAMP_BASE + (f & 7) * 2 + 1)->timer;
        if (b > a && b - a < 1000000000ull) {
            gLabRsxNs += b - a, gLabRsxFrames++;
            static uint32_t sSlow;
            if (b - a > 25000000ull && sSlow < 100) sSlow++, smg_log("[spike] RSX frame %u: %.1f ms on the RSX\n", f, (b - a) / 1e6);
            if (b - a > gLabRsxMaxNs) gLabRsxMaxNs = b - a;
            if (lastEnd && b > lastEnd && b - lastEnd < 1000000000ull) {
                gLabPeriodNs += b - lastEnd;
                if (b - lastEnd > gLabPeriodMaxNs) gLabPeriodMaxNs = b - lastEnd;
            }
        }
        lastEnd = b;
    }
}
/* The RSX's time by pass (lab command "gpuprof <frames>"): one frame in eight gets a stamp at each pass's start and at
   the frame's end; once the RSX has finished it the differences are added up by pass number, and after the last frame a
   table goes to the log. With the RSX the limit (the render thread waiting for it) the times are its own work. */
#define PROF_BASE 32 /* slots LAB_STAMP_BASE + 32 ... + 32 + PROF_MAX */
#define PROF_MAX 72
int gGpuProf; /* frames still to take */
static struct { uint32_t frame, count; struct { uint8_t kind; uint16_t target, items, w, h; } p[PROF_MAX]; } gProfFlight, gProfMeta;
static double gProfMs[PROF_MAX + 1];
static uint32_t gProfTaken;
void render_rsx_pass_stamp(uint32_t kind, uint32_t target, uint32_t items) {
    if (!gProfFlight.frame || gProfFlight.frame != gFrames || gProfFlight.count >= PROF_MAX - 2) return;
    flush_cpu_batch(); /* draws merged so far belong to the pass before */
    const uint32_t n = gProfFlight.count++;
    gProfFlight.p[n].kind = (uint8_t)kind, gProfFlight.p[n].target = (uint16_t)target, gProfFlight.p[n].items = (uint16_t)items;
    gProfFlight.p[n].w = (uint16_t)W, gProfFlight.p[n].h = (uint16_t)H;
    lab_stamp(PROF_BASE + n);
}
static void gpuprof_poll(void) {
    if (gProfFlight.frame && gFrameLabel && (int32_t)(*gFrameLabel - gProfFlight.frame) >= 0) {
        uint64_t t[PROF_MAX + 1];
        for (uint32_t i = 0; i <= gProfFlight.count; i++)
            t[i] = *(volatile uint64_t*)&gcmGetReportDataAddress(LAB_STAMP_BASE + PROF_BASE + i)->timer;
        for (uint32_t i = 0; i < gProfFlight.count; i++)
            if (t[i + 1] >= t[i] && t[i + 1] - t[i] < 1000000000ull) gProfMs[i] += (double)(t[i + 1] - t[i]) / 1e6;
        gProfMeta = gProfFlight;
        gProfFlight.frame = 0;
        gProfTaken++;
        if (--gGpuProf <= 0) {
            static const char* const kinds[] = {"draw", "clear", "copy-frame", "take-frame", "opaque-end", "scene-end", "bloom-hold", "bloom-normal", "bloom-simple", "probe", "show", "scene-begin", "bl-down", "bl-box", "bl-level1", "bl-level2", "bl-add"};
            double all = 0.0;
            for (uint32_t i = 0; i < gProfMeta.count; i++) all += gProfMs[i];
            smg_log("[gpuprof] %u frames, %u passes, %.2f ms a frame on the RSX in all\n", gProfTaken, gProfMeta.count, all / gProfTaken);
            for (uint32_t i = 0; i < gProfMeta.count; i++)
                if (gProfMs[i] / gProfTaken >= 0.05)
                    smg_log("[gpuprof] pass %2u %-10s target %3u %4ux%-4u items %4u: %6.2f ms\n", i, kinds[gProfMeta.p[i].kind < 17 ? gProfMeta.p[i].kind : 0],
                            gProfMeta.p[i].target, gProfMeta.p[i].w, gProfMeta.p[i].h, gProfMeta.p[i].items, gProfMs[i] / gProfTaken);
            memset(gProfMs, 0, sizeof(gProfMs));
            gProfTaken = 0, gGpuProf = 0;
        }
    }
    if (gGpuProf > 0 && !gProfFlight.frame && (gFrames & 7) == 0) gProfFlight.frame = gFrames + 1, gProfFlight.count = 0; /* the frame about to begin */
}
static void gpuprof_end(void) {
    if (gProfFlight.frame != gFrames) return;
    flush_cpu_batch();
    lab_stamp(PROF_BASE + gProfFlight.count);
}

/* out[0..4] pictures shown for 1/2/3/4+ refreshes and the longest; rsx[0] frames stamped, [1] mean us from a frame's first
   command to its last on the RSX, [2] the longest, [3] the render thread's wait for the RSX in us (whole window),
   [4] mean us between frames' ends on the RSX, [5] the longest. */
void render_rsx_lab_take(uint32_t shown[5], uint32_t rsx[6]) {
    static uint32_t before[4];
    for (int i = 0; i < 4; i++) { const uint32_t v = gShownFor[i]; shown[i] = v - before[i]; before[i] = v; }
    shown[4] = __atomic_exchange_n(&gShownFor[4], 0, __ATOMIC_RELAXED);
    rsx[0] = gLabRsxFrames;
    rsx[1] = gLabRsxFrames ? (uint32_t)(gLabRsxNs / gLabRsxFrames / 1000) : 0;
    rsx[2] = (uint32_t)(gLabRsxMaxNs / 1000);
    rsx[3] = (uint32_t)gLabGpuWaitUs;
    rsx[4] = gLabRsxFrames ? (uint32_t)(gLabPeriodNs / gLabRsxFrames / 1000) : 0;
    rsx[5] = (uint32_t)(gLabPeriodMaxNs / 1000);
    gLabRsxNs = gLabRsxMaxNs = gLabGpuWaitUs = gLabPeriodNs = gLabPeriodMaxNs = 0, gLabRsxFrames = 0;
}

static void video_cfg_reset(void);
static void wait_frame_done(uint32_t frame) {
    if (!gFlipPending || !gFrameLabel || frame == 0) return;
    if ((int32_t)(*gFrameLabel - frame) >= 0) return;
    RENDER_AT("rsx: waiting for the RSX (frame)", frame, *gFrameLabel);
    const uint64_t t = sysGetSystemTime();
    for (int waited = 0; (int32_t)(*gFrameLabel - frame) < 0; waited++) {
        usleep(100);
        if (waited % 1000 == 0) sysUtilCheckCallback(); /* Quit Game still works while the GPU is slow */
        if (waited == 10000) {                          /* 1 s: report once and go on rather than hang */
            smg_log("[rsx] frame %u not done after 1 s (label %u)\n", frame, *gFrameLabel);
            if (*gFrameLabel == 0 && frame <= 3) video_cfg_reset(); /* nothing ever drawn: the next start uses the defaults */
            break;
        }
    }
    gLabGpuWaitUs += sysGetSystemTime() - t;
    gGpuWaitUs += sysGetSystemTime() - t;
    gGpuWaitFrames++;
}
/* Before frame gFrames + 1: the frame before last is done. */
static void wait_for_flip(void) { wait_frame_done(gFrames - 1); }

/* The render thread waits here before it takes the render lock: the game thread's registrations go on meanwhile. */
void render_rsx_wait_flip(void) { wait_for_flip(); }

static uint32_t gFrameW, gFrameH;           /* the frame's size (W, H are a target's while one is drawn into) */

static uint32_t gSurfaceOffset, gSurfacePitch; /* the colour surface drawn into */
static void set_surface(void) {
    invalidate_draw_cache();
    gcmSurface s;
    memset(&s, 0, sizeof(s));
    if (!gSurfacePitch) gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    s.colorFormat = GCM_SURFACE_A8R8G8B8; /* the game keeps masks in the frame's alpha (destination-alpha blending) */
    s.colorTarget = GCM_SURFACE_TARGET_0;
    s.colorLocation[0] = GCM_LOCATION_RSX;
    s.colorOffset[0] = gSurfaceOffset;
    s.colorPitch[0] = gSurfacePitch;
    for (int i = 1; i < 4; i++) {
        s.colorLocation[i] = GCM_LOCATION_RSX;
        s.colorPitch[i] = 64;
    }
    s.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    s.depthLocation = GCM_LOCATION_RSX;
    s.depthOffset = gTargetDepthPitch ? gTargetDepthOffset : gDepthOffset;
    s.depthPitch = gTargetDepthPitch ? gTargetDepthPitch : gDepthPitch;
    s.type = GCM_SURFACE_TYPE_LINEAR;
    s.antiAlias = GCM_SURFACE_CENTER_1;
    s.width = (u16)W;
    s.height = (u16)H;
    rsxSetSurface(ctx, &s);
    float scale[4] = {W * 0.5f, H * -0.5f, 0.5f, 0.0f}, offset[4] = {W * 0.5f, H * 0.5f, 0.5f, 0.0f};
    rsxSetViewport(ctx, 0, 0, (u16)W, (u16)H, 0.0f, 1.0f, scale, offset);
    gDepthNear = 0.0f, gDepthFar = 1.0f;
    for (int i = 0; i < 8; i++) rsxSetViewportClip(ctx, i, W, H);
    rsxSetScissor(ctx, 0, 0, (u16)W, (u16)H);
}

/* Power-of-two sizes go up swizzled (the RSX repeats and mirrors only those); others linear, rows at 64-byte pitch,
   and those always clamp. */
/* Uploads through the RSX's own DMA: textures and mesh copies used to be written into RSX memory by the PPU, a word
   at a time and (for swizzled textures) in scattered order: uncached stores to video memory, 60-270 ms for one big
   texture on its first draw, the stutter on entering a scene. Now the PPU fills a staging ring in ordinary cached
   main memory (mapped for the RSX), and the RSX copies it into place in command order (the M2MF engine, with the
   explicit transfer primitives: this SDK's rsxSetTransferData loops forever), then waits for idle so the draws after
   see it. A label carries each copy's ticket: the ring is reused from its start once the RSX has passed them all. */
#define UPLOAD_LABEL 192 /* 192-199 free (frame 200, probes 201, skinning 64-191 and 202-253) */
#define STAGE_BYTES (2u << 20) /* main memory: 8 MB of it ran a galaxy load out of memory (2026-11-27); a wrap waits for the RSX */
static uint8_t* gStage;
static uint32_t gStageIo, gStageHead, gUploadTicket, gStageOff, gStageWraps, gStagedCopies, gDirectCopies;
static uint64_t gStagedBytes, gUploadPrepNs;
static volatile uint32_t* gUploadLabel;
int gStageWaitAll;
typedef struct { uint32_t start, ticket, lap; } StageRec;
#define STAGE_RECS 4096u
static StageRec gStageRecs[STAGE_RECS];
static uint32_t gStageRecFirst, gStageRecCount, gStageLap, gStageWaits;
static uint64_t gStageWaitNs;
/* Until the RSX has passed copy `ticket`; 0 (staging off) if it does not within 250 ms. */
static int stage_wait(uint32_t ticket) {
    if ((int32_t)(*gUploadLabel - ticket) >= 0) return 1;
    const uint64_t t0 = smg_now_ns(), until = t0 + 250000000ull;
    mesh_async_fence(); rsxFlushBuffer(ctx);
    gStageWaits++;
    while ((int32_t)(*gUploadLabel - ticket) < 0) {
        if (smg_now_ns() > until) {
            smg_log("[upload] the RSX did not reach upload %u (at %u): staging off\n", ticket, *gUploadLabel);
            gStageOff = 1;
            return 0;
        }
        sysUsleep(20);
    }
    gStageWaitNs += smg_now_ns() - t0;
    return 1;
}
/* opt stageover 1 (2026-12-29): when the ring would wait for a copy the RSX has not reached (a burst of more than the
   ring in one frame: Honeyhive's title card made four 512 KB font sheets with other textures, 2.2 MB, and waited 14 ms
   for that frame's own first copies), the bytes go to an overflow block instead: 1 MB pages mapped for the RSX, taken
   only then and given back once the RSX has passed its last copy and it has gone unused for 3 frames. */
#define OVER_BYTES (2u << 20)
int gStageOver = 1; /* on since lab164: Honeyhive title card 30-35 ms -> no spike, ring waits 0 */
static uint8_t* gOver;
static uint32_t gOverIo, gOverSize, gOverHead, gOverLast, gOverFrame, gOverUses, gOverAllocs, gOverFails;
static uint64_t gOverBytes;
static uint8_t* over_take(uint32_t bytes, uint32_t* io) {
    if (!gOver) {
        const uint32_t size = bytes > OVER_BYTES ? (bytes + 0xFFFFFu) & ~0xFFFFFu : OVER_BYTES;
        sys_mem_addr_t a = 0;
        if (sysMemoryAllocate(size, SYS_MEMORY_PAGE_SIZE_1M, &a) != 0 || !a) { gOverFails++; return NULL; }
        if (gcmMapMainMemory((void*)(uintptr_t)a, size, &gOverIo)) { sysMemoryFree(a); gOverFails++; return NULL; }
        gOver = (uint8_t*)(uintptr_t)a, gOverSize = size, gOverHead = 0, gOverAllocs++;
    }
    if (gOverHead + bytes > gOverSize) {
        if ((int32_t)(*gUploadLabel - gOverLast) < 0) return NULL; /* still read: the ring's wait instead */
        gOverHead = 0;
    }
    if (gOverHead + bytes > gOverSize) return NULL;
    uint8_t* p = gOver + gOverHead;
    *io = gOverIo + gOverHead;
    gOverHead += bytes, gOverUses++, gOverBytes += bytes, gOverFrame = gFrames;
    return p;
}
static int over_owns(uint32_t io) { return gOver && io >= gOverIo && io < gOverIo + gOverSize; }
static void over_release(void) { /* frame begin */
    if (!gOver || gFrames - gOverFrame < 3 || (int32_t)(*gUploadLabel - gOverLast) < 0) return;
    gcmUnmapIoAddress(gOverIo);
    sysMemoryFree((sys_mem_addr_t)(uintptr_t)gOver);
    gOver = NULL, gOverSize = 0;
}
static uint8_t* stage_take(uint32_t bytes, uint32_t* io) {
    if (gStageOff) return NULL;
    if (!gStage) {
        FILE* off = fopen("/dev_hdd0/game/SMGP00001/USRDIR/no_dma_upload", "rb"); /* the old way, without a new build */
        if (off) {
            fclose(off);
            gStageOff = 1;
            smg_log("[upload] USRDIR/no_dma_upload: uploads written by the PPU\n");
            return NULL;
        }
        gStage = (uint8_t*)memalign(1u << 20, STAGE_BYTES);
        if (!gStage || gcmMapMainMemory(gStage, STAGE_BYTES, &gStageIo)) {
            free(gStage);
            gStage = NULL, gStageOff = 1;
            smg_log("[upload] no staging ring: uploads written by the PPU\n");
            return NULL;
        }
        gUploadLabel = (volatile uint32_t*)gcmGetLabelAddress(UPLOAD_LABEL);
        *gUploadLabel = 0;
        smg_log("[upload] %u KB staging ring, RSX DMA uploads\n", STAGE_BYTES >> 10);
    }
    bytes = (bytes + 127u) & ~127u;
    if (bytes > STAGE_BYTES) return NULL;
    if (!gStageWaitAll && gStageOver) {
        uint32_t lap = gStageLap, to = gStageHead + bytes;
        if (to > STAGE_BYTES) lap++, to = bytes;
        for (uint32_t k = 0; k < gStageRecCount; k++) {
            const StageRec* r = &gStageRecs[(gStageRecFirst + k) % STAGE_RECS];
            if (r->lap == lap || (r->lap + 1 == lap && r->start >= to)) break;
            if ((int32_t)(*gUploadLabel - r->ticket) < 0) {
                uint8_t* p = over_take(bytes, io);
                if (p) return p;
                break;
            }
        }
    }
    if (!gStageWaitAll) {
        /* Only the copies whose bytes the new ones overwrite must be done (oldest first; a later ticket done means all
           before it are): the wrap no longer waits for the RSX to finish every copy so far, this frame's too (38 waits
           per 600 frames in Freezy Flake, whose snow sends two textures a frame). opt stagewaitall 1: the old way. */
        if (gStageHead + bytes > STAGE_BYTES) gStageHead = 0, gStageLap++, gStageWraps++;
        const uint32_t from = gStageHead, to = gStageHead + bytes;
        while (gStageRecCount) {
            const StageRec* r = &gStageRecs[gStageRecFirst];
            if (r->lap == gStageLap) break;
            if (r->lap + 1 == gStageLap && r->start >= to) break;
            if (!stage_wait(r->ticket)) return NULL;
            gStageRecFirst = (gStageRecFirst + 1) % STAGE_RECS, gStageRecCount--;
        }
        (void)from;
        uint8_t* p = gStage + gStageHead;
        *io = gStageIo + gStageHead;
        gStageHead += bytes;
        return p;
    }
    if (gStageHead + bytes > STAGE_BYTES) {
        /* The ring wraps: every copy staged so far must be done. */
        mesh_async_fence(); rsxFlushBuffer(ctx);
        const uint64_t until = smg_now_ns() + 250000000ull;
        while ((int32_t)(*gUploadLabel - gUploadTicket) < 0) {
            if (smg_now_ns() > until) {
                smg_log("[upload] the RSX did not reach upload %u (at %u): staging off\n", gUploadTicket, *gUploadLabel);
                gStageOff = 1;
                return NULL;
            }
            sysUsleep(100);
        }
        gStageHead = 0, gStageWraps++;
        gStageLap++, gStageRecCount = 0; /* every copy is done */
    }
    uint8_t* p = gStage + gStageHead;
    *io = gStageIo + gStageHead;
    gStageHead += bytes;
    return p;
}
/* opt swizrsx 1 (2026-12-29): a power-of-two texture's level goes to the ring in rows as it is (one memcpy) and the
   RSX's 2D engine swizzles it into place (rsxSetConvertSwizzleFormat: 1:1 scaled-image blits into a swizzled surface,
   1024 x 1024 blocks): the PPU's tiled swizzle (~4 ms a MB) leaves. Rows y0.. of a dst texture w x h from the ring at
   src. opt swizcheck 1: the first 8 compared with the PPU's swizzle once the RSX is done. */
int gSwizRsx = 1, gSwizCheck; /* on since lab160: bit-exact against the PPU swizzle on 32x32 .. 1024x512, 128x2048, 512x2048 (swizcheck) */
static uint32_t gSwizRsxCount, gSwizChecks;
static void stage_finish(uint32_t src, uint32_t bytes);
static void stage_swizzle_bpp(uint32_t dst, uint32_t src, uint32_t w, uint32_t h, uint32_t y0, uint32_t rows, uint32_t bpp) {
    __asm__ volatile("sync" ::: "memory");
    rsxSetConvertSwizzleFormat(ctx, dst, w, h, 0, y0, src, w * bpp, 0, 0, w, rows, bpp, GCM_TRANSFER_MAIN_TO_LOCAL);
    stage_finish(src, w * rows * bpp);
}
static void stage_swizzle(uint32_t dst, uint32_t src, uint32_t w, uint32_t h, uint32_t y0, uint32_t rows) {
    stage_swizzle_bpp(dst, src, w, h, y0, rows, 4);
}
static void stage_copy(uint32_t dst, uint32_t src, uint32_t bytes) {
    __asm__ volatile("sync" ::: "memory"); /* the staged bytes before the commands that read them */
    enum { LINE = 8192 };
    uint32_t done = 0;
    while (bytes - done >= LINE) {
        uint32_t lines = (bytes - done) / LINE;
        if (lines > 2047) lines = 2047;
        rsxSetTransferDataMode(ctx, GCM_TRANSFER_MAIN_TO_LOCAL);
        rsxSetTransferDataFormat(ctx, LINE, LINE, LINE, lines, 1, 1);
        rsxSetTransferDataOffset(ctx, dst + done, src + done);
        done += lines * LINE;
    }
    if (bytes > done) {
        const uint32_t rest = bytes - done;
        rsxSetTransferDataMode(ctx, GCM_TRANSFER_MAIN_TO_LOCAL);
        rsxSetTransferDataFormat(ctx, rest, rest, rest, 1, 1, 1);
        rsxSetTransferDataOffset(ctx, dst + done, src + done);
    }
    stage_finish(src, bytes);
}
static void stage_finish(uint32_t src, uint32_t bytes) {
    rsxSetWaitForIdle(ctx);
    rsxSetWriteBackendLabel(ctx, UPLOAD_LABEL, ++gUploadTicket);
    gStagedCopies++, gStagedBytes += bytes;
    if (over_owns(src)) { gOverLast = gUploadTicket; return; }
    {
        if (gStageRecCount == STAGE_RECS) {
            /* Full: the oldest record goes, once its copy is done. */
            if (!stage_wait(gStageRecs[gStageRecFirst].ticket)) return;
            gStageRecFirst = (gStageRecFirst + 1) % STAGE_RECS, gStageRecCount--;
        }
        StageRec* r = &gStageRecs[(gStageRecFirst + gStageRecCount++) % STAGE_RECS];
        r->start = src - gStageIo, r->ticket = gUploadTicket, r->lap = gStageLap;
    }
}
/* Swizzle into cached memory: the address is the x part OR the y part, each from a table built once per size. */
static void tex_swizzle_cached(const uint8_t* src, uint32_t* dst, uint32_t w, uint32_t h) {
    static uint32_t xs[4096], ys[4096], tw, th;
    if (w > 4096 || h > 4096) { tex_swizzle_rgba(src, dst, w, h); return; }
    if (tw != w || th != h) {
        for (uint32_t x = 0; x < w; x++) xs[x] = tex_morton(x, 0, w, h);
        for (uint32_t y = 0; y < h; y++) ys[y] = tex_morton(0, y, w, h);
        tw = w, th = h;
    }
    const uint32_t* s32 = (const uint32_t*)src;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t* const row = dst + ys[y];
        const uint32_t* const in = s32 + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) row[xs[x]] = in[x];
    }
}
/* One-channel texels the game writes (L8: r = g = b = a = l; the snow floors' depths, every frame) straight to swizzled
   RGBA words: the bytes the decode-then-swizzle way makes, in one pass and without the decoded copy. */
static void tex_swizzle_l8(const uint8_t* src, uint32_t* dst, uint32_t w, uint32_t h) {
    static uint32_t xs[4096], ys[4096], tw, th;
    if (tw != w || th != h) {
        for (uint32_t x = 0; x < w; x++) xs[x] = tex_morton(x, 0, w, h);
        for (uint32_t y = 0; y < h; y++) ys[y] = tex_morton(0, y, w, h);
        tw = w, th = h;
    }
    for (uint32_t y = 0; y < h; y++) {
        uint32_t* const row = dst + ys[y];
        const uint8_t* const in = src + (size_t)y * w;
        for (uint32_t x = 0; x < w; x++) row[xs[x]] = (uint32_t)in[x] * 0x01010101u;
    }
}
int gRgbaMips = 2; /* 2 since lab287 (2026-12-31): disc RGBA textures with their mip chains (Gusty's cloud sea mask
   aliased into grain without them); made textures stay one level (rgbamips 1 hung Good Egg). 0 = one level as before. */
int gL8FastOff, gGlareDump, gSwizTileOff, gMipStreamOff;
int gEnhMips; /* opt enhmips 1: Nebula's enhanced mipmaps (upload_dxt1) */
int gRingFast = 1; /* opt ringfast 0: the translated ocean_ring program, not the hand-tuned ocean_ring_fast. On since lab267
   (2026-12-30): lab214's lost light lines were cgcomp's swizzle bug ("|R0.y|" read as yxxx); with the fixed cgcomp the
   lines and shading match (Sea Slide shots, refraction wobble shifted by rounding only), the sea's big draw 4.2 -> 2.4 ms. */
static uint32_t gEnhReads;
static uint32_t gMipStreamed;
/* A texture with mip levels (opt rgbamips 1) without a whole-size copy (opt mipstreamoff 1: as before). The old ways took
   a w*h*4 working copy, and past the ring's half a second whole chain in cached memory: 9 MB of passing blocks for a
   1024x1024 picture, which left the heap holding 3.5 MB more from the system, and the part-1 replay (lab209, pcfix 3 +
   rgbamips 1) ran out of memory entering Gusty Garden (2026-12-29). Here level 0 goes from the texels through the ring
   (whole, or in min x min squares as the one-level way), the next levels from one quarter-size buffer, a ring piece at a
   time. 0 (nothing sent) when it cannot: the caller then takes the old way. */
static int upload_mip_stream(const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t levels, const RTexture* source, uint32_t dst) {
    const uint32_t half = STAGE_BYTES / 2, b0 = w * h * 4, S = w < h ? w : h;
    const uint32_t hw = w > 1 ? w / 2 : 1, hh = h > 1 ? h / 2 : 1;
    if (levels < 2 || (size_t)hw * hh * 4 > half || (b0 > half && ((size_t)S * S * 4 > half || S < 4))) return 0;
    uint8_t* buf = (uint8_t*)smg_big_alloc((size_t)hw * hh * 4);
    if (!buf) return 0;
    uint32_t io = 0;
    if (b0 <= half) {
        uint8_t* st = stage_take(b0, &io);
        if (!st) { smg_big_free(buf); return 0; }
        tex_swizzle_cached(rgba, (uint32_t*)st, w, h);
        stage_copy(dst, io, b0);
    } else {
        const uint32_t sq = S * S * 4, count = (w / S) * (h / S), per = half / sq;
        for (uint32_t first = 0; first < count; first += per) {
            const uint32_t k = count - first < per ? count - first : per;
            uint8_t* st = stage_take(k * sq, &io);
            if (!st) { smg_big_free(buf); return 0; }
            tex_swizzle_squares(rgba, st, w, h, first, k);
            stage_copy(dst + first * sq, io, k * sq);
        }
    }
    tex_downsample_to(rgba, buf, w, h);
    uint32_t mw = hw, mh = hh, mip = 1;
    size_t offset = b0;
    while (mip < levels) {
        const size_t rest = tex_mip_bytes(mw, mh, levels - mip);
        const uint32_t n = rest <= half ? levels - mip : 1;
        const uint32_t chunk = (uint32_t)(n == 1 ? (size_t)mw * mh * 4 : rest);
        uint8_t* st = stage_take(chunk, &io);
        if (!st) { smg_big_free(buf); return 0; }
        uint32_t at = 0;
        for (uint32_t k = 0; k < n; k++, mip++) {
            uint8_t* authored = source && source->width == w && source->height == h ? render_texture_decode_level(source, mip) : NULL;
            if (authored) { memcpy(buf, authored, (size_t)mw * mh * 4); smg_big_free(authored); gAuthoredMipLevels++; }
            tex_swizzle_cached(buf, (uint32_t*)(st + at), mw, mh);
            at += mw * mh * 4;
            if (mip + 1 < levels) tex_downsample_rgba(buf, mw, mh);
            mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
        }
        stage_copy(dst + (uint32_t)offset, io, chunk);
        offset += chunk;
    }
    smg_big_free(buf);
    gMipStreamed++;
    return 1;
}
static uint32_t gSwizTiled; /* opt l8fastoff 1: L8 texels decoded to RGBA first, as before */
static uint32_t gRgbaMipTextures, gL8Fast;
static int upload_any(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, const RTexture* source, const uint8_t* l8);
static int stage_wait(uint32_t ticket);
static void swiz_check(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t bytes) {
    if (!gSwizCheck || gSwizChecks >= 8 || (gSwizCheck == 2 && bytes < (1u << 20)) || (gSwizCheck == 3 && w <= 1024 && h <= 1024)) return; /* 2: big ones only, 3: a side over 1024 */
    gSwizChecks++;
    uint8_t* want = (uint8_t*)smg_big_alloc(bytes);
    if (want && stage_wait(gUploadTicket)) {
        tex_swizzle_tiled(rgba, want, w, h);
        const volatile uint8_t* got = (const volatile uint8_t*)t->pixels;
        uint32_t differ = 0, first = 0xffffffffu;
        for (uint32_t i = 0; i < bytes; i++)
            if (got[i] != want[i]) { differ++; if (first == 0xffffffffu) first = i; }
        smg_log("[swizrsx] check %ux%u: %u of %u bytes differ (first at %u)\n", w, h, differ, bytes, first);
    }
    smg_big_free(want);
}
static int upload(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, const RTexture* source) { return upload_any(t, rgba, w, h, source, NULL); }
static int upload_any(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, const RTexture* source, const uint8_t* l8) {
#ifndef SMG_LINEAR_TEXTURES
/* 0: power-of-two textures swizzled (the RSX's texture cache reads them far better than linear ones). Linear did not
   change the Sun's glare on the console; the water's trouble was the mip chains (SMG_TEXTURE_MIPS), kept off. */
#define SMG_LINEAR_TEXTURES 0
#endif
    /* gRgbaMips (opt rgbamips 1, textures made after it): the levels below the first for textures that are not block
       compressed too, the disc's own where the record has them (render_texture_decode_level), else halved; a draw reads
       them only where the game's material asks for a mip filter, within its own limits. Off: one level (since
       2026-11-26, when the mip chains were suspected of the water's trouble). */
    int pot = !SMG_LINEAR_TEXTURES && w && h && !(w & (w - 1)) && !(h & (h - 1));
    /* tiled: one level swizzled straight from the texels, a tile at a time with the output in order (texture_layout.h
       tex_swizzle_tiled; opt swiztileoff 1: through the level copy and the scattered word stores, as before). The PPU
       made textures at 126-167 MB/s that way (lab143: 144 ms for one galaxy's 18 MB). */
    /* wantMips: a chain for every power-of-two texture (opt rgbamips 1), or for one whose record holds the cook's generated
       levels under opt enhmips 1 (read only as Nebula's enhanced mipmaps would: texture_key) */
    const NebulaTexture* srcRec = source && source->source && source->source_format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(source->source) : NULL;
    const int srcGenerated = srcRec && (srcRec->flags & NEBULA_TEXTURE_GENERATED_LEVELS) && srcRec->levels > 1;
    /* opt rgbamips 2 (2026-12-30): the disc's textures only, not one the game makes while running (Good Egg remakes a
       128x2048 one every frame: with a chain for it, rgbamips 1 hung there at frame ~1530 every time, lab232-251) */
    const int madeTex = srcRec && srcRec->source_format == NEBULA_TEXTURE_MADE;
    const int wantMips = pot && ((gRgbaMips == 1 || (gRgbaMips == 2 && !madeTex)) || (gEnhMips && srcGenerated));
    t->generated = 0;
    const int tiled = pot && !gSwizTileOff && !wantMips && !l8 && w >= 4 && h >= 4 && w <= 4096 && h <= 4096;
    /* mipStream: upload_mip_stream, which needs no whole-size working copy (tried first; the old ways if it cannot). */
    const int mipStream = wantMips && !gMipStreamOff && !gStageOff && w >= 2 && h >= 2;
    uint8_t* level = pot && !l8 && !tiled && !mipStream ? (uint8_t*)smg_big_alloc((size_t)w * h * 4) : NULL; /* the one-pass L8 way needs none */
    if (pot && !level && !l8 && !tiled && !mipStream) pot = 0;
    uint32_t levels = pot && wantMips ? tex_mip_count(w, h) : 1;
    if (levels > 1) gRgbaMipTextures++;
    uint32_t pitch = pot ? 0 : (w * 4 + 63) & ~63u;
    RENDER_AT("rsx: texture upload (w, h)", w, h);
    if (rgba && (gUploads < 64 || w * h >= 512 * 512)) {
        const uint8_t* c = rgba + ((size_t)(h / 2) * w + w / 2) * 4;
        const NebulaTexture* rec = source && source->source && source->source_format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(source->source) : NULL;
        smg_log("[rsx] texture %ux%u %s, centre rgba %u %u %u %u, corner %u %u %u %u; source format %u layout %d gx %d levels %d, frame %u\n", w, h, pot ? "swizzled" : "linear", c[0], c[1], c[2], c[3],
                rgba[0], rgba[1], rgba[2], rgba[3], source ? source->source_format : 0, rec ? (int)rec->layout : -1, rec ? (int)rec->source_format : -1, rec ? (int)rec->levels : -1, gFrames);
    }
    uint32_t bytes = pot ? (uint32_t)tex_mip_bytes(w, h, levels) : pitch * h;
    RENDER_AT("rsx: texture, RSX memory (w, h)", w, h);
    const uint64_t allocStart = smg_now_ns();
    t->pixels = NULL;
    for (uint32_t k = 0; k < gRecycleCount; k++)
        if (gRecycle[k].bytes == bytes) {
            t->pixels = (uint32_t*)gRecycle[k].p;
            gRecycle[k] = gRecycle[--gRecycleCount];
            gRecycleHits++;
            break;
        }
    if (!t->pixels) t->pixels = (uint32_t*)rsxMemalign(128, bytes);
    gTexAllocNs += smg_now_ns() - allocStart;
    if (!t->pixels && pot) {
        /* Mips must not make an otherwise loadable scene lose its textures. */
        pot = 0, levels = 1, pitch = (w * 4 + 63) & ~63u;
        bytes = pitch * h;
        t->pixels = (uint32_t*)rsxMemalign(128, bytes);
        static uint32_t sNoMips;
        if (sNoMips++ < 20) smg_log("[rsx] mip allocation failed for %ux%u; using linear fallback\n", w, h);
    }
    if (!t->pixels) {
        static uint32_t sNoRoom;
        if (sNoRoom++ < 20) smg_log("[rsx] out of RSX memory for a %ux%u texture (%u times)\n", w, h, sNoRoom);
        smg_big_free(level);
        return 0;
    }
    gUploads++;
    gUploadBytes += bytes;
    t->alloc_bytes = bytes;
    RENDER_AT("rsx: texture, memory taken (bytes, pot)", bytes, pot);
    const uint64_t prepStart = smg_now_ns();
    uint32_t dstOffset = 0, stageIo = 0;
    const int mapped = !rsxAddressToOffset(t->pixels, &dstOffset);
    uint8_t* staged = !mapped || (mipStream && levels > 1) ? NULL : stage_take(bytes, &stageIo);
    RENDER_AT("rsx: texture, staging taken (staged, levels)", staged != NULL, levels);
    uint8_t* expanded = NULL;
    if (l8 && !(staged && pot && levels == 1)) {
        /* Not the one-pass case: decoded here, then the usual way. */
        expanded = (uint8_t*)smg_big_alloc((size_t)w * h * 4);
        if (pot && !level && !mipStream) level = (uint8_t*)smg_big_alloc((size_t)w * h * 4);
        if (!expanded || (pot && !level && !mipStream)) {
            smg_big_free(expanded);
            queue_free(t->pixels);
            t->pixels = NULL;
            smg_big_free(level);
            return 0;
        }
        for (size_t i = 0; i < (size_t)w * h; i++) memset(expanded + i * 4, l8[i], 4);
        rgba = expanded, l8 = NULL;
    }
    RENDER_AT("rsx: texture, copying (w, h)", w, h);
    if (mipStream && levels > 1 && mapped && !l8 && upload_mip_stream(rgba, w, h, levels, source, dstOffset)) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 1, staged != NULL);
        /* sent */
    } else if (mipStream && levels > 1 && !level && !(level = (uint8_t*)smg_big_alloc((size_t)w * h * 4))) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 2, staged != NULL);
        /* the old ways need the working copy: none to be had, so level 0 only (the levels below as allocated) */
        gDirectCopies++;
        tex_swizzle_rgba(rgba, (volatile uint32_t*)t->pixels, w, h);
    } else if (staged && l8) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 3, staged != NULL);
        tex_swizzle_l8(l8, (uint32_t*)staged, w, h);
        stage_copy(dstOffset, stageIo, bytes);
        gL8Fast++;
    } else if (staged && tiled && gSwizRsx && w >= 16 && h >= 4 && w <= 4096 && h <= 4096) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 4, staged != NULL);
        memcpy(staged, rgba, bytes);
        stage_swizzle(dstOffset, stageIo, w, h, 0, h);
        gSwizRsxCount++;
        swiz_check(t, rgba, w, h, bytes);
    } else if (staged && tiled) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 5, staged != NULL);
        tex_swizzle_tiled(rgba, staged, w, h);
        stage_copy(dstOffset, stageIo, bytes);
        gSwizTiled++;
    } else if (staged) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 6, staged != NULL);
        if (pot) {
            memcpy(level, rgba, (size_t)w * h * 4);
            uint32_t mw = w, mh = h;
            size_t offset = 0;
            for (uint32_t mip = 0; mip < levels; ++mip) {
                uint8_t* authored = mip && source && source->width==w && source->height==h ? render_texture_decode_level(source,mip) : NULL;
                if(authored) {memcpy(level,authored,(size_t)mw*mh*4);smg_big_free(authored);gAuthoredMipLevels++;}
                tex_swizzle_cached(level, (uint32_t*)(staged + offset), mw, mh);
                offset += (size_t)mw * mh * 4;
                if (mip + 1 < levels) tex_downsample_rgba(level, mw, mh);
                mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
            }
        } else {
            for (uint32_t y = 0; y < h; ++y) memcpy(staged + (size_t)y * pitch, rgba + (size_t)y * w * 4, w * 4);
        }
        stage_copy(dstOffset, stageIo, bytes);
    } else if (tiled && !gStageOff && gSwizRsx && bytes > STAGE_BYTES / 2 && w >= 16 && w * 4 * 4 <= STAGE_BYTES / 2) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 7, staged != NULL);
        /* too big for the ring at once: rows in pieces, each swizzled into its place by the RSX */
        const uint32_t per = (STAGE_BYTES / 2) / (w * 4);
        int ok = 1;
        for (uint32_t y0 = 0; y0 < h && ok; y0 += per) {
            const uint32_t rows = h - y0 < per ? h - y0 : per;
            uint32_t io = 0;
            RENDER_AT("rsx: texture rows in pieces, staging (y0, rows)", y0, rows);
            uint8_t* st = stage_take(rows * w * 4, &io);
            if (!st) { ok = 0; break; }
            RENDER_AT("rsx: texture rows in pieces, copy (y0, rows)", y0, rows);
            memcpy(st, rgba + (size_t)y0 * w * 4, (size_t)rows * w * 4);
            stage_swizzle(dstOffset, io, w, h, y0, rows);
        }
        if (!ok) {
            gDirectCopies++;
            tex_swizzle_rgba(rgba, (volatile uint32_t*)t->pixels, w, h);
        } else swiz_check(t, rgba, w, h, bytes);
        gSwizRsxCount++;
    } else if (tiled && !gStageOff && bytes > STAGE_BYTES / 2 &&
               (uint64_t)(w < h ? w : h) * (w < h ? w : h) * 4 <= STAGE_BYTES / 2) {
        /* Too big for the ring at once: its min x min squares (consecutive in the output) straight into ring pieces,
           no whole-texture copy in between. */
        const uint32_t S = w < h ? w : h, sq = S * S * 4, count = (w / S) * (h / S), per = (STAGE_BYTES / 2) / sq;
        int ok = 1;
        for (uint32_t first = 0; first < count && ok; first += per) {
            const uint32_t k = count - first < per ? count - first : per;
            uint32_t io = 0;
            uint8_t* st = stage_take(k * sq, &io);
            if (!st) { ok = 0; break; }
            tex_swizzle_squares(rgba, st, w, h, first, k);
            stage_copy(dstOffset + first * sq, io, k * sq);
        }
        if (!ok) {
            /* the ring stopped (staging off): the rest the old way, word by word into RSX memory */
            gDirectCopies++;
            tex_swizzle_rgba(rgba, (volatile uint32_t*)t->pixels, w, h);
        }
        gSwizTiled++;
    } else if (pot && !gStageOff && bytes > STAGE_BYTES / 2) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 8, staged != NULL);
        if (!level) level = (uint8_t*)smg_big_alloc((size_t)w * h * 4);
        /* Too big for the staging ring at once (a 512x2048 texture is 4 MB): swizzled in cached memory, then copied by the
           RSX in pieces through the ring. Written into RSX memory by the PPU a word at a time it took 100-270 ms (the
           [spike] lines, 2026-11-28). */
        uint8_t* whole = level ? (uint8_t*)smg_big_alloc(bytes) : NULL;
        if (whole) {
            memcpy(level, rgba, (size_t)w * h * 4);
            uint32_t mw = w, mh = h;
            size_t offset = 0;
            for (uint32_t mip = 0; mip < levels; ++mip) {
                tex_swizzle_cached(level, (uint32_t*)(whole + offset), mw, mh);
                offset += (size_t)mw * mh * 4;
                if (mip + 1 < levels) tex_downsample_rgba(level, mw, mh);
                mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
            }
            const uint32_t piece = STAGE_BYTES / 2;
            int ok = 1;
            for (uint32_t at = 0; at < bytes && ok; at += piece) {
                const uint32_t n = bytes - at < piece ? bytes - at : piece;
                uint32_t io = 0;
                uint8_t* st = stage_take(n, &io);
                if (!st) { ok = 0; break; }
                memcpy(st, whole + at, n);
                stage_copy(dstOffset + at, io, n);
            }
            if (!ok) {
                gDirectCopies++;
                for (uint32_t at = 0; at < bytes; at += 4) { uint32_t v; memcpy(&v, whole + at, 4); ((volatile uint32_t*)t->pixels)[at / 4] = v; }
            }
            smg_big_free(whole);
        } else goto direct_pot;
    } else if (pot) {
        RENDER_AT("rsx: texture copy branch (n, staged)", 9, staged != NULL);
    direct_pot:
        gDirectCopies++;
        if (!level) level = (uint8_t*)smg_big_alloc((size_t)w * h * 4);
        if (!level) { tex_swizzle_rgba(rgba, (volatile uint32_t*)t->pixels, w, h); goto direct_done; }
        memcpy(level, rgba, (size_t)w * h * 4);
        uint32_t mw = w, mh = h;
        size_t offset = 0;
        for (uint32_t mip = 0; mip < levels; ++mip) {
            uint8_t* authored = mip && source && source->width==w && source->height==h ? render_texture_decode_level(source,mip) : NULL;
            if(authored) {memcpy(level,authored,(size_t)mw*mh*4);smg_big_free(authored);gAuthoredMipLevels++;}
            tex_swizzle_rgba(level, (volatile uint32_t*)((uint8_t*)t->pixels + offset), mw, mh);
            offset += (size_t)mw * mh * 4; /* packed levels have no inter-level padding */
            if (mip + 1 < levels) tex_downsample_rgba(level, mw, mh);
            mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
        }
    } else {
        RENDER_AT("rsx: texture copy branch (n, staged)", 10, staged != NULL);
        gDirectCopies++;
        for (uint32_t y = 0; y < h; ++y)
            memcpy((uint8_t*)t->pixels + y * pitch, rgba + (size_t)y * w * 4, w * 4);
    }
direct_done:
    gUploadPrepNs += smg_now_ns() - prepStart;
    smg_big_free(level);
    smg_big_free(expanded);
    memset(&t->image, 0, sizeof(t->image));
    t->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | (pot ? GCM_TEXTURE_FORMAT_SWZ : GCM_TEXTURE_FORMAT_LIN);
    t->image.mipmap = (uint8_t)levels;
    t->generated = srcGenerated && levels > 1 && !gRgbaMips;
    t->image.dimension = GCM_TEXTURE_DIMS_2D;
    t->image.location = GCM_LOCATION_RSX;
    t->image.depth = 1;
    t->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_R_SHIFT);
    t->image.width = (u16)w;
    t->image.height = (u16)h;
    t->image.pitch = pitch;
    if (rsxAddressToOffset(t->pixels, &t->image.offset)) return 0;
    if (gUploads < 40) smg_log("[rsx] texture %ux%u at %p, RSX offset 0x%08x, pitch %u, format 0x%02x\n", w, h, (void*)t->pixels, t->image.offset, pitch, t->image.format);
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    return 1;
}

/* A BLOCK4 record (DXT1's blocks, little-endian colours, as PC and PS3 DXT data are) straight to RSX memory: power-of-two
   sizes only, the blocks in row order (2D DXT data is laid out the same with or without the swizzle bit), the disc's own
   mip levels after level 0 (not the cook's generated ones). Debug: mips off (level 0 only). */
int gDxtMipsOff;
/* opt enhmips 1 (Nebula's enhanced mipmaps, render_config.h enhanced_mipmaps; default off, as there): textures whose levels
   below the first the cook generated keep them, and a draw reads them where Nebula's TextureStore::samples_generated
   does: minified linearly with no mip filter asked, repeating both ways, 64 texels or more on a side. The Wii has level 0
   only there; at 1080p the far tiles of the seas of clouds (Good Egg, Gusty Garden, Hurry-Scurry) shimmer to grain and
   stripes without them (2026-12-29). Elsewhere a draw reads level 0 alone, as on the Wii. (gEnhMips: above.) */
static uint32_t gDxtUploads, gDxtBytes;
static int upload_dxt1(GpuTexture* t, const RTexture* source) {
    const NebulaTexture* rec = nebula_texture_record(source->source);
    if (!rec) return 0;
    const uint32_t w = rec->width, h = rec->height;
    const int dxt5 = rec->layout == 0x83u; /* LAYOUT_DXT5 (render_core.c encode_record): 16-byte blocks */
    const uint32_t block = dxt5 ? 16u : 8u;
    const int generated = (rec->flags & NEBULA_TEXTURE_GENERATED_LEVELS) != 0;
    uint32_t levels = (gDxtMipsOff || (generated && !gEnhMips)) ? 1 : rec->levels;
    if (levels < 1) levels = 1;
    if (levels > tex_mip_count(w, h)) levels = tex_mip_count(w, h);
    uint32_t bytes = 0;
    for (;;) {
        bytes = 0;
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            bytes += ((lw + 3) / 4) * ((lh + 3) / 4) * block;
        }
        if (levels == 1 || bytes <= source->source_size - NEBULA_TEXTURE_HEADER) break;
        levels--;
    }
    if (bytes > source->source_size - NEBULA_TEXTURE_HEADER) return 0;
    const uint8_t* blocks = source->source + NEBULA_TEXTURE_HEADER;
    RENDER_AT("rsx: DXT1 texture upload (w, h)", w, h);
    t->pixels = (uint32_t*)rsxMemalign(128, bytes);
    if (!t->pixels) {
        static uint32_t sNoRoom;
        if (sNoRoom++ < 20) smg_log("[rsx] out of RSX memory for a %ux%u DXT1 texture (%u times)\n", w, h, sNoRoom);
        return 0;
    }
    gUploads++, gDxtUploads++;
    gUploadBytes += bytes, gDxtBytes += bytes;
    t->alloc_bytes = bytes;
    const uint64_t prepStart = smg_now_ns();
    uint32_t dstOffset = 0, stageIo = 0;
    uint8_t* staged = rsxAddressToOffset(t->pixels, &dstOffset) ? NULL : stage_take(bytes, &stageIo);
    if (staged) {
        memcpy(staged, blocks, bytes);
        stage_copy(dstOffset, stageIo, bytes);
    } else {
        gDirectCopies++;
        volatile uint32_t* d = (volatile uint32_t*)t->pixels;
        const uint8_t* b = blocks;
        for (uint32_t i = 0; i < bytes / 4; i++) { uint32_t v; memcpy(&v, b + i * 4, 4); d[i] = v; }
    }
    gUploadPrepNs += smg_now_ns() - prepStart;
    memset(&t->image, 0, sizeof(t->image));
    t->image.format = (dxt5 ? GCM_TEXTURE_FORMAT_DXT45 : GCM_TEXTURE_FORMAT_DXT1) | GCM_TEXTURE_FORMAT_SWZ;
    t->image.mipmap = (uint8_t)levels;
    t->generated = generated && levels > 1;
    t->image.dimension = GCM_TEXTURE_DIMS_2D;
    t->image.location = GCM_LOCATION_RSX;
    t->image.depth = 1;
    t->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    t->image.width = (u16)w;
    t->image.height = (u16)h;
    t->image.pitch = 0;
    if (rsxAddressToOffset(t->pixels, &t->image.offset)) return 0;
    if (gDxtUploads <= 8) smg_log("[rsx] %s texture %ux%u, %u levels, %u bytes at RSX offset 0x%08x\n", dxt5 ? "DXT5" : "DXT1", w, h, levels, bytes, t->image.offset);
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    return 1;
}

/* USRDIR/res720 (host.c): the TV's own mode, never 1080p. */
static int gNo1080 = 0; /* unused: the output comes from video.cfg (default 1080p, render_rsx_init falls back to the TV's mode) */
void render_rsx_no_1080(void) { gNo1080 = 1; }

/* The GPU's command pointers: put (what the PPU wrote) and get (what the GPU has read). A get that stays behind put while
   nothing moves is a GPU that stopped. */
void render_rsx_gpu_state(char* out, unsigned size) {
    gcmControlRegister* c = gcmGetControlRegister();
    snprintf(out, size, "GPU put 0x%08x get 0x%08x ref 0x%08x, flip status %d, %u frames shown", c ? c->put : 0, c ? c->get : 0,
             c ? c->ref : 0, (int)gcmGetFlipStatus(), gFrames);
}

/* Resolution from the debug menu: 0 480p, 1 720p, 2 1080p. Applied by the render thread at a frame's start. */
static const uint8_t kModes[3] = {VIDEO_RESOLUTION_480, VIDEO_RESOLUTION_720, VIDEO_RESOLUTION_1080};
static volatile int gResWanted = -1;
static int gResNow = -1;
static uint8_t gAspect;
void render_rsx_want_resolution(int index) { gResWanted = index; }
int render_rsx_resolution(void) { return gResNow; }


/* The frame's colour buffers and depth as tiled regions (the RSX's own layout: faster for its colour and depth units),
   uncompressed so the PPU, the DMA engine (screen probes) and texture reads (frame copies) see them as before. Only
   when a row (width * 4) is already a pitch tiling takes (720p): the rest of the backend counts rows as width * 4. */
static int gTiled;
/* RSX colour/depth surfaces and linear textures need a pitch that is a multiple of 64 bytes: widths go to 16 pixels. */
static uint32_t pitch_safe_w(uint32_t w) { return w & ~15u; }
/* A frame's row pitch: the tiled pitch that holds it (1920 pixels: 8192 bytes, not 7680), so a 1080p frame is a tiled
   region too. Linear surfaces cost the RSX most of its fill rate: the Twilight Princess port measured +91 % at 1080p
   from tiling alone. Until 2026-12-19 only widths whose own pitch is a tiled one (1280) were tiled. USRDIR/no_tile1080
   (gTilePitchOff): rows at width * 4 again. */
int gTilePitchOff;
static uint32_t frame_pitch(uint32_t w) {
    const uint32_t p = w * 4u, t = gTilePitchOff ? 0 : gcmGetTiledPitchSize(p);
    return t >= p ? t : p;
}
static uint32_t frame_bytes(uint32_t w, uint32_t h) { return (frame_pitch(w) * ((h + 63u) & ~63u) + 0xFFFFu) & ~0xFFFFu; }
/* Z-cull on the frame's depth buffer (direction LESS): whole blocks of hidden pixels rejected before shading. On for a
   draw only while it tests depth with LESS, EQUAL or LEQUAL into the frame's own depth buffer; a draw that writes depth
   any other way leaves the culling data unsound, so it is invalidated before the next use (the Twilight Princess port's
   rules, rsxdev_cell.c). Debug: opt zculloff 1. */
int gZcullOff;
int gCullAll; /* measurement: all triangles culled (apply_draw_state) */
int gVpTest;
int gStencilSkipOff;
static int gStencilZero;
static uint32_t gStencilSkipped;
static int gZcBound, gZcOn, gZcDirty = 1;
static uint32_t gZcInvalidates, gZcDraws;
static void tile_frame(void) {
    for (int i = 0; i < 3; i++) gcmUnbindTile((uint8_t)i);
    gcmUnbindTile(8);
    if (gZcBound) gcmUnbindZcull(0), gZcBound = 0;
    gZcOn = 0, gZcDirty = 1;
    gTiled = 0;
    const uint32_t pitch = gFramePitch;
    if (gcmGetTiledPitchSize(pitch) != pitch) {
        smg_log("[rsx] frame %ux%u left linear (pitch %u is no tiled pitch)\n", W, H, pitch);
        return;
    }
    const uint32_t bytes = frame_bytes(W, H);
    int ok = 1;
    for (int i = 0; i < gNumBuf; i++) /* the third buffer in tile region 8 (2 is the depth's, 3-7 the targets') */
        ok &= gcmSetTileInfo((uint8_t)(i < 2 ? i : 8), GCM_LOCATION_RSX, gColorOffset[i], bytes, pitch, GCM_COMPMODE_DISABLED, 0, 0) == 0 &&
              gcmBindTile((uint8_t)(i < 2 ? i : 8)) == 0;
    /* The depth buffer compressed (Z32 separate stencil, tags from 0), 2026-12-22: Dark Room 16.4 -> 14.3 ms on the RSX
       (FallOutFieldDraw's full-screen depth and stencil fills), Factory -0.7, Phantom -0.6; pictures the same (12 stages,
       PS3 #1). USRDIR/no_zcomp (read once) leaves it uncompressed. */
    static int sZcomp = -1;
    if (sZcomp < 0) {
        FILE* zf = fopen("/dev_hdd0/game/SMGP00001/USRDIR/no_zcomp", "rb");
        sZcomp = zf == NULL;
        if (zf) fclose(zf);
    }
    ok &= gcmSetTileInfo(2, GCM_LOCATION_RSX, gDepthOffset, (gDepthPitch * ((H + 63u) & ~63u) + 0xFFFFu) & ~0xFFFFu, gDepthPitch,
                         sZcomp ? GCM_COMPMODE_Z32_SEPSTENCIL_REGULAR : GCM_COMPMODE_DISABLED, 0, 2) == 0 &&
          gcmBindTile(2) == 0;
    if (sZcomp) smg_log("[rsx] depth compression on (USRDIR/no_zcomp turns it off)\n");
    gTiled = ok;
    smg_log("[rsx] frame %ux%u tiled (pitch %u): %s\n", W, H, pitch, ok ? "colour and depth" : "FAILED (left as set)");
    if (ok) {
        const int r = gcmBindZcull(0, gDepthOffset, (W + 63u) & ~63u, (H + 63u) & ~63u, 0, GCM_ZCULL_Z24S8, GCM_SURFACE_CENTER_1,
                                   GCM_ZCULL_LESS, GCM_ZCULL_LONES, GCM_SCULL_SFUNC_ALWAYS, 0, 0);
        gZcBound = r == 0;
        smg_log("[rsx] z-cull on the frame's depth: %s (%d)\n", gZcBound ? "bound" : "FAILED", r);
    }
}
static void wait_for_flip(void);
static const uint16_t kInternal[6][2] = {{0, 0}, {640, 360}, {848, 480}, {960, 540}, {1280, 720}, {1920, 1080}};
static int gOutIdx = 1, gIntIdx = 0;       /* this start's */
static int gOutNext = -1, gIntNext = -1;   /* the file's (the next start's) */
static int gScaled;                        /* internal size != output size */
static uint32_t gOutW, gOutH, gDispOffset[5];
static uint32_t* gDispBuf[5];
static uint32_t* gDispDepth;
static uint32_t gDispDepthOffset;
/* Live resolution changes (the debug menu; the pattern of the Dusklight port): asked from any thread, applied here by
   the render thread at a frame's start, once the RSX has finished the frames before and the last flip is done. The
   frame is always drawn into internal buffers and scaled onto the output's display buffers (present_scaled), so an
   internal change makes only the internal colour and depth again and an output change only the display buffers and
   the video mode. The game's targets follow the frame's size on their next use (target_picture). */
static volatile int gIntWanted = -1, gOutWanted = -1;
static uint32_t gResizes;
static int drain_rsx(void) {
    flush_cpu_batch();
    mesh_async_fence(); rsxFlushBuffer(ctx);
    const uint64_t until = sysGetSystemTime() + 1000000;
    while (gFrameLabel && gFrames && (int32_t)(*gFrameLabel - gFrames) < 0) {
        if (sysGetSystemTime() > until) return 0;
        usleep(200);
    }
    while (gFlipPending && gcmGetFlipStatus() != 0) {
        if (sysGetSystemTime() > until) return 0;
        usleep(200);
    }
    return 1;
}
static int rsx_resize(uint32_t* w, uint32_t* h) {
    const int iw = gIntWanted;
    int ow = gOutWanted;
    if (iw < 0 && ow < 0) return 0;
    gIntWanted = gOutWanted = -1;
    if (!drain_rsx()) {
        smg_log("[rsx] resolution change: the RSX did not finish; not changed\n");
        return 0;
    }
    swap_reset();
    if (gNumBuf == 3) {
        /* three buffers only while the frame is the display: back to two (the RSX is idle, the last flip done) */
        gcmUnbindTile(8);
        if (gCurrent == 2) gCurrent = 0;
        gNumBuf = 2;
        for (int i = 0; i < 2; i++) gcmSetDisplayBuffer(i, gDispOffset[i], gOutPitch, gOutW, gOutH);
        rsxFree(gColorBuf[2]), gColorBuf[2] = NULL, gDispBuf[2] = NULL;
        smg_log("[rsx] resolution change: two colour buffers again\n");
    }
    if (!gScaled && ow < 0) ow = gOutIdx; /* the frame was the display: display buffers of their own first */
    if (ow >= 0 && (ow != gOutIdx || !gScaled)) {
        static const uint8_t kOutModes[3] = {VIDEO_RESOLUTION_480, VIDEO_RESOLUTION_720, VIDEO_RESOLUTION_1080};
        videoResolution res;
        videoConfiguration cfg;
        if (videoGetResolutionAvailability(VIDEO_PRIMARY, kOutModes[ow], VIDEO_ASPECT_AUTO, 0) != 1 ||
            videoGetResolution(kOutModes[ow], &res) != 0) {
            smg_log("[rsx] output mode %d: the display does not take it\n", ow);
        } else {
            uint32_t* disp[2] = {(uint32_t*)rsxMemalign(65536, frame_bytes(res.width, res.height)),
                                 (uint32_t*)rsxMemalign(65536, frame_bytes(res.width, res.height))};
            uint32_t* depth = (uint32_t*)rsxMemalign(65536, (frame_pitch(res.width) * ((res.height + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
            uint32_t off[2], doff;
            if (!disp[0] || !disp[1] || !depth || rsxAddressToOffset(disp[0], &off[0]) || rsxAddressToOffset(disp[1], &off[1]) ||
                rsxAddressToOffset(depth, &doff)) {
                if (disp[0]) rsxFree(disp[0]);
                if (disp[1]) rsxFree(disp[1]);
                if (depth) rsxFree(depth);
                smg_log("[rsx] output %ux%u: no RSX memory\n", res.width, res.height);
            } else {
                memset(&cfg, 0, sizeof(cfg));
                cfg.resolution = kOutModes[ow], cfg.format = VIDEO_BUFFER_FORMAT_XRGB, cfg.pitch = frame_pitch(res.width), cfg.aspect = gAspect;
                if (videoConfigure(VIDEO_PRIMARY, &cfg, NULL, 0) != 0) {
                    rsxFree(disp[0]), rsxFree(disp[1]), rsxFree(depth);
                    smg_log("[rsx] output %ux%u: videoConfigure refused\n", res.width, res.height);
                } else {
                    for (int i = 0; i < 2; i++) {
                        memset(disp[i], 0, res.width * res.height * 4);
                        gcmSetDisplayBuffer(i, off[i], frame_pitch(res.width), res.width, res.height);
                        if (gDispBuf[i] && gDispBuf[i] != gColorBuf[i]) rsxFree(gDispBuf[i]);
                        gDispBuf[i] = disp[i], gDispOffset[i] = off[i];
                    }
                    if (gDispDepth) rsxFree(gDispDepth);
                    gDispDepth = depth, gDispDepthOffset = doff;
                    gOutW = res.width, gOutH = res.height, gOutIdx = ow, gResNow = ow;
                    gOutPitch = frame_pitch(res.width);
                    gScaled = 1;
                    gcmSetFlipMode(GCM_FLIP_VSYNC); /* rsx_frame_begin sets the wanted mode again */
                    smg_log("[rsx] output now %ux%u\n", gOutW, gOutH);
                }
            }
        }
    }
    int internalChanged = 0;
    if (iw >= 0 && !gScaled) smg_log("[rsx] internal size not changed: no display buffers of their own could be made\n");
    if (iw >= 0 && gScaled) {
        const uint32_t nw = pitch_safe_w(iw ? kInternal[iw][0] : gOutW), nh = iw ? kInternal[iw][1] : gOutH;
        if (nw != gFrameW || nh != gFrameH) {
            /* The old frame freed first (the RSX has finished with it: drain_rsx), so a 1080p frame fits where the
               old one was; if the new size still does not fit, the old size again. */
            for (int i = 0; i < 3; i++) gcmUnbindTile((uint8_t)i);
            rsxFree(gColorBuf[0]), rsxFree(gColorBuf[1]), rsxFree(gDepthBuf);
            gColorBuf[0] = gColorBuf[1] = NULL, gDepthBuf = NULL;
            const uint32_t tries[2][2] = {{nw, nh}, {gFrameW, gFrameH}};
            int made = -1;
            for (int t = 0; t < 2 && made < 0; t++) {
                const uint32_t aw = tries[t][0], ah = tries[t][1];
                uint32_t* color[2] = {(uint32_t*)rsxMemalign(65536, frame_bytes(aw, ah)), (uint32_t*)rsxMemalign(65536, frame_bytes(aw, ah))};
                uint32_t* depth = (uint32_t*)rsxMemalign(65536, (frame_pitch(aw) * ((ah + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
                uint32_t off[2], doff;
                if (!color[0] || !color[1] || !depth || rsxAddressToOffset(color[0], &off[0]) || rsxAddressToOffset(color[1], &off[1]) ||
                    rsxAddressToOffset(depth, &doff)) {
                    if (color[0]) rsxFree(color[0]);
                    if (color[1]) rsxFree(color[1]);
                    if (depth) rsxFree(depth);
                    smg_log("[rsx] internal %ux%u: no RSX memory%s\n", aw, ah, t == 0 ? "; the old size again" : "");
                    continue;
                }
                for (int i = 0; i < 2; i++) {
                    memset(color[i], 0, aw * ah * 4);
                    gColorBuf[i] = color[i], gColorOffset[i] = off[i];
                }
                gDepthBuf = depth, gDepthOffset = doff, gDepthPitch = gFramePitch = frame_pitch(aw);
                W = gFrameW = aw, H = gFrameH = ah;
                made = t;
            }
            tile_frame();
            internalChanged = 1;
            if (made == 0) smg_log("[rsx] internal now %ux%u\n", W, H);
            else if (made < 0) smg_log("[rsx] internal: no frame could be made\n");
        }
        gIntIdx = iw;
    }
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch, gTargetDepthPitch = 0;
    invalidate_draw_cache();
    gPlanEpoch++;
    gResizes++;
    *w = W, *h = H;
    return internalChanged;
}

/* ---- the command buffer: our own ring and our own callback --------------------------------------------------------
   PSL1GHT leaves a full buffer to the system libgcm's callback. On the console, warping to the Observatory left the
   render thread in that callback for good with the RSX idle (put == get, 32 KB from the buffer's end); RPCS3 has its
   own callback and never hung. So the commands go to a ring in the IO region's upper half (the system's buffer is the
   lower half), and ring_callback, written here, moves on: it flushes what is written, wraps with a jump at the end,
   and waits only while the RSX still has unread commands in the window about to be written (put == get: nothing
   unread, never a wait). The PPU writes at most RING_WINDOW bytes ahead of each check. */
#include <ppu-asm.h>
#define RING_OFFSET COMMAND_BUFFER_SIZE /* in the IO region (HOST_SIZE): its upper half */
#define RING_BYTES (HOST_SIZE - COMMAND_BUFFER_SIZE)
#define RING_WINDOW (64u << 10)
#define RING_SPARE 8u /* words kept free at a window's end: the wrap's jump */
static uint32_t* gRingBegin;
static uint32_t* gRingEnd; /* one past the ring's last word */
static uint32_t gRingBeginOff;
static uint32_t gRingWraps, gRingWaits;

static uint32_t ring_offset(const uint32_t* p) { return gRingBeginOff + (uint32_t)((const uint8_t*)p - (const uint8_t*)gRingBegin); }

static void enc_close(void);
static int gEncOpen;
static s32 ring_callback(gcmContextData* c, u32 count) {
    if (gEncOpen) { /* an SPU run was open (enc_open left no room so that the next command comes here first) */
        enc_close();
        if (c->current + count <= c->end) return 0;
    }
    gcmControlRegister volatile* ctrl = gcmGetControlRegister();
    uint32_t* start = c->current;
    if (start + count + RING_SPARE > gRingEnd) {
        /* The end: a jump to the ring's start, which the RSX takes when it gets there. */
        *start = gRingBeginOff | 0x20000000u; /* RSX_METHOD_FLAG_JUMP */
        mesh_async_fence();
        __asm__ volatile("sync" ::: "memory");
        ctrl->put = gRingBeginOff;
        start = gRingBegin;
        gRingWraps++;
    } else {
        mesh_async_fence();
        __asm__ volatile("sync" ::: "memory");
        ctrl->put = ring_offset(start);
    }
    uint32_t* end = start + RING_WINDOW / 4u;
    if (end > gRingEnd) end = gRingEnd;
    const uint32_t from = ring_offset(start), to = ring_offset(end);
    for (int waited = 0;; waited++) {
        const uint32_t get = ctrl->get, put = ctrl->put;
        if (get == put || get < from || get >= to) break;
        if (waited == 0) gRingWaits++;
        usleep(30);
        if (waited == 100000) { /* ~3 s: the RSX is not moving; report and go on rather than hang */
            smg_log("[rsx] command ring: the RSX stays at 0x%08x (put 0x%08x), window 0x%08x-0x%08x\n", get, put, from, to);
            break;
        }
    }
    c->current = start;
    c->end = end - RING_SPARE;
    return 0;
}

/* The system's buffer and callback are the default again: our ring stalled the RSX on the console (frame 59, 2026-11-15).
   USRDIR/own_ring (host.c) still turns it on. By default the system's callback is wrapped (sys_callback_wrap) only
   to leave breadcrumbs around it, so a stall shows whether the render thread was inside it. */
static int gOwnRing;
void render_rsx_own_ring(void) { gOwnRing = 1; }
extern s32 rsxContextCallback(gcmContextData* context, u32 count); /* librsx: calls context->callback (a 32-bit descriptor) */
static gcmContextCallback gSysCallback;
static uint32_t gSysCallbacks;
static uint64_t gSysCallbackNs,gSysCallbackMaxNs;
static uint64_t gDrawSampleNs;
static uint32_t gDrawSampleCount,gDrawSampleSerial;
/* The system's buffer walked by our own callback, for the SPU encoder (enc_job.h). The system's callback moves to the
   next 32 KB fragment of the buffer and then waits until the RSX's GET is inside the buffer and outside that fragment;
   while the RSX runs a stream the encoder wrote (outside the buffer) it waits for nothing: 5 ms a frame of the render
   thread in the first builds (2026-12-19; "command callbacks 663 ms" in 3 s). This one moves on the same way (PUT at
   the old fragment's end, a jump there to the next: fragments 1-15 in turn, as the system's does) and asks the RSX
   where it is by its reference register instead: each fragment starts with SET_REF of its serial number, and the
   fragment about to be written is free once the RSX has started the fragment after its last use (or has nothing
   left to read). Taken over once, when the encoder is first turned on, after the RSX has read everything. */
static int gFragOwn;
static uint32_t gFragSerial, gFragFirst, gFragWaits, gFragSwitches;
static uint64_t gFragWaitNs, gFragWaitFrameNs; /* the second: this frame's, for the spike line */
#define FRAG_BYTES (32u << 10)
#define FRAG_COUNT (COMMAND_BUFFER_SIZE / FRAG_BYTES)
static s32 frag_callback(gcmContextData* c, u32 count) {
    (void)count;
    gcmControlRegister volatile* ctrl = gcmGetControlRegister();
    const uint32_t at = (uint32_t)((uint8_t*)c->current - (uint8_t*)gHost);
    const uint32_t index = at / FRAG_BYTES, next = index >= FRAG_COUNT - 1 ? 1 : index + 1;
    mesh_async_fence();
    __asm__ volatile("sync" ::: "memory");
    ctrl->put = at; /* the RSX may read up to here */
    *c->current = (next * FRAG_BYTES) | 0x20000000u; /* and jumps on when PUT moves past */
    uint32_t* begin = (uint32_t*)((uint8_t*)gHost + next * FRAG_BYTES);
    c->begin = begin, c->current = begin, c->end = (uint32_t*)((uint8_t*)begin + FRAG_BYTES - 4);
    const uint32_t serial = ++gFragSerial;
    gFragSwitches++;
    if ((int32_t)(serial - FRAG_COUNT + 1 - gFragFirst) >= 0) { /* the fragment was written before, as serial - 15 */
        const uint32_t need = serial - (FRAG_COUNT - 1) + 1;
        uint64_t t = 0;
        for (uint32_t spins = 0;; spins++) {
            if (ctrl->get == ctrl->put || (int32_t)(ctrl->ref - need) >= 0) break;
            if (!spins) t = smg_now_ns(), gFragWaits++, RENDER_AT("rsx: command ring full, waiting for the RSX (put, wanted)", ctrl->put, need);
            usleep(30);
            if (spins == 100000) {
                smg_log("[rsx] fragment callback: the RSX stays at 0x%08x (put 0x%08x, ref %u, wanted %u)\n", ctrl->get, ctrl->put, ctrl->ref, need);
                break;
            }
        }
        if (t) gFragWaitNs += smg_now_ns() - t, gFragWaitFrameNs += smg_now_ns() - t;
    }
    c->current[0] = (1u << 18) | 0x50; /* NV406E_SET_REFERENCE */
    c->current[1] = serial;
    c->current += 2;
    return 0;
}
/* Before the first run: everything written so far is read by the RSX, then the buffer is ours to walk. */
static int frag_takeover(void) {
    gcmControlRegister volatile* ctrl = gcmGetControlRegister();
    uint32_t at = 0;
    if (gOwnRing || rsxAddressToOffset(ctx->current, &at) || at != (uint32_t)((uint8_t*)ctx->current - (uint8_t*)gHost) || at >= COMMAND_BUFFER_SIZE) return 0;
    mesh_async_fence(); rsxFlushBuffer(ctx);
    for (uint32_t spins = 0; ctrl->get != ctrl->put; spins++) {
        if (spins == 10000) return 0;
        usleep(30);
    }
    gFragSerial = gFragFirst = 1000;
    gFragOwn = 1;
    smg_log("[rsx] command buffer: walked by our own callback from now on (the SPU encoder's streams lie outside it)\n");
    return 1;
}
static s32 sys_callback_wrap(gcmContextData* c, u32 count) {
    if (gEncOpen) { /* as in ring_callback */
        enc_close();
        if (c->current + count <= c->end) return 0;
    }
    if (gFragOwn) return frag_callback(c, count);
    RENDER_AT("rsx: system command buffer callback (current, count)", (uint32_t)(uintptr_t)c->current, count);
    mesh_async_fence();
    c->callback = gSysCallback;
    const uint64_t started=smg_now_ns();
    const s32 r = rsxContextCallback(c, count);
    const uint64_t elapsed=smg_now_ns()-started;
    gSysCallbackNs+=elapsed;if(elapsed>gSysCallbackMaxNs)gSysCallbackMaxNs=elapsed;
    c->callback = (gcmContextCallback)__get_opd32(sys_callback_wrap);
    gSysCallbacks++;
    RENDER_AT("rsx: system callback returned (current, result)", (uint32_t)(uintptr_t)c->current, (uint32_t)r);
    return r;
}

static void ring_start(void) {
    if (!gOwnRing) {
        gSysCallback = ctx->callback;
        ctx->callback = (gcmContextCallback)__get_opd32(sys_callback_wrap);
        smg_log("[rsx] command buffer: the system's (begin %p, end %p), its callback wrapped for breadcrumbs\n", (void*)ctx->begin,
                (void*)ctx->end);
        return;
    }
    gRingBegin = (uint32_t*)((uint8_t*)gHost + RING_OFFSET);
    gRingEnd = gRingBegin + RING_BYTES / 4u;
    if (rsxAddressToOffset(gRingBegin, &gRingBeginOff) != 0) {
        smg_log("[rsx] command ring: no IO offset, the system's buffer stays\n");
        return;
    }
    /* The RSX goes over from the system's buffer with a jump, then waits at the ring's start for commands. */
    rsxSetJumpCommand(ctx, gRingBeginOff);
    mesh_async_fence();
    __asm__ volatile("sync" ::: "memory");
    gcmGetControlRegister()->put = gRingBeginOff;
    ctx->begin = gRingBegin;
    ctx->current = gRingBegin;
    ctx->end = gRingBegin + RING_WINDOW / 4u - RING_SPARE;
    ctx->callback = (gcmContextCallback)__get_opd32(ring_callback);
    smg_log("[rsx] command ring: %u KB at IO offset 0x%08x, our own callback\n", RING_BYTES >> 10, gRingBeginOff);
}

/* Output and internal resolution (debug menu, applied at the next start: a switch while running left buffers and the
   game's render targets at the old size, and hung at 1080p). Output: the video mode (0 480p, 1 720p, 2 1080p).
   Internal: the size the game is drawn at (0 the output's own, or kInternal[k]); when it differs, the frame is drawn
   into internal-size buffers and scaled onto the output's display buffers by the RSX at each flip, the debug overlay
   drawn after at the output's size. Kept in USRDIR/video.cfg ("output=N internal=N"). */
#define VIDEO_CFG "/dev_hdd0/game/SMGP00001/USRDIR/video.cfg"
static void video_cfg_read(void) {
    FILE* f = fopen(VIDEO_CFG, "rb");
    int o = 2, i = 0; /* default (no video.cfg): 1080p out, drawn at the output's own 1080p (2026-12-29) */
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "output=", 7)) o = atoi(line + 7);
            if (!strncmp(line, "internal=", 9)) i = atoi(line + 9);
        }
        fclose(f);
    }
    gOutNext = o >= 0 && o <= 2 ? o : 2, gIntNext = i >= 0 && i <= 5 ? i : 0;
}
static void video_cfg_reset(void) {
    static int done;
    if (done) return;
    done = 1;
    FILE* f = fopen(VIDEO_CFG, "wb");
    if (f) fputs("output=1\ninternal=0\n", f), fclose(f);
    smg_log("[rsx] the RSX finished no frame: video.cfg reset to 720p, internal = output, for the next start\n");
}
static void video_cfg_write(void) {
    FILE* f = fopen(VIDEO_CFG, "wb");
    if (f) fprintf(f, "output=%d\ninternal=%d\n", gOutNext, gIntNext), fclose(f);
    smg_log("[rsx] video at the next start: output %d, internal %d\n", gOutNext, gIntNext);
}
int render_rsx_video_next(int which) { if (gOutNext < 0) video_cfg_read(); return which ? gIntNext : gOutNext; }
int render_rsx_video_now(int which) { return which ? gIntIdx : gOutIdx; }
void render_rsx_video_set_next(int which, int value) {
    if (gOutNext < 0) video_cfg_read();
    if (which) gIntNext = (value % 6 + 6) % 6, gIntWanted = gIntNext; else gOutNext = (value % 3 + 3) % 3, gOutWanted = gOutNext;
    video_cfg_write(); /* kept for the next start too */
}
uint32_t render_rsx_internal_w(void) { return W; }
uint32_t render_rsx_internal_h(void) { return H; }

extern int gRsxClips; /* render_core.c */
int render_rsx_init(uint32_t* width, uint32_t* height) {
    videoState state;
    videoResolution res;
    videoConfiguration cfg;
    gHost = memalign(1u << 20, HOST_SIZE);
    if (!gHost || rsxInit(&ctx, COMMAND_BUFFER_SIZE, HOST_SIZE, gHost) != 0 || !ctx) return 0;
    ring_start();
    gRsxClips = 1; /* the stream's positions are clip-space: the RSX cuts at the near plane */
    if (videoGetState(0, 0, &state) != 0 || state.state != 0 || videoGetResolution(state.displayMode.resolution, &res) != 0)
        return 0;
    /* The configured output (default 1080p); the TV's own mode when that one is unavailable. */
    uint8_t mode = state.displayMode.resolution;
    videoResolution full;
    video_cfg_read();
    static const uint8_t kOutModes[3] = {VIDEO_RESOLUTION_480, VIDEO_RESOLUTION_720, VIDEO_RESOLUTION_1080};
    const uint8_t preferred = kOutModes[gOutNext];
    if (videoGetResolutionAvailability(VIDEO_PRIMARY, preferred, VIDEO_ASPECT_AUTO, 0) == 1 &&
        videoGetResolution(preferred, &full) == 0)
        mode = preferred, res = full;
    memset(&cfg, 0, sizeof(cfg));
    cfg.resolution = mode;
    cfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    cfg.pitch = frame_pitch(res.width);
    cfg.aspect = state.displayMode.aspect;
    if (videoConfigure(0, &cfg, NULL, 0) != 0) {
        if (mode == state.displayMode.resolution || videoGetResolution(state.displayMode.resolution, &res) != 0) return 0;
        cfg.resolution = state.displayMode.resolution, cfg.pitch = frame_pitch(res.width); /* 1080p refused: the TV's mode */
        if (videoConfigure(0, &cfg, NULL, 0) != 0) return 0;
    }
    smg_log("[rsx] video %ux%u (mode %u)\n", res.width, res.height, cfg.resolution);
    gAspect = cfg.aspect;
    gResNow = cfg.resolution == VIDEO_RESOLUTION_1080 ? 2 : cfg.resolution == VIDEO_RESOLUTION_720 ? 1 : 0;
    gOutIdx = gResNow, gIntIdx = gIntNext;
    gOutW = res.width, gOutH = res.height;
    W = pitch_safe_w(gIntIdx ? kInternal[gIntIdx][0] : res.width);
    H = gIntIdx ? kInternal[gIntIdx][1] : res.height;
    /* The internal frame is shown as it is when it has the output's size (720p in and out, the default): drawing a
       scaled copy into separate display buffers stopped reaching the screen after any system drawing (a "battery
       low" notification at the start: the title stayed on its first frame, 2026-11-28), and it cost a full-screen
       pass a frame. A live resolution change makes the display buffers then (rsx_resize). */
    gScaled = W != gOutW || H != gOutH;
    gFrameW = W, gFrameH = H;
    gFramePitch = frame_pitch(W), gOutPitch = frame_pitch(gOutW);
    gcmSetFlipHandler(on_flip);
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    for (int i = 0; i < 2; i++) {
        gColorBuf[i] = (uint32_t*)rsxMemalign(65536, frame_bytes(W, H)); /* tile regions: 64 KB aligned and sized */
        if (!gColorBuf[i] || rsxAddressToOffset(gColorBuf[i], &gColorOffset[i])) return 0;
        memset(gColorBuf[i], 0, W * H * 4);
        if (gScaled) {
            /* The output's display buffers: the frame is scaled onto them at each flip. */
            gDispBuf[i] = (uint32_t*)rsxMemalign(65536, frame_bytes(gOutW, gOutH));
            if (!gDispBuf[i] || rsxAddressToOffset(gDispBuf[i], &gDispOffset[i])) return 0;
            memset(gDispBuf[i], 0, gOutW * gOutH * 4);
        } else {
            gDispBuf[i] = gColorBuf[i], gDispOffset[i] = gColorOffset[i];
        }
        if (gcmSetDisplayBuffer(i, gDispOffset[i], gOutPitch, gOutW, gOutH) != 0) return 0;
    }
    if (!gScaled) {
        /* on since lab267 (2026-12-30: Sea Slide 49.9 -> 57.5 pictures/s, Bonefin 57.9 -> 59.4, Galaxy Reactor 56.0 -> 58.7,
           same-build A/B on PS3 #2); USRDIR/no_fb3 (lab switch) keeps two */
        FILE* fb3 = fopen("/dev_hdd0/game/SMGP00001/USRDIR/no_fb3", "rb");
        if (fb3) fclose(fb3), smg_log("[rsx] two colour buffers (USRDIR/no_fb3)\n");
        else {
            gColorBuf[2] = (uint32_t*)rsxMemalign(65536, frame_bytes(W, H));
            if (gColorBuf[2] && rsxAddressToOffset(gColorBuf[2], &gColorOffset[2]) == 0) {
                memset(gColorBuf[2], 0, W * H * 4);
                gDispBuf[2] = gColorBuf[2], gDispOffset[2] = gColorOffset[2];
                if (gcmSetDisplayBuffer(2, gDispOffset[2], gOutPitch, gOutW, gOutH) == 0) gNumBuf = 3;
            }
            if (gNumBuf != 3 && gColorBuf[2]) rsxFree(gColorBuf[2]), gColorBuf[2] = NULL;
            smg_log("[rsx] three colour buffers: %s\n", gNumBuf == 3 ? "yes" : "NO (no RSX memory or display buffer refused)");
        }
    }
    if (gScaled) {
        gDispDepth = (uint32_t*)rsxMemalign(65536, (gOutPitch * ((gOutH + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
        if (!gDispDepth || rsxAddressToOffset(gDispDepth, &gDispDepthOffset)) return 0;
    }
    smg_log("[rsx] output %ux%u, drawn at %ux%u%s\n", gOutW, gOutH, W, H, gScaled ? " (scaled by the RSX at each flip)" : "");
    gDepthPitch = gFramePitch;
    gDepthBuf = (uint32_t*)rsxMemalign(65536, (gDepthPitch * ((H + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
    if (!gDepthBuf || rsxAddressToOffset(gDepthBuf, &gDepthOffset)) return 0;
    smg_log("[rsx] colour buffers at offsets 0x%08x, 0x%08x; depth at 0x%08x (pitch %u)\n", gColorOffset[0], gColorOffset[1], gDepthOffset, gDepthPitch);
    tile_frame();
    target_pool_make();

    uint32_t bytes;
    gVp = (rsxVertexProgram*)smg_full_vpo;
    rsxVertexProgramGetUCode(gVp, &gVpCode, &bytes);
    gFp = (rsxFragmentProgram*)smg_basic_fpo;
    void* code;
    rsxFragmentProgramGetUCode(gFp, &code, &bytes);
    uint32_t* fpMem = (uint32_t*)rsxMemalign(64, bytes);
    if (!fpMem) return 0;
    memcpy(fpMem, code, bytes);
    if (rsxAddressToOffset(fpMem, &gFpOffset)) return 0;

    for (int i = 0; i < 2; i++) {
        gVerts[i] = (float*)rsxMemalign(128, MAX_VERTICES * VERTEX_FLOATS * sizeof(float));
        gIndices[i] = (uint32_t*)rsxMemalign(128, MAX_INDICES * sizeof(uint32_t));
        if (!gIndices[i]) return 0;
        gFpRing[i] = (uint8_t*)rsxMemalign(64, FP_RING);
        if (!gVerts[i] || !gFpRing[i]) return 0;
    }
    {
        /* Before the worker pool and the mixer take the SPUs: this one gets its own. USRDIR/no_spu_skin keeps it off. */
        FILE* off = fopen("/dev_hdd0/game/SMGP00001/USRDIR/no_spu_skin", "rb");
        if (off) fclose(off), smg_log("[skin-spu] off (USRDIR/no_spu_skin)\n");
        gSkinRows[0] = (uint8_t*)memalign(128, SKIN_ROWS_BYTES), gSkinRows[1] = (uint8_t*)memalign(128, SKIN_ROWS_BYTES);
        if (!off && gSkinRows[0] && gSkinRows[1] && !skin_async_start()) smg_log("[skin-spu] could not start: the PPU places skinned meshes\n");
    }
    {
        /* The shadow rays' SPUs (ray_async.c), also before the pool. USRDIR/rays0 none (the PPU casts them), rays1 one. */
        extern int smg_rays_start(int spus);
        int n = 1; /* one since the draw encoder took an SPU (2026-12-19); USRDIR/rays2: two */
        FILE* f = fopen("/dev_hdd0/game/SMGP00001/USRDIR/rays0", "rb");
        if (f) fclose(f), n = 0;
        else if ((f = fopen("/dev_hdd0/game/SMGP00001/USRDIR/rays2", "rb")) != NULL) fclose(f), n = 2;
        if (n && !smg_rays_start(n)) smg_log("[rays] could not start: the PPU casts the shadows' rays\n");
    }
    {
        extern int smg_pose_start(void);
        FILE* off = fopen("/dev_hdd0/game/SMGP00001/USRDIR/pose0", "rb");
        if (off) fclose(off), smg_log("[pose] off (USRDIR/pose0)\n");
        else if (!smg_pose_start()) smg_log("[pose] could not start: the PPU samples the clips\n");
    }
    {
        FILE* off = fopen("/dev_hdd0/game/SMGP00001/USRDIR/enc0", "rb");
        if (off) fclose(off), smg_log("[enc] off (USRDIR/enc0)\n");
        else if (!enc_start()) smg_log("[enc] could not start: the PPU encodes every draw\n");
    }
    static const uint8_t white[4] = {255, 255, 255, 255};
    if (!upload(&gWhite, white, 1, 1, NULL)) return 0;

    gcmResetFlipStatus();
    for (uint32_t i = 0; i < 2 * SKIN_LABELS; i++) *(volatile uint32_t*)gcmGetLabelAddress(skin_label(i)) = 0; /* the skinning SPU's */
    gFrameLabel = (volatile uint32_t*)gcmGetLabelAddress(FRAME_LABEL);
    if (gFrameLabel) *gFrameLabel = 0;
    gCurrent = 0;
    *width = W;
    *height = H;
    return 1;
}

/* The flip mode the debug menu asks for (render.h): set between frames, on the thread that flips. */
static volatile int gWantVsync = 1;
static int gVsync = 1;
void render_rsx_set_vsync(int on) { gWantVsync = on != 0; }

/* ---- the game's movies (movie.c decodes them): four slots of Y, U and V planes, A8R8G8B8 linear (the movie material
   reads .r), made and freed here by the render thread at a frame's start, filled by movie.c's decoder thread ---------- */
#define MOVIE_SLOTS 4
static struct {
    volatile uint32_t wantW, wantH;   /* asked by the decoder */
    volatile int state;               /* 0 none, 1 made, -1 failed */
    volatile int release;
    uint32_t w, h, pitch[3];
    uint8_t* mem[MOVIE_SLOTS][3];
    uint32_t offset[MOVIE_SLOTS][3];
    volatile int32_t tag[MOVIE_SLOTS]; /* the frame a slot holds, -1 none */
    volatile uint32_t lastShown[MOVIE_SLOTS];
    volatile int32_t wanted;
    int shown;                         /* the slot drawn now, -1 black */
    uint32_t chosenAt;
    uint8_t* black[3];                 /* a black picture for before the first frame */
    uint32_t blackOffset[3];
} gMovie = {.shown = -1};
static GpuTexture gMovieTex[3];
static RTexture gMovieRT[3];
int render_rsx_movie_planes(uint32_t w, uint32_t h) {
    if (gMovie.release) return 0; /* the last movie's planes are still being let go */
    if (gMovie.state == 1 && (gMovie.w != w || gMovie.h != h)) { gMovie.release = 1; return 0; }
    if (gMovie.state == 0) gMovie.wantW = w, gMovie.wantH = h;
    return gMovie.state;
}
void* render_rsx_movie_plane_mem(int slot, int plane, uint32_t* pitch) {
    if (gMovie.state != 1 || slot < 0 || slot >= MOVIE_SLOTS || plane < 0 || plane > 2) return NULL;
    *pitch = gMovie.pitch[plane];
    return gMovie.mem[slot][plane];
}
void render_rsx_movie_slot_ready(int slot, int32_t frame) { if (slot >= 0 && slot < MOVIE_SLOTS) gMovie.tag[slot] = frame; }
int render_rsx_movie_slot_free(int slot) {
    return slot >= 0 && slot < MOVIE_SLOTS && gMovie.shown != slot && gFrames - gMovie.lastShown[slot] > 3;
}
void render_rsx_movie_want(int32_t frame) { gMovie.wanted = frame; }
void render_rsx_movie_release(void) { gMovie.release = 1; }

static void movie_service(void) { /* a frame's start, the render thread */
    if (gMovie.release) {
        for (int s = 0; s < MOVIE_SLOTS; s++)
            for (int p = 0; p < 3; p++)
                if (gMovie.mem[s][p]) queue_free(gMovie.mem[s][p]), gMovie.mem[s][p] = NULL;
        for (int p = 0; p < 3; p++)
            if (gMovie.black[p]) queue_free(gMovie.black[p]), gMovie.black[p] = NULL;
        gMovie.state = 0, gMovie.shown = -1, gMovie.wantW = gMovie.wantH = 0, gMovie.wanted = -1;
        __sync_synchronize();
        gMovie.release = 0;
        smg_log("[movie] pictures freed\n");
        return;
    }
    if (gMovie.state != 0 || !gMovie.wantW || !gMovie.wantH) return;
    const uint32_t w = gMovie.wantW, h = gMovie.wantH;
    int ok = 1;
    for (int p = 0; p < 3; p++) {
        const uint32_t pw = p ? w / 2 : w, ph = p ? h / 2 : h, pitch = (pw * 4 + 63) & ~63u;
        gMovie.pitch[p] = pitch;
        for (int s = 0; s <= MOVIE_SLOTS && ok; s++) {
            uint8_t* m = (uint8_t*)rsxMemalign(128, pitch * ph);
            uint32_t off = 0;
            if (!m || rsxAddressToOffset(m, &off)) { if (m) rsxFree(m); ok = 0; break; }
            memset(m, p ? 0x80 : 0x00, pitch * ph); /* black: Y 0, U and V 128 */
            if (s == MOVIE_SLOTS) gMovie.black[p] = m, gMovie.blackOffset[p] = off;
            else gMovie.mem[s][p] = m, gMovie.offset[s][p] = off;
        }
    }
    if (!ok) {
        for (int s = 0; s < MOVIE_SLOTS; s++)
            for (int p = 0; p < 3; p++)
                if (gMovie.mem[s][p]) rsxFree(gMovie.mem[s][p]), gMovie.mem[s][p] = NULL;
        for (int p = 0; p < 3; p++)
            if (gMovie.black[p]) rsxFree(gMovie.black[p]), gMovie.black[p] = NULL;
        gMovie.state = -1;
        smg_log("[movie] %ux%u pictures: no RSX memory\n", w, h);
        return;
    }
    gMovie.w = w, gMovie.h = h, gMovie.shown = -1, gMovie.chosenAt = 0;
    for (int s = 0; s < MOVIE_SLOTS; s++) gMovie.tag[s] = -1, gMovie.lastShown[s] = 0;
    __sync_synchronize();
    gMovie.state = 1;
    smg_log("[movie] %ux%u pictures: %u KB of RSX memory\n", w, h,
            (unsigned)((MOVIE_SLOTS + 1) * (gMovie.pitch[0] * h + 2 * gMovie.pitch[1] * (h / 2)) >> 10));
}

/* render_core.c: the movie quad's plane `plane` (NEBULA_TEXTURE_MOVIE_Y + plane), the newest decoded frame at or
   before the one the game shows */
RTexture* render_movie_plane(uint32_t plane) {
    if (plane > 2 || gMovie.state != 1) return NULL;
    if (gMovie.chosenAt != gFrames) {
        gMovie.chosenAt = gFrames;
        const int32_t want = gMovie.wanted;
        int best = gMovie.shown;
        for (int s = 0; s < MOVIE_SLOTS; s++) {
            const int32_t t = gMovie.tag[s];
            if (t < 0 || t > want) continue;
            if (best < 0 || gMovie.tag[best] > want || t > gMovie.tag[best]) best = s;
        }
        gMovie.shown = best;
        if (best >= 0) gMovie.lastShown[best] = gFrames;
    }
    const int s = gMovie.shown;
    const uint32_t pw = plane ? gMovie.w / 2 : gMovie.w, ph = plane ? gMovie.h / 2 : gMovie.h;
    GpuTexture* g = &gMovieTex[plane];
    memset(&g->image, 0, sizeof(g->image));
    g->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    g->image.mipmap = 1;
    g->image.dimension = GCM_TEXTURE_DIMS_2D;
    g->image.location = GCM_LOCATION_RSX;
    g->image.depth = 1;
    g->image.width = (u16)pw, g->image.height = (u16)ph, g->image.pitch = gMovie.pitch[plane];
    g->image.offset = s >= 0 ? gMovie.offset[s][plane] : gMovie.blackOffset[plane];
    g->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    RTexture* t = &gMovieRT[plane];
    t->width = pw, t->height = ph, t->backend = g;
    return t;
}

/* ---- the XMB over the picture (PS button) -------------------------------------------------------------------------
   Seen 2026-11-28: on the setup screen, frames went on drawing (145 in 4.8 s under the XMB) but once the XMB closed the
   screen stayed black. [xmb-rsx] lines read one pixel of the drawn frame and of the shown buffer around it, to tell a
   drawing that went wrong from a display that did. gXmbReset (the setup screen sets it; the game leaves it off until
   proven on hardware): once the XMB closes, set the display buffers, flip mode and tiles again and forget every cached
   RSX state, as if the XMB had changed them all. */
int host_xmb_open(void); /* host.c */
uint32_t host_xmb_events(void); /* host.c: system draw events so far */
int gXmbReset;
static void xmb_probe(const char* when, uint32_t n) {
    char g[160];
    render_rsx_gpu_state(g, sizeof(g));
    const uint32_t i = gCurrent; /* drawn by frame gFrames - 1, which is done */
    const uint32_t c = gColorBuf[i] ? gColorBuf[i][(gFrameH / 2) * (gFramePitch / 4) + 20] : 0;
    const uint32_t d = gDispBuf[i] ? gDispBuf[i][(gOutH / 2) * (gOutPitch / 4) + 20] : 0;
    smg_log("[xmb-rsx] %s %u: frame %u, label %u, drawn px %08x, shown-buffer px %08x (want ~ 1a1340), tiled %d, %s\n", when,
            n, gFrames, gFrameLabel ? *gFrameLabel : 0, c, d, gTiled, g);
}
static void xmb_default_states(void);
static void xmb_restore(void) {
    wait_frame_done(gFrames); /* nothing in flight while tiles and display buffers are set again */
    int ok = 1;
    for (int i = 0; i < gNumBuf; i++) ok &= gcmSetDisplayBuffer(i, gDispOffset[i], gOutPitch, gOutW, gOutH) == 0;
    gcmSetFlipMode(gVsync ? GCM_FLIP_VSYNC : GCM_FLIP_HSYNC);
    const uint32_t w = W, h = H;
    W = gFrameW, H = gFrameH;
    tile_frame();
    W = w, H = h;
    xmb_default_states();
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    smg_log("[xmb-rsx] after the XMB: display buffers %s, flip mode, tiles, default states and caches set again\n", ok ? "ok" : "REFUSED");
}
/* Every RSX state this renderer never sets (it relies on the defaults), set to them: the system's XMB draws with the same
   RSX and may leave any of them changed. The probes showed our display draws stop landing (the shown buffer kept the
   XMB's black dimming layer, alpha d2 -> a3 -> 10) while the cleared frame stayed right. */
static void xmb_default_states(void) {
    rsxSetRenderEnable(ctx, GCM_TRUE, 0); /* no conditional rendering */
    rsxSetAntialiasingControl(ctx, GCM_FALSE, GCM_FALSE, GCM_FALSE, 0xFFFF);
    rsxSetAlphaTestEnable(ctx, GCM_FALSE);
    gAlphaTestOn = 0;
    rsxSetBlendEnableMrt(ctx, GCM_FALSE, GCM_FALSE, GCM_FALSE);
    rsxSetColorMaskMrt(ctx, 0);
    rsxSetLogicOpEnable(ctx, GCM_FALSE);
    rsxSetDitherEnable(ctx, GCM_TRUE);
    rsxSetFrontPolygonMode(ctx, GCM_POLYGON_MODE_FILL);
    rsxSetBackPolygonMode(ctx, GCM_POLYGON_MODE_FILL);
    rsxSetShadeModel(ctx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetPolygonOffsetFillEnable(ctx, GCM_FALSE);
    rsxSetPolygonOffsetLineEnable(ctx, GCM_FALSE);
    rsxSetPolygonSmoothEnable(ctx, GCM_FALSE);
    rsxSetDepthBoundsTestEnable(ctx, GCM_FALSE);
    rsxSetUserClipPlaneControl(ctx, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
                               GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
    rsxSetFrequencyDividerOperation(ctx, 0);
    rsxSetPointSpriteControl(ctx, GCM_FALSE, 0, 0);
    rsxSetFragmentProgramGammaEnable(ctx, GCM_FALSE);
    rsxSetZCullEnable(ctx, GCM_FALSE, GCM_FALSE);
    gZcOn = 0, gZcDirty = 1; /* what the system drew is not in the culling data */
    rsxSetSCullControl(ctx, GCM_SCULL_SFUNC_ALWAYS, 0, 0xFF);
    rsxSetTwoSideLightEnable(ctx, GCM_FALSE);
    rsxSetRestartIndexEnable(ctx, GCM_FALSE);
    rsxSetZPixelCountEnable(ctx, GCM_FALSE);
    rsxSetBlendColor(ctx, 0, 0);
    rsxSetCylindricalWrap(ctx, 0);
    for (int i = 0; i < 16; i++) rsxTextureControl(ctx, (u8)i, GCM_FALSE, 0, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    for (int i = 0; i < 4; i++) rsxVertexTextureControl(ctx, (u8)i, GCM_FALSE, 0, 12 << 8);
    /* vertex inputs the system's drawing may have left switched on: all off (size 0), ours are bound again */
    for (int i = 0; i < 16; i++) rsxBindVertexArrayAttrib(ctx, (u8)i, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    invalidate_draw_cache(); /* the units bound before are off now: bind them again */
    memset(gConstValid, 0, sizeof(gConstValid));
    gVpLoaded = NULL;
}
static void xmb_watch(void) {
    static int sOpen;
    static uint32_t sClosedAt, sOpenedAt;
    const int open = host_xmb_open();
    if (open && !sOpen) sOpenedAt = gFrames, xmb_probe("XMB opening", 0);
    if (open && sOpenedAt && (gFrames - sOpenedAt == 30 || gFrames - sOpenedAt == 120)) xmb_probe("under the XMB +", gFrames - sOpenedAt);
    if (!open && sOpen) {
        xmb_probe("XMB closed, before reset", 0);
        if (gXmbReset) xmb_restore();
        sClosedAt = gFrames;
    }
    if (sClosedAt) {
        const uint32_t k = gFrames - sClosedAt;
        if (k == 3 || k == 30 || k == 120) xmb_probe("after the XMB +", k);
    }
    sOpen = open;
    /* Any system drawing (the XMB, a notification such as "the controller's battery is low", the save utility) uses
       the RSX and leaves its states: the game's picture then stopped reaching the screen until another scene (the
       title stayed black, 2026-11-28; a notification sends only DRAW_END, so an open/close pair is not waited for).
       After each such event, and while it is open: display buffers, tiles and every state set again, for 2 seconds. */
    {
        static uint32_t sEvents, sUntil;
        const uint32_t events = host_xmb_events();
        if (events != sEvents) {
            sEvents = events;
            xmb_restore();
            sUntil = gFrames + 120;
            smg_log("[xmb-rsx] the system drew (event %u): states set again for 2 s\n", events);
        }
        if (open || gXmbReset || (int32_t)(sUntil - gFrames) > 0) xmb_default_states();
    }
}

static void rsx_frame_begin(void) {
    gSpikeFrameStart = smg_now_ns();
    if (gMeshUnlimitedFrames > 0) gMeshUnlimitedFrames--;
    gSpikeTexNs = gSpikeMeshNs = 0, gSpikeTexCount = gSpikeMeshCount = gSpikeTexBig = 0;
    { const uint64_t b0 = smg_now_ns();
    flush_cpu_batch();
    const uint64_t b1 = smg_now_ns();
    enc_finish();
    const uint64_t b2 = smg_now_ns();
    wait_for_flip(); /* the frame before last is done: its vertex region and freed textures are free again */
    const uint64_t b3 = smg_now_ns();
    gSpikeBatchNs = b1 - b0, gSpikeEncNs = b2 - b1, gSpikeFlipNs = b3 - b2, gSpikeProgNs = 0, gSpikeProgCount = 0, gFragWaitFrameNs = 0; }
    /* opt rendersample 2 (2026-12-31): the samples summed over 600 frames, the steps listed then ([spike-steps] every 600) */
    if (gRenderSample) { static int sOnce; if (!sOnce) sOnce = 1, sampler_line(); else if (gRenderSample == 2 && gFrames % 600 == 0) sampler_line(), gSampleReset = 1; if (gRenderSample != 2) gSampleReset = 1; }
    xmb_watch();
    movie_service();
    if (gVsync != gWantVsync) gVsync = gWantVsync, gcmSetFlipMode(gVsync ? GCM_FLIP_VSYNC : GCM_FLIP_HSYNC);
    capture_step();
    poll_probes();
    gpu_profile_poll();
    gpuprof_poll();
    gFrames++;
    over_release();
    enc_frame_begin();
    gGpuProfileActive = gGpuDrawsWanted && !gGpuProfileFrame;
    {static int sCounting; /* z-pass counting for the profiled frame (its stamps carry the count) */
     if(gGpuProfileActive||sCounting){
      if(ctx->current+4>ctx->end&&ctx->callback!=NULL)rsxContextCallback(ctx,4);
      ctx->current[0]=(1u<<18)|0x17c8;ctx->current[1]=1; /* reset the count */
      ctx->current[2]=(1u<<18)|0x17cc;ctx->current[3]=gGpuProfileActive?1u:0u; /* counting on or off */
      ctx->current+=4;sCounting=gGpuProfileActive;}}
    if(gGpuProfileActive){gGpuProfileFrame=gFrames;gGpuProfileCount=0;gGpuDrawsWanted=0;gGpuSkipLeft=gGpuProfileSkip;gGpuProfileSkipped=gGpuProfileSkip;gGpuProfileSkip=0;}
    RENDER_AT("rsx: freeing (frame, queued)", gFrames, gFreeCount);
    for (uint32_t i = 0; i < gFreeCount;) {
        if (gFrames - gFreeQueue[i].frame >= 2 && gFreeQueue[i].bytes && !gTexRecycleOff && gRecycleCount < RECYCLE_SLOTS) {
            gRecycle[gRecycleCount].p = gFreeQueue[i].p, gRecycle[gRecycleCount].bytes = gFreeQueue[i].bytes;
            gRecycle[gRecycleCount++].frame = gFrames;
            gFreeQueue[i] = gFreeQueue[--gFreeCount];
        } else if (gFrames - gFreeQueue[i].frame >= 2) {
            const uint64_t f0 = smg_now_ns();
            rsxFree(gFreeQueue[i].p);
            gTexFreeNs += smg_now_ns() - f0, gTexFrees++;
            gFreeQueue[i] = gFreeQueue[--gFreeCount];
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < gRecycleCount;) {
        if (gTexRecycleOff || gFrames - gRecycle[i].frame > 60) {
            rsxFree(gRecycle[i].p);
            gRecycle[i] = gRecycle[--gRecycleCount];
        } else {
            i++;
        }
    }
    gVertCursor = 0;
    gIndexCursor = 0;
    gRawMainCursor = 0;
    gSkinRowsUsed = 0, gSkinLabels = 0;
    input_frees_step(0);
    W = gFrameW, H = gFrameH;
    gTargetDepthPitch = 0;
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    gFpCursor = 0;
    gDrawsThisFrame = 0;
    debug_find_frame(gFindIndex);
    gFindIndex = 0;
    lab_stamps_poll();
    if (gLabStamps) lab_stamp((gFrames & 7) * 2);
    set_surface();
    rsxSetColorMask(ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetDepthTestEnable(ctx, GCM_FALSE); /* 2D first: draws in list order */
    rsxSetDepthWriteEnable(ctx, GCM_FALSE);
    rsxSetStencilTestEnable(ctx, GCM_FALSE);
    rsxSetTwoSidedStencilTestEnable(ctx, GCM_FALSE);
    rsxSetCullFaceEnable(ctx, GCM_FALSE);
    vp_bind(gVp, gVpCode);
    { const RGpuMesh empty={0};upload_vertex_constants(gVp,&empty); }
    gVpLoaded = gVp;
    /* Depth clamped, not clipped at near and far: the game's skies lie just past far (the CPU path clamps the same). */
    { extern int gZClip; rsxSetZMinMaxControl(ctx, gZClip ? GCM_TRUE : GCM_FALSE, GCM_TRUE, GCM_FALSE); }
    gGpuVertices = 0;
}

static void rsx_clear(uint32_t rgba, int color, int depth) {
    invalidate_draw_cache();
    if (depth && !gTargetDepthPitch) gStencilZero = 1; /* the whole frame's depth and stencil (the scissor below is the frame) */
    rsxSetColorMask(ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetScissor(ctx, 0, 0, (u16)W, (u16)H);
    /* The scene's alpha cleared to one (no alpha channel on PC: a copy of the screen reads alpha one). */
    const uint32_t clearRgba = !gDrawingTarget && !gSceneAlphaOld ? (rgba | 0xFFu) : rgba;
    rsxSetClearColor(ctx, (clearRgba & 255) << 24 | clearRgba >> 8); /* ARGB */
    rsxSetClearDepthStencil(ctx, 0xffffff00);
    rsxClearSurface(ctx, (color ? GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A : 0) | (depth ? GCM_CLEAR_Z | GCM_CLEAR_S : 0));
}

static uint32_t gcm_factor(uint8_t f) {
    static const uint32_t map[] = {GCM_ZERO, GCM_ONE, GCM_SRC_COLOR, GCM_ONE_MINUS_SRC_COLOR, GCM_SRC_ALPHA,
                                   GCM_ONE_MINUS_SRC_ALPHA, GCM_DST_ALPHA, GCM_ONE_MINUS_DST_ALPHA, GCM_DST_COLOR,
                                   GCM_ONE_MINUS_DST_COLOR};
    return f < 10 ? map[f] : GCM_ONE;
}

/* The scene as Nebula's PC renderer has it (pipelines_vk.cpp): its target has no alpha channel, so a blend reads the
   destination's alpha as one (DST_ALPHA one, INV_DST_ALPHA zero) and nothing writes alpha there; only texture targets
   keep alpha (ALPHA_WRITE or ALPHA_PASS). Our scene surface has alpha, and what earlier draws left in it changed how
   later transparent materials blended (2026-11-28: ice, crystals, bubbles). Debug: off (as before). */
static uint8_t scene_factor(uint8_t f) {
    if (gSceneAlphaOld || gDrawingTarget) return f;
    return f == 6 ? 1 : f == 7 ? 0 : f; /* NEBULA_FACTOR_DST_ALPHA -> ONE, INV_DST_ALPHA -> ZERO */
}
/* Cache draw groups independently; clears/targets/frame starts invalidate them. */
/* The viewport's depth part as the draw's view asks (set_surface sets 0 to 1). */
static void apply_depth_range(const RDraw* d) {
    float n = d->depth_near, f = d->depth_far;
    if (n == 0.0f && f == 0.0f && !d->gpu && !d->vertex_count) n = 0.0f, f = 1.0f;
    if (n == gDepthNear && f == gDepthFar) return;
    gDepthNear = n, gDepthFar = f;
    float scale[4] = {W * 0.5f, H * -0.5f, 0.5f * (f - n), 0.0f}, offset[4] = {W * 0.5f, H * 0.5f, n + 0.5f * (f - n), 0.0f};
    rsxSetViewport(ctx, 0, 0, (u16)W, (u16)H, 0.0f, 1.0f, scale, offset);
}
/* debug (opt showmesh N): draws of model N (mesh key >> 12, as the probes print it) with colour on, depth test always,
   no stencil: to see where a pass that writes no colour lands (Mario's silhouette mark, 2026-12-29). */
int gShowMesh;
int gUvProbe; /* render_core.c: opt uvprobe */
/* opt alphaskip 1: blended draws whose pixels of alpha 0 change nothing (source by its alpha, the destination kept by 1 -
   alpha or 1, added; no depth or stencil written) take the RSX's alpha test (alpha > 0): those pixels skip the blend's
   read and write of the picture. Dreadnought's launch-star flash: seven particle quads of up to a whole 1080p screen
   each, 4.8 ms of the RSX at the blend unit's rate (2026-12-29). DISPROVEN on the console (lab238, Dreadnought step
   5100 A/B): pixels blended 14.3M -> 9.6M but the RSX's time the same (16.07 / 16.06 ms inside draws), and one of two
   shots 27k pixels apart. Kept off; the switch stays for the record. */
int gBubbleView; static uint32_t gBubbleViews; /* opt bubbleview: see bubble_rows */
/* opt bubbleview (2026-12-29, Bubble Breeze's white bubble): BigBubbleDrawer's environment lookup takes the raw normal
   through the camera view matrix's rotation (its GX texture matrix is the view matrix with the translation (1, 1, 1.5));
   rows 21-23 are the game's normal matrix, which it loads as identity for this draw: the world normal then reads the
   map's opaque edge. The big bubble's draws (site pixel 6) get the view's rotation (rows 18-20) in rows 21-23. */
static const RGpuMesh* bubble_rows(const RDraw* d) {
    if (!gBubbleView || d->site_pixel != 6 || !d->gpu->rows || d->gpu->row_count < 24) return d->gpu;
    static float sBubbleRows[GPU_ROWS][4];
    static RGpuMesh sBubbleMesh;
    const uint32_t n = d->gpu->row_count < GPU_ROWS ? d->gpu->row_count : GPU_ROWS;
    memcpy(sBubbleRows, d->gpu->rows, sizeof(float[4]) * n);
    for (int row = 0; row < 3; ++row) {
        for (int c = 0; c < 3; ++c) sBubbleRows[21 + row][c] = sBubbleRows[18 + row][c];
        sBubbleRows[21 + row][3] = 0.0f;
    }
    sBubbleMesh = *d->gpu;
    sBubbleMesh.rows = (const float(*)[4])sBubbleRows;
    gBubbleViews++;
    return &sBubbleMesh;
}
int gAlphaSkip;
static uint32_t gAlphaSkipDraws;
static int alpha_skip(const RDraw* d, uint8_t src, uint8_t dst) {
    if (!gAlphaSkip || d->blend.op != 1) return 0;
    const uint32_t sf = gcm_factor(src), df = gcm_factor(dst);
    if (sf != GCM_SRC_ALPHA || (df != GCM_ONE_MINUS_SRC_ALPHA && df != GCM_ONE)) return 0;
    if (d->depth_test && d->depth_write) return 0;
    if (d->stencil_test && d->stencil_op) return 0;
    return 1;
}

static void apply_draw_state(const RDraw* d) {
    static RDraw sShow;
    /* -1: every draw that marks the stencil behind a surface without colour (depth GEQUAL, stencil add): the silhouette
       mark and the shadow volumes' front faces */
    const int markState = d->depth_test && (d->depth_func & 7u) == 6 && !d->depth_write && d->stencil_test == 1 && d->stencil_op == 1 && !d->blend.color_write;
    if (gShowMesh && (gShowMesh == -1 ? markState : (d->mesh_key >> 12) == (uint32_t)gShowMesh)) {
        sShow = *d;
        sShow.depth_test = 1, sShow.depth_func = 7, sShow.depth_write = 0, sShow.stencil_test = 0, sShow.stencil_op = 0;
        sShow.blend.color_write = 1, sShow.blend.op = 0;
        d = &sShow;
    }
    apply_depth_range(d);
    const uint8_t src = scene_factor(d->blend.src), dst = scene_factor(d->blend.dst);
    const int alphaWrite = d->blend.alpha_write && (gSceneAlphaOld || gDrawingTarget);
    const uint32_t keys[3] = {
        (uint32_t)d->depth_test | (uint32_t)d->depth_func << 8 | (uint32_t)d->depth_write << 16 |
            (uint32_t)d->stencil_test << 24 | (uint32_t)d->stencil_op << 28 | (uint32_t)(gZcullOff != 0) << 30,
        (uint32_t)d->blend.op | (uint32_t)src << 8 | (uint32_t)dst << 16 | (uint32_t)alpha_skip(d, src, dst) << 24,
        (uint32_t)d->blend.color_write | (uint32_t)alphaWrite << 8 | (uint32_t)(gCullMode ? d->cull : 0) << 16 | (uint32_t)gCullMode << 20 | (uint32_t)(gCullAll && !gInOverlay) << 24
    };
    for (uint32_t group = 0; group < 3; ++group) {
        if (!gNoCaches && (gDrawValid & (1u << group)) && gDrawKeys[group] == keys[group]) { gStateSkipped++; continue; }
        gStateSent++;
        if (group == 0) {
            rsxSetDepthTestEnable(ctx, d->depth_test ? GCM_TRUE : GCM_FALSE);
            if (d->depth_test) rsxSetDepthFunc(ctx, GCM_NEVER + (d->depth_func & 7u));
            rsxSetDepthWriteEnable(ctx, d->depth_test && d->depth_write ? GCM_TRUE : GCM_FALSE);
            {
                const int culls = (d->depth_func & 7u) == 1 || (d->depth_func & 7u) == 2 || (d->depth_func & 7u) == 3; /* LESS, EQUAL, LEQUAL */
                const int own = !gTargetDepthPitch; /* the frame's depth buffer, which the culling data belongs to */
                const int use = gZcBound && !gZcullOff && own && d->depth_test && culls;
                if (use && gZcDirty) rsxSetZCullInvalidate(ctx), gZcInvalidates++, gZcDirty = 0;
                if (use != gZcOn) rsxSetZCullEnable(ctx, use ? GCM_TRUE : GCM_FALSE, GCM_FALSE), gZcOn = use;
                if (own && d->depth_test && d->depth_write && !culls) gZcDirty = 1;
                gZcDraws += (uint32_t)use;
            }
            rsxSetStencilTestEnable(ctx, d->stencil_test ? GCM_TRUE : GCM_FALSE);
            if (d->stencil_test) {
                static const uint32_t test[4] = {GCM_ALWAYS, GCM_ALWAYS, GCM_EQUAL, GCM_NOTEQUAL};
                static const uint32_t op[4] = {GCM_KEEP, GCM_INCR, GCM_DECR, GCM_ZERO};
                rsxSetStencilFunc(ctx, test[d->stencil_test & 3], 0, 0xff);
                rsxSetStencilMask(ctx, 0xff);
                rsxSetStencilOp(ctx, GCM_KEEP, GCM_KEEP, op[d->stencil_op & 3]);
            }
        } else if (group == 1) {
            rsxSetBlendEnable(ctx, d->blend.op ? GCM_TRUE : GCM_FALSE);
            if (d->blend.op) {
                const uint32_t eq = d->blend.op == 2 ? GCM_FUNC_REVERSE_SUBTRACT : GCM_FUNC_ADD;
                const uint32_t sf = d->blend.op == 2 ? GCM_ONE : gcm_factor(src);
                const uint32_t df = d->blend.op == 2 ? GCM_ONE : gcm_factor(dst);
                /* the alpha channel takes alpha factors for colour ones (pipelines_vk.cpp alpha_factor) */
                const uint32_t sa = sf == GCM_SRC_COLOR ? GCM_SRC_ALPHA : sf == GCM_ONE_MINUS_SRC_COLOR ? GCM_ONE_MINUS_SRC_ALPHA :
                                    sf == GCM_DST_COLOR ? GCM_DST_ALPHA : sf == GCM_ONE_MINUS_DST_COLOR ? GCM_ONE_MINUS_DST_ALPHA : sf;
                const uint32_t da = df == GCM_SRC_COLOR ? GCM_SRC_ALPHA : df == GCM_ONE_MINUS_SRC_COLOR ? GCM_ONE_MINUS_SRC_ALPHA :
                                    df == GCM_DST_COLOR ? GCM_DST_ALPHA : df == GCM_ONE_MINUS_DST_COLOR ? GCM_ONE_MINUS_DST_ALPHA : df;
                rsxSetBlendEquation(ctx, eq, eq);
                rsxSetBlendFunc(ctx, sf, df, sa, da);
            }
            {
                const int skip = alpha_skip(d, src, dst);
                if (skip != gAlphaTestOn) {
                    if (skip) rsxSetAlphaFunc(ctx, GCM_GREATER, 0);
                    rsxSetAlphaTestEnable(ctx, skip ? GCM_TRUE : GCM_FALSE);
                    gAlphaTestOn = skip;
                }
                gAlphaSkipDraws += (uint32_t)skip;
            }
        } else {
            rsxSetColorMask(ctx, (d->blend.color_write ? GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R : 0) |
                (alphaWrite ? GCM_COLOR_MASK_A : 0));
            /* Face culling as the game asks (NEBULA_CULL_BACK 1, FRONT 2). Until 2026-11-28 the RSX drew both faces of
               everything: Matter Splatter's stencil volumes (front faces add, back faces take) cancelled out, so its dark
               fill covered the screen; closed see-through objects blended twice; every back face cost fill. The RSX
               measures winding from the upper-left corner as D3D does (RPCS3's notes), and the game's front is clockwise
               there. Debug: 1 as the game, 2 the winding flipped, 0 off. */
            const uint8_t cull = gCullMode ? d->cull : 0;
            if (gCullAll && !gInOverlay) {
                /* a measurement (opt cullall 1): every triangle rejected after its vertices are worked out, so the RSX's
                   time is the vertices' and the draws' own, without any pixels */
                rsxSetFrontFace(ctx, GCM_FRONTFACE_CW);
                rsxSetCullFace(ctx, GCM_CULL_ALL);
                rsxSetCullFaceEnable(ctx, GCM_TRUE);
            } else if (cull == 1 || cull == 2) {
                rsxSetFrontFace(ctx, gCullMode == 2 ? GCM_FRONTFACE_CCW : GCM_FRONTFACE_CW);
                rsxSetCullFace(ctx, cull == 1 ? GCM_CULL_BACK : GCM_CULL_FRONT);
                rsxSetCullFaceEnable(ctx, GCM_TRUE);
            } else {
                rsxSetCullFaceEnable(ctx, GCM_FALSE);
            }
        }
        gDrawKeys[group] = keys[group];
        gDrawValid |= 1u << group;
    }
}

/* Vertex programs stay resident in the RSX's 512 instruction slots: each is uploaded once at a free place and later
   draws only move the start (a program with no instructions and that start: PSL1GHT's block loader then sends only
   the start and the masks). The game's programs have no branches (checked: no BRA/CAL/RET in vprograms), so their
   code runs at any address. When the slots are full, all are forgotten and filling starts over at 0. */
enum { VP_SLOTS = 512, VP_RESIDENT = 40 };
/* The programs in the slots now (at most 512 / 19 of the smallest at once), oldest first. When the next upload does not
   fit, filling wraps to 0 and only the programs it overwrites are forgotten: the recently used ones stay (the earlier
   cache forgot all 512 slots each time they filled, 90 uploads a frame in Honeyhive). */
static struct { const void* code; uint16_t start, length; } gVpResident[VP_RESIDENT];
static uint32_t gVpResidentCount, gVpNext;
static uint32_t gVpSwitches, gVpUploads, gVpResets;
int gVpCacheOff; /* debug menu: every switch uploads the program at 0, as before */
static void vp_bind(const rsxVertexProgram* vp, const void* ucode) {
    if (gVpCacheOff) {
        rsxLoadVertexProgramBlock(ctx, (rsxVertexProgram*)vp, ucode);
        gVpResidentCount = 0, gVpNext = 0, gVpUploads++;
        return;
    }
    for (uint32_t i = 0; i < gVpResidentCount; i++)
        if (gVpResident[i].code == ucode) {
            rsxVertexProgram sw = *vp;
            sw.insn_start = gVpResident[i].start, sw.num_insn = 0; /* only the start and the masks are sent */
            rsxLoadVertexProgramBlock(ctx, &sw, ucode);
            gVpSwitches++;
            return;
        }
    const uint32_t n = vp->num_insn;
    if (gVpNext + n > VP_SLOTS) gVpNext = 0, gVpResets++;
    /* Forget what the upload overwrites (and the oldest if the list is full). */
    uint32_t keep = 0;
    for (uint32_t i = 0; i < gVpResidentCount; i++) {
        const uint32_t s0 = gVpResident[i].start, s1 = s0 + gVpResident[i].length;
        if (s1 <= gVpNext || s0 >= gVpNext + n) gVpResident[keep++] = gVpResident[i];
    }
    gVpResidentCount = keep;
    if (gVpResidentCount == VP_RESIDENT) {
        memmove(&gVpResident[0], &gVpResident[1], sizeof(gVpResident[0]) * (VP_RESIDENT - 1));
        gVpResidentCount--;
    }
    rsxVertexProgram up = *vp;
    up.insn_start = gVpNext;
    rsxLoadVertexProgramBlock(ctx, &up, ucode);
    gVpUploads++;
    gVpResident[gVpResidentCount].code = ucode, gVpResident[gVpResidentCount].start = (uint16_t)gVpNext;
    gVpResident[gVpResidentCount++].length = (uint16_t)n;
    gVpNext += n;
}

extern float gItemEyeToWorld[3][4];
static void upload_vertex_constants(const rsxVertexProgram* vp, const RGpuMesh* g) {
    /* Programs are immutable. Keep compact sorted metadata for the complete
       working set, rather than thrashing a 64-entry, 240 KB direct-mapped cache.
       Store 16-bit source indices, not 64-bit pointers. Allocation failure keeps
       the identical stack-built plan; no shader or draw can be dropped. */
    typedef struct ConstPlan {const rsxVertexProgram *vp;struct ConstPlan *next;
        uint32_t count;uint16_t ordered[];} ConstPlan;
    static ConstPlan *plans[512];
    uint32_t bucket=(((uintptr_t)vp>>6)^((uintptr_t)vp>>13))&511;
    ConstPlan *plan=plans[bucket];while(plan && plan->vp!=vp)plan=plan->next;
    const rsxProgramConst *cs=(const rsxProgramConst*)((const uint8_t*)vp+vp->const_off);
    uint16_t stackOrdered[468];const uint16_t *ordered;uint32_t planCount;
    if(!plan) {
        uint16_t byreg[468];memset(byreg,0xff,sizeof(byreg));
        for(uint32_t i=0;i<vp->num_const;i++)if(cs[i].index<468)byreg[cs[i].index]=(uint16_t)i;
        planCount=0;
        for(uint32_t at=0;at<468;at++)if(byreg[at]!=0xffff)stackOrdered[planCount++]=byreg[at];
        const uint32_t bytes=sizeof(*plan)+planCount*sizeof(uint16_t);
        if(gVertexPlanCount<512 && bytes<=(128u<<10)-gVertexPlanBytes)plan=malloc(bytes);
        if(plan) {
            plan->vp=vp;plan->count=planCount;memcpy(plan->ordered,stackOrdered,planCount*sizeof(uint16_t));
            plan->next=plans[bucket];plans[bucket]=plan;gVertexPlanCount++;gVertexPlanBytes+=bytes;
        }
    }
    if(plan){ordered=plan->ordered;planCount=plan->count;}else ordered=stackOrdered;
    if(!gConstProgram) {
        memset(gConstValid,0,sizeof(gConstValid));
    }
    gConstProgram=vp;
    uint32_t first=0,count=0;
    for(uint32_t i=0;i<planCount;i++) {
        const rsxProgramConst *c=cs+ordered[i];uint32_t at=c->index;
        const float zero[4]={0};const void *value=zero;
        if(c->is_internal)value=c->values;
        else if(c->values[0].u>=457u&&c->values[0].u<460u)value=gItemEyeToWorld[c->values[0].u-457u]; /* render_core.c item_eye_to_world */
        else if(c->values[0].u<g->row_count)value=g->rows[c->values[0].u];
        gConstSeen++;
        int changed=gNoCaches||!gConstValid[at]||memcmp(gConstRegs[at],value,16);
        if(count && (!changed || at!=first+count)) {
            rsxLoadVertexProgramParameterBlock(ctx,first,count,&gConstRegs[first][0]);
            gConstSent+=count;count=0;
        }
        if(changed) {
            memcpy(gConstRegs[at],value,16);gConstValid[at]=1;
            if(!count)first=at;
            count++;
        }
    }
    if(count) {
        rsxLoadVertexProgramParameterBlock(ctx,first,count,&gConstRegs[first][0]);
        gConstSent+=count;
    }
}

static uint32_t gcm_wrap(uint8_t mode) {
    return mode == 1 ? GCM_TEXTURE_REPEAT : mode == 2 ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE;
}

int render_rsx_load_vprograms(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        smg_log("[rsx] vertex programs: cannot open %s (the CPU transforms everything)\n", path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    gVPack = n > 16 ? (uint8_t*)memalign(64, (size_t)n) : NULL;
    size_t got = gVPack ? fread(gVPack, 1, (size_t)n, f) : 0;
    fclose(f);
    if (!gVPack || got != (size_t)n || memcmp(gVPack, "SMGVPRG1", 8) != 0) {
        smg_log("[rsx] vertex programs: %s unreadable\n", path);
        free(gVPack);
        gVPack = NULL;
        return 0;
    }
    memcpy(&gVEntryCount, gVPack + 8, 4);
    gVEntries = (const ProgramEntry*)(gVPack + 16);
    return (int)gVEntryCount;
}

int render_rsx_load_programs(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        smg_log("[rsx] programs: cannot open %s\n", path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    gPack = n > 16 ? (uint8_t*)memalign(64, (size_t)n) : NULL;
    size_t got = gPack ? fread(gPack, 1, (size_t)n, f) : 0;
    fclose(f);
    if (!gPack || got != (size_t)n || memcmp(gPack, "SMGPROG1", 8) != 0) {
        smg_log("[rsx] programs: %s unreadable (%ld bytes, read %lu, %s)\n", path, n, (unsigned long)got,
                gPack ? "not a program pack" : "no memory");
        return 0;
    }
    memcpy(&gEntryCount, gPack + 8, 4);
    gEntries = (const ProgramEntry*)(gPack + 16);
    return (int)gEntryCount;
}

/* A program by its id: found before in one step (a table of 512 by the id's bits), else by the search below. Each draw
   asked two to four times, a dozen steps through 5800 entries each (profile, 2026-12-19). The packs never change once
   loaded. opt lookupoff 1: the search every time. */
int gLookupOff;
typedef struct ProgramHit { uint64_t id; const ProgramEntry* entry; uint32_t known; } ProgramHit;
static ProgramHit gPixelHits[512], gVertexHits[512];
static const ProgramEntry* find_program_search(uint64_t id);
static const ProgramEntry* find_program(uint64_t id) {
    ProgramHit* h = &gPixelHits[(uint32_t)(id ^ id >> 23 ^ id >> 41) & 511u];
    if (h->known && h->id == id && !gLookupOff) return h->entry;
    const ProgramEntry* e = find_program_search(id);
    if (gEntryCount) h->id = id, h->entry = e, h->known = 1;
    return e;
}
static const ProgramEntry* find_program_search(uint64_t id) {
    static const ProgramEntry sun = {0xd21bc1528a941fb6ull,0,sizeof(smg_sun_material),{3,0,0xff}};
    if(id==sun.id)return &sun;
    static const ProgramEntry re879ed4207415262={0xe879ed4207415262ull,0,sizeof(smg_recovered_e879ed4207415262),{1,8,3,0,0xff}};
    if(id==re879ed4207415262.id)return &re879ed4207415262;
    static const ProgramEntry r7517c1df3fedd974={0x7517c1df3fedd974ull,0,sizeof(smg_recovered_7517c1df3fedd974),{1,8,3,0,0xff}};
    if(id==r7517c1df3fedd974.id)return &r7517c1df3fedd974;
    static const ProgramEntry rdb47d82d48518f9d={0xdb47d82d48518f9dull,0,sizeof(smg_recovered_db47d82d48518f9d),{1,8,3,0,0xff}};
    if(id==rdb47d82d48518f9d.id)return &rdb47d82d48518f9d;
    static const ProgramEntry raa14bdcb6981c4d9={0xaa14bdcb6981c4d9ull,0,sizeof(smg_recovered_aa14bdcb6981c4d9),{1,8,3,0,0xff}};
    if(id==raa14bdcb6981c4d9.id)return &raa14bdcb6981c4d9;
    uint32_t lo = 0, hi = gEntryCount;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (gEntries[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < gEntryCount && gEntries[lo].id == id ? &gEntries[lo] : NULL;
}

/* A constant's value into each place the program's code holds it, halves of each word swapped (as PSL1GHT's
   rsxSetFragmentProgramParameter writes them). */
static void patch_value(uint8_t* ucode, const uint32_t* offsets, uint32_t count, const float v[4]) {
    uint32_t w[4];
    memcpy(w, v, sizeof(w));
    for (int i = 0; i < 4; i++) w[i] = w[i] << 16 | w[i] >> 16;
    for (uint32_t k = 0; k < count; k++) memcpy(ucode + offsets[k], w, sizeof(w));
}

/* The SPU encoder's draws (enc_draw): the bind is noted for the draw's record, not written here. */
int gTccTest; /* debug: texcoord 1's control word (opt tcc 1..4: 0, 2D, 3D, both) after the PPU's fragment binds */
static int gEncDefer, gEncFpMode;
static const rsxFragmentProgram* gEncFp;
static uint32_t gEncFpOffset;
static void bind_fragment(const rsxFragmentProgram *fp,uint32_t offset) {
    if (gEncDefer) {
        if (gFragmentBound == fp) {
            if (gFragmentOffset == offset) { gFragmentBindSkipped++; return; }
            gEncFpMode = 2, gFragmentBindAddress++;
        } else gEncFpMode = 1, gFragmentBindSent++;
        gEncFp = fp, gEncFpOffset = offset;
        gFragmentBound = fp, gFragmentOffset = offset;
        return;
    }
    if(!gNoCaches && gFragmentBound==fp) {
        if(gFragmentOffset==offset){gFragmentBindSkipped++;return;}
        rsxUpdateFragmentProgramLocation(ctx,offset,GCM_LOCATION_RSX);
        gFragmentBindAddress++;
    } else {
        rsxLoadFragmentProgramLocation(ctx,(rsxFragmentProgram*)fp,offset,GCM_LOCATION_RSX);
        gFragmentBindSent++;
    }
    gFragmentBound=fp;gFragmentOffset=offset;
    if (gTccTest) { /* debug (opt tcc N, the PPU's binds): texcoord 1's control word set to N - 1 after each */
        static const uint32_t kVal[4] = {0x00, 0x01, 0x10, 0x11};
        if (ctx->current + 2 > ctx->end && ctx->callback != NULL) mesh_async_fence(), rsxContextCallback(ctx, 2);
        ctx->current[0] = (1u << 18) | (0x0b40 + 4);
        ctx->current[1] = kVal[(gTccTest - 1) & 3];
        ctx->current += 2;
    }
}
#define SMG_BIND_FRAGMENT(fp,offset) bind_fragment(fp,offset)
#define SMG_FRAGMENT_CODE_CHANGED() (gFragmentBound=NULL)

int gWaterWposOff; /* debug: the water materials read the screen copy through the game's projection again */
/* The screen-copy choice (hlsl_to_cg.py screen_pick): scrmaps[row] flags which of the draw's textures (4 a row) are
   copies of the frame, so their projected reads take the pixel's screen place; scrxf turns WPOS into the copy's
   texture coordinates. Written by both program paths (cached_fragment and load_program_blob): a constant either left
   unwritten keeps what cgcomp put in (2026-11-28: skies read by the screen place when they were no copy). */
static void screen_copy_values(int row, const RDraw* d, float out[4]) {
    if (row < 0) {
        out[0] = 1.0f / (float)W;
        out[1] = gRefractMode == 1 ? 1.0f / (float)H : -1.0f / (float)H;
        out[2] = gRefractMode == 1 ? 0.0f : 1.0f, out[3] = 0.0f;
        return;
    }
    for (uint32_t j = 0; j < 4; j++) {
        const uint32_t k = 4u * (uint32_t)row + j;
        const RTexture* tex = k < d->map_count ? d->maps[k].texture : NULL;
        out[j] = gRefractMode != 2 && tex && tex->screen_copy ? 1.0f : 0.0f;
    }
}
/* each program that reads a screen copy, once: by the screen place (it has scrmaps) or not (the next one to look at) */
static void screen_copy_note(const RDraw* d, int picks) {
    int copyMap = -1;
    for (uint32_t k = 0; k < d->map_count; k++)
        if (d->maps[k].texture && d->maps[k].texture->screen_copy) { copyMap = (int)k; break; }
    if (copyMap < 0) return;
    if (picks && gRefractMode != 2) gScreenPicks++;
    static uint64_t sSeen[64];
    static uint32_t sSeenCount;
    for (uint32_t k = 0; k < sSeenCount; k++)
        if (sSeen[k] == d->pixel_program) return;
    if (sSeenCount == 64) return;
    sSeen[sSeenCount++] = d->pixel_program;
    smg_log("[screen-copy] p%016llx reads a screen copy (map %d of %u): %s\n", (unsigned long long)d->pixel_program, copyMap, d->map_count,
            picks ? "by the screen place" : "NOT by the screen place (its own coordinates)");
}
/* The constants tools/fp_slim.py moved off the RSX: mr[k] = 1 / m[k] per component (0 stays 0), mf[k] = m[k]'s fog range
   (x start, y end) as the scale and offset of one multiply-add: saturate(z * scale + offset) = fog_amount(z, start, end). */
static void slim_values(int fog, const float* row, float* out) {
    if (fog) {
        const float range = fmaxf(row[1] - row[0], 1.0e-6f);
        out[0] = 1.0f / range, out[1] = -row[0] / range, out[2] = out[3] = 0.0f;
    } else {
        for (int c = 0; c < 4; c++) out[c] = row[c] != 0.0f ? 1.0f / row[c] : 0.0f;
    }
}
/* ocean_ring_fast2's constants (2026-12-30), what ocean_ring_fast computed every pixel from constants alone: ringk = the
   step texture's offset scale m[2].x / m[2].zw (x, y) and its -128 centre with the screen's flip, 1 - 128 k (z, w);
   wflip = the screen place's scale (1 / W, -1 / H), the light line's level m[0].a * 255 (z) and the flip's 1 (w). */
int gRingK = 1; /* opt ringk 0: ocean_ring_fast (its 36 instructions) instead of ocean_ring_fast2 */
int gRingNoStep = 1; /* opt ringnostep 0: the translated ocean_ring where the step texture is off, not ocean_ring_fast3 */
/* water_camera_fast (the screen under water): its strength m[0].a, 0 where it rounds to 0 in 8 bits ("wcama").
   opt wcamfast 1 takes it (2026-12-30: 17 -> 11 instructions; off until a same-build A/B). */
int gWcamFast;
static void wcam_values(const RDraw* d, float* out) {
    const float a = d->pixel_row_count > 0 ? d->pixel_rows[0][3] : 0.0f;
    out[0] = floorf(a * 255.0f + 0.5f) <= 0.0f ? 0.0f : a, out[1] = out[2] = out[3] = 0.0f;
}
static void ring_values(int flip, const RDraw* d, float* out) {
    static const float kNone[4];
    if (flip) {
        const float* r0 = d->pixel_row_count > 0 ? d->pixel_rows[0] : kNone;
        out[0] = 1.0f / (float)W, out[1] = -1.0f / (float)H, out[2] = r0[3] * 255.0f, out[3] = 1.0f;
    } else {
        const float* r2 = d->pixel_row_count > 2 ? d->pixel_rows[2] : kNone;
        const float kx = r2[2] != 0.0f ? r2[0] / r2[2] : 0.0f, ky = r2[3] != 0.0f ? r2[0] / r2[3] : 0.0f;
        out[0] = kx, out[1] = ky, out[2] = -128.0f * kx, out[3] = 1.0f - 128.0f * ky;
    }
}
/* cgcomp's perspective rule (opt pcfix 1): it set "perspective correction off" on every MUL, DP2, DP2A, DP3, DP4 and DIV,
   and with it off the RSX hands the instruction an interpolated input divided by w. Only reads whose result does not
   depend on the input's scale may have it (NRM, a cube map's direction; the rule the L4D2 port's cgcomp keeps): a
   projected read's uv.xy / uv.z multiplied a w-divided xy by a whole 1/z, and a normal dotted straight from its input
   came out w times too small (2026-12-22: the crystals' highlight read HightLight00 at about (0, 0), black). The bit
   is cleared in the copy sent to the RSX; the instruction after one that reads a constant holds the constant. */
int gPcFix = 4; /* 4 since lab287 (2026-12-31: with vprograms4 and rgbamips 2 the skies' projected reads match the Wii
   reference; 43-galaxy replays on PS3 #1). 0 never, 1 every program, 2 the programs below (proven on the console), 3 every program but the deny list,
                   4 every program, a projected pair's RCP joined to its MUL (fp_pc_fix) */
static int pc_fix_on(const RDraw* d) {
    if (gPcFix == 1 || gPcFix == 4) return 1;
    if (gPcFix == 3) {
        /* 2026-12-29: every program (Hurry-Scurry's sky back from a milky grey band to its blue swirl, its tiles' checker
           pattern back), but the ones it breaks: Good Egg's sea of clouds (noise, 2026-12-22). */
        return !d || d->pixel_program != 0x6fff4d9e9a32e085ull;
    }
    if (gPcFix != 2 || !d) return 0;
    /* 2026-12-22: the crystals' highlight (HightLight00 by the projected normal: white streaks back). Not every
       program: Good Egg's sea of clouds (p6fff4d9e9a32e085) turned to noise with it, not understood yet. */
    return d->pixel_program == 0x2f3788d425bcadf8ull;
}
/* opt pcfix 4: a projected read's pair, RCP Rk <- tcN.z then MUL with the bit (tcN.xy * Rk), keeps the bit on its MUL
   and gets it on its RCP too: (xy / w) * (1 / (z / w)) = xy / z, w cancelled, nothing rebuilt per pixel. Cleared on
   the MUL instead (pcfix 1 and 3), the RSX's own division of both by w turned Good Egg's sea of clouds to per-pixel
   noise and streaks (2026-12-22, again 2026-12-29 with mips). Returns the pairs joined. */
static uint32_t gPcPairs;
static int fp_pc_pair(uint8_t* code, uint32_t bytes, uint32_t* keep, int keepMax) {
    enum { MAXI = 512 };
    uint32_t at[MAXI];
    int n = 0, kept = 0;
    for (uint32_t o = 0; o + 16 <= bytes && n < MAXI; o += 16) {
        uint32_t h0, h1, h2, h3, w[4];
        memcpy(w, code + o, 16);
        h0 = (w[0] >> 16) | (w[0] << 16), h1 = (w[1] >> 16) | (w[1] << 16), h2 = (w[2] >> 16) | (w[2] << 16), h3 = (w[3] >> 16) | (w[3] << 16);
        (void)h3;
        at[n++] = o;
        const int branch = (h2 >> 31) & 1;
        const int constant = !branch && ((h1 & 3u) == 2u || (h2 & 3u) == 2u || (w[3] >> 16 & 3u) == 2u);
        if (h0 & 1u) break;
        if (constant) o += 16;
    }
    for (int i = 0; i < n; i++) {
        uint32_t w[4], h[4];
        memcpy(w, code + at[i], 16);
        for (int k = 0; k < 4; k++) h[k] = (w[k] >> 16) | (w[k] << 16);
        const uint32_t op = (h[0] >> 24) & 0x3f, input = (h[0] >> 13) & 15, dst = (h[0] >> 1) & 63;
        if (op != 0x1a || (h[2] >> 31) || (h[1] & 3u) != 1u || input < 4 || input > 11 || ((h[0] >> 7) & 1)) continue; /* RCP R <- tc */
        for (int j = i + 1; j < n; j++) {
            uint32_t v[4], g[4];
            memcpy(v, code + at[j], 16);
            for (int k = 0; k < 4; k++) g[k] = (v[k] >> 16) | (v[k] << 16);
            const uint32_t op2 = (g[0] >> 24) & 0x3f;
            if (op2 != 0x02 || !(g[3] >> 31) || ((g[0] >> 13) & 15) != input) continue;
            int reads = 0;
            for (int k = 1; k <= 2; k++) reads |= (g[k] & 3u) == 0u && ((g[k] >> 2) & 63) == dst && !((g[k] >> 8) & 1);
            if (!reads) continue;
            h[3] |= 0x80000000u;
            w[3] = (h[3] >> 16) | (h[3] << 16);
            memcpy(code + at[i], w, 16);
            if (kept < keepMax) keep[kept++] = at[j];
            gPcPairs++;
            break;
        }
    }
    return kept;
}
static void fp_pc_fix(uint8_t* code, uint32_t bytes) {
    uint32_t keep[32];
    const int kept = gPcFix == 4 ? fp_pc_pair(code, bytes, keep, 32) : 0;
    for (uint32_t o = 0; o + 16 <= bytes; o += 16) {
        int paired = 0;
        for (int k = 0; k < kept; k++) paired |= keep[k] == o;
        if (paired) {
            uint32_t w0; memcpy(&w0, code + o, 4);
            const uint32_t h0 = (w0 >> 16) | (w0 << 16);
            uint32_t w[4]; memcpy(w, code + o, 16);
            const uint32_t h1 = (w[1] >> 16) | (w[1] << 16), h2 = (w[2] >> 16) | (w[2] << 16), h3 = (w[3] >> 16) | (w[3] << 16);
            const int constant = !((h2 >> 31) & 1) && ((h1 & 3u) == 2u || (h2 & 3u) == 2u || (h3 & 3u) == 2u);
            if (h0 & 1u) break;
            if (constant) o += 16;
            continue;
        }
        uint32_t w[4];
        memcpy(w, code + o, 16);
        uint32_t h[4];
        for (int k = 0; k < 4; k++) h[k] = (w[k] >> 16) | (w[k] << 16);
        const int branch = (h[2] >> 31) & 1;
        const uint32_t op = (h[0] >> 24) & 0x3f;
        if (!branch && (op == 0x02 || op == 0x05 || op == 0x06 || op == 0x38 || op == 0x2e || op == 0x3a) && (h[3] >> 31)) {
            h[3] &= 0x7fffffffu;
            w[3] = (h[3] >> 16) | (h[3] << 16);
            memcpy(code + o, w, 16);
        }
        const int constant = !branch && ((h[1] & 3u) == 2u || (h[2] & 3u) == 2u || (h[3] & 3u) == 2u);
        if (h[0] & 1u) break;
        if (constant) o += 16;
    }
}
#include "fp_fold.h"
static void part_values(int which, const RDraw* d, float* out); /* the slim particle cases' constants (below) */
static int part_band(const RDraw* d, float* out); /* the band particle cases' pband (below) */
#include "fp_cache.h"

/* The draw's copy of a program (`fp`, `size` bytes as cgcomp wrote it) in this frame's ring, constants written in
   (m[k] the draw's pixel rows, lights[k] its light rows, sheet its first map's size): 1, or 0 with no room. */
static const rsxFragmentProgram* gLastBlob; /* the last program load_program_blob bound, and its size: a kept draw's (RsxPlan) */
static uint32_t gLastBlobSize;
/* the bound textures of units 0-3: size, mip levels, minification filter (GCM_TEXTURE_*: 1 nearest 2 linear, 3-6 mipmapped), max LOD */
static void gpu_profile_tex(int slot) {
    for (int u = 0; u < 4; u++) {
        const TextureBinding* k = &gTextureState[u];
        gGpuProfile[slot].tw[u] = gTextureValid[u] ? k->image.width : 0, gGpuProfile[slot].th[u] = gTextureValid[u] ? k->image.height : 0;
        gGpuProfile[slot].tm[u] = gTextureValid[u] ? k->image.mipmap : 0, gGpuProfile[slot].tf[u] = (uint8_t)k->min_filter, gGpuProfile[slot].ml[u] = gTextureValid[u] ? (uint16_t)k->max_lod : 0;
    }
}
static uint16_t gpu_profile_ins(void) { return gLastBlob && gLastBlobSize > gLastBlob->ucode_off ? (uint16_t)((gLastBlobSize - gLastBlob->ucode_off) / 16) : 0; }
static int load_program_blob(const rsxFragmentProgram* fp, uint32_t size, const RDraw* d) {
    gLastBlob = fp, gLastBlobSize = size;
    if(cached_fragment(fp,size,d))return 1;
    const uint32_t ucode_size = size - fp->ucode_off;
    if (gFpCursor + ucode_size + 64 > FP_RING) return 0;
    uint8_t* code = gFpRing[gFrames & 1] + gFpCursor;
    memcpy(code, (const uint8_t*)fp + fp->ucode_off, ucode_size);
    if (pc_fix_on(d)) fp_pc_fix(code, ucode_size);
    const rsxProgramConst* consts = (const rsxProgramConst*)((const uint8_t*)fp + fp->const_off);
    static const float kZero[4];
    static float sFold[FOLD_KS][4]; /* tools/fp_fold.py's constants, from the program in k0's name */
    for (uint32_t c = 0; c < fp->num_const; c++) {
        const char* prog = NULL;
        if (consts[c].index != 0xffffffffu && fold_name((const char*)fp + consts[c].name_off, &prog) >= 0 && prog) {
            fold_eval(prog, d, sFold);
            break;
        }
    }
    for (uint32_t c = 0; c < fp->num_const; c++) {
        if (consts[c].index == 0xffffffffu) continue;
        const char* name = (const char*)fp + consts[c].name_off;
        const float* v = kZero;
        const int foldIndex = fold_name(name, NULL);
        if (foldIndex >= 0) {
            v = sFold[foldIndex];
        } else if (name[0] == 'm' && name[1] == '[') {
            uint32_t k = (uint32_t)atoi(name + 2);
            if (k < d->pixel_row_count) v = d->pixel_rows[k];
        } else if (strncmp(name, "lights[", 7) == 0) {
            uint32_t k = (uint32_t)atoi(name + 7);
            if (k < d->light_row_count) v = d->light_rows[k];
        } else if (strcmp(name, "screen") == 0) {
            static float s[4];
            s[0] = 1.0f / (float)W, s[1] = 1.0f / (float)H, s[2] = (float)W, s[3] = (float)H; /* the surface drawn to */
            v = s;
        } else if (strcmp(name, "pband") == 0) {
            static float s[4];
            part_band(d, s);
            v = s;
        } else if (strcmp(name, "pk0") == 0 || strcmp(name, "pk1") == 0 || strcmp(name, "pref") == 0) {
            static float s[4];
            part_values(name[1] == 'r' ? 2 : name[2] - '0', d, s);
            v = s;
        } else if (strcmp(name, "wcama") == 0) {
            static float s[4];
            wcam_values(d, s);
            v = s;
        } else if (strcmp(name, "ringk") == 0 || strcmp(name, "wflip") == 0) {
            static float s[4];
            ring_values(name[0] == 'w', d, s);
            v = s;
        } else if (strcmp(name, "wscreen") == 0) {
            static float s[4];
            s[0] = 1.0f / (float)W, s[1] = 1.0f / (float)H, s[2] = gWaterWposOff ? 0.0f : 1.0f, s[3] = 0.0f;
            v = s;
        } else if ((name[0] == 'm' && (name[1] == 'r' || name[1] == 'f') && name[2] == '[')) {
            static float sv[4];
            const uint32_t k = (uint32_t)atoi(name + 3);
            memset(sv, 0, sizeof(sv));
            if (k < d->pixel_row_count) slim_values(name[1] == 'f', d->pixel_rows[k], sv);
            v = sv;
        } else if (strncmp(name, "scrmaps[", 8) == 0) {
            static float sv[4];
            screen_copy_values(atoi(name + 8), d, sv);
            v = sv;
        } else if (strcmp(name, "scrxf") == 0) {
            static float sv[4];
            screen_copy_values(-1, d, sv);
            v = sv;
        } else if (strcmp(name, "sheet") == 0) {
            static float s[4];
            const RTexture* tex = d->map_count ? d->maps[0].texture : NULL;
            s[0] = tex ? (float)tex->width : 1.0f, s[1] = tex ? (float)tex->height : 1.0f, s[2] = s[3] = 0.0f;
            v = s;
        } else {
            continue;
        }
        const uint32_t* table = (const uint32_t*)((const uint8_t*)fp + consts[c].index);
        patch_value(code, table + 1, table[0], v);
    }
    {
        int picks = 0;
        for (uint32_t c = 0; c < fp->num_const; c++)
            if (consts[c].index != 0xffffffffu && !strncmp((const char*)fp + consts[c].name_off, "scrmaps[", 8)) picks = 1;
        screen_copy_note(d, picks);
    }
    uint32_t offset;
    if (rsxAddressToOffset(code, &offset)) return 0;
    bind_fragment(fp,offset);
    gFpCursor += (ucode_size + 63) & ~63u;
    return 1;
}

int gRefractMode; /* debug menu "Refraction": 0 screen position (WPOS), 1 the same flipped, 2 the game's coordinates */
#include "shaders/crystal_vp.h"
#include "shaders/sea_vp.h"
int gSeaVp; /* debug (opt seavp 1/2/3): Good Egg's sea vertex program vd1c374ab212ad882 hand-compiled (shaders/sea_vp/) */
int gCrystalVp; /* debug (opt crystalvp 1/2): the crystals' highlight vertex program without its projected guard / with a ?: guard */
int gCrystalTest; /* debug (opt crystaltest 1..5): parts of the crystals' highlight alone (shaders/crystal_test*.fcg) */
int gSeaTest; /* opt seatest 1-3: see load_program */
int gGlareTest; /* debug menu: 0 off; 1 mask, 2 uv1, 3 strength, 4 texture 0 of the Sun's glare as opaque colours */
static int load_program(const ProgramEntry* e, const RDraw* d) {
    const uint8_t *code=NULL;uint32_t size=0,which=0;
    if (e->id == 0x99265d76e8ece1efull && gGlareTest) {
        static const unsigned char* const kTest[4] = {smg_glare_mask, smg_glare_uv1, smg_glare_strength, smg_glare_tex0};
        static const uint32_t kSize[4] = {sizeof(smg_glare_mask), sizeof(smg_glare_uv1), sizeof(smg_glare_strength), sizeof(smg_glare_tex0)};
        const int k = (gGlareTest - 1) & 3;
        return load_program_blob((const rsxFragmentProgram*)kTest[k], kSize[k], d);
    }
    if (e->id == 0x6fff4d9e9a32e085ull && gSeaTest >= 1 && gSeaTest <= 3) {
        /* opt seatest (2026-12-29): Good Egg's sea of clouds as its projected coordinate (1), texture 0 alone (2), q (3) */
        static const unsigned char* const kTest[3] = {smg_sea_test1, smg_sea_test2, smg_sea_test3};
        static const uint32_t kSize[3] = {sizeof(smg_sea_test1), sizeof(smg_sea_test2), sizeof(smg_sea_test3)};
        return load_program_blob((const rsxFragmentProgram*)kTest[gSeaTest - 1], kSize[gSeaTest - 1], d);
    }
    if (e->id == 0x2f3788d425bcadf8ull && gCrystalTest >= 1 && gCrystalTest <= 33) {
        static const unsigned char* const kTest[33] = {smg_crystal_test1, smg_crystal_test2, smg_crystal_test3, smg_crystal_test4, smg_crystal_test5,
                                                      smg_crystal_test6, smg_crystal_test7, smg_crystal_test8, smg_crystal_test9, smg_crystal_test10,
                                                      smg_crystal_test11, smg_crystal_test12, smg_crystal_test13, smg_crystal_test14, smg_crystal_test15, smg_crystal_test16,
                                                      smg_crystal_test17, smg_crystal_test18, smg_crystal_test19, smg_crystal_test20,
                                                      smg_crystal_test21, smg_crystal_test22, smg_crystal_test23, smg_crystal_test24, smg_crystal_test25, smg_crystal_test26, smg_crystal_test27,
                                                      smg_crystal_test28, smg_crystal_test29, smg_crystal_test30,
                                                      smg_crystal_test31, smg_crystal_test32, smg_crystal_test33};
        static const uint32_t kSize[33] = {sizeof(smg_crystal_test1), sizeof(smg_crystal_test2), sizeof(smg_crystal_test3), sizeof(smg_crystal_test4),
                                          sizeof(smg_crystal_test5), sizeof(smg_crystal_test6), sizeof(smg_crystal_test7), sizeof(smg_crystal_test8),
                                          sizeof(smg_crystal_test9), sizeof(smg_crystal_test10), sizeof(smg_crystal_test11),
                                          sizeof(smg_crystal_test12), sizeof(smg_crystal_test13),
                                          sizeof(smg_crystal_test14), sizeof(smg_crystal_test15), sizeof(smg_crystal_test16),
                                          sizeof(smg_crystal_test17), sizeof(smg_crystal_test18), sizeof(smg_crystal_test19), sizeof(smg_crystal_test20),
                                          sizeof(smg_crystal_test21), sizeof(smg_crystal_test22), sizeof(smg_crystal_test23),
                                          sizeof(smg_crystal_test24), sizeof(smg_crystal_test25), sizeof(smg_crystal_test26), sizeof(smg_crystal_test27),
                                          sizeof(smg_crystal_test28), sizeof(smg_crystal_test29), sizeof(smg_crystal_test30),
                                          sizeof(smg_crystal_test31), sizeof(smg_crystal_test32), sizeof(smg_crystal_test33)};
        return load_program_blob((const rsxFragmentProgram*)kTest[gCrystalTest - 1], kSize[gCrystalTest - 1], d);
    }
    switch(e->id) {
    case 0xe879ed4207415262ull:return load_program_blob((const rsxFragmentProgram*)smg_recovered_e879ed4207415262,sizeof(smg_recovered_e879ed4207415262),d);
    case 0x7517c1df3fedd974ull:return load_program_blob((const rsxFragmentProgram*)smg_recovered_7517c1df3fedd974,sizeof(smg_recovered_7517c1df3fedd974),d);
    case 0xdb47d82d48518f9dull:return load_program_blob((const rsxFragmentProgram*)smg_recovered_db47d82d48518f9d,sizeof(smg_recovered_db47d82d48518f9d),d);
    case 0xaa14bdcb6981c4d9ull:return load_program_blob((const rsxFragmentProgram*)smg_recovered_aa14bdcb6981c4d9,sizeof(smg_recovered_aa14bdcb6981c4d9),d);
    case 0x3cfbd10ca5507e11ull:code=smg_waterfall_exact;size=sizeof(smg_waterfall_exact);which=0;break;
    case 0xc6c870633469b505ull:code=smg_water_surface_exact;size=sizeof(smg_water_surface_exact);which=1;break;
    case 0x056bbfd4e15b15aeull: /* the refraction behind water: by screen position unless the debug row says otherwise */
        if(gRefractMode==0||gRefractMode>=3){code=smg_water_back_screen;size=sizeof(smg_water_back_screen);}
        else if(gRefractMode==1){code=smg_water_back_screen_flip;size=sizeof(smg_water_back_screen_flip);}
        else {code=smg_water_back_exact;size=sizeof(smg_water_back_exact);}
        which=2;break;
    case 0xfca1149b55822346ull: /* Peach's castle lake's bottom: the same screen-copy read as the refraction above */
        if(gRefractMode==0||gRefractMode>=3){code=smg_lake_screen;size=sizeof(smg_lake_screen);}
        else if(gRefractMode==1){code=smg_lake_screen_flip;size=sizeof(smg_lake_screen_flip);}
        if(code)which=2;
        break;
    case 0xe73544dec343e3b4ull: /* the crystals' refracting body (CrystalCage IndTex): the same screen-copy read as the lake */
        if(gRefractMode==0||gRefractMode>=3){code=smg_crystal_screen;size=sizeof(smg_crystal_screen);}
        else if(gRefractMode==1){code=smg_crystal_screen_flip;size=sizeof(smg_crystal_screen_flip);}
        if(code)which=2;
        break;
    case 0x99265d76e8ece1efull:code=smg_glare_line_exact;size=sizeof(smg_glare_line_exact);which=3;break;
    case 0xd21bc1528a941fb6ull:code=smg_sun_material;size=sizeof(smg_sun_material);which=4;break;
    }
    if(code){gMaterialFixDraws[which]++;return load_program_blob((const rsxFragmentProgram*)code,size,d);}
    return load_program_blob((const rsxFragmentProgram*)(gPack + e->offset), e->size, d);
}

static const ProgramEntry* find_vprogram_search(uint64_t id);
static const ProgramEntry* find_vprogram(uint64_t id) {
    ProgramHit* h = &gVertexHits[(uint32_t)(id ^ id >> 23 ^ id >> 41) & 511u];
    if (h->known && h->id == id && !gLookupOff) return h->entry;
    const ProgramEntry* e = find_vprogram_search(id);
    if (gVPack) h->id = id, h->entry = e, h->known = 1;
    return e;
}
static const ProgramEntry* find_vprogram_search(uint64_t id) {
    uint32_t lo = 0, hi = gVEntryCount;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (gVEntries[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < gVEntryCount && gVEntries[lo].id == id ? &gVEntries[lo] : NULL;
}

/* Every (field, slot) the pixel program reads is among those the vertex program writes. */
static int layouts_meet(const uint8_t* vs, const uint8_t* ps) {
    for (int k = 0; k < 24 && ps[k] != 0xFF; k += 2) {
        int found = 0;
        for (int j = 0; j < 24 && vs[j] != 0xFF && !found; j += 2) found = vs[j] == ps[k] && vs[j + 1] == ps[k + 1];
        if (!found) return 0;
    }
    return 1;
}

static int gGpuReadyLogged;
/* A written material's vertex stage as an RSX program (shaders/written/<name>.vcg): by its shader number. */
int gWrittenGpuOff; /* debug: written materials' vertex stages on the PPU again */
extern int gWrittenOff;
int gBowlRsx = 1;
/* opt partring 1: the particle corners the game writes into the ring (ParticleDraw's stripes, lines and points: Robot
   Reactor's electric arcs, 14-16 ms a frame of PPU shading at 204-vertex draws, 2026-12-29) placed by the RSX
   (shaders/particle_ring.vcg, the PPU path's math), read from the ring as the game wrote them. On by default since the
   console's pictures matched (Robot Reactor's flight at step 4561, partring 0 and 1 in one build: 5 sparkle pixels apart;
   windows 38-40 46.8/34.7/54.6 -> 59.8/46.9/60.0 steps/s, the 46.9 the probe's own held frame). opt partring 0: the PPU. */
int gPartRing = 1;
static const rsxVertexProgram* written_vp(uint64_t vertex_program) {
    if (gWrittenGpuOff || gWrittenOff || !(vertex_program & NEBULA_PROGRAM_SITE)) return NULL;
    const uint32_t shader = (uint32_t)((vertex_program & ~NEBULA_PROGRAM_SITE) >> 1);
    if (shader == NEBULA_SHADER_PARTICLE) return gPartRing ? (const rsxVertexProgram*)smg_particle_ring_vpo : NULL;
    /* Beach Bowl's sea on the RSX (its vertex program reads four coordinate sets, bound since 2026-12-20). On by
       default since its pictures were compared on the console (six in-game shots alternating, 2026-12-20: PPU and RSX
       differ no more than two shots of either; Heavenly Beach 52.9 -> 59.8 fps). opt bowlrsx 0: the PPU shades it. */
    if (shader == NEBULA_SHADER_OCEAN_BOWL && !gBowlRsx) return NULL;
    for (unsigned k = 0; k < sizeof(kWrittenVp) / sizeof(kWrittenVp[0]); k++)
        if (kWrittenVp[k].blob && kWrittenVp[k].shader == shader) return (const rsxVertexProgram*)kWrittenVp[k].blob;
    return NULL;
}
int render_rsx_written_rows(uint64_t vertex_program) {
    if (!written_vp(vertex_program)) return -1; /* the same answer the draw will get (debug switches included) */
    const uint32_t shader = (uint32_t)((vertex_program & ~NEBULA_PROGRAM_SITE) >> 1);
    if (shader == NEBULA_SHADER_PARTICLE) return 0; /* particle_ring.vcg reads no material rows */
    for (unsigned k = 0; k < sizeof(kWrittenVp) / sizeof(kWrittenVp[0]); k++)
        if (kWrittenVp[k].blob && kWrittenVp[k].shader == shader) return kWrittenVp[k].rows;
    return -1;
}
/* 1 when the written material's vertex stage reads the vertex colours (build_ps3_host.sh looks at material_vertex). */
static int written_vp_colour(uint64_t vertex_program) {
    const uint32_t shader = (uint32_t)((vertex_program & ~NEBULA_PROGRAM_SITE) >> 1);
    for (unsigned k = 0; k < sizeof(kWrittenVp) / sizeof(kWrittenVp[0]); k++)
        if (kWrittenVp[k].blob && kWrittenVp[k].shader == shader) return kWrittenVp[k].colour;
    return 1;
}
static uint32_t gWrittenGpuDraws, gWrittenGpuVertices;
#include "projective_vps.h"
/* Debug "Projected texgen": 0 the CPU transforms the vertex programs with a projected texgen (the default: on the RSX
   their projected coordinates came out wrong, 2026-11-28), 1 the RSX does (as before). */
int gProjOnRsx = 1; /* RSX by default again: the title matrix (2026-11-28) showed the CPU route loses the planet */
static uint32_t gProjCpuDraws;
static int projective_vp(uint64_t id) {
    uint32_t lo = 0, hi = sizeof(kProjectiveVps) / sizeof(kProjectiveVps[0]);
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (kProjectiveVps[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < sizeof(kProjectiveVps) / sizeof(kProjectiveVps[0]) && kProjectiveVps[lo] == id;
}
static int rsx_gpu_ready(uint64_t vertex_program, uint64_t pixel_program) {
    if (!gProjOnRsx && projective_vp(vertex_program)) { gProjCpuDraws++; return 0; }
    static const uint8_t kBasicReads[24] = {1, 8, 3, 0, 0xFF}; /* the basic program: colour, coordinate 0 */
    const uint64_t flatId = NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1;
    if (vertex_program == flatId && pixel_program == 0 && gDebugMode == 0) return 1;
    if (vertex_program != flatId && pixel_program == 0 && gDebugMode == 0 && written_vp(vertex_program)) return 1;
    const ProgramEntry* v = gVPack && gDebugMode == 0 ? find_vprogram(vertex_program) : NULL;
    if (!v) return 0;
    const ProgramEntry* p = pixel_program ? find_program(pixel_program) : NULL;
    const int ok = layouts_meet(v->layout, p ? p->layout : kBasicReads);
    if (!ok && gGpuReadyLogged < 20) {
        gGpuReadyLogged++;
        smg_log("[rsx] v%016llx does not write what p%016llx reads: the CPU transforms those\n", (unsigned long long)vertex_program,
                (unsigned long long)pixel_program);
    }
    return ok;
}

/* The meshes the RSX transforms: each (mesh, pipeline) put together once in RSX memory, its indices beside. */
typedef struct GpuMeshCopy {
    uint64_t key; /* mesh << 32 | pipeline; 0 empty */
    float* vertices;
    void* indices;
    uint32_t vertex_offset, index_offset;
    uint32_t stride,index_type;
    uint8_t attrib_offset[8];
    float* inputs; /* bounded main-memory cache of decoded, unposed vertices */
    uint32_t input_bytes, input_frame;
    int8_t arena; /* the shared buffer its vertices are in (-1: its own) */
} GpuMeshCopy;
static GpuMeshCopy* gMeshCopies;
static uint32_t gMeshCopyCap, gMeshCopyCount;
static uint32_t gMeshUploads, gMeshUploadKB;
static uint64_t gGpuPackedBytes,gGpuLegacyBytes,gGpuIndexBytes,gGpuLegacyIndexBytes;
#include "gpu_input.h"
#define INPUT_CACHE_BYTES (1280u << 10) /* 2 MB until 2026-12-20: Freezeflame was down to 1 MB of free memory after a long session; Honeyhive uses 0.8 MB */
static uint32_t gInputBytes, gInputHits, gInputMisses, gInputEvictions;

/* Evicted inputs are freed two frames later: the skinning SPU may still be reading them. */
static struct { void* p; uint32_t frame; } gInputFrees[256];
static uint32_t gInputFreeCount;
static void input_frees_step(int all) {
    for (uint32_t i = 0; i < gInputFreeCount;)
        if (all || gFrames - gInputFrees[i].frame >= 2) free(gInputFrees[i].p), gInputFrees[i] = gInputFrees[--gInputFreeCount];
        else i++;
}
static void drop_inputs(GpuMeshCopy* e) {
    if (!e->inputs) return;
    gInputBytes -= e->input_bytes;
    if (gInputFreeCount == 256) input_frees_step(1); /* full: the oldest are long done */
    gInputFrees[gInputFreeCount].p = e->inputs, gInputFrees[gInputFreeCount++].frame = gFrames;
    e->inputs = NULL;
    e->input_bytes = 0;
}

int gFetchWordsOff, gFetchCheck, gFetchPrefetchOff, gFetchZeroOff;
static uint32_t gFetchWordsMeshes, gFetchWordsVertices, gFetchChecks;
static const float* mesh_inputs(GpuMeshCopy* e, const RGpuMesh* g) {
    e->input_frame = gFrames;
    if (e->inputs) { gInputHits++; return e->inputs; }
    gInputMisses++;
    const size_t bytes = (size_t)g->vertex_count * GPU_VERTEX_FLOATS * sizeof(float);
    if (!bytes || bytes > INPUT_CACHE_BYTES) return NULL;
    while (gInputBytes + bytes > INPUT_CACHE_BYTES) {
        GpuMeshCopy* victim = NULL;
        for (uint32_t i = 0; i < gMeshCopyCap; ++i) {
            GpuMeshCopy* p = &gMeshCopies[i];
            if (p != e && p->key && p->inputs && (!victim || (int32_t)(p->input_frame - victim->input_frame) < 0)) victim = p;
        }
        if (!victim) return NULL;
        drop_inputs(victim);
        gInputEvictions++;
    }
    e->inputs = (float*)memalign(128, bytes + 128); /* a vertex of room after: the SPU reads them in pairs */
    if (!e->inputs) return NULL;
    memset((uint8_t*)e->inputs + bytes, 0, 128);
    e->input_bytes = (uint32_t)bytes;
    gInputBytes += e->input_bytes;
    if (g->fetch_words && !gFetchWordsOff) { /* the 22 words at their own places (gpu_input_plan's dynamic plan); word 7 stays 0 */
        static const uint8_t kIdentity[8] = {0, 3, 4, 8, 12, 16, 18, 20};
        memset(e->inputs, 0, bytes);
        g->fetch_words(g->ctx, 0, g->vertex_count, kIdentity, GPU_VERTEX_FLOATS, (uint32_t*)e->inputs);
        gFetchWordsMeshes++, gFetchWordsVertices += g->vertex_count;
        if (gFetchCheck && gFetchChecks < 80) {
            float* ref = (float*)malloc(bytes);
            if (ref) {
                for (uint32_t i = 0; i < g->vertex_count; ++i) g->fetch(g->ctx, i, ref + (size_t)i * GPU_VERTEX_FLOATS);
                uint32_t differ = 0;
                for (size_t w = 0; w < bytes / 4; w++) if (((const uint32_t*)ref)[w] != ((const uint32_t*)e->inputs)[w]) differ++;
                gFetchChecks++;
                smg_log("[fetchwords] inputs check %u: %u vertices, %u words differ\n", gFetchChecks, g->vertex_count, differ);
                free(ref);
            }
        }
    } else
    for (uint32_t i = 0; i < g->vertex_count; ++i)
        g->fetch(g->ctx, i, e->inputs + (size_t)i * GPU_VERTEX_FLOATS);
    return e->inputs;
}

static GpuMeshCopy* mesh_copy_find(uint64_t key, int add) {
    if (add && (gMeshCopyCount + 1) * 2 > gMeshCopyCap) {
        GpuMeshCopy* old = gMeshCopies;
        const uint32_t oldCap = gMeshCopyCap;
        gMeshCopyCap = oldCap ? oldCap * 2 : 1024;
        gMeshCopies = (GpuMeshCopy*)calloc(gMeshCopyCap, sizeof(GpuMeshCopy));
        gMeshCopyCount = 0;
        for (uint32_t i = 0; i < oldCap; i++)
            if (old[i].key) *mesh_copy_find(old[i].key, 1) = old[i], gMeshCopyCount++;
        free(old);
    }
    if (!gMeshCopyCap) return NULL;
    uint32_t h = (uint32_t)(key ^ (key >> 29) ^ (key >> 47)) * 2654435761u;
    for (uint32_t i = 0; i < gMeshCopyCap; i++) {
        GpuMeshCopy* e = &gMeshCopies[(h + i) & (gMeshCopyCap - 1)];
        if (e->key == key) return e;
        if (!e->key) return add ? e : NULL;
    }
    return NULL;
}

static void queue_free(void* p) {
    if (!p) return;
    if (gFreeCount < FREE_QUEUE) {
        gFreeQueue[gFreeCount].p = p, gFreeQueue[gFreeCount].bytes = 0;
        gFreeQueue[gFreeCount++].frame = gFrames;
    } else {
        rsxFree(p); /* the queue is full: at once (rare) */
    }
}

static void arena_release(int a); /* below: shared vertex buffers */
static void rsx_meshes_dropped(uint32_t first, uint32_t count) {
    gPlanEpoch++; /* kept draws' plans point at mesh copies */
    for (uint32_t i = 0; i < gMeshCopyCap; i++) {
        GpuMeshCopy* e = &gMeshCopies[i];
        const uint32_t mesh = (uint32_t)(e->key >> 32) & 0x7fffffffu;
        if (e->key && mesh >= first && mesh < first + count) {
            if (e->arena >= 0) arena_release(e->arena);
            else queue_free(e->vertices);
            queue_free(e->indices);
            drop_inputs(e);
            e->key = 0;
            e->vertices = NULL, e->indices = NULL;
            gMeshCopyCount--;
            /* Rehash the run after it so lookups still find what follows. */
            for (uint32_t j = (i + 1) & (gMeshCopyCap - 1); gMeshCopies[j].key; j = (j + 1) & (gMeshCopyCap - 1)) {
                GpuMeshCopy moved = gMeshCopies[j];
                gMeshCopies[j].key = 0;
                gMeshCopyCount--;
                *mesh_copy_find(moved.key, 1) = moved;
                gMeshCopyCount++;
            }
        }
    }
}

/* Static meshes of one layout share a buffer (16 MB each, per vertex layout), their indices pointing past the meshes
   before them: every draw of that layout binds the same attributes, which bind_vertex_attrib's cache then skips (the
   ~3 us a draw "attributes" cost). Uploads go by the RSX's DMA, after earlier draws in the command stream, so space a
   freed mesh leaves is reused only once every mesh of the buffer is gone (a galaxy change). Debug: off. */
#define ARENA_COUNT 6
#define ARENA_BYTES (16u << 20)
typedef struct VertexArena { uint32_t floats; uint8_t off[8]; float* base; uint32_t base_offset, used, cap, live; } VertexArena;
static VertexArena gArenas[ARENA_COUNT];
int gArenaOff = 1; /* off: 16 MB a layout ran the RSX out of texture memory (fonts lost, uploads retried every draw) */
static uint32_t gArenaHits, gArenaMisses;
static int arena_take(const GpuInputPlan* plan, uint32_t vertices, uint32_t* first) {
    if (gArenaOff || !vertices) return -1;
    int free_slot = -1;
    for (int a = 0; a < ARENA_COUNT; a++) {
        VertexArena* r = &gArenas[a];
        if (!r->base) { if (free_slot < 0) free_slot = a; continue; }
        if (r->floats != plan->floats || memcmp(r->off, plan->offset, sizeof(r->off)) != 0) continue;
        if (r->used + vertices > r->cap) { gArenaMisses++; return -1; }
        *first = r->used, r->used += vertices, r->live++, gArenaHits++;
        return a;
    }
    if (free_slot < 0) { gArenaMisses++; return -1; }
    VertexArena* r = &gArenas[free_slot];
    r->base = (float*)rsxMemalign(128, ARENA_BYTES);
    if (!r->base || rsxAddressToOffset(r->base, &r->base_offset)) { if (r->base) rsxFree(r->base); r->base = NULL; gArenaMisses++; return -1; }
    r->floats = plan->floats, memcpy(r->off, plan->offset, sizeof(r->off));
    r->cap = ARENA_BYTES / (plan->floats * 4u), r->used = 0, r->live = 0;
    if (vertices > r->cap) { gArenaMisses++; return -1; }
    *first = 0, r->used = vertices, r->live = 1, gArenaHits++;
    return free_slot;
}
static void arena_release(int a) {
    if (a < 0 || a >= ARENA_COUNT || !gArenas[a].base) return;
    if (gArenas[a].live && --gArenas[a].live == 0) gArenas[a].used = 0; /* every mesh of it gone: from the start again */
}
static uint64_t gMcAllocNs, gMcVertNs, gMcIndexNs, gMcTableNs;
static uint32_t gMcCount, gMcVerts, gMcIdx;
static GpuMeshCopy* mesh_copy(const RGpuMesh* g,const rsxVertexProgram *vp) {
    const uint64_t key = (uint64_t)g->key << 32 | g->pipeline;
    GpuMeshCopy* e = mesh_copy_find(key, 0);
    if (e) return e;
    /* A budget for new copies, as for textures: ~1.3 ms each, 60-110 ms in one frame when an area came into view (the
       [spike] lines, 2026-11-28). Past 4 ms in a frame the rest wait for the next frames (a mesh may show a frame or two
       late); the frames after a stage starts have none (the screen still fades in). Debug: off. */
    if (!gMeshBudgetOff && gMeshUnlimitedFrames == 0 && gSpikeMeshNs > 4000000ull) {
        gMeshDeferred++;
        return NULL;
    }
    const uint64_t mc0 = smg_now_ns();
    GpuInputPlan plan;gpu_input_plan(vp?vp->input_mask:0x71fu,g->dynamic,&plan);
    uint32_t arenaFirst = 0;
    const int arena = g->dynamic ? -1 : arena_take(&plan, g->vertex_count, &arenaFirst);
    const uint32_t index16 = arenaFirst + g->vertex_count <= 65536u;
    const size_t vbytes=(size_t)g->vertex_count*plan.floats*4;
    const size_t ibytes=(size_t)g->index_count*(index16?2:4);
    RENDER_AT("rsx: mesh copy, RSX memory (vertices, indices)", g->vertex_count, g->index_count);
    float* v = g->dynamic ? NULL : arena >= 0 ? gArenas[arena].base + (size_t)arenaFirst * plan.floats : (float*)rsxMemalign(128, vbytes);
    void* ix = rsxMemalign(128, ibytes ? ibytes : 4);
    if ((!g->dynamic && !v) || !ix) {
        if (v && arena < 0) rsxFree(v);
        if (ix) rsxFree(ix);
        arena_release(arena);
        return NULL;
    }
    const uint64_t mc1 = smg_now_ns();
    RENDER_AT("rsx: mesh copy, filling (vertices, indices)", g->vertex_count, g->index_count);
    float tmp[GPU_VERTEX_FLOATS];
    const uint64_t prepStart = smg_now_ns();
    RENDER_AT("rsx: packed vertex upload (stride, count)",plan.floats*4,g->vertex_count);
    {
        /* Through the staging ring and the RSX's DMA (see stage_take); written by the PPU only without it. */
        uint32_t dst = 0, io = 0;
        float* sv = (!g->dynamic && vbytes && !rsxAddressToOffset(v, &dst)) ? (float*)stage_take((uint32_t)vbytes, &io) : NULL;
        float* out = sv ? sv : v;
        static MeshWordsPlan sPlan;
        if (gMeshSpu && !g->dynamic && g->fetch_plan && !gFetchWordsOff && g->vertex_count >= 64 && vbytes && !((uintptr_t)out & 15) && mesh_async_room(g->vertex_count) &&
            g->fetch_plan(g->ctx, plan.offset, plan.floats, &sPlan) && (sPlan.count = g->vertex_count, mesh_async_words(&sPlan, out))) {
            gMeshSpuVertJobs++, gFetchWordsMeshes++, gFetchWordsVertices += g->vertex_count;
            if (gFetchCheck && gFetchChecks < 40 && sv) { /* the SPU's words against the per-vertex way */
                mesh_async_fence();
                float* ref = (float*)malloc(vbytes);
                if (ref) {
                    for (uint32_t i = 0; i < g->vertex_count; i++) { g->fetch(g->ctx, i, tmp); gpu_input_pack(&plan, tmp, ref + (size_t)i * plan.floats); }
                    uint32_t differ = 0;
                    for (size_t w = 0; w < vbytes / 4; w++) if (((const uint32_t*)ref)[w] != ((const uint32_t*)out)[w]) differ++;
                    gFetchChecks++;
                    smg_log("[fetchwords] SPU check %u: %u vertices, %u words a vertex, %u words differ\n", gFetchChecks, g->vertex_count, plan.floats, differ);
                    free(ref);
                }
            }
        } else if (!g->dynamic && g->fetch_words && !gFetchWordsOff) {
            if (sv && !gFetchZeroOff) /* the ring's lines claimed without reading them first (stage_take: 128-byte pieces) */
                for (size_t z = 0; z < vbytes; z += 128) __asm__ volatile("dcbz 0,%0" :: "r"((uint8_t*)sv + z) : "memory");
            g->fetch_words(g->ctx, 0, g->vertex_count, plan.offset, plan.floats, (uint32_t*)out);
            gFetchWordsMeshes++, gFetchWordsVertices += g->vertex_count;
            if (gFetchCheck && gFetchChecks < 40 && sv) { /* the per-vertex way into a scratch copy, word for word */
                float* ref = (float*)malloc(vbytes ? vbytes : 4);
                if (ref) {
                    for (uint32_t i = 0; i < g->vertex_count; i++) { g->fetch(g->ctx, i, tmp); gpu_input_pack(&plan, tmp, ref + (size_t)i * plan.floats); }
                    uint32_t differ = 0;
                    for (size_t w = 0; w < vbytes / 4; w++) if (((const uint32_t*)ref)[w] != ((const uint32_t*)out)[w]) differ++;
                    gFetchChecks++;
                    smg_log("[fetchwords] check %u: %u vertices, %u words a vertex, %u words differ\n", gFetchChecks, g->vertex_count, plan.floats, differ);
                    free(ref);
                }
            }
        } else
        for (uint32_t i = 0; !g->dynamic && i < g->vertex_count; i++) {
            g->fetch(g->ctx, i, tmp);
            gpu_input_pack(&plan,tmp,out+(size_t)i*plan.floats); /* ordered writes, no RSX readback */
        }
        if (sv) stage_copy(dst, io, (uint32_t)vbytes);
        else if (!g->dynamic) gDirectCopies++;
    }
    const uint64_t mc2 = smg_now_ns();
    RENDER_AT("rsx: mesh index upload (bytes, count)",index16?2:4,g->index_count);
    {
        uint32_t dst = 0, io = 0;
        uint8_t* si = (ibytes && !rsxAddressToOffset(ix, &dst)) ? stage_take((uint32_t)ibytes, &io) : NULL;
        MeshIndexJob ij;
        memset(&ij, 0, sizeof(ij));
        ij.input = (uint64_t)(uintptr_t)g->indices, ij.count = g->index_count, ij.in_bytes = g->index_bytes == 4 ? 4 : 2;
        ij.out_bytes = index16 ? 2 : 4, ij.vertices = g->vertex_count, ij.add = arenaFirst;
        const int indexSpu = gMeshSpu && g->index_count >= 256 && mesh_async_room(g->index_count / 8) && mesh_async_index(&ij, si ? (void*)si : ix);
        if (indexSpu) {
            gMeshSpuIndexJobs++;
            if (gFetchCheck && gFetchChecks < 80 && si) {
                mesh_async_fence();
                uint32_t differ = 0;
                for (uint32_t i = 0; i < g->index_count; i++) {
                    uint32_t k;
                    if (g->index_bytes == 4) memcpy(&k, g->indices + 4 * (size_t)i, 4);
                    else { uint16_t h; memcpy(&h, g->indices + 2 * (size_t)i, 2); k = h; }
                    k = (k < g->vertex_count ? k : 0) + arenaFirst;
                    if (index16 ? ((const uint16_t*)si)[i] != (uint16_t)k : ((const uint32_t*)si)[i] != k) differ++;
                }
                gFetchChecks++;
                smg_log("[fetchwords] SPU index check %u: %u indices (%u bytes), %u differ\n", gFetchChecks, g->index_count, index16 ? 2 : 4, differ);
            }
        }
        for (uint32_t i = 0; !indexSpu && i < g->index_count; i++) {
            uint32_t k;
            if (g->index_bytes == 4) {
                memcpy(&k, g->indices + 4 * (size_t)i, 4);
            } else {
                uint16_t s;
                memcpy(&s, g->indices + 2 * (size_t)i, 2);
                k = s;
            }
            k=(k<g->vertex_count?k:0)+arenaFirst; /* into the shared buffer: past the meshes before it */
            if (si) {
                if(index16)((uint16_t*)si)[i]=(uint16_t)k;
                else ((uint32_t*)si)[i]=k;
            } else {
                if(index16)((volatile uint16_t*)ix)[i]=(uint16_t)k;
                else ((volatile uint32_t*)ix)[i]=k;
            }
        }
        if (si) stage_copy(dst, io, (uint32_t)ibytes);
        else if (ibytes) gDirectCopies++;
    }
    gUploadPrepNs += smg_now_ns() - prepStart;
    const uint64_t mc3 = smg_now_ns();
    e = mesh_copy_find(key, 1);
    if (!e) return NULL;
    e->key = key, e->vertices = v, e->indices = ix;
    e->stride=plan.floats*4;e->index_type=index16?GCM_INDEX_TYPE_16B:GCM_INDEX_TYPE_32B;
    memcpy(e->attrib_offset,plan.offset,sizeof(plan.offset));
    gGpuPackedBytes+=g->dynamic?0:vbytes;
    gGpuLegacyBytes+=g->dynamic?0:(uint64_t)g->vertex_count*GPU_VERTEX_FLOATS*4;
    gGpuIndexBytes+=ibytes;gGpuLegacyIndexBytes+=(uint64_t)g->index_count*4;
    e->inputs = NULL, e->input_bytes = 0, e->input_frame = 0;
    e->arena = (int8_t)arena;
    if (arena >= 0) e->vertex_offset = gArenas[arena].base_offset; /* the buffer's start: the indices carry the rest */
    else if (v) rsxAddressToOffset(v, &e->vertex_offset);
    rsxAddressToOffset(ix, &e->index_offset);
    gMeshCopyCount++;
    gPlanEpoch++; /* the table of copies may have moved */
    gMeshUploads++;
    gMeshUploadKB += (uint32_t)(((g->dynamic ? 0 : vbytes) + ibytes) >> 10);
    { const uint64_t mc4 = smg_now_ns();
      gMcAllocNs += mc1 - mc0, gMcVertNs += mc2 - mc1, gMcIndexNs += mc3 - mc2, gMcTableNs += mc4 - mc3;
      gMcCount++, gMcVerts += g->dynamic ? 0 : g->vertex_count, gMcIdx += g->index_count; }
    return e;
}

static const float* varying_field(const RVarying* v, uint8_t field) {
    static float lit_light[4];
    if (field == 0) return v->pos;
    if (field == 1) return v->color;
    if (field == 2) return v->color1;
    if (field >= 3 && field <= 10) return v->uv[field - 3];
    if (field == 11) return v->lit_eye;
    if (field == 12) return v->lit_nrm;
    lit_light[0] = v->lit_light;
    return lit_light;
}

#include "vertex_stream.h"

/* Writes into RSX memory (the frame's vertex ring) in 16-byte AltiVec stores: the PPU's stores to RSX memory are not
   cached, each one a transaction of its own, so a vertex written a float at a time cost ~0.3 us (Loopdeeswoop's ring
   draws: 10 ms a frame for 34k vertices). Both ends 16-byte aligned (VERTEX_FLOATS is 44: 176-byte slots) and `bytes` a
   multiple of 16; otherwise memcpy. Debug: off (memcpy as before). */
#include <altivec.h>
int gVectorStoresOff;
static uint64_t gVecStoreBytes;
static inline void rsx_store(void* dst, const void* src, size_t bytes) {
    if (gVectorStoresOff || ((uintptr_t)dst & 15) || ((uintptr_t)src & 15) || (bytes & 15)) {
        memcpy(dst, src, bytes);
        return;
    }
    vector float* d = (vector float*)dst;
    const vector float* s = (const vector float*)src;
    size_t n = bytes >> 4, k = 0;
    for (; k + 4 <= n; k += 4) {
        const vector float a = s[k], b = s[k + 1], c = s[k + 2], e = s[k + 3];
        d[k] = a, d[k + 1] = b, d[k + 2] = c, d[k + 3] = e;
    }
    for (; k < n; k++) d[k] = s[k];
    gVecStoreBytes += bytes;
}
/* Any source into 16-byte aligned RSX memory: through an aligned bounce buffer in cached memory, 16-byte stores out; the
   last block padded with zeros (the destination has the room: callers round up). */
static void rsx_store_any(void* dst, const void* src, size_t bytes) {
    static uint8_t bounce[4096] __attribute__((aligned(16)));
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    while (bytes) {
        const size_t n = bytes < sizeof(bounce) ? bytes : sizeof(bounce);
        const size_t padded = (n + 15) & ~(size_t)15;
        memcpy(bounce, s, n);
        if (padded > n) memset(bounce + n, 0, padded - n);
        rsx_store(d, bounce, padded);
        d += padded, s += n, bytes -= n;
    }
}
/* Constant inputs for attributes a ring layout lacks (stride 0: every vertex reads the same): zero, and one (colour 0). */
static uint32_t gRawDraws, gRawVertices, gRawFallbacks, gTex3Left;
int gRawGameOff; /* debug: the game's own programs keep the placed route on ring draws */
int gRawGameAll; /* debug: every ring draw of the game's programs, not only site meshes, on the raw route */
int gRawColourOff; /* debug: colour-reading materials keep the placed route (float colours) */
static float* gConstAttr;
static uint32_t gConstAttrOffset;
/* opt rawmain 1 (2026-12-31, OFF until A/B): raw ring draws' records and indices copied into main memory the RSX reads
   (two buffers, a frame's each, as the vertex ring) instead of stored by the PPU into the RSX's own memory: Loopdeeswoop's
   ~550 water ring draws, 3.5 MB a frame, took 2.9 ms of the render thread copying at ~1.2 GB/s into the RSX's memory. */
#define RAW_MAIN_BYTES (6u << 20)
int gRawMain;
static uint8_t* gRawMainBuf[2];
static uint32_t gRawMainIo[2], gRawMainDraws, gRawMainFull;
/* A raw ring draw's attributes from its layout, its records at vo in loc (rsx_draw's raw route). */
static void raw_bind_inputs(const RDraw* d, const rsxVertexProgram* vp, uint32_t vo, uint32_t loc) {
    const NebulaLayoutInput* li = (const NebulaLayoutInput*)d->gpu->raw_inputs;
    static const uint8_t attributes[8]={GCM_VERTEX_ATTRIB_POS,GCM_VERTEX_ATTRIB_WEIGHT,GCM_VERTEX_ATTRIB_NORMAL,
        GCM_VERTEX_ATTRIB_COLOR0,GCM_VERTEX_ATTRIB_COLOR1,GCM_VERTEX_ATTRIB_TEX0,GCM_VERTEX_ATTRIB_TEX1,GCM_VERTEX_ATTRIB_TEX2};
    for (unsigned k = 0; k < 8; k++) {
        if (!(vp->input_mask & (1u << attributes[k]))) {
            bind_vertex_attrib(ctx, attributes[k], 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            continue;
        }
        int found = -1;
        const uint16_t want = k == 2 ? NEBULA_INPUT_NORMAL : k == 3 ? NEBULA_INPUT_COLOR0 : k == 4 ? NEBULA_INPUT_COLOR1 :
                              k >= 5 ? (uint16_t)(NEBULA_INPUT_COORD0 + (k - 5)) : 0xFFFF;
        const uint8_t fmt = k == 2 ? 0 : (k == 3 || k == 4) ? 2 : 1;
        for (uint32_t j = 0; k != 0 && k != 1 && j < d->gpu->raw_input_count; j++)
            if (li[j].semantic == want && li[j].format == fmt && li[j].stream != 2) found = (int)j;
        if (k == 0) {
            bind_vertex_attrib(ctx, attributes[k], 0, vo, d->gpu->raw_stride, 3, GCM_VERTEX_DATA_TYPE_F32, loc);
        } else if (found >= 0 && (fmt != 2 || !gRawColourOff)) {
            const uint32_t size = fmt == 0 ? 3 : fmt == 1 ? 2 : 4;
            bind_vertex_attrib(ctx, attributes[k], 0, vo + li[found].offset, d->gpu->raw_stride, size,
                               fmt == 2 ? GCM_VERTEX_DATA_TYPE_U8 : GCM_VERTEX_DATA_TYPE_F32, loc);
        } else {
            /* Absent: the PPU path's defaults (colour 0 white, the rest zero), every vertex the same. */
            bind_vertex_attrib(ctx, attributes[k], 0, gConstAttrOffset + (k == 3 ? 16u : 0u), 0, 4,
                               GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        }
    }
    if (vp->input_mask & (1u << GCM_VERTEX_ATTRIB_TEX3)) {
        /* a fourth coordinate set (ocean_bowl): this route alone has it, from the game's own vertices */
        int found = -1;
        for (uint32_t j = 0; j < d->gpu->raw_input_count; j++)
            if (li[j].semantic == (uint16_t)(NEBULA_INPUT_COORD0 + 3) && li[j].format == 1 && li[j].stream != 2) found = (int)j;
        if (found >= 0) bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX3, 0, vo + li[found].offset, d->gpu->raw_stride, 2, GCM_VERTEX_DATA_TYPE_F32, loc);
        else bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX3, 0, gConstAttrOffset, 0, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    }
}
/* opt rawprefetch N (2026-12-31, OFF until A/B): a raw ring draw's records and indices touched (dcbt) before they are
   copied, and N KB of the ring after them (the next draws' records follow in the ring): lds_r0 copied ~1.5 MB a frame in
   2.9 ms (0.5 GB/s, a cache miss after another, ~3 KB a draw). */
int gRawPrefetch;
static inline void touch_range(const void* p, uint32_t bytes) {
    const uintptr_t a = (uintptr_t)p & ~(uintptr_t)127, e = (uintptr_t)p + bytes;
    for (uintptr_t q = a; q < e; q += 128) __builtin_prefetch((const void*)q, 0, 3);
}
/* [raw-merge] (2026-12-31, a count only): how many raw ring draws follow another raw ring draw with everything but their
   records the same (vertex program, layout, rows, pixel program and rows, maps, blend, depth, stencil, scissor), and so
   could be drawn as one; and which part kept the others apart. */
static struct { const void* vp; const void* inputs; uint32_t stride, rowc, prowc, frame, issued; uint64_t pprog;
                float rows[64][4], prows[32][4]; RMap maps[8]; uint32_t mapc; RBlend blend; uint8_t dt, df, dw, cull, sp, st, so;
                int sc[4]; } gRawPrev;
static uint32_t gRawMergeable, gRawMergeRows, gRawMergePixel, gRawMergeState, gRawMergeOther, gRawMergeSeen;
static uint32_t gDrawsIssued; /* every draw rsx_draw issued (to tell a raw draw right after another) */
static void raw_merge_count(const RDraw* d, const void* vp) {
    const RGpuMesh* g = d->gpu;
    const uint32_t rowc = g->row_count < 64 ? g->row_count : 64, prowc = d->pixel_row_count < 32 ? d->pixel_row_count : 32;
    gRawMergeSeen++;
    if (gRawPrev.frame == gFrames && gRawPrev.issued == gDrawsIssued) {
        if (gRawPrev.vp != vp || gRawPrev.inputs != g->raw_inputs || gRawPrev.stride != g->raw_stride) gRawMergeOther++;
        else if (gRawPrev.pprog != d->pixel_program || gRawPrev.mapc != d->map_count || memcmp(gRawPrev.maps, d->maps, sizeof(RMap) * d->map_count) ||
                 memcmp(&gRawPrev.blend, &d->blend, sizeof(RBlend)) || gRawPrev.dt != d->depth_test || gRawPrev.df != d->depth_func ||
                 gRawPrev.dw != d->depth_write || gRawPrev.cull != d->cull || gRawPrev.sp != d->site_pixel || gRawPrev.st != d->stencil_test ||
                 gRawPrev.so != d->stencil_op || memcmp(gRawPrev.sc, d->scissor, sizeof(gRawPrev.sc))) gRawMergeState++;
        else if (gRawPrev.prowc != prowc || (prowc && memcmp(gRawPrev.prows, d->pixel_rows, prowc * 16))) gRawMergePixel++;
        else if (gRawPrev.rowc != rowc || memcmp(gRawPrev.rows, g->rows, rowc * 16)) gRawMergeRows++;
        else gRawMergeable++;
    }
    gRawPrev.vp = vp, gRawPrev.inputs = g->raw_inputs, gRawPrev.stride = g->raw_stride, gRawPrev.rowc = rowc, gRawPrev.prowc = prowc;
    gRawPrev.pprog = d->pixel_program, gRawPrev.mapc = d->map_count;
    memcpy(gRawPrev.maps, d->maps, sizeof(RMap) * (d->map_count < 8 ? d->map_count : 8));
    gRawPrev.blend = d->blend, gRawPrev.dt = d->depth_test, gRawPrev.df = d->depth_func, gRawPrev.dw = d->depth_write;
    gRawPrev.cull = d->cull, gRawPrev.sp = d->site_pixel, gRawPrev.st = d->stencil_test, gRawPrev.so = d->stencil_op;
    memcpy(gRawPrev.sc, d->scissor, sizeof(gRawPrev.sc));
    if (rowc) memcpy(gRawPrev.rows, g->rows, rowc * 16);
    if (prowc) memcpy(gRawPrev.prows, d->pixel_rows, prowc * 16);
    gRawPrev.frame = gFrames, gRawPrev.issued = gDrawsIssued + 1;
}
/* opt rawbatch 1 (2026-12-31, OFF until A/B): raw ring draws that follow one another with everything but their records
   the same drawn as one. The first sets up its state as ever and holds its draw; the ones after it add their records (and
   their indices, moved past the records before them) to a cached buffer and leave; the next draw that differs, or any of
   flush_cpu_batch's points, stores the records once, binds the attributes and draws them all. lds_q0's [raw-merge]: 98%
   of Loopdeeswoop's ~520 water ring draws a frame could join the one before them; each costs ~10 us of the render thread. */
int gRawBatch;
#define RAW_BATCH_BYTES (2u << 20)
#define RAW_BATCH_INDICES (256u << 10)
static uint8_t* gRawBatchRec;
static uint32_t* gRawBatchIdx;
extern float gItemEyeToWorld[3][4];
static struct {
    int on, indexed;
    uint32_t bytes, records, indices, draws;
    const rsxVertexProgram* vp;
    RGpuMesh g;
    RDraw d;
    uint32_t rowc, prowc, lrowc, mapc, w, h;
    int target, overlay;
    float rows[GPU_ROWS][4], prows[64][4], lrows[80][4], e2w[3][4];
} gRB;
static uint32_t gRawBatchJoined, gRawBatchFlushes, gRawBatchStarted;
static int raw_batch_same(const RDraw* d) {
    const RGpuMesh* g = d->gpu;
    const RDraw* b = &gRB.d;
    if (g->vertex_program != gRB.g.vertex_program || g->raw_inputs != gRB.g.raw_inputs || g->raw_stride != gRB.g.raw_stride ||
        g->raw_input_count != gRB.g.raw_input_count || (g->raw_indices != NULL) != gRB.indexed ||
        (!gRB.indexed && g->vertex_count != g->raw_count) || g->site != gRB.g.site) return 0;
    if (d->pixel_program != b->pixel_program || d->source_pixel != b->source_pixel || d->map_count != gRB.mapc ||
        memcmp(d->maps, b->maps, sizeof(RMap) * d->map_count) || memcmp(&d->blend, &b->blend, sizeof(RBlend)) ||
        d->depth_test != b->depth_test || d->depth_func != b->depth_func || d->depth_write != b->depth_write || d->cull != b->cull ||
        d->site_pixel != b->site_pixel || d->stencil_test != b->stencil_test || d->stencil_op != b->stencil_op ||
        memcmp(d->scissor, b->scissor, sizeof(d->scissor)) || d->depth_near != b->depth_near || d->depth_far != b->depth_far) return 0;
    if (gRB.target != gDrawingTarget || gRB.overlay != gInOverlay || gRB.w != W || gRB.h != H) return 0;
    if (g->row_count != gRB.rowc || (gRB.rowc && memcmp(gRB.rows, g->rows, gRB.rowc * 16))) return 0;
    if (d->pixel_row_count != gRB.prowc || (gRB.prowc && memcmp(gRB.prows, d->pixel_rows, gRB.prowc * 16))) return 0;
    if (d->light_row_count != gRB.lrowc || (gRB.lrowc && memcmp(gRB.lrows, d->light_rows, gRB.lrowc * 16))) return 0;
    if (memcmp(gRB.e2w, gItemEyeToWorld, sizeof(gRB.e2w))) return 0;
    return 1;
}
static void flush_raw_batch(void) {
    if (!gRB.on) return;
    gRB.on = 0;
    const uint32_t padded = (gRB.bytes + 15u) & ~15u;
    if (padded > gRB.bytes) memset(gRawBatchRec + gRB.bytes, 0, padded - gRB.bytes);
    float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
    rsx_store(out, gRawBatchRec, padded);
    uint32_t vo = 0;
    rsxAddressToOffset(out, &vo);
    gVertCursor += (gRB.bytes + VERTEX_FLOATS * 4 - 1) / (VERTEX_FLOATS * 4);
    raw_bind_inputs(&gRB.d, gRB.vp, vo, GCM_LOCATION_RSX);
    if (gRB.indexed) {
        const uint32_t icur = (gIndexCursor + 3u) & ~3u, n4 = (gRB.indices + 3u) & ~3u;
        uint32_t* idx = gIndices[gFrames & 1] + icur;
        rsx_store(idx, gRawBatchIdx, (size_t)n4 * 4);
        uint32_t io = 0;
        rsxAddressToOffset(idx, &io);
        gIndexCursor = icur + n4;
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, io, gRB.indices, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        gGpuVertices += gRB.indices;
    } else {
        rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, gRB.records);
        gGpuVertices += gRB.records;
    }
    gRawBatchFlushes++;
}
/* Room for `bytes` more records and `indices` more indices, in the batch buffers and in this frame's rings at the flush. */
static int raw_batch_fits(uint32_t bytes, uint32_t indices) {
    if (gRB.bytes + bytes > RAW_BATCH_BYTES || gRB.indices + indices + 4 > RAW_BATCH_INDICES) return 0;
    if ((gRB.bytes + bytes + VERTEX_FLOATS * 4 - 1) / (VERTEX_FLOATS * 4) > MAX_VERTICES - gVertCursor) return 0;
    if (((gIndexCursor + 3u) & ~3u) + gRB.indices + indices + 8 > MAX_INDICES) return 0;
    return 1;
}
static void raw_batch_add(const RGpuMesh* g) {
    const uint32_t bytes = g->raw_count * g->raw_stride;
    memcpy(gRawBatchRec + gRB.bytes, g->raw, bytes);
    if (gRB.indexed) {
        const uint32_t base = gRB.records, n = g->vertex_count;
        const uint32_t* s = (const uint32_t*)g->raw_indices;
        uint32_t* o = gRawBatchIdx + gRB.indices;
        for (uint32_t i = 0; i < n; i++) o[i] = s[i] + base;
        gRB.indices += n;
    }
    gRB.bytes += bytes, gRB.records += g->raw_count, gRB.draws++;
}
static int append_raw_batch(const RDraw* d) {
    if (!gRB.on || !d->gpu || !d->gpu->raw || d->particles) return 0;
    const RGpuMesh* g = d->gpu;
    if (!raw_batch_same(d) || !raw_batch_fits(g->raw_count * g->raw_stride, gRB.indexed ? g->vertex_count : 0)) return 0;
    if (gRawPrefetch) touch_range(g->raw, g->raw_count * g->raw_stride + (uint32_t)gRawPrefetch * 1024u);
    raw_batch_add(g);
    gRawBatchJoined++, gRawDraws++, gRawVertices += g->raw_count;
    return 1;
}
/* The raw route's start of a batch: 1 when it holds this draw (its records in the buffer, no attributes bound yet). */
static int start_raw_batch(const RDraw* d, const rsxVertexProgram* vp) {
    const RGpuMesh* g = d->gpu;
    const int indexed = g->raw_indices != NULL;
    if (!gRawBatch) return 0;
    const int why = gGpuProfileActive ? 1 : gDbg.dump_draws ? 2 : g->row_count > GPU_ROWS ? 3 : d->pixel_row_count > 64 ? 4 :
                    d->light_row_count > 80 ? 5 : d->map_count > 8 ? 6 : (!indexed && g->vertex_count != g->raw_count) ? 7 : 0;
    if (why) {
        static uint32_t sNoted;
        if (sNoted < 12) sNoted++, smg_log("[raw-batch] frame %u: not held (reason %d: rows %u pixel rows %u light rows %u maps %u vertices %u records %u)\n",
                                           gFrames, why, g->row_count, d->pixel_row_count, d->light_row_count, d->map_count, g->vertex_count, g->raw_count);
        return 0;
    }
    if (!gRawBatchRec) {
        gRawBatchRec = (uint8_t*)memalign(128, RAW_BATCH_BYTES + 128);
        gRawBatchIdx = (uint32_t*)memalign(128, RAW_BATCH_INDICES * 4u);
        if (!gRawBatchRec || !gRawBatchIdx) { gRawBatch = 0; smg_log("[raw-batch] no memory: off\n"); return 0; }
    }
    gRB.bytes = gRB.records = gRB.indices = gRB.draws = 0, gRB.indexed = indexed;
    if (!raw_batch_fits(g->raw_count * g->raw_stride, indexed ? g->vertex_count : 0)) {
        static uint32_t sNoted;
        if (sNoted < 4) sNoted++, smg_log("[raw-batch] frame %u: no room (vertex cursor %u, index cursor %u)\n", gFrames, gVertCursor, gIndexCursor);
        return 0;
    }
    gRB.vp = vp, gRB.g = *g, gRB.d = *d, gRB.d.gpu = &gRB.g;
    gRB.rowc = g->row_count, gRB.prowc = d->pixel_row_count, gRB.lrowc = d->light_row_count, gRB.mapc = d->map_count;
    if (gRB.rowc) memcpy(gRB.rows, g->rows, gRB.rowc * 16);
    if (gRB.prowc) memcpy(gRB.prows, d->pixel_rows, gRB.prowc * 16);
    if (gRB.lrowc) memcpy(gRB.lrows, d->light_rows, gRB.lrowc * 16);
    memcpy(gRB.e2w, gItemEyeToWorld, sizeof(gRB.e2w));
    gRB.target = gDrawingTarget, gRB.overlay = gInOverlay, gRB.w = W, gRB.h = H;
    raw_batch_add(g);
    gRB.on = 1;
    gRawBatchStarted++;
    return 1;
}
static uint8_t* raw_main_take(uint32_t bytes, uint32_t* io) {
    const uint32_t f = gFrames & 1u;
    if (!gRawMainBuf[f]) {
        static int sFailed;
        if (sFailed) return NULL;
        sys_mem_addr_t a = 0;
        if (sysMemoryAllocate(RAW_MAIN_BYTES, SYS_MEMORY_PAGE_SIZE_1M, &a) != 0 || !a) { sFailed = 1; smg_log("[raw-main] no %u MB of main memory: off\n", RAW_MAIN_BYTES >> 20); return NULL; }
        if (gcmMapMainMemory((void*)(uintptr_t)a, RAW_MAIN_BYTES, &gRawMainIo[f])) { sysMemoryFree(a); sFailed = 1; smg_log("[raw-main] not mapped: off\n"); return NULL; }
        gRawMainBuf[f] = (uint8_t*)(uintptr_t)a;
        smg_log("[raw-main] buffer %u: %u MB at io 0x%x\n", f, RAW_MAIN_BYTES >> 20, gRawMainIo[f]);
    }
    const uint32_t at = (gRawMainCursor + 127u) & ~127u;
    if (at + bytes > RAW_MAIN_BYTES) { gRawMainFull++; return NULL; }
    gRawMainCursor = at + bytes;
    *io = gRawMainIo[f] + at;
    return gRawMainBuf[f] + at;
}

#include "draw_batch.h"
static DrawBatchKey gCpuBatchKey;
static StreamPlan gCpuBatchPlan;
static float *gCpuBatchBase;
static uint32_t gCpuBatchVertices,gCpuBatchGroups,gCpuBatchMerged,gCpuBatchMergedVertices;
static void flush_cpu_batch(void) {
 flush_raw_batch();
 if(!gCpuBatchVertices)return;
 RENDER_AT("rsx: merged triangle submit (vertices, groups)",gCpuBatchVertices,gCpuBatchGroups);
 rsxDrawVertexArray(ctx,GCM_TYPE_TRIANGLES,0,gCpuBatchVertices);
 gCpuBatchVertices=0;gCpuBatchGroups++;
}
static int append_cpu_batch(const RDraw *d) {
 if(!gCpuBatchVertices||!draw_batch_matches(&gCpuBatchKey,d,W,H,gDebugMode))return 0;
 float *out=gCpuBatchBase+(size_t)gCpuBatchVertices*gCpuBatchPlan.floats;
 {
  StreamFast fast;stream_fast_init(&gCpuBatchPlan,W,H,&fast);
  static float sBatch[64*VERTEX_FLOATS] __attribute__((aligned(16)));
  for(uint32_t i=0;i<d->vertex_count;i+=64) {
   const uint32_t n=d->vertex_count-i<64?d->vertex_count-i:64;
   for(uint32_t k=0;k<n;k++) pack_stream_fast(d->vertices+i+k,&fast,sBatch+(size_t)k*gCpuBatchPlan.floats);
   rsx_store(out+(size_t)i*gCpuBatchPlan.floats,sBatch,(size_t)n*gCpuBatchPlan.floats*4);
  }
 }
 gCpuBatchVertices+=d->vertex_count;gVertCursor+=d->vertex_count;
 gCpuBatchMerged++;gCpuBatchMergedVertices+=d->vertex_count;
 gStreamOldBytes+=(uint64_t)d->vertex_count*VERTEX_FLOATS*4;
 gStreamNewBytes+=(uint64_t)d->vertex_count*gCpuBatchPlan.floats*4;
 return 1;
}


/* Debugging modes: 0 the game's pixel programs; 1 the basic program (colour times map 0) for every draw; 2 the basic
   program without textures; 3 the game's programs with white textures. R3 (host.c) captures all four: each mode is
   drawn for a few frames, then the shown picture is saved as USRDIR/smg_mode<n>.bmp (half size). */
#ifndef SMG_START_MODE
#define SMG_START_MODE 0
#endif
static int gDebugMode = SMG_START_MODE;
static uint32_t gProgNotes[6];
static uint64_t gProgFirst[6][4];
void render_program_note(int why, uint64_t id) {
    if (why < 0 || why > 5) return;
    uint32_t n = gProgNotes[why]++;
    for (uint32_t k = 0; k < 4 && why != 5; k++) {
        if (gProgFirst[why][k] == id) break;
        if (gProgFirst[why][k] == 0) {
            gProgFirst[why][k] = id;
            break;
        }
    }
    (void)n;
}
static int gCaptureMode = -1, gCaptureWait;
int render_rsx_debug_mode(void) { return gDebugMode; }
void render_rsx_set_debug_mode(int mode) { gDebugMode = mode & 3; }
void render_rsx_debug_cycle(void) {
    if (gCaptureMode >= 0) return;
    gCaptureMode = 0;
    gDebugMode = 0;
    gCaptureWait = 4;
    smg_log("[rsx] capturing the four debug modes\n");
}

static void save_bmp(const uint32_t* px, const char* name) {
    const uint32_t w = W / 2, h = H / 2, row = (w * 3 + 3) & ~3u;
    char path[128];
    snprintf(path, sizeof(path), "/dev_hdd0/game/SMGP00001/USRDIR/%s.bmp", name);
    FILE* f = fopen(path, "wb");
    if (!f) {
        smg_log("[rsx] cannot write %s\n", path);
        return;
    }
    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    const uint32_t size = 54 + row * h;
#define PUT32(o, v) (hdr[o] = (uint8_t)(v), hdr[o + 1] = (uint8_t)((v) >> 8), hdr[o + 2] = (uint8_t)((v) >> 16), hdr[o + 3] = (uint8_t)((v) >> 24))
    hdr[0] = 'B', hdr[1] = 'M';
    PUT32(2, size);
    PUT32(10, 54);
    PUT32(14, 40);
    PUT32(18, w);
    PUT32(22, h);
    hdr[26] = 1, hdr[28] = 24;
    PUT32(34, row * h);
#undef PUT32
    fwrite(hdr, 1, 54, f);
    uint8_t* line = (uint8_t*)calloc(1, row);
    for (uint32_t y = 0; y < h && line; y++) {
        const uint32_t* src = px + (size_t)(H - 1 - 2 * y) * (gFramePitch / 4); /* bottom-up */
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t c = src[2 * x]; /* X8R8G8B8 */
            line[3 * x] = (uint8_t)c, line[3 * x + 1] = (uint8_t)(c >> 8), line[3 * x + 2] = (uint8_t)(c >> 16);
        }
        fwrite(line, 1, row, f);
    }
    free(line);
    fclose(f);
    smg_log("[rsx] saved %s\n", path);
}

/* The test matrix (2026-11-28: the hardware answers instead of guesses): every combination of the suspect switches,
   held for a few frames each, the shown picture saved as USRDIR/smg_<tag>_<combo>.bmp, combo = m<mipmaps 1 on/0 off>
   p<projected texgen 1 CPU/0 RSX> w<world rows 1 new/0 old>. Started at the title screen, 600 frames into each stage
   and by L3; the switches come back as they were. */
extern int gProjOnRsx;
static int gWorldRowsOff; /* the world rows are gone again (2026-11-28): the matrix keeps its slot */
static int gMatrixStep = -1, gMatrixWait, gMatrixSaved[3];
static char gMatrixTag[24];
static void matrix_apply(int combo) {
    gNoMips = !(combo & 4), gProjOnRsx = !(combo & 2), gWorldRowsOff = !(combo & 1);
    invalidate_draw_cache();
}
void render_rsx_capture_matrix(const char* tag) {
    if (gMatrixStep >= 0) return;
    snprintf(gMatrixTag, sizeof(gMatrixTag), "%s", tag && tag[0] ? tag : "x");
    for (char* c = gMatrixTag; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9'))) *c = '_';
    gMatrixSaved[0] = gNoMips, gMatrixSaved[1] = gProjOnRsx, gMatrixSaved[2] = gWorldRowsOff;
    gMatrixStep = 0, gMatrixWait = 8;
    matrix_apply(7);
    smg_log("[matrix] %s: capturing 8 switch combinations\n", gMatrixTag);
}
static void matrix_step(void) {
    if (gMatrixStep < 0) return;
    if (gMatrixWait > 0) { gMatrixWait--; return; }
    const int combo = 7 - gMatrixStep;
    char name[64];
    snprintf(name, sizeof(name), "smg_%s_m%dp%dw%d", gMatrixTag, (combo >> 2) & 1, (combo >> 1) & 1, combo & 1);
    wait_frame_done(gFrames), save_bmp(gColorBuf[prev_buf()], name);
    if (++gMatrixStep == 8) {
        gNoMips = gMatrixSaved[0], gProjOnRsx = gMatrixSaved[1], gWorldRowsOff = gMatrixSaved[2];
        invalidate_draw_cache();
        gMatrixStep = -1;
        smg_log("[matrix] %s: done\n", gMatrixTag);
        return;
    }
    matrix_apply(7 - gMatrixStep);
    gMatrixWait = 8;
}

/* At a frame's start (the last frame shown): the capture's next step. */
static void capture_step(void) {
    matrix_step();
    if (gDbg.screenshot) {
        static uint32_t shots;
        char name[32];
        snprintf(name, sizeof(name), "smg_shot%u", ++shots);
        wait_frame_done(gFrames), save_bmp(gColorBuf[prev_buf()], name);
        gDbg.screenshot = 0;
    }
#if defined(SMG_TEST_SECONDS) && SMG_TEST_SECONDS > 0
    /* Test builds save the picture at frames 300 and 600 by themselves (USRDIR/smg_frame<n>.bmp). */
    if (gFrames == 301 || gFrames == 601) {
        char name[32];
        snprintf(name, sizeof(name), "smg_frame%u", gFrames - 1);
        wait_frame_done(gFrames), save_bmp(gColorBuf[prev_buf()], name);
    }
#endif
    if (gCaptureMode < 0) return;
    if (gCaptureWait > 0) {
        gCaptureWait--;
        return;
    }
    {
        char name[32];
        snprintf(name, sizeof(name), "smg_mode%d", gCaptureMode);
        wait_frame_done(gFrames), save_bmp(gColorBuf[prev_buf()], name);
    }
    if (++gCaptureMode == 4) {
        gCaptureMode = -1;
        gDebugMode = 0;
        return;
    }
    gDebugMode = gCaptureMode;
    gCaptureWait = 4;
}

#ifndef SMG_DRAW_LIMIT
#define SMG_DRAW_LIMIT 0 /* debugging: draw only the first n draws of each frame (0: all) */
#endif
static uint64_t gCurPixel; /* the draw being bound: debug overrides by program */
int gChannelsOff = 1; /* targets read as plain colour (default again 2026-11-28: the remap broke more than it fixed); 0 as passes ask */
static uint32_t gChannelReads;
int gCopyAlphaOne; /* debug: frame copies asked for in colour and alpha read with alpha one (opt copyalpha 1) */
static void texture_key(uint32_t u, const RMap* map, const GpuTexture* t, TextureBinding* out) {
        TextureBinding key;
        memset(&key, 0, sizeof(key));
        key.image = t->image;
        /* debug (opt copyalpha 1): a frame copy asked for in colour and alpha read with alpha one, as the Wii's captures
           (CaptureScreenDirector's RGB565) were */
        const uint32_t chAsked = map->texture ? (gCopyAlphaOne && map->texture->screen_copy && !map->texture->channels ? 3u : map->texture->channels) : 0u;
        if (!gChannelsOff && map->texture && chAsked && t != &gWhite) {
            /* A target read as its pass asked (NebulaTargetChannels): alpha in every channel, red in every channel, or
               colour with alpha one. Matter Splatter's mask is drawn into alpha only and read this way (2026-11-28: read
               as colour it was zero, the whole world masked out). */
            const uint32_t ch = chAsked, from = ch == 1 ? GCM_TEXTURE_REMAP_COLOR_A : GCM_TEXTURE_REMAP_COLOR_R;
            const uint32_t typeA = ch == 3 ? GCM_TEXTURE_REMAP_TYPE_ONE : GCM_TEXTURE_REMAP_TYPE_REMAP;
            const uint32_t types = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                                   (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                                   (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) | (typeA << GCM_TEXTURE_REMAP_TYPE_A_SHIFT);
            if (ch == 3)
                key.image.remap = types | (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) |
                                  (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                                  (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                                  (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT);
            else
                key.image.remap = types | (from << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) | (from << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                                  (from << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) | (from << GCM_TEXTURE_REMAP_COLOR_B_SHIFT);
            gChannelReads++;
        }
        const int pow2 = !(t->image.width & (t->image.width - 1)) && !(t->image.height & (t->image.height - 1));
        key.wrap_s = pow2 ? gcm_wrap(map->wrap_s) : GCM_TEXTURE_CLAMP_TO_EDGE;
        /* Debug (Refraction "screen, streaks wrap"): the big waterfall's streak texture repeated across instead of
           clamped, to see whether its coordinates past 1 (uv0 1.06-1.18) are what flattens the streaks. */
        /* The big waterfall's streak layer (Honeyhive): its streak texture repeated across, not clamped. Its first
           coordinate runs 1.06-1.18 and clamped it read one column (a flat sheet); repeated, the streaks show as on the
           Wii (2026-11-27, Refraction "streaks wrap"). Off only with the "game's coords (old)" row. */
        if (gRefractMode != 2 && gCurPixel == 0x3cfbd10ca5507e11ull && u == 1) key.wrap_s = GCM_TEXTURE_REPEAT;
        key.wrap_t = pow2 ? gcm_wrap(map->wrap_t) : GCM_TEXTURE_CLAMP_TO_EDGE;
        /* Authored filtering controls distortion and alpha edges, not depth testing. */
        const int minLinear = map->filter_valid ? map->min_linear : map->linear;
        /* the cook's levels: read only as Nebula's enhanced mipmaps would (gEnhMips), never for a mip filter the game asked */
        /* opt enhmips 2 (2026-12-31): also the chains rgbamips made from the disc's level 0 (Hurry-Scurry's 1024x512 cloud
           sheet, sampled linear without a mip filter, aliased to grain where it recedes) */
        const int enh = gEnhMips && (t->generated || gEnhMips == 2) && !gNoMips && t->image.mipmap > 1 && map->filter_valid && !map->mip_filter &&
                        minLinear && map->linear && pow2 && gcm_wrap(map->wrap_s) != GCM_TEXTURE_CLAMP_TO_EDGE &&
                        gcm_wrap(map->wrap_t) != GCM_TEXTURE_CLAMP_TO_EDGE && (t->image.width >= 64 || t->image.height >= 64);
        const int useMips = !gNoMips && map->filter_valid && map->mip_filter && t->image.mipmap > 1 && !t->generated;
        key.mag_filter = map->linear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
        key.min_filter = minLinear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
        if(useMips) {
            key.min_filter = map->mip_filter==1 ? (minLinear?GCM_TEXTURE_LINEAR_MIPMAP_NEAREST:GCM_TEXTURE_NEAREST_MIPMAP_NEAREST) :
                (minLinear?GCM_TEXTURE_LINEAR_MIPMAP_LINEAR:GCM_TEXTURE_NEAREST_MIPMAP_LINEAR);
            const float limit=(float)(t->image.mipmap-1u);
            float lo=isfinite(map->min_lod)?map->min_lod:0, hi=isfinite(map->max_lod)?map->max_lod:0;
            if(lo<0)lo=0;
            if(lo>limit)lo=limit;
            if(hi<lo)hi=lo;
            if(hi>limit)hi=limit;
            key.min_lod=(uint32_t)(lo*256.0f);key.max_lod=(uint32_t)(hi*256.0f);
        } else if (enh) {
            key.min_filter = GCM_TEXTURE_LINEAR_MIPMAP_LINEAR;
            key.min_lod = 0, key.max_lod = (uint32_t)(t->image.mipmap - 1u) * 256u;
            gEnhReads++;
        }
        float bias=map->filter_valid && isfinite(map->lod_bias)?map->lod_bias:0;
        if(bias<-16)bias=-16;
        if(bias>15.996f)bias=15.996f;
        key.lod_bias=(uint32_t)((int32_t)(bias*256.0f))&0x1fffu;
        key.anisotropy=GCM_TEXTURE_MAX_ANISO_1; /* preserve established sampling cost */
        *out = key;
}
static void bind_cached_texture(uint32_t u, const RMap* map, const GpuTexture* t, int depthTest) {
        TextureBinding key;
        (void)depthTest;
        texture_key(u, map, t, &key);
        if (!gNoCaches && gTextureValid[u] && memcmp(&key, &gTextureState[u], sizeof(key)) == 0) { gTextureSkipped++; return; }
        gTextureSent++;
        rsxTextureControl(ctx, u, GCM_TRUE, key.min_lod, key.max_lod, key.anisotropy);
        rsxLoadTexture(ctx, u, &key.image);
        rsxTextureWrapMode(ctx, u, key.wrap_s, key.wrap_t, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
        rsxTextureFilter(ctx, u, key.lod_bias, key.min_filter, key.mag_filter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        gTextureState[u] = key;
        gTextureValid[u] = 1;
}


enum { PREP_VERTICES=12288 };
static float *gPrepared,*gPreviousPrepared;
static uint32_t gPreviousCount;
static uint32_t gPreparedCount,gPreparedUsed;
typedef struct PreparedDraw {uint32_t id,key,pipeline,count,offset;} PreparedDraw;
static PreparedDraw gPreparedDraw[16],gPreviousDraw[16];
enum { PREP_PARTICLE_VERTICES=(512u<<10)/sizeof(RVertex) };
static RVertex *gPreparedParticles,*gPreviousParticles;
static struct PreviousParticle {uint32_t id,count,verts;const RVertex *data;} gPreviousParticle[16];
static uint32_t gPreviousParticleCount,gPreviousParticleMask;
static ParticleContext gParticleContexts[16];
static ParticleRequest gParticleRequests[16];
static uint32_t gParticleIds[16],gPreparedParticleCount,gPreparedParticleUsed,gPreparedParticleMask,gPreparedAsync;
static void rsx_prepare_particles(uint32_t id,const ParticleContext *c,const float (*src)[4],uint32_t count,uint32_t per) {
 if(!id||!c||!src||!count||count>64||c->verts<3||c->verts>48||c->verts%3||per<10||gPreparedParticleCount==16)return;
 /* Each request starts on a 4-vertex boundary (4 x 228 bytes is 16-aligned): the SPUs write its vertices there
    directly, their last 16-byte put spilling at most into this padding, never into the next request (spu_jobs.c). */
 gPreparedParticleUsed=(gPreparedParticleUsed+3)&~3u;
 uint32_t vertices=count*c->verts;if(gPreparedParticleUsed+vertices+4>PREP_PARTICLE_VERTICES)return;
 if(!gPreparedParticles)gPreparedParticles=memalign(128,PREP_PARTICLE_VERTICES*sizeof(RVertex));
 if(!gPreparedParticles)return;
 uint32_t i=gPreparedParticleCount++;gParticleContexts[i]=*c;gParticleIds[i]=id;
 gParticleRequests[i]=(ParticleRequest){gParticleContexts+i,src,count,per,gPreparedParticles+gPreparedParticleUsed,sizeof(RVertex)};
 gPreparedParticleUsed+=vertices;
}
static const RVertex *rsx_prepared_particles(uint32_t id,uint32_t first,uint32_t count) {
 for(uint32_t i=0;i<gPreviousParticleCount;i++)if((gPreviousParticleMask&(1u<<i)) && gPreviousParticle[i].id==id &&
  first<=gPreviousParticle[i].count && count<=gPreviousParticle[i].count-first)
  return gPreviousParticle[i].data+first*gPreviousParticle[i].verts;
 for(uint32_t i=0;i<gPreparedParticleCount;i++)if(gParticleIds[i]==id &&
  first<=gParticleRequests[i].count && count<=gParticleRequests[i].count-first) {
  if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
  if(gPreparedParticleMask&(1u<<i))return (const RVertex*)gParticleRequests[i].dest+first*gParticleContexts[i].verts;
 }
 return NULL;
}
static void rsx_prepare_reset(void) {
 flush_cpu_batch();
 if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
 gPreparedCount=gPreparedUsed=gPreparedParticleCount=gPreparedParticleUsed=gPreparedParticleMask=0;
 gPreviousCount=gPreviousParticleCount=gPreviousParticleMask=0;
}
static void rsx_prepare_begin(void) {
 if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
 gPreviousCount=gPreparedCount;memcpy(gPreviousDraw,gPreparedDraw,gPreparedCount*sizeof(PreparedDraw));
 float *previous=gPreviousPrepared;gPreviousPrepared=gPrepared;gPrepared=previous;
 gPreviousParticleCount=gPreparedParticleCount;gPreviousParticleMask=gPreparedParticleMask;
 for(unsigned i=0;i<gPreparedParticleCount;i++)gPreviousParticle[i]=(struct PreviousParticle){gParticleIds[i],
  gParticleRequests[i].count,gParticleContexts[i].verts,gParticleRequests[i].dest};
 RVertex *particles=gPreviousParticles;gPreviousParticles=gPreparedParticles;gPreparedParticles=particles;
 gPreparedCount=gPreparedUsed=0;
 gPreparedParticleCount=gPreparedParticleUsed=gPreparedParticleMask=0;
 if(!gPrepared)gPrepared=memalign(128,PREP_VERTICES*88);
}
static void rsx_prepare_gpu(const RGpuMesh *g) {
 if(!gSkinOff && skin_async_ready())return; /* skinned meshes go to the skinning SPU: no PPU wait or copy */
 if(!g->dynamic||!gPrepared||gPreparedCount==16||g->vertex_count>PREP_VERTICES-gPreparedUsed)return;
 GpuMeshCopy *mc=mesh_copy(g,NULL);if(!mc)return;
 const float *src=mesh_inputs(mc,g);if(!src)return;
 if(!spu_batch_add(src,g->vertex_count,g->pose_rows,g->pose_matrices,gPrepared+gPreparedUsed*22))return;
 unsigned i=gPreparedCount++;
 gPreparedDraw[i].id=g->prepare_id;gPreparedDraw[i].key=g->key;gPreparedDraw[i].pipeline=g->pipeline;
 gPreparedDraw[i].count=g->vertex_count;gPreparedDraw[i].offset=gPreparedUsed;
 gPreparedUsed+=g->vertex_count;
}
static void rsx_prepare_end(void) {
 gPreparedParticleMask=spu_prepare_dispatch(gParticleRequests,gPreparedParticleCount);
 gPreparedAsync=spu_prepare_pending();
}
static const float *prepared_mesh(const RGpuMesh *g) {
 for(uint32_t i=0;i<gPreviousCount;i++)if(gPreviousDraw[i].id==g->prepare_id &&
  gPreviousDraw[i].key==g->key&&gPreviousDraw[i].pipeline==g->pipeline&&gPreviousDraw[i].count==g->vertex_count)
  return gPreviousPrepared+gPreviousDraw[i].offset*22;
 for(uint32_t i=0;i<gPreparedCount;i++)if(gPreparedDraw[i].id==g->prepare_id &&
  gPreparedDraw[i].key==g->key&&gPreparedDraw[i].pipeline==g->pipeline&&gPreparedDraw[i].count==g->vertex_count) {
  if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
  return gPrepared+gPreparedDraw[i].offset*22;
 }
 return NULL;
}

/* Screen-sized plain quads (fills, fades): what they are, to see which change nothing ([quad-cases] lines). */
static struct { uint32_t key, draws; float c[4]; uint64_t pixel; } gQuadCase[16];
static void flat_census(const RDraw* d) {
    const float* c = d->vertices ? d->vertices[0].v.color : d->pixel_row_count ? d->pixel_rows[0] : NULL;
    const uint32_t key = d->blend.op | d->blend.src << 4 | d->blend.dst << 8 | d->blend.color_write << 12 | d->blend.alpha_write << 13 |
                         d->depth_test << 14 | d->depth_write << 15 | (d->depth_func & 7u) << 16 | d->stencil_test << 20 | (uint32_t)d->site_pixel << 24;
    for (unsigned k = 0; k < 16; k++) {
        if (gQuadCase[k].draws && (gQuadCase[k].key != key || gQuadCase[k].pixel != d->pixel_program || (c && memcmp(gQuadCase[k].c, c, 16)))) continue;
        gQuadCase[k].key = key, gQuadCase[k].draws++, gQuadCase[k].pixel = d->pixel_program;
        if (c) memcpy(gQuadCase[k].c, c, 16);
        return;
    }
}
static void flat_census_report(void) {
    for (unsigned k = 0; k < 16 && gQuadCase[k].draws; k++)
        smg_log("[quad-cases] site %u p%016llx blend %u/%u/%u cw %u aw %u depth %u/%u/%u stencil %u colour %.3f %.3f %.3f %.3f: %u draws\n", gQuadCase[k].key >> 24,
                (unsigned long long)gQuadCase[k].pixel, gQuadCase[k].key & 15u, gQuadCase[k].key >> 4 & 15u, gQuadCase[k].key >> 8 & 15u, gQuadCase[k].key >> 12 & 1u,
                gQuadCase[k].key >> 13 & 1u, gQuadCase[k].key >> 14 & 1u, gQuadCase[k].key >> 16 & 7u, gQuadCase[k].key >> 15 & 1u, gQuadCase[k].key >> 20 & 3u,
                (double)gQuadCase[k].c[0], (double)gQuadCase[k].c[1], (double)gQuadCase[k].c[2], (double)gQuadCase[k].c[3], gQuadCase[k].draws);
    memset(gQuadCase, 0, sizeof(gQuadCase));
}
/* particle.fcg by case (shaders/generate_particle_cases.py): the case a draw's constants name, or -1 for the general
   program (fog, an alpha test of another form). Index ((colour * 2 + alpha) * 16 + flags) * 2 + test. Debug: opt
   partcaseoff 1. */
int gPartCaseOff;
static uint32_t gParticleCase;
/* opt partslim 1: the indirect cases (flags 1) from shaders/generate_particle_slim.py, their constant-only work here:
   pk0/pk1 = m[12]/m[13] over the sheet (texture 0's size, as the cases' "sheet"), w = -128 times their sum (the step's
   centre, read through a w of 1); pref = the alpha references rounded to 8 bits (2026-12-30: Sea Slide's 3.4 ms draw,
   case 292, 23 instructions -> 17). On since lab286 (2026-12-31, same-build A/B on PS3 #2: Sea Slide 58.85 -> 59.20, its 3.4 ms
   draw 2.34 ms with the same pixels; Beach Bowl 59.38 -> 59.48; Ghostly even; pictures identical where the scenes line up);
   opt partslim 0 takes the cases as compiled before. */
int gPartSlim = 1;
static uint32_t gParticleSlim;
/* opt partfix 1: the alpha test's two-compare cases (test 2) compiled by the fixed cgcomp (2026-12-30): the old compile
   read |R2.z|'s closing bar as a swizzle, so the XOR / XNOR logic compared the wrong value (slim ones have the fix). */
int gPartFix;
static void part_values(int which, const RDraw* d, float* out) {
    static const float kNone[4];
    const float (*m)[4] = d->pixel_rows;
    if (which == 2) {
        const float* r = d->pixel_row_count > 20 ? m[20] : kNone;
        out[0] = floorf(r[0] * 255.0f + 0.5f), out[1] = floorf(r[1] * 255.0f + 0.5f), out[2] = out[3] = 0.0f;
        return;
    }
    const RTexture* t = d->map_count ? d->maps[0].texture : NULL;
    const float size = fmaxf(t ? (float)(which ? t->height : t->width) : 1.0f, 1.0f);
    const float* r = d->pixel_row_count > 13 ? m[12 + which] : kNone;
    out[0] = r[0] / size, out[1] = r[1] / size, out[2] = r[2] / size;
    out[3] = -128.0f * (out[0] + out[1] + out[2]);
}
/* The alpha values a particle's two compares and their logic pass (particle.fcg's test, test 2 of the cases) as one band:
   out = (lo, hi, 1 when all but the band pass else 0, 0). 0 when that set is no band nor all but one (then the case program). */
int gPartBand = 1; /* default since 2026-12-31: lab298 43-galaxy A/B (p_a0/p_a1, p_b0/p_b1) fps -0.009/-0.017 (noise), repeated pictures 191 -> 173, Sea Slide 13.8 -> 12.1 ms of RSX; pictures differ only by replay drift and the miscompiled streak. opt partband 0: off */
uint32_t gPartBandDraws;
static int part_band(const RDraw* d, float* out) {
    const float (*m)[4] = d->pixel_rows;
    if (d->pixel_row_count < 23) return 0;
    const int op0 = (int)m[22][0], op1 = (int)m[22][1], logic = (int)m[22][2];
    const float r0 = floorf(m[20][0] * 255.0f + 0.5f), r1 = floorf(m[20][1] * 255.0f + 0.5f);
    uint8_t pass[256];
    for (int a8 = 0; a8 < 256; a8++) {
        const int p0 = ((op0 & 1) && a8 < r0) || ((op0 & 2) && a8 == r0) || ((op0 & 4) && a8 > r0);
        const int p1 = ((op1 & 1) && a8 < r1) || ((op1 & 2) && a8 == r1) || ((op1 & 4) && a8 > r1);
        pass[a8] = (uint8_t)(logic == 0 ? (p0 && p1) : logic == 1 ? (p0 || p1) : logic == 2 ? (p0 != p1) : (p0 == p1));
    }
    /* one run of the value v (v = 1: passing values a band; v = 0: failing ones a band, all else passing) */
    for (int v = 1; v >= 0; v--) {
        int lo = -1, hi = -1, runs = 0;
        for (int a8 = 0; a8 < 256; a8++)
            if (pass[a8] == v && (a8 == 0 || pass[a8 - 1] != v)) { runs++; lo = a8; }
        if (runs > 1) continue;
        for (int a8 = 255; a8 >= 0; a8--) if (pass[a8] == v) { hi = a8; break; }
        if (runs == 0) lo = 1, hi = 0; /* none of v: an empty band */
        out[0] = (float)lo, out[1] = (float)hi, out[2] = v ? 0.0f : 1.0f, out[3] = 0.0f;
        return 1;
    }
    return 0;
}
static uint32_t gPartProfile; static uint16_t gPartRefs; /* this draw's particle program for the gpudraws line (0: not a particle) */
int gPartTestGen = 1; /* opt parttestgen 0: particles with any other alpha test take the general program again */
static int particle_case_variant(const float (*m)[4], unsigned count) {
    if (count < 23 || m[19][3] != 0.0f) return -1; /* fog */
    const float mode = m[21][0], alpha = m[21][1], flags = m[21][2], a = m[22][0], b = m[22][1], logic = m[22][2];
    if (!(mode >= 0.0f && mode <= 5.0f) || (float)(int)mode != mode || !(alpha == 0.0f || alpha == 1.0f)) return -1;
    if (!(flags >= 0.0f && flags <= 15.0f) || (float)(int)flags != flags) return -1;
    int test;
    if (logic == 0.0f && a == 7.0f && b == 7.0f) test = 0;      /* both always */
    else if (logic == 0.0f && a == 4.0f && b == 7.0f) test = 1; /* above the first reference, and always */
    else if (gPartTestGen && a >= 0.0f && a <= 7.0f && (float)(int)a == a && b >= 0.0f && b <= 7.0f && (float)(int)b == b &&
             logic >= 0.0f && logic <= 3.0f && (float)(int)logic == logic) test = 2; /* any two compares and logic (2026-12-29:
             Beach Bowl's underwater particles, ops 6 and 3 with logic 3, took the 315-slot general program: 2 ms a draw) */
    else return -1;
    return (((int)mode * 2 + (int)alpha) * 16 + (int)flags) * 3 + test;
}
/* Which cases of the general particle program are drawn (the [particle-cases] lines): the ones worth a program of
   their own. Key: colour mode, alpha mode, flags (1 indirect, 2 third texture, 4 projected, 8 child), the alpha test's
   two compares and logic, the fog type. */
static struct { uint32_t key, draws, vertices; } gPartCase[24];
static void particle_census(const RDraw* d) {
    const float (*m)[4] = d->pixel_rows;
    const uint32_t key = ((uint32_t)m[21][0] & 15u) | ((uint32_t)m[21][1] & 1u) << 4 | ((uint32_t)m[21][2] & 15u) << 8 |
                         ((uint32_t)m[22][0] & 7u) << 12 | ((uint32_t)m[22][1] & 7u) << 16 | ((uint32_t)m[22][2] & 3u) << 20 | ((uint32_t)m[19][3] & 15u) << 24;
    for (unsigned k = 0; k < 24; k++) {
        if (gPartCase[k].draws && gPartCase[k].key != key) continue;
        if (!gPartCase[k].draws && (m[22][0] != 7.0f || m[22][1] != 7.0f)) /* a new case with a real alpha test: its references */
            smg_log("[particle-cases] new case: test %g %g logic %g, references %g %g (8-bit %d %d)\n", m[22][0], m[22][1], m[22][2], m[20][0], m[20][1],
                    (int)(m[20][0] * 255.0f + 0.5f), (int)(m[20][1] * 255.0f + 0.5f));
        gPartCase[k].key = key, gPartCase[k].draws++, gPartCase[k].vertices += d->vertex_count;
        return;
    }
}
static void particle_census_report(void) {
    for (unsigned k = 0; k < 24 && gPartCase[k].draws; k++)
        smg_log("[particle-cases] colour %u alpha %u flags %x test %u %u logic %u fog %u: %u draws %u vertices\n", gPartCase[k].key & 15u, gPartCase[k].key >> 4 & 1u,
                gPartCase[k].key >> 8 & 15u, gPartCase[k].key >> 12 & 7u, gPartCase[k].key >> 16 & 7u, gPartCase[k].key >> 20 & 3u, gPartCase[k].key >> 24 & 15u,
                gPartCase[k].draws, gPartCase[k].vertices);
    memset(gPartCase, 0, sizeof(gPartCase));
}
/* What rsx_draw resolved for a kept draw (RDraw.memo, render_core.c memo_draw): its pixel program's blob (NULL: the basic
   program), its vertex program and its mesh's copy. The next frames go straight to binding them (rsx_draw's fast path)
   instead of finding all of it again: the program by id, the written and particle cases, the copy by its key, the
   diagnostics for single materials. Used while gPlanEpoch stands (a mesh copy made or dropped, a resize, a debug switch).
   opt planoff 1: found again every draw. */
typedef struct RsxPlan {
    uint32_t epoch, blobSize;
    const rsxFragmentProgram* blob;
    const rsxVertexProgram* vp;
    GpuMeshCopy* mc;
    uint64_t mcKey;
    const uint8_t* layout;
    struct EncStatic* stat; /* what the SPU encoder sends for it (enc_static_make); NULL: the PPU sends it */
    uint32_t skinned;       /* 1: a mesh the skinning SPU places each frame (its plan is used by the SPU encoder only) */
} RsxPlan;
typedef char RsxPlanFits[sizeof(RsxPlan) <= RENDER_MEMO_BYTES ? 1 : -1];
int gPlanOff;
static uint32_t gPlanEpoch = 1, gPlanDraws, gPlanMade;
static uint32_t gPlanRuns, gPlanRunFrames, gPlanLast, gPlanOthers; /* runs of kept draws in a row, and the draws between them */
void render_rsx_plan_forget(void) { gPlanEpoch++; }

/* The effect materials' programs by case (tools/fx_variants.py): which one a draw's constants name, and for the blur the
   rows it reads: m[1].x one over the weights' sum, m[1].y the alpha scale, m[2 + n] pair n's offset and weight, computed
   here as gaussian_blur.hlsl computes them for every pixel. Debug: opt fxoff 1 (the general programs again). */
#include "fx_shaders.h"
#include <math.h>
int gFxOff;
static uint32_t gFxDraws, gFxPairsMost;
static const FxFp* fx_find(uint32_t shader, uint32_t variant) {
    for (unsigned k = 0; k < sizeof(kFxFp) / sizeof(kFxFp[0]); k++)
        if (kFxFp[k].shader == shader && kFxFp[k].variant == variant) return &kFxFp[k];
    return NULL;
}
static const FxFp* fx_variant(const RDraw* d, RDraw* out) {
    *out = *d;
    if (d->site_pixel == NEBULA_SHADER_IMAGE_EFFECT) {
        if (d->pixel_row_count < 3) return NULL;
        const float mode = d->pixel_rows[2][0];
        return fx_find(NEBULA_SHADER_IMAGE_EFFECT, mode == 0.0f ? 0 : mode == 1.0f ? 1 : mode == 4.0f ? 4 : mode == 6.0f ? 6 : mode == 7.0f ? 7 : 5);
    }
    if (d->site_pixel == NEBULA_SHADER_FRAME_DEPTH) {
        if (d->pixel_row_count < 1) return NULL;
        const float x = d->pixel_rows[0][0];
        return fx_find(NEBULA_SHADER_FRAME_DEPTH, x == 0.0f ? 0 : x == 1.0f ? 1 : 2);
    }
    if (d->pixel_row_count < 1) return NULL;
    static float rows[18][4];
    const float* m0 = d->pixel_rows[0];
    const RTexture* tex = d->map_count ? d->maps[0].texture : NULL;
    const float width = tex ? (float)tex->width : 1.0f, height = tex ? (float)tex->height : 1.0f;
    const float sx = m0[0] / width, sy = m0[1] / height;
    float sigma = m0[2] / (sx + sy);
    if (!(sigma > 0.25f)) sigma = 0.25f;
    const int radius = (int)floorf(ceilf(3.0f * sigma));
    const float k = -0.5f / (sigma * sigma);
    float weights = 1.0f;
    uint32_t pairs = 0;
    for (int n = 1; n <= 31 && n <= radius; n += 2) {
        const float w0 = expf(k * (float)(n * n)), w1 = expf(k * (float)((n + 1) * (n + 1))), w = w0 + w1;
        const float at = ((float)n * w0 + (float)(n + 1) * w1) / w;
        rows[2 + pairs][0] = sx * at, rows[2 + pairs][1] = sy * at, rows[2 + pairs][2] = w, rows[2 + pairs][3] = 0.0f;
        weights += 2.0f * w;
        pairs++;
    }
    memcpy(rows[0], m0, sizeof(rows[0]));
    rows[1][0] = 1.0f / weights, rows[1][1] = m0[3], rows[1][2] = rows[1][3] = 0.0f;
    out->pixel_rows = (const float(*)[4])rows, out->pixel_row_count = 2 + pairs;
    if (pairs > gFxPairsMost) gFxPairsMost = pairs;
    return fx_find(NEBULA_SHADER_GAUSSIAN_BLUR, pairs + (m0[3] > 0.0f ? 32u : 0u));
}

/* The draw routine's time by kind of draw, on one frame in eight (the [draw-kinds] line): 0 a kept draw's fast path, 1 a
   mesh the RSX transforms, 2 a mesh placed for it each frame (skinned), 3 a ring draw read as written, 4 a ring draw
   placed, 5 vertices from the PPU, 6 merged into the draw before, 7 left out. */
static int gDrawKind;
static uint64_t gKindNsRsx[8];
static uint32_t gKindDrawsRsx[8], gKindVertsRsx[8];

/* ---- kept draws encoded by an SPU (enc_job.h, spu/enc_spu.c) -------------------------------------------------------
   On by default since 2026-12-19 (Honeyhive's render thread 17.3 -> 14.4 ms, Bowser 3's 17.0 -> 13.8, pictures the
   same); opt enc 0 sends every draw from the PPU again. USRDIR/enc0: the SPU is not started. */
#include <sys/spu.h>
#include "enc_job.h"
#include "spu/enc_spu_bin.h"
typedef char EncTextureIs[sizeof(TextureBinding) == sizeof(EncTexture) ? 1 : -1];
int gEncOn = 1;
static EncControl* gEncControl;
static EncStatus* gEncStatus;
static EncRec* gEncRing;
static uint8_t* gEncArena;
static uint32_t gEncArenaIo;
static sysSpuImage gEncImage;
static sys_spu_group_t gEncGroup;
static sys_spu_thread_t gEncThread;
static int gEncReady;
static uint32_t* gEncSavedEnd;
static uint32_t gEncTail, gEncRunsTotal, gEncFrameRuns, gEncFrameWords, gEncWordsAtFrame, gEncWordsLastFrame;
#define ENC_POOL_BYTES (512u << 10)
static uint8_t* gEncPool;
static uint32_t gEncPoolUsed, gEncPoolEpoch, gEncPoolResets;
static uint32_t gEncDraws, gEncRuns, gEncSignals, gEncNoRoom, gEncNoStat, gEncVpUploads, gEncEmpty, gEncWaits, gEncFrames;
static uint64_t gEncWaitNs;
static struct { uint32_t draws, words, chunks, constRows, constSent, texSent, texSkipped, attribSent, attribSkipped; } gEncSeen;

static int enc_start(void) {
    gEncControl = (EncControl*)memalign(128, sizeof(EncControl));
    gEncStatus = (EncStatus*)memalign(128, sizeof(EncStatus));
    gEncRing = (EncRec*)memalign(128, sizeof(EncRec) * ENC_RING);
    /* The stream lies in the IO region's upper half, which only our own command ring used (USRDIR/own_ring): no memory
       of its own (the 43-stage route ran out of memory with a megabyte more taken, 2026-12-19). */
    if (gOwnRing) return 0;
    gEncArena = (uint8_t*)gHost + COMMAND_BUFFER_SIZE;
    gEncPool = (uint8_t*)memalign(128, ENC_POOL_BYTES);
    if (!gEncControl || !gEncStatus || !gEncRing || !gEncArena || !gEncPool) return 0;
    memset(gEncControl, 0, sizeof(*gEncControl)), memset(gEncStatus, 0, sizeof(*gEncStatus));
    if (rsxAddressToOffset(gEncArena, &gEncArenaIo) || ENC_REGION > HOST_SIZE - COMMAND_BUFFER_SIZE) return 0;
    (void)sysSpuInitialize(6, 0);
    if (sysSpuImageImport(&gEncImage, smg_enc_spu, 0)) return 0;
    sysSpuThreadGroupAttribute ga;
    memset(&ga, 0, sizeof(ga));
    ga.name = "smg-enc", ga.nsize = 8;
    if (sysSpuThreadGroupCreate(&gEncGroup, 1, 150, &ga)) return 0;
    sysSpuThreadAttribute ta;
    sysSpuThreadArgument args;
    memset(&ta, 0, sizeof(ta)), memset(&args, 0, sizeof(args));
    ta.name = "smg-enc", ta.nsize = 8;
    args.arg0 = (uint64_t)(uintptr_t)gEncControl, args.arg1 = (uint64_t)(uintptr_t)gEncStatus, args.arg2 = (uint64_t)(uintptr_t)gEncRing;
    if (sysSpuThreadInitialize(&gEncThread, gEncGroup, 0, &gEncImage, &ta, &args) || sysSpuThreadSetConfiguration(gEncThread, SPU_SIGNAL1_OR) ||
        sysSpuThreadGroupStart(gEncGroup)) {
        sysSpuThreadGroupDestroy(gEncGroup);
        return 0;
    }
    gEncReady = 1;
    smg_log("[enc] kept draws can be encoded by an SPU of their own (opt enc 1); its stream at IO 0x%08x\n", gEncArenaIo);
    return 1;
}
int render_rsx_enc_spus(void) { return gEncReady ? 1 : 0; }
int render_rsx_enc_active(void) { return gEncReady && gEncOn && gFragOwn && !gNoCaches && !gVpCacheOff && !gGpuProfileActive && !gInOverlay; }

static EncRec* enc_rec(void) { return &gEncRing[gEncTail % ENC_RING]; }
static uint32_t gEncCum[ENC_RING], gEncMaxTotal;
static void enc_publish(void) {
    gEncCum[gEncTail % ENC_RING] = gEncMaxTotal;
    __asm__ volatile("sync" ::: "memory");
    gEncControl->tail = ++gEncTail;
    __asm__ volatile("sync" ::: "memory");
    if (gEncStatus->asleep) sysSpuThreadWriteSignal(gEncThread, 0, 1), gEncSignals++;
}
/* A draw's record inside a run: the SPU is reading (it looks again for milliseconds before it sleeps, and a run's end
   wakes it if it did), so the tail moves on with the stores kept in order and nothing more (the full barriers and the
   look at the SPU's line cost a kept draw a tenth of its time). */
static inline void enc_publish_draw(void) {
    gEncCum[gEncTail % ENC_RING] = gEncMaxTotal;
    __asm__ volatile("eieio" ::: "memory");
    gEncControl->tail = ++gEncTail;
}
/* The run ends: what the SPU sent of constants, streams and textures is unknown here, so the next draw sends its own. */
static void enc_close(void) {
    if (!gEncOpen) return;
    EncRec* r = enc_rec();
    r->kind = ENC_KIND_END, r->flags = 0;
    enc_publish();
    gEncOpen = 0;
    ctx->end = gEncSavedEnd;
    gVertexBindingValid = 0;
    memset(gTextureValid, 0, sizeof(gTextureValid));
    gConstProgram = NULL;
}
/* A run begins: the main stream calls its trampoline, and has no room left until the run is closed, so whatever writes
   a command next comes to the buffer's callback first, which closes the run (sys_callback_wrap, ring_callback). */
static int enc_open(void) {
    if (gEncFrameRuns >= ENC_TRAMPS) return 0;
    if (ctx->current + 1 > ctx->end && rsxContextCallback(ctx, 1) != 0) return 0;
    const uint32_t parity = gFrames & 1u, at = parity * ENC_TRAMPS * 4u + gEncFrameRuns * 4u;
    uint32_t* tramp = (uint32_t*)(gEncArena + at);
    *tramp = (gEncArenaIo + at) | 0x20000000u; /* a jump to itself, until the SPU has the run's first commands */
    __asm__ volatile("sync" ::: "memory");
    *ctx->current++ = (gEncArenaIo + at) | 0x00000002u; /* CALL */
    EncRec* r = enc_rec();
    r->kind = ENC_KIND_BEGIN, r->flags = gEncFrameRuns ? 0 : ENC_FRAME;
    r->tramp = (uint32_t)(uintptr_t)tramp, r->trampOffset = gEncArenaIo + at;
    r->arena = (uint32_t)(uintptr_t)(gEncArena + ENC_STREAM_AT), r->arenaOffset = gEncArenaIo + ENC_STREAM_AT;
    enc_publish();
    gEncFrameRuns++, gEncRunsTotal++, gEncRuns++;
    gEncSavedEnd = ctx->end;
    ctx->end = ctx->current;
    gEncOpen = 1;
    return 1;
}
/* Every run's commands are in memory (the frame's rows and records are free again). */
static void enc_finish(void) {
    if (!gEncReady) return;
    enc_close();
    /* every run written, and every record read (the frame's rows among them: their memory is the core's to reuse) */
    if (gEncStatus->runsDone == gEncRunsTotal && gEncStatus->head == gEncTail) return;
    const uint64_t t = smg_now_ns();
    gEncWaits++;
    for (uint32_t spins = 0; gEncStatus->runsDone != gEncRunsTotal || gEncStatus->head != gEncTail; spins++) {
        if (gEncStatus->asleep && gEncStatus->head != gEncTail) sysSpuThreadWriteSignal(gEncThread, 0, 1);
        usleep(30);
        if (spins == 30000) {
            smg_log("[enc] the SPU has not finished its runs (%u of %u, records %u of %u): encoder off\n", gEncStatus->runsDone, gEncRunsTotal,
                    gEncStatus->head, gEncTail);
            gEncReady = 0;
            break;
        }
    }
    gEncWaitNs += smg_now_ns() - t;
}

/* A vertex program's constants in register order, as upload_vertex_constants walks them (made once a program). */
static const EncVp* enc_vp_table(const rsxVertexProgram* vp, uint32_t* bytesOut) {
    static struct EncVpNote { const rsxVertexProgram* vp; EncVp* table; uint32_t bytes; struct EncVpNote* next; }* notes[256];
    const uint32_t bucket = (((uintptr_t)vp >> 6) ^ ((uintptr_t)vp >> 13)) & 255u;
    for (struct EncVpNote* n = notes[bucket]; n; n = n->next)
        if (n->vp == vp) { *bytesOut = n->bytes; return n->table; }
    const rsxProgramConst* cs = (const rsxProgramConst*)((const uint8_t*)vp + vp->const_off);
    uint16_t byreg[468];
    memset(byreg, 0xff, sizeof(byreg));
    for (uint32_t i = 0; i < vp->num_const; i++)
        if (cs[i].index < 468) byreg[cs[i].index] = (uint16_t)i;
    uint32_t count = 0, values = 0;
    for (uint32_t at = 0; at < 468; at++)
        if (byreg[at] != 0xffff) count++, values += cs[byreg[at]].is_internal ? 1u : 0u;
    if (values > 128) return NULL; /* the SPU's table room */
    const uint32_t valuesAt = (16u + count * 4u + 15u) & ~15u, bytes = valuesAt + values * 16u;
    EncVp* t = (EncVp*)memalign(16, (bytes + 15u) & ~15u);
    struct EncVpNote* note = (struct EncVpNote*)malloc(sizeof(*note));
    if (!t || !note) { free(t), free(note); return NULL; }
    t->count = count, t->values = values, t->valuesAt = valuesAt, t->pad = 0;
    uint32_t k = 0, v = 0;
    for (uint32_t at = 0; at < 468; at++) {
        if (byreg[at] == 0xffff) continue;
        const rsxProgramConst* c = cs + byreg[at];
        t->c[k].reg = (uint16_t)at;
        if (c->is_internal) {
            memcpy((uint8_t*)t + valuesAt + v * 16u, c->values, 16);
            t->c[k].src = (uint16_t)(0x8000u | v++);
        } else t->c[k].src = c->values[0].u < ENC_ROWS ? (uint16_t)c->values[0].u : 0xffffu;
        k++;
    }
    note->vp = vp, note->table = t, note->bytes = bytes, note->next = notes[bucket], notes[bucket] = note;
    *bytesOut = bytes;
    return t;
}
/* What a plan's draw sends that stays as it is while the plan lives. The blocks are given out in a row and all taken
   back when the plans' epoch has moved on (every plan that points at one is void then) and the SPU reads none. */
static EncStatic* enc_static_make(const RDraw* d, const rsxVertexProgram* vp, const GpuMeshCopy* mc, int skinned) {
    if (!gEncReady || d->map_count > 8) return NULL;
    const uint32_t units = d->map_count ? d->map_count : 1, bytes = (96u + units * (uint32_t)sizeof(EncTexture) + 15u) & ~15u;
    if (gEncPoolUsed + bytes > ENC_POOL_BYTES) return NULL;
    uint32_t tableBytes = 0;
    const EncVp* table = enc_vp_table(vp, &tableBytes);
    if (!table) return NULL;
    EncStatic* st = (EncStatic*)(gEncPool + gEncPoolUsed);
    memset(st, 0, bytes);
    st->bytes = bytes;
    st->vpTable = (uint32_t)(uintptr_t)table, st->vpTableBytes = tableBytes;
    st->indexOffset = mc->index_offset, st->indexCount = d->gpu->index_count, st->indexType = mc->index_type, st->vertexCount = d->gpu->vertex_count;
    static const uint8_t attributes[8]={GCM_VERTEX_ATTRIB_POS,GCM_VERTEX_ATTRIB_WEIGHT,GCM_VERTEX_ATTRIB_NORMAL,
        GCM_VERTEX_ATTRIB_COLOR0,GCM_VERTEX_ATTRIB_COLOR1,GCM_VERTEX_ATTRIB_TEX0,GCM_VERTEX_ATTRIB_TEX1,GCM_VERTEX_ATTRIB_TEX2};
    static const uint8_t sizes[8]={3,1,3,4,4,2,2,2};
    for (unsigned k = 0; k < 8; k++) {
        const uint32_t active = (vp->input_mask & (1u << attributes[k])) != 0;
        st->attribIndex[k] = attributes[k];
        st->attribOffset[k] = active ? (skinned ? 0u : mc->vertex_offset) + mc->attrib_offset[k] * 4 : 0; /* skinned: from this frame's vertices */
        st->attribStride[k] = (uint8_t)(active ? mc->stride : 0), st->attribSize[k] = (uint8_t)(active ? sizes[k] : 0);
    }
    if (mc->stride > 255) return NULL;
    st->units = units;
    for (uint32_t u = 0; u < units; u++) {
        const RMap* map = &d->maps[u];
        const GpuTexture* t = u < d->map_count && map->texture && map->texture->backend ? (const GpuTexture*)map->texture->backend : &gWhite;
        texture_key(u, map, t, (TextureBinding*)&st->tex[u]);
    }
    /* the most words the draw can take: every state group, every constant alone, every unit, the draw itself */
    st->maxWords = 160u + 6u * table->count + 28u * units + 24u + d->gpu->index_count / 256u;
    if (st->maxWords > 640u) return NULL; /* the room check's bound for a record not read yet (enc_draw) */
    gEncPoolUsed += bytes;
    return st;
}
static void draw_state_keys(const RDraw* d, uint32_t keys[3], uint8_t* srcOut, uint8_t* dstOut) {
    const uint8_t src = scene_factor(d->blend.src), dst = scene_factor(d->blend.dst);
    const int alphaWrite = d->blend.alpha_write && (gSceneAlphaOld || gDrawingTarget);
    keys[0] = (uint32_t)d->depth_test | (uint32_t)d->depth_func << 8 | (uint32_t)d->depth_write << 16 |
              (uint32_t)d->stencil_test << 24 | (uint32_t)d->stencil_op << 28 | (uint32_t)(gZcullOff != 0) << 30;
    keys[1] = (uint32_t)d->blend.op | (uint32_t)src << 8 | (uint32_t)dst << 16;
    keys[2] = (uint32_t)d->blend.color_write | (uint32_t)alphaWrite << 8 | (uint32_t)(gCullMode ? d->cull : 0) << 16 | (uint32_t)gCullMode << 20 | (uint32_t)(gCullAll && !gInOverlay) << 24;
    *srcOut = src, *dstOut = dst;
}
/* A kept draw handed to the SPU: 1 (its record is written, or it is outside the scissor and not drawn), 0 when the
   PPU sends it itself. The PPU does here, in the stream's order, what it must know afterwards: which fragment program
   is bound, the state groups, the depth range, the vertex program, the scissor. */
/* Whether a draw of that block can be taken now (enc_draw's own first checks). */
/* The most words this frame's records can have taken so far: what the SPU has written, plus the bounds of the records
   it has not read yet (gEncCum: the running sum of the records' bounds, by record). The first builds took 640 for
   each waiting record, and refused draws for nothing whenever the SPU was a few dozen records behind. */
static uint32_t enc_words_bound(void) {
    const uint32_t head = gEncStatus->head;
    const uint32_t waiting = head == gEncTail ? 0u : gEncMaxTotal - (head ? gEncCum[(head - 1u) % ENC_RING] : 0u);
    return (gEncStatus->words - gEncWordsAtFrame) + waiting;
}
static int enc_room(const EncStatic* st) {
    return st && enc_words_bound() + st->maxWords + ENC_OUT_WORDS + 8192u + gEncWordsLastFrame <= ENC_STREAM / 4u &&
           gEncTail - gEncStatus->head <= ENC_RING - 8u && (gEncOpen || gEncFrameRuns < ENC_TRAMPS);
}
static uint32_t gEncSkinBase, gEncSkinLabel, gEncSkinValue; /* enc_draw: a skinned draw's vertices and its label */
static uint32_t gEncSkinned;
static int enc_draw(const RDraw* d, const RsxPlan* plan) {
    const RGpuMesh* g = d->gpu;
    const RRowSources* s = g->sources;
    const EncStatic* st = plan->stat;
    if (!st || !s) { gEncNoStat++; return 0; }
    /* Room in the stream's ring: what the SPU has written this frame, the most the records it has not read yet can take,
       this draw, a chunk's worth for the ring's end, and all of the frame before (the RSX may still be reading it). */
    if (enc_words_bound() + st->maxWords + ENC_OUT_WORDS + 8192u + gEncWordsLastFrame > ENC_STREAM / 4u ||
        gEncTail - gEncStatus->head > ENC_RING - 8u ||
        (!gEncOpen && gEncFrameRuns >= ENC_TRAMPS)) {
        gEncNoRoom++;
        return 0;
    }
    int x0 = d->scissor[0] < 0 ? 0 : d->scissor[0], y0 = d->scissor[1] < 0 ? 0 : d->scissor[1];
    int x1 = d->scissor[2] > (int)W ? (int)W : d->scissor[2], y1 = d->scissor[3] > (int)H ? (int)H : d->scissor[3];
    if (x1 <= x0 || y1 <= y0) { gEncEmpty++; return 1; }
    /* The vertex program must be in the RSX's slots before the run: a program not there is uploaded by the PPU, after
       the run before it (an upload may overwrite a program that run's draws still use). */
    const rsxVertexProgram* vp = plan->vp;
    int vpStart = -1;
    if (gVpLoaded != vp) {
        const void* ucode = (const uint8_t*)vp + vp->ucode_off;
        for (uint32_t i = 0; i < gVpResidentCount; i++)
            if (gVpResident[i].code == ucode) { vpStart = gVpResident[i].start; break; }
        if (vpStart < 0) {
            enc_close();
            vp_bind(vp, ucode);
            gVpLoaded = vp;
            gEncVpUploads++;
        }
    }
    /* The fragment program: found (or made) as always, its bind noted. */
    gEncFpMode = 0, gEncDefer = 1;
    int ok = 1;
    if (plan->blob) ok = load_program_blob(plan->blob, plan->blobSize, d);
    else bind_fragment(gFp, gFpOffset);
    gEncDefer = 0;
    if (!ok) return 0;
    if (!gEncOpen && !enc_open()) {
        /* no run to put it in: the bind goes out here, and the PPU sends the draw */
        if (gEncFpMode == 1) rsxLoadFragmentProgramLocation(ctx, (rsxFragmentProgram*)gEncFp, gEncFpOffset, GCM_LOCATION_RSX);
        else if (gEncFpMode == 2) rsxUpdateFragmentProgramLocation(ctx, gEncFpOffset, GCM_LOCATION_RSX);
        gEncNoRoom++;
        return 0;
    }
    EncRec* r = enc_rec();
    uint32_t flags = gEncFpMode == 1 ? ENC_FP_LOAD : gEncFpMode == 2 ? ENC_FP_MOVE : 0;
    r->fp = (uint32_t)(uintptr_t)gEncFp, r->fpOffset = gEncFpOffset;
    {   /* apply_depth_range */
        const float n = d->depth_near, f = d->depth_far;
        if (n != gDepthNear || f != gDepthFar) {
            gDepthNear = n, gDepthFar = f;
            r->vpScale[0] = W * 0.5f, r->vpScale[1] = H * -0.5f, r->vpScale[2] = 0.5f * (f - n), r->vpScale[3] = 0.0f;
            r->vpOffset[0] = W * 0.5f, r->vpOffset[1] = H * 0.5f, r->vpOffset[2] = n + 0.5f * (f - n), r->vpOffset[3] = 0.0f;
            flags |= ENC_DEPTH;
        }
    }
    r->w = (uint16_t)W, r->h = (uint16_t)H;
    {   /* apply_draw_state */
        uint32_t keys[3];
        uint8_t src, dst;
        draw_state_keys(d, keys, &src, &dst);
        for (uint32_t group = 0; group < 3; ++group) {
            r->key[group] = keys[group];
            if ((gDrawValid & (1u << group)) && gDrawKeys[group] == keys[group]) { gStateSkipped++; continue; }
            gStateSent++;
            flags |= ENC_STATE0 << group;
            if (group == 0) {
                const int culls = (d->depth_func & 7u) == 1 || (d->depth_func & 7u) == 2 || (d->depth_func & 7u) == 3;
                const int own = !gTargetDepthPitch;
                const int use = gZcBound && !gZcullOff && own && d->depth_test && culls;
                if (use && gZcDirty) flags |= ENC_ZC_INVALIDATE, gZcInvalidates++, gZcDirty = 0;
                if (use != gZcOn) flags |= ENC_ZC_SET | (use ? ENC_ZC_ON : 0), gZcOn = use;
                if (own && d->depth_test && d->depth_write && !culls) gZcDirty = 1;
                gZcDraws += (uint32_t)use;
            } else if (group == 1 && d->blend.op) {
                const uint32_t sf = d->blend.op == 2 ? GCM_ONE : gcm_factor(src);
                const uint32_t df = d->blend.op == 2 ? GCM_ONE : gcm_factor(dst);
                r->sf = (uint16_t)sf, r->df = (uint16_t)df;
                r->sa = (uint16_t)(sf == GCM_SRC_COLOR ? GCM_SRC_ALPHA : sf == GCM_ONE_MINUS_SRC_COLOR ? GCM_ONE_MINUS_SRC_ALPHA :
                                   sf == GCM_DST_COLOR ? GCM_DST_ALPHA : sf == GCM_ONE_MINUS_DST_COLOR ? GCM_ONE_MINUS_DST_ALPHA : sf);
                r->da = (uint16_t)(df == GCM_SRC_COLOR ? GCM_SRC_ALPHA : df == GCM_ONE_MINUS_SRC_COLOR ? GCM_ONE_MINUS_SRC_ALPHA :
                                   df == GCM_DST_COLOR ? GCM_DST_ALPHA : df == GCM_ONE_MINUS_DST_COLOR ? GCM_ONE_MINUS_DST_ALPHA : df);
            }
            gDrawKeys[group] = keys[group];
            gDrawValid |= 1u << group;
        }
    }
    if (gVpLoaded != vp) {
        flags |= ENC_VP;
        r->vpStart = (uint32_t)vpStart, r->vpInput = vp->input_mask, r->vpOutput = vp->output_mask, r->vpRegs = vp->num_regs;
        gVpLoaded = vp;
        gVpSwitches++;
    }
    {
        const int scissor[4] = {x0, y0, x1 - x0, y1 - y0};
        if (!gScissorValid || memcmp(scissor, gLastScissor, sizeof(scissor)) != 0) {
            r->scissor[0] = (uint16_t)scissor[0], r->scissor[1] = (uint16_t)scissor[1], r->scissor[2] = (uint16_t)scissor[2], r->scissor[3] = (uint16_t)scissor[3];
            memcpy(gLastScissor, scissor, sizeof(scissor));
            gScissorValid = 1;
            flags |= ENC_SCISSOR;
        }
    }
    if (s->flat) flags |= ENC_FLAT;
    if (s->written) flags |= ENC_WRITTEN;
    { extern int gTexgenScale; if (gTexgenScale) flags |= ENC_TEXGEN; }
    if (plan->skinned) flags |= ENC_SKINNED, r->arena = gEncSkinBase, r->labelIndex = gEncSkinLabel, r->labelValue = gEncSkinValue, gEncSkinned++;
    r->kind = ENC_KIND_DRAW, r->flags = flags;
    r->stat = (uint32_t)(uintptr_t)st, r->statBytes = st->bytes;
    r->view = (uint32_t)(uintptr_t)s->view, r->vrows = (uint32_t)(uintptr_t)s->vrows, r->prows = (uint32_t)(uintptr_t)s->prows;
    r->matrix = (uint32_t)(uintptr_t)s->matrix, r->lights = (uint32_t)(uintptr_t)s->lights;
    r->vrowCount = s->vrow_count, r->pcount = s->pcount, r->lightRows = s->light_rows, r->lightAt = s->light_at;
    r->rowCount = g->row_count;
    gEncMaxTotal += st->maxWords;
    enc_publish_draw();
    gEncFrameWords += st->maxWords;
    gEncDraws++;
    return 1;
}
/* The frame's matrix rows made by the encoder's SPU (enc_job.h EncRowsRec): the record goes first in the frame. Returns
   the ticket to ask about (0: not taken, the caller makes the rows itself). */
static uint32_t gEncRowsTicket;
uint32_t render_rsx_rows_async(const void* blocks, uint32_t blockCount, const void* cameras, uint32_t cameraCount, const void* models, uint32_t modelStride,
                               uint32_t modelCount, void* rows, const uint32_t* blockRows, const uint32_t* blockMatrices, uint32_t epoch) {
    if (!render_rsx_enc_active() || gEncOpen || gEncTail - gEncStatus->head > ENC_RING - 8u) return 0;
    if (!++gEncRowsTicket) ++gEncRowsTicket;
    EncRowsRec* r = (EncRowsRec*)enc_rec();
    r->kind = ENC_KIND_ROWS, r->ticket = gEncRowsTicket;
    r->blocks = (uint32_t)(uintptr_t)blocks, r->blockCount = blockCount, r->cameras = (uint32_t)(uintptr_t)cameras, r->cameraCount = cameraCount;
    r->models = (uint32_t)(uintptr_t)models, r->modelStride = modelStride, r->modelCount = modelCount;
    r->rows = (uint32_t)(uintptr_t)rows, r->blockRows = (uint32_t)(uintptr_t)blockRows, r->blockMatrices = (uint32_t)(uintptr_t)blockMatrices;
    r->epoch = epoch;
    enc_publish();
    return gEncRowsTicket;
}
/* Blocks made so far of the frame with that ticket (all: 0xFFFFFFFF; none yet: 0). Wakes the SPU if it sleeps. */
uint32_t render_rsx_rows_done(uint32_t ticket) {
    if (gEncStatus->rowsTicket != ticket) {
        if (gEncStatus->asleep && gEncStatus->head != gEncTail) sysSpuThreadWriteSignal(gEncThread, 0, 1);
        return 0;
    }
    return gEncStatus->rowsDone;
}
uint32_t render_rsx_rows_bad(void) { return gEncStatus ? gEncStatus->rowsBad : 0; }
static void enc_frame_begin(void) {
    if (gEncReady && gEncOn && !gFragOwn && !frag_takeover()) {
        smg_log("[enc] the command buffer could not be taken over: encoder off\n");
        gEncReady = 0;
    }
    gEncFrameRuns = 0, gEncFrameWords = 0, gEncFrames++;
    if (gEncStatus) gEncWordsLastFrame = gEncStatus->words - gEncWordsAtFrame, gEncWordsAtFrame = gEncStatus->words;
    /* The plans' epoch moved on: the blocks' room is free again. One more step of the epoch first, so that plans made
       since the change (their blocks lie in the room given out again) are void too. */
    /* The blocks' room nearly all given out (a kept draw made again takes a new block; Heavenly Beach filled the room and
       then sent 20 draws a frame from the PPU for want of one): every plan is made again, from an empty room. */
    if (gEncPoolUsed > ENC_POOL_BYTES - (24u << 10)) gPlanEpoch++, gEncPoolResets++;
    if (gEncPoolEpoch != gPlanEpoch) gPlanEpoch++, gEncPoolEpoch = gPlanEpoch, gEncPoolUsed = 0;
}
static void enc_stats(void) {
    if (!gEncReady && !gEncDraws) return;
    const EncStatus now = *gEncStatus;
    smg_log("[enc] stream: %u words last frame of %u; records waiting now %u; the blocks' room emptied %u times since report\n", gEncWordsLastFrame, ENC_STREAM / 4u,
            gEncTail - gEncStatus->head, gEncPoolResets);
    gEncPoolResets = 0;
    smg_log("[enc] %s: %u kept draws in %u runs by the SPU over %u frames (%u words in %u chunks; constants %u of %u rows sent, textures %u sent %u same, "
            "streams %u sent %u same; %u of the draws skinned); the PPU sent %u for want of room and %u without a block, uploaded %u vertex programs; %u outside the scissor; "
            "%u signals; frame-end waits %u, %.3f ms in all; blocks %u KB\n",
            gEncOn ? "on" : "off", gEncDraws, gEncRuns, gEncFrames, now.words - gEncSeen.words, now.chunks - gEncSeen.chunks, now.constSent - gEncSeen.constSent,
            now.constRows - gEncSeen.constRows, now.texSent - gEncSeen.texSent, now.texSkipped - gEncSeen.texSkipped, now.attribSent - gEncSeen.attribSent,
            now.attribSkipped - gEncSeen.attribSkipped, gEncSkinned, gEncNoRoom, gEncNoStat, gEncVpUploads, gEncEmpty, gEncSignals, gEncWaits, (double)gEncWaitNs / 1e6,
            gEncPoolUsed >> 10);
    if (now.error) smg_log("[enc] the SPU's stream ran out of room: draws were left out\n");
    if (gFragOwn) smg_log("[enc] command buffer: %u fragments walked by our callback, %u waits for the RSX, %.2f ms in all\n", gFragSwitches, gFragWaits, (double)gFragWaitNs / 1e6);
    gFragSwitches = gFragWaits = 0, gFragWaitNs = 0;
    gEncSeen.words = now.words, gEncSeen.chunks = now.chunks, gEncSeen.constSent = now.constSent, gEncSeen.constRows = now.constRows;
    gEncSeen.texSent = now.texSent, gEncSeen.texSkipped = now.texSkipped, gEncSeen.attribSent = now.attribSent, gEncSeen.attribSkipped = now.attribSkipped;
    gEncDraws = gEncRuns = gEncSignals = gEncNoRoom = gEncNoStat = gEncVpUploads = gEncEmpty = gEncWaits = gEncFrames = gEncSkinned = 0;
    gEncWaitNs = 0;
}

static uint32_t gSiteKindDraws[8], gSiteKindVerts[8]; /* site meshes by the way they were sent (the [site-kinds] line) */
static void rsx_draw_inner(const RDraw* d);
/* particle_rsx.vcg's draws ([part-rsx] line); refusals: the core expanded those as before */
int gPartFreq = 1; /* debug: opt partfreq (see the particle draw) */
static uint32_t gPartRsxDraws, gPartRsxCount, gPartRsxVerts, gPartRsxRefusals;
static uint64_t gPartRsxNs;
static void rsx_draw(const RDraw* d) {
    if (gFrames & 7u) { rsx_draw_inner(d); return; }
    const uint64_t t = smg_now_ns();
    gDrawKind = 7;
    rsx_draw_inner(d);
    gKindNsRsx[gDrawKind] += smg_now_ns() - t, gKindDrawsRsx[gDrawKind]++, gKindVertsRsx[gDrawKind] += d->gpu ? d->gpu->vertex_count : d->vertex_count;
}
int gMarkFunc; /* debug (opt markfunc N): the stencil marks' depth compare (depth GEQUAL, no write, stencil add, no colour) set to N */
static void rsx_draw_inner(const RDraw* d) {
    if (gMarkFunc && d->depth_test && (d->depth_func & 7u) == 6 && !d->depth_write && d->stencil_test == 1 && d->stencil_op == 1 && !d->blend.color_write) {
        static RDraw sMark;
        sMark = *d, sMark.depth_func = (uint8_t)gMarkFunc, d = &sMark;
    }
    /* debug: in the frame gpudraws dumps, each draw's depth range, scissor, cull and vertex count (the silhouette mark
       passing no pixel in Sweet Sweet's wall slide, 2026-12-29) */
    if (gGpuProfileActive && gGpuProfileFrame == gFrames)
        smg_log("[drawdepth] mesh %08x st %u%u depth %u%u%u range %.4f %.4f cull %u scissor %d %d %d %d verts %u target %d; gpu %d memo %d skinned %d "
                "pose %u dynamic %d rows %u\n", d->mesh_key,
                d->stencil_op, d->stencil_test, d->depth_test, d->depth_func, d->depth_write, d->depth_near, d->depth_far, d->cull,
                d->scissor[0], d->scissor[1], d->scissor[2], d->scissor[3], d->vertex_count, gTargetDepthPitch != 0, d->gpu != NULL,
                d->memo != NULL, d->memo ? ((const RsxPlan*)d->memo)->skinned : -1, d->gpu ? d->gpu->pose_matrices : 0,
                d->gpu ? d->gpu->dynamic : -1, d->gpu ? d->gpu->row_count : 0);
    RENDER_AT("rsx: draw begins (vertices, maps)", d->vertex_count, d->map_count);
    if (gTexInfoPixel && (d->pixel_program == gTexInfoPixel || d->source_pixel == gTexInfoPixel) && gTexInfoLeft > 0) { /* lab: texinfo <program> (either id, as gpudraws prints) */
        gTexInfoLeft--;
        for (uint32_t u = 0; u < d->map_count; u++) {
            const RMap* mp = &d->maps[u];
            const RTexture* tx = mp->texture;
            const GpuTexture* g = tx && tx->backend ? (const GpuTexture*)tx->backend : NULL;
            smg_log("[texinfo] p%016llx map %u: %ux%u source format %u, rsx format 0x%x remap 0x%x levels %u, linear %u min %u (valid %u) mip %u lod %.2f..%.2f bias %.2f wrap %u/%u screen copy %u channels %u\n",
                    (unsigned long long)d->pixel_program, u, tx ? tx->width : 0, tx ? tx->height : 0, tx ? tx->source_format : 0,
                    g ? g->image.format : 0, g ? g->image.remap : 0, g ? g->image.mipmap : 0, mp->linear, mp->min_linear, mp->filter_valid,
                    mp->mip_filter, mp->min_lod, mp->max_lod, mp->lod_bias, mp->wrap_s, mp->wrap_t, tx ? tx->screen_copy : 0, tx ? tx->channels : 0);
            if (g && g->pixels && !tx->screen_copy && tx->width >= 8 && tx->height >= 8) { /* an 8x8 grid of the uploaded words */
                smg_log("[texinfo]   map %u pitch %u format 0x%x (words as stored; swizzled unless linear)\n", u, g->image.pitch, g->image.format);
                for (uint32_t gy = 0; gy < 8; gy++) {
                    char line[8 * 10 + 1]; int at = 0;
                    for (uint32_t gx = 0; gx < 8; gx++) {
                        const uint32_t y = gy * tx->height / 8 + tx->height / 16, x = gx * tx->width / 8 + tx->width / 16;
                        const uint32_t word = g->image.pitch ? *(const uint32_t*)((const uint8_t*)g->pixels + y * g->image.pitch + 4u * x)
                                                             : g->pixels[y * tx->width + x];
                        at += snprintf(line + at, sizeof(line) - (size_t)at, " %08x", word);
                    }
                    smg_log("[texinfo]   map %u row %u:%s\n", u, gy, line);
                }
            }
        }
        for (uint32_t r = 0; r < d->pixel_row_count && d->pixel_rows; r++)
            smg_log("[texinfo]  m[%u] %g %g %g %g\n", r, d->pixel_rows[r][0], d->pixel_rows[r][1], d->pixel_rows[r][2], d->pixel_rows[r][3]);
        if (d->gpu && d->gpu->rows) /* the vertex program's m[k] is rc[6 + k] (tools/hlsl_to_cg_vertex.py) */
            for (uint32_t r = 6; r < 18 && r < d->gpu->row_count; r++)
                smg_log("[texinfo]  vertex m[%u] %g %g %g %g\n", r - 6, d->gpu->rows[r][0], d->gpu->rows[r][1], d->gpu->rows[r][2], d->gpu->rows[r][3]);
        else smg_log("[texinfo]  vertex rows: gpu %d rows %d\n", d->gpu != NULL, d->gpu && d->gpu->rows);
    }
    int partSlots = 0; /* 1: a particle draw (particle_rsx.vcg), its slots already counted */
    gCurPixel = d->pixel_program;
    /* The frame's stencil known to be zero everywhere (since its clear, no draw wrote it): a draw that only zeroes
       stencil changes nothing, and one that draws only where stencil is set draws nothing. The Bowser arenas and Matter
       Splatter zero the stencil with a screen quad right after the frame's clear, 0.43 ms at 1080p (2026-12-19).
       opt stencilskipoff 1: all drawn. */
    if (!gTargetDepthPitch && !gInOverlay && d->stencil_test) {
        const int onlyZeroes = d->stencil_test == 1 && d->stencil_op == 3 && !d->blend.color_write && !d->blend.alpha_write && !(d->depth_test && d->depth_write);
        if (gStencilZero && !gStencilSkipOff && (onlyZeroes || d->stencil_test == 3)) { gStencilSkipped++; return; }
        if (d->stencil_op != 0 && !onlyZeroes) gStencilZero = 0;
    }
    if (!gInOverlay && debug_find_hidden(gFindIndex++, d->pixel_program, d->source_vertex, d->vertex_count)) return;
    if (gBloomFillNext && !gInOverlay) {
        gBloomFillNext = 0;
        if (gBloomHeld && !gDrawingTarget && d->vertex_count == 6 && d->map_count == 0 && d->depth_test == 0 && d->blend.op == NEBULA_BLEND_ADD &&
            d->blend.src == NEBULA_FACTOR_SRC_ALPHA && d->blend.dst == NEBULA_FACTOR_INV_SRC_ALPHA) {
            flush_cpu_batch();
            rsxSetColorMask(ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
            {
                int cx0 = 0, cy0 = 0, cx1 = (int)W, cy1 = (int)H;
                const int cur = gBloomBoxOff ? 2 : gGlowState;
                if (gBloomClearBox && cur != 2 && sGlowDirtyState != 2) {
                    /* the union of what last frame's models left and where this frame's go */
                    int u[4] = {1 << 30, 1 << 30, -(1 << 30), -(1 << 30)}, any = 0;
                    if (sGlowDirtyState == 1) memcpy(u, sGlowDirty, sizeof(u)), any = 1;
                    if (cur == 1) {
                        const int g[4] = {(int)floorf(gGlowBox[0]), (int)floorf(gGlowBox[1]), (int)ceilf(gGlowBox[2]), (int)ceilf(gGlowBox[3])};
                        if (!any) memcpy(u, g, sizeof(u)), any = 1;
                        else { if (g[0] < u[0]) u[0] = g[0]; if (g[1] < u[1]) u[1] = g[1]; if (g[2] > u[2]) u[2] = g[2]; if (g[3] > u[3]) u[3] = g[3]; }
                    }
                    if (!any) cx1 = cx0, cy1 = cy0;
                    else {
                        cx0 = u[0] < 0 ? 0 : u[0], cy0 = u[1] < 0 ? 0 : u[1];
                        cx1 = u[2] > (int)W ? (int)W : u[2], cy1 = u[3] > (int)H ? (int)H : u[3];
                    }
                }
                if (cur == 1) {
                    sGlowDirty[0] = (int)floorf(gGlowBox[0]), sGlowDirty[1] = (int)floorf(gGlowBox[1]);
                    sGlowDirty[2] = (int)ceilf(gGlowBox[2]), sGlowDirty[3] = (int)ceilf(gGlowBox[3]);
                }
                sGlowDirtyState = cur;
                if (cx1 > cx0 && cy1 > cy0) {
                    rsxSetScissor(ctx, (u16)cx0, (u16)cy0, (u16)(cx1 - cx0), (u16)(cy1 - cy0)), gScissorValid = 0;
                    rsxSetClearColor(ctx, 0);
                    rsxClearSurface(ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
                }
                rsxSetScissor(ctx, 0, 0, (u16)W, (u16)H), gScissorValid = 0;
            }
            invalidate_draw_cache();
            gBloomFillsCleared++;
            return;
        }
    }
    if (gRefractMode == 3 && d->pixel_program == 0x3cfbd10ca5507e11ull) return; /* debug: the waterfall's streak layer hidden */
    if (!gTestDraw && gDrawsThisFrame++ >= SMG_DRAW_LIMIT && SMG_DRAW_LIMIT) return;
    if (d->vertex_count == 0 || gVertCursor + d->vertex_count > MAX_VERTICES) return;
    if (d->indices && gIndexCursor + d->index_count > MAX_INDICES) return;
    if (d->gpu && d->gpu->frame_indices && gIndexCursor + d->gpu->frame_index_count > MAX_INDICES) return;
    const uint64_t sampleStart=((++gDrawSampleSerial&31u)==0)?smg_now_ns():0;
    if (gRB.on && append_raw_batch(d)) {
        gDrawKind = 3;
        if(sampleStart){gDrawSampleNs+=smg_now_ns()-sampleStart;gDrawSampleCount++;}
        RENDER_AT("rsx: raw ring draw joined the batch (draws, records)", gRB.draws, gRB.records);
        return;
    }
    if(!gGpuProfileActive && !d->particles && append_cpu_batch(d)) {
        gDrawKind = 6;
        if (gDbg.dump_draws == 1) smg_log("[rsx-draw] p%016llx merged into the previous draw's batch (%u vertices)\n", (unsigned long long)d->pixel_program, d->vertex_count);
        if(sampleStart){gDrawSampleNs+=smg_now_ns()-sampleStart;gDrawSampleCount++;}
        RENDER_AT("rsx: effect triangles batched (vertices, draws)",gCpuBatchVertices,gCpuBatchMerged);return;
    }
    flush_cpu_batch();
    RENDER_AT("rsx: draw, batch flushed (vertices, kept)", d->vertex_count, d->memo != NULL);
    uint64_t mark_ = sampleStart;
    if (d->memo && d->gpu && !gPlanOff && gDebugMode == 0 && gDbg.dump_draws == 0 && !gVpTest) {
        const RsxPlan* plan = (const RsxPlan*)d->memo;
        RENDER_AT("rsx: draw, its kept plan (skinned, vertices)", plan->skinned, d->vertex_count);
        if (plan->epoch == gPlanEpoch && plan->mc && plan->mc->key == plan->mcKey) {
            if (plan->skinned) {
                /* A skinned mesh: its vertices are placed by the skinning SPU into this frame's ring (queued here, as the
                   PPU path queues it), its commands written by the encoder's SPU. Anything in the way: the PPU path. */
                const uint32_t vc = d->gpu->vertex_count, rowBytes = d->gpu->pose_matrices * 96u;
                const float* inputs = NULL;
                if (!render_rsx_enc_active() || !enc_room(plan->stat) || !d->gpu->sources || gSkinOff || !skin_async_ready() || gSkinLabels >= SKIN_LABELS ||
                    !d->gpu->pose_matrices || d->gpu->pose_matrices > JOB_MATRICES || gVertCursor + vc > MAX_VERTICES || gSkinRowsUsed + rowBytes > SKIN_ROWS_BYTES ||
                    !(inputs = mesh_inputs(plan->mc, d->gpu)))
                    goto plan_missed;
                float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
                float* rows = (float*)(gSkinRows[gFrames & 1] + gSkinRowsUsed);
                uint32_t outOffset = 0;
                if (rsxAddressToOffset(out, &outOffset)) goto plan_missed;
                memcpy(rows, d->gpu->pose_rows, rowBytes);
                const uint8_t index = skin_label((gFrames & 1u) * SKIN_LABELS + gSkinLabels);
                if (!++gSkinTicket) ++gSkinTicket;
                if (!skin_async_submit(inputs, out, rows, vc, d->gpu->pose_matrices, (volatile uint32_t*)gcmGetLabelAddress(index), gSkinTicket)) goto plan_missed;
                gSkinRowsUsed += (rowBytes + 127u) & ~127u;
                gSkinLabels++;
                gSkinDraws++, gSkinVertices += vc;
                gEncSkinBase = outOffset, gEncSkinLabel = index, gEncSkinValue = gSkinTicket;
                if (!enc_draw(d, plan)) {
                    /* not taken after all (its program could not be bound): the RSX is told to wait here, and the PPU
                       sends the draw from the vertices just queued */
                    gSkinLabels--, gSkinRowsUsed -= (rowBytes + 127u) & ~127u, gSkinDraws--, gSkinVertices -= vc;
                    goto plan_missed;
                }
                gVertCursor += vc;
                gHybridDraws++, gHybridVertices += vc;
                gGpuVertices += vc;
                gPlanDraws++;
                if (!gPlanLast) gPlanRuns++, gPlanLast = 1;
                gDrawKind = 2;
                if (sampleStart) { gDrawSampleNs += smg_now_ns() - sampleStart; gDrawSampleCount++; }
                return;
            }
            if (render_rsx_enc_active() && enc_draw(d, plan)) {
                gGpuVertices += d->gpu->vertex_count;
                gPlanDraws++;
                if (!gPlanLast) gPlanRuns++, gPlanLast = 1;
                gDrawKind = 0;
                if (sampleStart) { gDrawSampleNs += smg_now_ns() - sampleStart; gDrawSampleCount++; }
                return;
            }
            if (plan->skinned) goto plan_missed; /* (not reached: a skinned plan returns or leaves above) */
            enc_close();
            if (!d->gpu->rows && d->gpu->sources) ((RGpuMesh*)d->gpu)->rows = render_memo_stage();
            /* A kept draw: its programs and its mesh's copy as found before; this frame's state, rows and textures. */
            if (plan->blob) { if (!load_program_blob(plan->blob, plan->blobSize, d)) goto plan_missed; }
            else bind_fragment(gFp, gFpOffset);
            apply_draw_state(d);
            const rsxVertexProgram* vp = plan->vp;
            const GpuMeshCopy* mc = plan->mc;
            if (gVpLoaded != vp) {
                vp_bind(vp, (const uint8_t*)vp + vp->ucode_off);
                gVpLoaded = vp;
            }
            upload_vertex_constants(vp, bubble_rows(d));
            {
                const uint32_t stride = mc->stride, o = mc->vertex_offset;
                static const uint8_t attributes[8]={GCM_VERTEX_ATTRIB_POS,GCM_VERTEX_ATTRIB_WEIGHT,GCM_VERTEX_ATTRIB_NORMAL,
                    GCM_VERTEX_ATTRIB_COLOR0,GCM_VERTEX_ATTRIB_COLOR1,GCM_VERTEX_ATTRIB_TEX0,GCM_VERTEX_ATTRIB_TEX1,GCM_VERTEX_ATTRIB_TEX2};
                static const uint8_t sizes[8]={3,1,3,4,4,2,2,2};
                for (unsigned k = 0; k < 8; k++) {
                    const uint32_t active = (vp->input_mask & (1u << attributes[k])) != 0;
                    bind_vertex_attrib(ctx, attributes[k], 0, active ? o + mc->attrib_offset[k] * 4 : 0, active ? stride : 0, active ? sizes[k] : 0,
                                       GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                }
            }
            const uint32_t units = d->map_count ? d->map_count : 1;
            for (uint32_t u = 0; u < units; u++) {
                const RMap* map = &d->maps[u];
                const GpuTexture* t = u < d->map_count && map->texture && map->texture->backend ? (const GpuTexture*)map->texture->backend : &gWhite;
                bind_cached_texture(u, map, t, d->depth_test);
            }
            int x0 = d->scissor[0] < 0 ? 0 : d->scissor[0], y0 = d->scissor[1] < 0 ? 0 : d->scissor[1];
            int x1 = d->scissor[2] > (int)W ? (int)W : d->scissor[2], y1 = d->scissor[3] > (int)H ? (int)H : d->scissor[3];
            if (x1 <= x0 || y1 <= y0) return;
            const int scissor[4] = {x0, y0, x1 - x0, y1 - y0};
            if (!gScissorValid || memcmp(scissor, gLastScissor, sizeof(scissor)) != 0) {
                rsxSetScissor(ctx, (u16)scissor[0], (u16)scissor[1], (u16)scissor[2], (u16)scissor[3]);
                memcpy(gLastScissor, scissor, sizeof(scissor));
                gScissorValid = 1;
            }
            int slot = -1;
            if (gGpuProfileActive && gpu_profile_take()) {
                slot = (int)gGpuProfileCount++;
                gGpuProfile[slot].vertex = d->source_vertex, gGpuProfile[slot].pixel = d->source_pixel ? d->source_pixel : d->pixel_program;
                gGpuProfile[slot].mesh = d->mesh_key, gGpuProfile[slot].vertices = d->vertex_count;
                gGpuProfile[slot].blend = d->blend.op, gGpuProfile[slot].maps = (uint8_t)d->map_count;
                gGpuProfile[slot].depth = (uint8_t)(d->depth_test | d->depth_write << 1 | (d->depth_func & 7) << 4);
                gGpuProfile[slot].target = (uint8_t)(gDrawingTarget ? 1 : 0), gGpuProfile[slot].w = (uint16_t)W, gGpuProfile[slot].h = (uint16_t)H;
                gGpuProfile[slot].stencil = (uint8_t)(d->stencil_test | d->stencil_op << 4), gGpuProfile[slot].writes = (uint8_t)(d->blend.color_write | d->blend.alpha_write << 1 | d->blend.src << 2 | (d->blend.dst & 3) << 6), gGpuProfile[slot].colour = 0, gGpuProfile[slot].part = 0;
                gpu_stamp(GPU_REPORT_BASE + slot * 2);
            }
            rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, mc->index_offset, d->gpu->index_count, mc->index_type, GCM_LOCATION_RSX);
            if (slot >= 0) gGpuProfile[slot].ins = gpu_profile_ins(), gpu_profile_tex(slot), gpu_stamp(GPU_REPORT_BASE + slot * 2 + 1);
            gGpuVertices += d->gpu->vertex_count;
            gPlanDraws++;
            if (!gPlanLast) gPlanRuns++, gPlanLast = 1;
            gDrawKind = 0;
            if (sampleStart) { gDrawSampleNs += smg_now_ns() - sampleStart; gDrawSampleCount++; }
            return;
        }
    }
plan_missed:;
    RENDER_AT("rsx: draw, no kept plan (vertices, maps)", d->vertex_count, d->map_count);
    gPlanLast = 0, gPlanOthers++;
    enc_close();
    if (d->gpu && !d->gpu->rows && d->gpu->sources) ((RGpuMesh*)d->gpu)->rows = render_memo_stage();

    /* The pixel program and where its varyings go; without one, the colour times map 0. */
    static const uint8_t kBasic[24] = {1, 8, 3, 0, 0xFF};
    const uint64_t progStart = smg_now_ns();
    const ProgramEntry* prog = d->pixel_program && (gDebugMode == 0 || gDebugMode == 3) ? find_program(d->pixel_program) : NULL;
#if defined(SMG_GPU_TEST_VP)
    if (d->gpu) prog = NULL; /* debugging: the basic program shows the test's colour */
#endif
    if (d->pixel_program && !prog) render_program_note(3, d->pixel_program);
    const uint8_t* layout = prog ? prog->layout : kBasic;
    if (prog && !load_program(prog, d)) render_program_note(4, d->pixel_program), prog = NULL, layout = kBasic;
    else if (prog) render_program_note(5, d->pixel_program);
    { const uint64_t pd = smg_now_ns() - progStart; if (pd > 50000u) gSpikeProgNs += pd, gSpikeProgCount++; }
    /* Written shaders the backend has: text (font_text.hlsl), particles (particle.hlsl). */
    int written = 0;
    if (!prog && d->site_pixel == NEBULA_SHADER_FONT_TEXT && d->pixel_row_count >= 3 && gDebugMode == 0)
        written = load_program_blob((const rsxFragmentProgram*)smg_font_fpo, sizeof(smg_font_fpo), d);
    static const uint8_t kParticle[24] = {1, 8, 2, 9, 3, 0, 4, 1, 0, 2, 0xFF}; /* prm, env, uv0, uv1, clip position */
    if (!prog && d->site_pixel == NEBULA_SHADER_PARTICLE && d->pixel_row_count >= 23 && gDebugMode == 0) {
        const int variant = particle_fast_variant(d->pixel_rows, d->pixel_row_count);
        int pcase = -1;
        if(variant>=0) {
            written=load_program_blob((const rsxFragmentProgram*)smg_particle_fast[variant],smg_particle_fast_size[variant],d);
            gParticleFast++;
        } else if (!gPartCaseOff && (pcase = particle_case_variant(d->pixel_rows, d->pixel_row_count)) >= 0) {
            float band[4];
            if (gPartBand && pcase % 3 == 2 && smg_particle_band[pcase] && part_band(d, band))
                written = load_program_blob((const rsxFragmentProgram*)smg_particle_band[pcase], smg_particle_band_size[pcase], d), gPartBandDraws++;
            else if (gPartSlim && smg_particle_slim[pcase])
                written = load_program_blob((const rsxFragmentProgram*)smg_particle_slim[pcase], smg_particle_slim_size[pcase], d), gParticleSlim++;
            else if (gPartFix && smg_particle_fixed[pcase])
                written = load_program_blob((const rsxFragmentProgram*)smg_particle_fixed[pcase], smg_particle_fixed_size[pcase], d);
            else
                written = load_program_blob((const rsxFragmentProgram*)smg_particle_case[pcase], smg_particle_case_size[pcase], d);
            gParticleCase++;
        } else {
            written = load_program_blob((const rsxFragmentProgram*)smg_particle_fpo, sizeof(smg_particle_fpo), d);
            gParticleFull++;
            particle_census(d);
        }
        if (written) layout = kParticle;
        { /* the gpudraws line's "part": the program (1 fast variant, 2 case, 3 general) and index, the alpha test's compares, logic, flags, colour mode */
            const float (*m)[4] = d->pixel_rows;
            gPartProfile = (uint32_t)(variant >= 0 ? 1 : pcase >= 0 ? 2 : 3) << 28 | (uint32_t)((variant >= 0 ? variant : pcase >= 0 ? pcase : 0) & 0xfff) << 16 |
                           ((uint32_t)m[22][0] & 7u) << 12 | ((uint32_t)m[22][1] & 7u) << 8 | ((uint32_t)m[22][2] & 3u) << 6 | ((uint32_t)m[21][2] & 15u) << 2 | ((uint32_t)m[21][1] & 1u) << 1;
            gPartRefs = (uint16_t)((uint32_t)(m[20][0] * 255.0f + 0.5f) << 8 | ((uint32_t)(m[20][1] * 255.0f + 0.5f) & 255u));
        }
    }
    if (d->vertex_count == 6 && !d->gpu && !gInOverlay && d->map_count == 0 && !gTestDraw) flat_census(d);
    /* The renderer's own passes (the bloom below): their program, constants from the draw's pixel rows. */
    if (!prog && !written && gHostFp && load_program_blob(gHostFp, gHostFpSize, d)) {
        static const uint8_t kHostLayout[24] = {1, 8, 3, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        layout = kHostLayout, written = 1;
    }
    /* The full-screen effect materials: the program of the case their constants name (fx_variant). */
    static const uint8_t kFxLayout[24] = {1, 8, 3, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!prog && !written && !gWrittenOff && !gFxOff && gDebugMode == 0 &&
        (d->site_pixel == NEBULA_SHADER_IMAGE_EFFECT || d->site_pixel == NEBULA_SHADER_GAUSSIAN_BLUR || d->site_pixel == NEBULA_SHADER_FRAME_DEPTH)) {
        static RDraw fxDraw;
        const FxFp* fx = fx_variant(d, &fxDraw);
        if (fx && load_program_blob((const rsxFragmentProgram*)fx->blob, fx->size, &fxDraw)) layout = kFxLayout, written = 1, gWrittenDraws++, gFxDraws++;
    }
    /* Nebula's written materials (shaders/written, tools/written_materials.py): their pixel stage, the varyings
       their vertex stage left (render_core.c): colour, second colour, coordinates 0-3. */
    static uint8_t kWrittenLayout[24];
    extern int gWrittenFast;
    if (!prog && !written && !gWrittenOff && d->site_pixel != 0xFF && gDebugMode == 0) {
        for (unsigned k = 0; k < sizeof(kWrittenFp) / sizeof(kWrittenFp[0]); k++) {
            const WrittenFp* w = &kWrittenFp[k];
            /* the hand-tuned variants (shader | 0x80) come first in the table: taken under opt writtenfast */
            if (w->shader != d->site_pixel && !(gWrittenFast && w->shader == (d->site_pixel | 0x80))) continue;
            /* ocean_ring_fast assumes the WPOS screen place and the step texture on (its own file says so) */
            /* ocean_ring_fast: off unless opt ringfast 1 (lab214's Sea Slide frame lost the surface's light lines and shading) */
            if (w->shader == (NEBULA_SHADER_WATER_CAMERA | 0x80) && !gWcamFast) continue;
            /* ocean_ring_fast3: the step texture off (m[2].y 0, or no row 2); the others need it on */
            if (w->shader == (15 | 0x80)) {
                const int stepOn = d->pixel_row_count >= 3 && d->pixel_rows[2][1] != 0.0f;
                if (!gRingFast || gWaterWposOff || d->pixel_row_count < 2) continue;
                if (w->blob == smg_written_ocean_ring_fast3) {
                    if (stepOn || !gRingNoStep) continue;
                } else if (!stepOn || (w->blob == smg_written_ocean_ring_fast2 && !gRingK)) {
                    continue;
                }
            }
            if (load_program_blob((const rsxFragmentProgram*)w->blob, w->size, d)) {
                uint32_t n = 0;
                kWrittenLayout[n++] = 1, kWrittenLayout[n++] = 8;
                if (w->color1) kWrittenLayout[n++] = 2, kWrittenLayout[n++] = 9;
                for (uint32_t c = 0; c < w->coords && c < 4; c++) kWrittenLayout[n++] = (uint8_t)(3 + c), kWrittenLayout[n++] = (uint8_t)c;
                while (n < 24) kWrittenLayout[n++] = 0xFF;
                layout = kWrittenLayout, written = 1, gWrittenDraws++;
            }
            break;
        }
    }
    if (!prog && !written) bind_fragment(gFp,gFpOffset);
    RENDER_AT("rsx: draw, program bound (written, vertices)", written, d->vertex_count);
    if (gDbg.dump_draws == 1)
        smg_log("[rsx-draw] p%016llx v%016llx: %s, %s, blend %u/%u/%u cw %u aw %u depth %u/%u/%u, %u maps, %u vertices%s\n",
                (unsigned long long)d->pixel_program, (unsigned long long)d->source_vertex,
                prog ? "game program" : written ? "written program" : d->pixel_program ? "BASIC FALLBACK" : "basic", d->gpu ? "RSX vertices" : "CPU vertices",
                d->blend.op, d->blend.src, d->blend.dst, d->blend.color_write, d->blend.alpha_write, d->depth_test, d->depth_func,
                d->depth_write, d->map_count, d->vertex_count, gDebugMode ? " (debug render mode)" : "");
    DRAW_MARK(0);

    {
        static uint32_t seen;
        const uint64_t waterIds[3]={0x3cfbd10ca5507e11ull,0xc6c870633469b505ull,0x056bbfd4e15b15aeull};
        for(unsigned k=0;k<3;k++)if(d->source_pixel==waterIds[k] && !(seen&(1u<<k))) {
            seen|=1u<<k;
            smg_log("[water] shader %016llx vertex %016llx GPU %d rows %u maps %u\n",(unsigned long long)d->source_pixel,(unsigned long long)d->source_vertex,d->gpu!=NULL,d->pixel_row_count,d->map_count);
            for(uint32_t j=0;j<d->pixel_row_count;j++)smg_log("[water] m[%u] %.6g %.6g %.6g %.6g\n",j,(double)d->pixel_rows[j][0],(double)d->pixel_rows[j][1],(double)d->pixel_rows[j][2],(double)d->pixel_rows[j][3]);
            for(uint32_t j=0;j<d->map_count;j++)smg_log("[water] map%u %ux%u min/mag %u/%u mip %u LOD %.2f..%.2f bias %.2f\n",j,d->maps[j].texture?d->maps[j].texture->width:0,d->maps[j].texture?d->maps[j].texture->height:0,d->maps[j].min_linear,d->maps[j].linear,d->maps[j].mip_filter,(double)d->maps[j].min_lod,(double)d->maps[j].max_lod,(double)d->maps[j].lod_bias);
        }
    }
    if ((d->site_pixel == 15 || d->site_pixel == 17) && d->gpu && d->gpu->fetch) {
        /* Every 10 s, the first water draw of a frame: what its first vertices carry (alpha 0 is discarded), and the place. */
        static uint32_t sWaterSampleFrame;
        if (gFrames - sWaterSampleFrame >= 600) {
            sWaterSampleFrame = gFrames;
            float in[GPU_VERTEX_FLOATS];
            d->gpu->fetch(d->gpu->ctx, 0, in);
            const float(*r)[4] = d->gpu->rows;
            float e[3], c[4];
            for (int k = 0; k < 3; k++) e[k] = r[18 + k][0] * in[0] + r[18 + k][1] * in[1] + r[18 + k][2] * in[2] + r[18 + k][3];
            for (int k = 0; k < 4; k++) c[k] = r[k][0] * e[0] + r[k][1] * e[1] + r[k][2] * e[2] + r[k][3];
            smg_log("[water-sample] frame %u shader %u: %u vertices, %s, vertex 0 colour %.3f %.3f %.3f alpha %.3f, model pos %.1f %.1f %.1f, "
                    "clip %.2f %.2f %.2f w %.2f, material alpha row m[2] %.3f %.3f %.3f %.3f\n", gFrames, d->site_pixel, d->vertex_count,
                    d->gpu->raw && d->gpu->ring ? "ring" : d->gpu->ring ? "ring (placed)" : d->gpu->dynamic ? "mesh (placed)" : "mesh",
                    (double)in[8], (double)in[9], (double)in[10], (double)in[11], (double)in[0], (double)in[1], (double)in[2],
                    (double)c[0], (double)c[1], (double)c[2], (double)c[3], d->pixel_row_count > 2 ? (double)d->pixel_rows[2][0] : 0.0,
                    d->pixel_row_count > 2 ? (double)d->pixel_rows[2][1] : 0.0, d->pixel_row_count > 2 ? (double)d->pixel_rows[2][2] : 0.0,
                    d->pixel_row_count > 2 ? (double)d->pixel_rows[2][3] : 0.0);
        }
    }
    if (d->site_pixel == 17 || d->site_pixel == 15 || d->site_pixel == 2) { /* water_road / ocean_ring / ocean_bowl: once each */
        static uint32_t sWaterSeen;
        const uint32_t bit = d->site_pixel == 17 ? 1u : d->site_pixel == 15 ? 2u : 4u;
        if (!(sWaterSeen & bit)) {
            sWaterSeen |= bit;
            smg_log("[water-site] shader %u %s vertices %u, rows %u, maps %u, blend %u/%u/%u depth %u/%u/%u, raw %d ring %d\n", d->site_pixel,
                    d->gpu ? "RSX" : "CPU", d->vertex_count, d->pixel_row_count, d->map_count, d->blend.op, d->blend.src, d->blend.dst,
                    d->depth_test, d->depth_func, d->depth_write, d->gpu && d->gpu->raw != NULL, d->gpu && d->gpu->ring);
            for (uint32_t j = 0; j < d->pixel_row_count && j < 20; j++)
                smg_log("[water-site] m[%u] %.4g %.4g %.4g %.4g\n", j, (double)d->pixel_rows[j][0], (double)d->pixel_rows[j][1],
                        (double)d->pixel_rows[j][2], (double)d->pixel_rows[j][3]);
            for (uint32_t j = 0; j < d->map_count; j++) {
                const RTexture* t = d->maps[j].texture;
                smg_log("[water-site] map %u: %ux%u on the RSX %d wrap %u/%u\n", j, t ? t->width : 0, t ? t->height : 0, t && t->backend != NULL,
                        d->maps[j].wrap_s, d->maps[j].wrap_t);
            }
        }
    }
    if (d->site_pixel == 6) { /* the big bubble (big_bubble.hlsl): once, what it draws with */
        static int sBubble;
        static uint32_t sBubbleFrame;
        if (sBubble < 8 && gFrames - sBubbleFrame >= 600) { /* every 10 s while one shows (at birth it is a point) */
            sBubble++, sBubbleFrame = gFrames;
            smg_log("[bubble] %s vertices %u, rows %u, maps %u, blend %u/%u/%u cw %u aw %u, program %s\n", d->gpu ? "RSX" : "CPU",
                    d->vertex_count, d->pixel_row_count, d->map_count, d->blend.op, d->blend.src, d->blend.dst, d->blend.color_write,
                    d->blend.alpha_write, written ? "written" : prog ? "game" : "BASIC");
            for (uint32_t j = 0; j < d->pixel_row_count && j < 6; j++)
                smg_log("[bubble] m[%u] %.4g %.4g %.4g %.4g\n", j, (double)d->pixel_rows[j][0], (double)d->pixel_rows[j][1],
                        (double)d->pixel_rows[j][2], (double)d->pixel_rows[j][3]);
            for (uint32_t j = 0; j < d->map_count; j++) {
                const RTexture* t = d->maps[j].texture;
                smg_log("[bubble] map %u: %ux%u on the RSX %d wrap %u/%u\n", j, t ? t->width : 0, t ? t->height : 0, t && t->backend != NULL,
                        d->maps[j].wrap_s, d->maps[j].wrap_t);
            }
            if (d->gpu && d->gpu->rows && d->gpu->row_count >= 24)
                for (uint32_t j = 18; j < 24; j++)
                    smg_log("[bubble] rc[%u] %.4g %.4g %.4g %.4g (ring %d raw %d, bubbleview %d: %u draws)\n", j, (double)d->gpu->rows[j][0],
                            (double)d->gpu->rows[j][1], (double)d->gpu->rows[j][2], (double)d->gpu->rows[j][3], d->gpu->ring != 0,
                            d->gpu->raw != 0, gBubbleView, gBubbleViews);
            if (d->gpu && d->gpu->fetch)
                for (uint32_t k = 0; k < 3 && k < d->gpu->vertex_count; k++) {
                    float in[GPU_VERTEX_FLOATS];
                    d->gpu->fetch(d->gpu->ctx, k * (d->gpu->vertex_count / 3), in);
                    smg_log("[bubble] vertex %u pos %.3f %.3f %.3f nrm %.3f %.3f %.3f uv %.3f %.3f\n", k, (double)in[0], (double)in[1],
                            (double)in[2], (double)in[4], (double)in[5], (double)in[6], (double)in[16], (double)in[17]);
                }
        }
    }
    {
        static uint32_t seenSun;
        unsigned bit=d->source_pixel==0xd21bc1528a941fb6ull?1:d->source_pixel==0x99265d76e8ece1efull?2:0;
        if(bit && !(seenSun&bit)) {
            seenSun|=bit;
            smg_log("[sun-source] p%016llx v%016llx GPU %u maps %u pixel rows %u blend %u/%u/%u\n",
                (unsigned long long)d->source_pixel,(unsigned long long)d->source_vertex,d->gpu!=NULL,d->map_count,d->pixel_row_count,d->blend.op,d->blend.src,d->blend.dst);
            for(unsigned j=0;j<d->map_count;j++) {
                const RTexture *t=d->maps[j].texture;
                smg_log("[sun-source] unit %u texture %ux%u source %u present %u\n",j,t?t->width:0,t?t->height:0,t?t->source_format:0,t&&t->backend!=NULL);
            }
            for(unsigned j=0;j<d->pixel_row_count&&j<3;j++)smg_log("[sun-source] m%u %.6g %.6g %.6g %.6g\n",j,
                (double)d->pixel_rows[j][0],(double)d->pixel_rows[j][1],(double)d->pixel_rows[j][2],(double)d->pixel_rows[j][3]);
        }
    }
    if (gGlareDump && d->pixel_program == 0x99265d76e8ece1efull) {
        /* (opt glaredump 1: off by default since 2026-12-29: reading the maps back from RSX memory and writing two files
           in the middle of a draw was a 91 ms hitch the first time the Sun shows, Dusty Dune 4.7 s in.)
           The Sun's glare: once, the bytes the RSX samples for each of its maps go to USRDIR (smg_glare_map<u>.bin: the
           gcmTexture, then the texels as laid out in RSX memory), with the draw's program and debug state in the log. */
        static int sSaved;
        if (!sSaved) {
            sSaved = 1;
            smg_log("[glare] program %s, debug mode %d, caches %s, %u maps\n", prog ? "the game's" : "BASIC FALLBACK", gDebugMode,
                    gNoCaches ? "off" : "on", d->map_count);
            for (uint32_t u = 0; u < d->map_count && u < 2; u++) {
                const GpuTexture* t = d->maps[u].texture ? (const GpuTexture*)d->maps[u].texture->backend : NULL;
                if (!t || !t->pixels) continue;
                char path[96];
                snprintf(path, sizeof(path), "/dev_hdd0/game/SMGP00001/USRDIR/smg_glare_map%u.bin", u);
                FILE* f = fopen(path, "wb");
                if (!f) continue;
                fwrite(&t->image, sizeof(t->image), 1, f);
                static uint8_t* copy; /* a debug tool's buffer: taken when first used (256 KB of the program's memory otherwise) */
                if (!copy) copy = (uint8_t*)malloc(256 * 1024);
                if (!copy) { fclose(f); continue; }
                const uint32_t n = t->alloc_bytes < 256u * 1024u ? t->alloc_bytes : 256u * 1024u;
                for (uint32_t k = 0; k < n; k += 4) memcpy(copy + k, (const uint8_t*)t->pixels + k, 4); /* word reads of RSX memory */
                fwrite(copy, 1, n, f);
                fclose(f);
                smg_log("[glare] map %u: %ux%u format 0x%02x pitch %u mipmap %u remap 0x%08x, %u bytes saved to %s\n", u, t->image.width,
                        t->image.height, t->image.format, t->image.pitch, t->image.mipmap, t->image.remap, n, path);
            }
        }
    }
    apply_draw_state(d);
    RENDER_AT("rsx: draw, state applied (vertices, gpu)", d->vertex_count, d->gpu != NULL);

    GpuMeshCopy* mc = NULL;
    const rsxVertexProgram* planVp = NULL; /* the vertex program a kept draw's plan notes */
    int rawIndexed = 0; /* a raw ring draw: 1 in order, 2 indexed */
    int rawMain = 0; /* its records and indices in main memory (opt rawmain) */
    uint32_t rawIndexOffset = 0;
    GpuMeshCopy dynamicCopy;
    GpuMeshCopy* skinStatic = NULL; /* a skinned mesh's own copy (dynamicCopy stands for it this frame) */
    int skinQueued = 0;
    if (d->gpu) {
        /* The game's vertex program on the RSX: the mesh's copy in RSX memory, the draw's rows in rc[]. */
        const uint64_t flatId = NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1;
        const int flatSite = d->gpu->vertex_program == flatId;
        const rsxVertexProgram* wvp = flatSite ? NULL : written_vp(d->gpu->vertex_program);
        const ProgramEntry* ve = flatSite || wvp ? NULL : find_vprogram(d->gpu->vertex_program);
        if(!ve && !flatSite && !wvp)return;
#if defined(SMG_GPU_TEST_VP)
        const rsxVertexProgram* vp = (const rsxVertexProgram*)smg_gputest_vpo; /* debugging: place only, magenta */
#else
        const rsxVertexProgram* vp = flatSite ? (const rsxVertexProgram*)smg_flat_vpo : wvp ? wvp :
            gSeaVp == 1 && d->gpu->vertex_program == 0xd1c374ab212ad882ull ? (const rsxVertexProgram*)smg_sea_vp1 :
            gSeaVp == 2 && d->gpu->vertex_program == 0xd1c374ab212ad882ull ? (const rsxVertexProgram*)smg_sea_vp2 :
            gSeaVp == 3 && d->gpu->vertex_program == 0xd1c374ab212ad882ull ? (const rsxVertexProgram*)smg_sea_vp3 :
            gSeaVp == 4 && d->gpu->vertex_program == 0xd1c374ab212ad882ull ? (const rsxVertexProgram*)smg_sea_vp4 :
            gSeaVp == 5 && d->gpu->vertex_program == 0xd1c374ab212ad882ull ? (const rsxVertexProgram*)smg_sea_vp5 :
            gCrystalVp == 1 && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull ? (const rsxVertexProgram*)smg_crystal_vp1 :
            gCrystalVp == 2 && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull ? (const rsxVertexProgram*)smg_crystal_vp2 :
            gCrystalVp == 3 && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull ? (const rsxVertexProgram*)smg_crystal_vp3 :
            gCrystalVp == 4 && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull ? (const rsxVertexProgram*)smg_crystal_vp4 :
            gCrystalVp == 5 && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull ? (const rsxVertexProgram*)smg_crystal_vp5 :
            (const rsxVertexProgram*)(gVPack + ve->offset);
#endif
        if (gCrystalVp && d->gpu->vertex_program == 0x680b8ecd3bc2ba6bull) {
            static int sNoted[4];
            if (!sNoted[gCrystalVp & 3]++) smg_log("[crystal-vp] variant %d taken (plan %p)\n", gCrystalVp, (void*)d->memo);
        }
        if (wvp) gWrittenGpuDraws++, gWrittenGpuVertices += d->gpu->vertex_count;
        /* A ring draw the RSX reads as the game wrote it: its records and indices copied in bulk, attributes from its
           layout, the vertex program places it (no per-vertex PPU work). Only inputs among the eight the RSX path binds. */
        /* Only written materials whose vertex stage ignores the vertex colours (the water track's water_road: Loopdeeswoop's
           ~520 ring draws, 38k vertices a frame, 12.7 ms of PPU placement otherwise). The game's own programs (the HUD's
           layout panes among them) broke on this route on the console (2026-11-27: white, misplaced dialog boxes) and
           keep the placed route; colours stay off it (the RSX's byte order for them is unproven). */
        /* Colour-reading written materials too (Loopdeeswoop's ocean_ring: ~200 ring draws a frame during the race, 27 ms of
           PPU placement), their colours bound as the game's bytes (R, G, B, A in memory order); debug: off (placed). */
        /* Flat-colour ring draws too (the shadow volumes: some 190 draws of a dozen vertices a frame in Honeyhive, which
           the PPU shaded, packed and stored at 28 us a draw of the render thread until 2026-12-19): the flat program
           needs their positions only. */
        /* The game's own programs too (2026-12-22: CubeBubbleExLv2's water, ~42k ring vertices a frame, 13 ms of PPU
           placement): the double-matrix and byte-colour faults that kept them off (2026-11-27) are fixed; debug: rawgameoff. */
        const int rawGame = ve && !gRawGameOff && (gRawGameAll || d->gpu->site);
        if (d->gpu->raw && (wvp || flatSite || rawGame) && (flatSite || !gRawColourOff || (wvp && !written_vp_colour(d->gpu->vertex_program)) ||
            !(vp->input_mask & ((1u << GCM_VERTEX_ATTRIB_COLOR0) | (1u << GCM_VERTEX_ATTRIB_COLOR1)))) && (vp->input_mask & ~0xF1Fu) == 0) {
            if (!gConstAttr) {
                gConstAttr = (float*)rsxMemalign(128, 64);
                if (gConstAttr) {
                    const float k[8] = {0, 0, 0, 0, 1, 1, 1, 1};
                    memcpy(gConstAttr, k, sizeof(k));
                    rsxAddressToOffset(gConstAttr, &gConstAttrOffset);
                }
            }
            const uint32_t bytes = d->gpu->raw_count * d->gpu->raw_stride;
            const uint32_t slots = (bytes + VERTEX_FLOATS * 4 - 1) / (VERTEX_FLOATS * 4);
            const uint32_t indexed = d->gpu->raw_indices != NULL, count = d->gpu->vertex_count;
            const uint32_t icur = (gIndexCursor + 3u) & ~3u;
            if (gRenderSample == 2) raw_merge_count(d, vp);
            if (gRawPrefetch) {
                touch_range(d->gpu->raw, bytes + (uint32_t)gRawPrefetch * 1024u);
                if (indexed) touch_range(d->gpu->raw_indices, count * 4u);
            }
            if (gConstAttr && start_raw_batch(d, vp)) {
                if (gVpLoaded != vp) {
                    vp_bind(vp, (const uint8_t*)vp + vp->ucode_off);
                    gVpLoaded = vp;
                }
                upload_vertex_constants(vp, bubble_rows(d));
                gRawDraws++, gRawVertices += d->gpu->raw_count;
                rawIndexed = 3;
                goto raw_bound;
            }
            uint32_t mainIo = 0;
            uint8_t* mainAt = gRawMain && gConstAttr ? raw_main_take(bytes + (indexed ? count * 4u + 16u : 0u), &mainIo) : NULL;
            if (mainAt) {
                RENDER_AT("rsx: raw ring draw, copying its records to main memory (bytes, vertices)", bytes, d->gpu->raw_count);
                memcpy(mainAt, d->gpu->raw, bytes);
                uint32_t vo = mainIo, io = 0;
                if (indexed) {
                    const uint32_t ia = (bytes + 15u) & ~15u;
                    memcpy(mainAt + ia, d->gpu->raw_indices, (size_t)count * 4);
                    io = mainIo + ia;
                }
                rawMain = 1, gRawMainDraws++;
                RENDER_AT("rsx: raw ring draw, records copied (indices, vertices)", count, d->gpu->raw_count);
                if (gVpLoaded != vp) {
                    vp_bind(vp, (const uint8_t*)vp + vp->ucode_off);
                    gVpLoaded = vp;
                }
                upload_vertex_constants(vp, bubble_rows(d));
                raw_bind_inputs(d, vp, vo, GCM_LOCATION_CELL);
                gRawDraws++, gRawVertices += d->gpu->raw_count;
                rawIndexed = indexed ? 2 : 1, rawIndexOffset = io;
                goto raw_bound;
            }
            if (gConstAttr && slots <= MAX_VERTICES - gVertCursor && (!indexed || icur + count + 4 <= MAX_INDICES)) {
                float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
                RENDER_AT("rsx: raw ring draw, copying its records (bytes, vertices)", bytes, d->gpu->raw_count);
                rsx_store_any(out, d->gpu->raw, bytes);
                RENDER_AT("rsx: raw ring draw, records copied (indices, vertices)", count, d->gpu->raw_count);
                uint32_t vo = 0, io = 0;
                rsxAddressToOffset(out, &vo);
                if (indexed) {
                    uint32_t* idx = gIndices[gFrames & 1] + icur;
                    rsx_store_any(idx, d->gpu->raw_indices, (size_t)count * 4);
                    rsxAddressToOffset(idx, &io);
                    gIndexCursor = icur + ((count + 3u) & ~3u);
                }
                /* The record is counted in the vertex ring now; the draw below adds vertex_count more. */
                gVertCursor += slots;
                if (gVpLoaded != vp) {
                    vp_bind(vp, (const uint8_t*)vp + vp->ucode_off);
                    gVpLoaded = vp;
                }
                RENDER_AT("rsx: raw ring draw, vertex constants (rows, vertices)", d->gpu->row_count, d->gpu->raw_count);
                upload_vertex_constants(vp, bubble_rows(d));
                RENDER_AT("rsx: raw ring draw, attributes (inputs, vertices)", d->gpu->raw_input_count, d->gpu->raw_count);
                raw_bind_inputs(d, vp, vo, GCM_LOCATION_RSX);
                gRawDraws++, gRawVertices += d->gpu->raw_count;
                rawIndexed = indexed ? 2 : 1, rawIndexOffset = io;
                goto raw_bound;
            }
        }
        if (vp->input_mask & (1u << GCM_VERTEX_ATTRIB_TEX3)) { gTex3Left++; return; } /* its fourth coordinates are only on the route above */
        RENDER_AT("rsx: draw, mesh lookup (vertices, dynamic)", d->gpu->vertex_count, d->gpu->dynamic);
        { const uint64_t m0 = smg_now_ns();
          mc = (ve || flatSite || wvp) ? mesh_copy(d->gpu,vp) : NULL;
          const uint64_t md = smg_now_ns() - m0;
          if (md > 100000u) gSpikeMeshNs += md, gSpikeMeshCount++; } /* a lookup over 0.1 ms made the copy */
        if (!mc) return;
        DRAW_MARK(1);
        if (d->gpu->dynamic) {
            /* Animated inputs are rebuilt into this frame's fenced ring, never
               into a cached buffer which the previous frame may still read. */
            const uint64_t t = smg_now_ns();
            float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
            RENDER_AT("rsx: animated mesh (vertices, matrices)", d->gpu->vertex_count, d->gpu->pose_matrices);
            const float* prepared = d->gpu->ring ? NULL : prepared_mesh(d->gpu);
            int queued = 0;
            if (!prepared && !d->gpu->ring && !gSkinOff && skin_async_ready() && gSkinLabels < SKIN_LABELS && d->gpu->pose_matrices &&
                d->gpu->pose_matrices <= JOB_MATRICES) {
                const float* inputs = mesh_inputs(mc, d->gpu);
                const uint32_t rowBytes = d->gpu->pose_matrices * 96u;
                if (inputs && gSkinRowsUsed + rowBytes <= SKIN_ROWS_BYTES) {
                    float* rows = (float*)(gSkinRows[gFrames & 1] + gSkinRowsUsed);
                    memcpy(rows, d->gpu->pose_rows, rowBytes);
                    const uint8_t index = skin_label((gFrames & 1u) * SKIN_LABELS + gSkinLabels);
                    if (!++gSkinTicket) ++gSkinTicket;
                    if (skin_async_submit(inputs, out, rows, d->gpu->vertex_count, d->gpu->pose_matrices,
                                          (volatile uint32_t*)gcmGetLabelAddress(index), gSkinTicket)) {
                        gSkinRowsUsed += (rowBytes + 127u) & ~127u;
                        gSkinLabels++;
                        rsxSetWaitLabel(ctx, index, gSkinTicket); /* the RSX draws it once the SPU has written it */
                        gSkinDraws++, gSkinVertices += d->gpu->vertex_count;
                        queued = 1, skinQueued = 1;
                    }
                }
            }
            if (!queued) {
            RENDER_AT("rsx: animated mesh placed here, not by the SPU skinning (vertices, prepared)", d->gpu->vertex_count, prepared != NULL);
            if (prepared) rsx_store(out, prepared, (size_t)d->gpu->vertex_count * 88);
            const float* inputs = prepared || d->gpu->ring ? NULL : mesh_inputs(mc, d->gpu);
            uint32_t prefix = prepared ? d->gpu->vertex_count : d->gpu->ring ? 0 : spu_jobs_submit(inputs, d->gpu->vertex_count, d->gpu->pose_rows, d->gpu->pose_matrices);
            enum { PLACE_BATCH = 32 };
            float raw[PLACE_BATCH * GPU_VERTEX_FLOATS] __attribute__((aligned(16))), vertices[PLACE_BATCH * GPU_VERTEX_FLOATS] __attribute__((aligned(16)));
            for (uint32_t i = prefix; i < d->gpu->vertex_count; i += PLACE_BATCH) {
                const uint32_t n = d->gpu->vertex_count - i < PLACE_BATCH ? d->gpu->vertex_count - i : PLACE_BATCH;
                const float* input = inputs ? inputs + (size_t)i * GPU_VERTEX_FLOATS : raw;
                if (!inputs) for (uint32_t k = 0; k < n; ++k) d->gpu->fetch(d->gpu->ctx, i + k, raw + k * GPU_VERTEX_FLOATS);
                d->gpu->place_batch(d->gpu->ctx, input, n, vertices);
                rsx_store(out + (size_t)i * GPU_VERTEX_FLOATS, vertices, (size_t)n * GPU_VERTEX_FLOATS * sizeof(float));
            }
            if (prefix && !prepared) {
                if (spu_jobs_wait()) rsx_store(out, spu_jobs_result(), (size_t)prefix * 88);
                else for (uint32_t i = 0; i < prefix; i += PLACE_BATCH) {
                    uint32_t n = prefix-i < PLACE_BATCH ? prefix-i : PLACE_BATCH;
                    d->gpu->place_batch(d->gpu->ctx, inputs+(size_t)i*22, n, vertices);
                    rsx_store(out+(size_t)i*22, vertices, (size_t)n*88);
                }
            }
            }
            skinStatic = mc;
            dynamicCopy = *mc;
            if (rsxAddressToOffset(out, &dynamicCopy.vertex_offset)) return;
            mc = &dynamicCopy;
            if(flatSite){gFlatAnimatedDraws++;gFlatAnimatedVertices+=d->gpu->vertex_count;}
            gHybridDraws++, gHybridVertices += d->gpu->vertex_count;
            gHybridNs += smg_now_ns() - t;
        }

        DRAW_MARK(2);
        planVp = vp;
        if (flatSite) gFlatDraws++, gFlatVertices += d->vertex_count;
        /* a measurement (opt vptest 1, with cullall): every kept mesh through the shortest vertex program, to see how much
           of the RSX's time per vertex is the program's length (pictures are wrong with it) */
        if (gVpTest && !d->gpu->dynamic && !d->gpu->ring) vp = (const rsxVertexProgram*)smg_flat_vpo;
        if (gVpLoaded != vp) {
            vp_bind(vp, (const uint8_t*)vp + vp->ucode_off);
            gVpLoaded = vp;
        }
        DRAW_MARK(3);
        if (d->gpu->ring && d->gpu->raw) {
            /* The core set the draw's own matrix in rc[18-23] for the raw route, but this draw took the placed route (its
               vertices already placed by gpu_place): identity there, or the matrix is applied twice (2026-11-27: HUD
               panes misplaced, Loopdeeswoop's water off the screen). */
            static float sFixed[GPU_ROWS][4];
            static RGpuMesh sFixedMesh;
            const uint32_t n = d->gpu->row_count < GPU_ROWS ? d->gpu->row_count : GPU_ROWS;
            memcpy(sFixed, d->gpu->rows, sizeof(float[4]) * n);
            if (n >= 24) {
                memset(sFixed[18], 0, sizeof(float[4]) * 6);
                for (int row = 0; row < 3; ++row) sFixed[18 + row][row] = sFixed[21 + row][row] = 1.0f;
            }
            sFixedMesh = *d->gpu;
            sFixedMesh.rows = (const float(*)[4])sFixed;
            gRawFallbacks++;
            upload_vertex_constants(vp, &sFixedMesh);
        } else
        upload_vertex_constants(vp, bubble_rows(d));
        DRAW_MARK(4);
        const uint32_t stride=mc->stride,o=mc->vertex_offset;
        static const uint8_t attributes[8]={GCM_VERTEX_ATTRIB_POS,GCM_VERTEX_ATTRIB_WEIGHT,GCM_VERTEX_ATTRIB_NORMAL,
            GCM_VERTEX_ATTRIB_COLOR0,GCM_VERTEX_ATTRIB_COLOR1,GCM_VERTEX_ATTRIB_TEX0,GCM_VERTEX_ATTRIB_TEX1,GCM_VERTEX_ATTRIB_TEX2};
        static const uint8_t sizes[8]={3,1,3,4,4,2,2,2};
        for(unsigned k=0;k<8;k++) {
            const uint32_t active=(vp->input_mask&(1u<<attributes[k]))!=0;
            bind_vertex_attrib(ctx,attributes[k],0,active?o+mc->attrib_offset[k]*4:0,
                active?stride:0,active?sizes[k]:0,GCM_VERTEX_DATA_TYPE_F32,GCM_LOCATION_RSX);
        }
        raw_bound:;
        RENDER_AT("rsx: draw, vertices bound (raw, vertices)", rawIndexed, d->vertex_count);

    } else if (d->particles) {
        /* Particles expanded by the RSX (particle_rsx.vcg): the game's rows a particle (stride 160) read once per corner
           through the frequency divider (index / corners), the corner table through its modulo (index % corners). */
        const RParticles* pr = d->particles;
        const rsxVertexProgram* pvp = (const rsxVertexProgram*)smg_particle_rsx_vpo;
        /* gPartFreq (opt partfreq): 1 both through the divider; 2 neither (every corner its own copy of the rows and its
           corner); 3 rows by the divider, corners copied; 4 corners by the modulo, rows copied. */
        const int fr = gPartFreq < 1 || gPartFreq > 4 ? 1 : gPartFreq;
        const int rowsDiv = fr == 1 || fr == 3, cornersMod = fr == 1 || fr == 4;
        const uint32_t rowBytes = pr->count * 160u * (rowsDiv ? 1u : pr->verts), cornerAt = (rowBytes + 127u) & ~127u,
                       cornerBytes = pr->verts * 32u * (cornersMod ? 1u : pr->count);
        const uint32_t slots = (cornerAt + cornerBytes + VERTEX_FLOATS * 4u - 1u) / (VERTEX_FLOATS * 4u);
        if (layout != kParticle || !written || pr->verts == 0 || pr->verts > 48 || gVertCursor + slots > MAX_VERTICES) {
            extern int gPartRefused;
            gPartRefused = 1, gPartRsxRefusals++;
            return;
        }
        const uint64_t tPart = smg_now_ns();
        uint8_t* base = (uint8_t*)(gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS);
        if (rowsDiv && pr->per == 10) rsx_store_any(base, pr->rows, rowBytes);
        else if (rowsDiv) for (uint32_t g = 0; g < pr->count; g++) rsx_store_any(base + (size_t)g * 160u, pr->rows + (size_t)g * pr->per, 160u);
        else for (uint32_t g = 0; g < pr->count; g++)
            for (uint32_t v = 0; v < pr->verts; v++) rsx_store_any(base + ((size_t)g * pr->verts + v) * 160u, pr->rows + (size_t)g * pr->per, 160u);
        {
            static float sCorner[48][8] __attribute__((aligned(16)));
            for (uint32_t v = 0; v < pr->verts; v++) {
                memcpy(sCorner[v], pr->pp[v], 16);
                sCorner[v][4] = pr->st[v][0], sCorner[v][5] = pr->st[v][1], sCorner[v][6] = sCorner[v][7] = 0.0f;
            }
            const uint32_t one = pr->verts * 32u;
            for (uint32_t g = 0; g < (cornersMod ? 1u : pr->count); g++) rsx_store(base + cornerAt + (size_t)g * one, sCorner, one);
        }
        gVertCursor += slots, partSlots = 1;
        uint32_t off;
        rsxAddressToOffset(base, &off);
        if (gVpLoaded != pvp) {
            vp_bind(pvp, (const uint8_t*)pvp + pvp->ucode_off);
            gVpLoaded = pvp;
        }
        {
            static float rows[6][4];
            memcpy(rows, pr->clip, sizeof(pr->clip));
            rows[4][0] = pr->vw / (float)W, rows[4][1] = pr->vh / (float)H;
            rows[4][2] = (2.0f * pr->vx + pr->vw) / (float)W - 1.0f, rows[4][3] = 1.0f - (2.0f * pr->vy + pr->vh) / (float)H;
            rows[5][0] = pr->mode == 0, rows[5][1] = pr->mode == 1, rows[5][2] = pr->mode == 2, rows[5][3] = 0.0f;
            RGpuMesh cm;
            memset(&cm, 0, sizeof(cm));
            cm.rows = (const float(*)[4])rows, cm.row_count = 6;
            upload_vertex_constants(pvp, &cm);
        }
        const uint32_t f = rowsDiv ? pr->verts : 0, fc = cornersMod ? pr->verts : 0, co = off + cornerAt;
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_POS, f, off, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX0, f, off + 16, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX1, f, off + 32, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_COLOR0, f, off + 144, 160, 4, GCM_VERTEX_DATA_TYPE_U8, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_COLOR1, f, off + 148, 160, 4, GCM_VERTEX_DATA_TYPE_U8, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX2, f, off + 96, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX3, f, off + 112, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX4, f, off + 128, 160, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX5, fc, co, 32, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX6, fc, co + 16, 32, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        bind_vertex_attrib(ctx, GCM_VERTEX_ATTRIB_TEX7, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxSetFrequencyDividerOperation(ctx, (1u << GCM_VERTEX_ATTRIB_TEX5) | (1u << GCM_VERTEX_ATTRIB_TEX6));
        gPartRsxDraws++, gPartRsxCount += pr->count, gPartRsxVerts += pr->count * pr->verts;
        gPartRsxNs += smg_now_ns() - tPart;
    } else {
    if (gVpLoaded != gVp) {
            vp_bind(gVp, gVpCode);
        { const RGpuMesh empty={0};upload_vertex_constants(gVp,&empty); }
        gVpLoaded = gVp;
    }
    float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
    StreamPlan stream;make_stream_plan(layout,&stream);
    gCpuBatchPlan=stream;
    {
        StreamFast fast;stream_fast_init(&stream,W,H,&fast);
        /* Packed in cached memory 64 at a time, then copied out in 16-byte stores (rsx_store). */
        static float sBatch[64*VERTEX_FLOATS] __attribute__((aligned(16)));
        for(uint32_t i=0;i<d->vertex_count;i+=64) {
            const uint32_t n=d->vertex_count-i<64?d->vertex_count-i:64;
            for(uint32_t k=0;k<n;k++) pack_stream_fast(&d->vertices[i+k],&fast,sBatch+(size_t)k*stream.floats);
            rsx_store(out+(size_t)i*stream.floats,sBatch,(size_t)n*stream.floats*sizeof(float));
        }
    }
    gStreamOldBytes+=(uint64_t)d->vertex_count*VERTEX_FLOATS*4;
    gStreamNewBytes+=(uint64_t)d->vertex_count*stream.floats*4;
    uint32_t offset;
    rsxAddressToOffset(out,&offset);
    const uint32_t stride=stream.floats*sizeof(float);
    bind_vertex_attrib(ctx,GCM_VERTEX_ATTRIB_POS,0,offset,stride,4,GCM_VERTEX_DATA_TYPE_F32,GCM_LOCATION_RSX);
    for(uint32_t slot=0;slot<10;slot++) {
        uint32_t attrib=slot==8?GCM_VERTEX_ATTRIB_COLOR0:slot==9?GCM_VERTEX_ATTRIB_COLOR1:GCM_VERTEX_ATTRIB_TEX0+slot;
        uint32_t at=stream.offset[slot];
        bind_vertex_attrib(ctx,attrib,0,at?offset+at*4:0,at?stride:0,at?4:0,GCM_VERTEX_DATA_TYPE_F32,GCM_LOCATION_RSX);
    }

    }
    DRAW_MARK(5);
    const uint32_t units = d->map_count ? d->map_count : 1;
    RENDER_AT("rsx: draw, textures bound (maps, vertices)", d->map_count, d->vertex_count);
    for (uint32_t u = 0; u < units; u++) {
        const RMap* map = &d->maps[u];
        const GpuTexture* t = u < d->map_count && map->texture && map->texture->backend && gDebugMode != 2 && gDebugMode != 3
                                  ? (const GpuTexture*)map->texture->backend
                                  : &gWhite;
        bind_cached_texture(u, map, t, d->depth_test);
    }

    int x0 = d->scissor[0] < 0 ? 0 : d->scissor[0], y0 = d->scissor[1] < 0 ? 0 : d->scissor[1];
    int x1 = d->scissor[2] > (int)W ? (int)W : d->scissor[2], y1 = d->scissor[3] > (int)H ? (int)H : d->scissor[3];
    if (x1 <= x0 || y1 <= y0) return;
    /* The RSX's scissor counts rows from the top here, as the core's do (the settings menu's list showed a flip
       mirrored its box: rows over the page buttons, the bottom rows cut). */
    const int scissor[4] = {x0, y0, x1 - x0, y1 - y0};
    if (!gScissorValid || memcmp(scissor, gLastScissor, sizeof(scissor)) != 0) {
        rsxSetScissor(ctx, (u16)scissor[0], (u16)scissor[1], (u16)scissor[2], (u16)scissor[3]);
        memcpy(gLastScissor, scissor, sizeof(scissor));
        gScissorValid = 1;
    }
    {
        static uint32_t sLogged;
        if (gFrames == 300 && sLogged < 80) {
            sLogged++;
            smg_log("[draw] prog %016llx%s blend op %u src %u dst %u cw %u aw %u depth %u/%u/%u maps %u tex %ux%u scissor %d,%d-%d,%d\n",
                    (unsigned long long)d->pixel_program, prog ? "" : " (basic)", d->blend.op, d->blend.src, d->blend.dst, d->blend.color_write,
                    d->blend.alpha_write, d->depth_test, d->depth_func, d->depth_write, d->map_count,
                    d->map_count && d->maps[0].texture ? d->maps[0].texture->width : 0, d->map_count && d->maps[0].texture ? d->maps[0].texture->height : 0,
                    x0, y0, x1, y1);
        }
    }
    DRAW_MARK(6);
    RENDER_AT("rsx: draw (first vertex, count)", gVertCursor, d->vertex_count);
    int profileSlot=-1;
    if(gGpuProfileActive && gpu_profile_take()) {
        profileSlot=(int)gGpuProfileCount++;
        gGpuProfile[profileSlot].vertex=d->source_vertex;gGpuProfile[profileSlot].pixel=d->source_pixel?d->source_pixel:d->pixel_program;
        gGpuProfile[profileSlot].mesh=d->mesh_key;gGpuProfile[profileSlot].vertices=d->vertex_count;
        gGpuProfile[profileSlot].blend=d->blend.op;gGpuProfile[profileSlot].maps=(uint8_t)d->map_count;
        gGpuProfile[profileSlot].depth=(uint8_t)(d->depth_test|d->depth_write<<1|(d->depth_func&7)<<4);
        gGpuProfile[profileSlot].target=(uint8_t)(gDrawingTarget?1:0)|(uint8_t)(gInOverlay?2:0);gGpuProfile[profileSlot].w=(uint16_t)W;gGpuProfile[profileSlot].h=(uint16_t)H;
        gGpuProfile[profileSlot].stencil=(uint8_t)(d->stencil_test|d->stencil_op<<4);
        gGpuProfile[profileSlot].writes=(uint8_t)(d->blend.color_write|d->blend.alpha_write<<1|d->blend.src<<2|(d->blend.dst&3)<<6);
        {uint32_t c=0;if(d->pixel_rows&&d->pixel_row_count)for(int k=0;k<4;k++){float f=d->pixel_rows[0][k];int v=(int)(f*255.0f+0.5f);c=c<<8|(uint32_t)(v<0?0:v>255?255:v);}gGpuProfile[profileSlot].colour=c;}
        gGpuProfile[profileSlot].part=d->site_pixel==NEBULA_SHADER_PARTICLE?gPartProfile:0;gGpuProfile[profileSlot].refs=gPartRefs;
        { /* its triangles' screen area (pixels, each triangle's area scaled by its box's on-screen part): the pixels the RSX shades before depth and discards */
         double area=0;
         if(gGpuProfile[profileSlot].part && d->vertices)for(uint32_t t=0;t+2<d->vertex_count;t+=3){
          const RVertex*a=&d->vertices[t],*b=&d->vertices[t+1],*c=&d->vertices[t+2];
          const double full=fabs((double)(b->x-a->x)*(c->y-a->y)-(double)(c->x-a->x)*(b->y-a->y))*0.5;
          const float x0=fminf(a->x,fminf(b->x,c->x)),x1=fmaxf(a->x,fmaxf(b->x,c->x)),y0=fminf(a->y,fminf(b->y,c->y)),y1=fmaxf(a->y,fmaxf(b->y,c->y));
          const double box=(double)(x1-x0)*(y1-y0);
          const double on=(double)(fminf(x1,(float)W)-fmaxf(x0,0.0f))*(fminf(y1,(float)H)-fmaxf(y0,0.0f));
          if(box>0 && on>0 && fminf(x1,(float)W)>fmaxf(x0,0.0f))area+=full*(on<box?on/box:1.0);
         }
         gGpuProfile[profileSlot].area=(uint32_t)area;
        }
        gpu_stamp(GPU_REPORT_BASE+profileSlot*2);
    }
    /* The arrays are bound at this draw's own vertices: they start at 0 (the cursor was counted twice). */
    if (rawIndexed == 3) {
        /* held: flush_raw_batch draws it, with the draws that join it */
    } else if (rawIndexed == 2) {
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, rawIndexOffset, d->gpu->vertex_count, GCM_INDEX_TYPE_32B, rawMain ? GCM_LOCATION_CELL : GCM_LOCATION_RSX);
        gGpuVertices += d->gpu->vertex_count;
    } else if (rawIndexed == 1) {
        rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, d->gpu->vertex_count);
        gGpuVertices += d->gpu->vertex_count;
    } else if (mc && d->gpu->frame_indices) {
        /* opt nearclip 2: the mesh's kept vertices, this frame's triangles (the index ring, as a CPU draw's) */
        uint32_t* idx = gIndices[gFrames & 1] + gIndexCursor;
        volatile uint32_t* dst = idx; /* aligned word stores (see the CPU draw's index copy below) */
        for (uint32_t i = 0; i < d->gpu->frame_index_count; ++i) dst[i] = d->gpu->frame_indices[i];
        uint32_t ioff;
        rsxAddressToOffset(idx, &ioff);
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, ioff, d->gpu->frame_index_count, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        gIndexCursor += d->gpu->frame_index_count;
        gGpuVertices += d->gpu->vertex_count;
    } else if (mc) {
        RENDER_AT("rsx: mesh indexed submit (offset, count)", mc->index_offset, d->gpu->index_count);
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, mc->index_offset, d->gpu->index_count, mc->index_type, GCM_LOCATION_RSX);
        gGpuVertices += d->gpu->vertex_count;
        if (d->memo && planVp && mc != &dynamicCopy && !d->gpu->dynamic && !d->gpu->ring && !written && gDebugMode == 0 && !gPlanOff && !gVpTest) {
            /* a kept draw (render_core.c): what was found for it, for the frames to come */
            RsxPlan* plan = (RsxPlan*)d->memo;
            plan->blob = prog ? gLastBlob : NULL, plan->blobSize = prog ? gLastBlobSize : 0;
            plan->vp = planVp, plan->mc = mc, plan->mcKey = mc->key, plan->layout = NULL;
            plan->epoch = gPlanEpoch;
            plan->stat = enc_static_make(d, planVp, mc, 0);
            plan->skinned = 0;
            gPlanMade++;
        } else if (d->memo && planVp && mc == &dynamicCopy && skinQueued && skinStatic && !d->gpu->ring && !written && gDebugMode == 0 && !gPlanOff && !gVpTest && gEncReady) {
            /* a kept skinned draw: the same, for the SPU encoder (the mesh's own copy holds its indices and layout) */
            RsxPlan* plan = (RsxPlan*)d->memo;
            plan->blob = prog ? gLastBlob : NULL, plan->blobSize = prog ? gLastBlobSize : 0;
            plan->vp = planVp, plan->mc = skinStatic, plan->mcKey = skinStatic->key, plan->layout = NULL;
            plan->epoch = gPlanEpoch;
            plan->stat = enc_static_make(d, planVp, skinStatic, 1);
            plan->skinned = 1;
            if (!plan->stat) plan->epoch = 0;
            gPlanMade++;
        }
    } else if (d->indices) {
        uint32_t* idx = gIndices[gFrames & 1] + gIndexCursor;
        RENDER_AT("rsx: index copy (cursor, count)", gIndexCursor, d->index_count);
        /* An odd index cursor is only 4-byte aligned. The linked memcpy uses
           unconditional 64-bit stores, which can hang on unaligned RSX memory
           writes on hardware. Volatile keeps this upload as aligned word stores
           instead of allowing the compiler to turn the loop back into memcpy. */
        volatile uint32_t* dst = idx;
        for (uint32_t i = 0; i < d->index_count; ++i) dst[i] = d->indices[i];
        uint32_t ioff;
        RENDER_AT("rsx: index address (cursor, count)", gIndexCursor, d->index_count);
        rsxAddressToOffset(idx, &ioff);
        RENDER_AT("rsx: indexed submit (offset, count)", ioff, d->index_count);
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, ioff, d->index_count, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        gIndexCursor += d->index_count;
    } else if (partSlots) {
        rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, d->vertex_count);
    } else {
        RENDER_AT("rsx: array submit (first, count)", 0, d->vertex_count);
        if(!gGpuProfileActive && draw_batch_eligible(d)) {
            draw_batch_key(&gCpuBatchKey,d,W,H,gDebugMode);
            gCpuBatchBase=gVerts[gFrames&1]+(size_t)gVertCursor*VERTEX_FLOATS;
            gCpuBatchVertices=d->vertex_count;
        } else rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, d->vertex_count);
    }
    if(profileSlot>=0)gGpuProfile[profileSlot].ins=gpu_profile_ins(),gpu_profile_tex(profileSlot),gpu_stamp(GPU_REPORT_BASE+profileSlot*2+1);
    gDrawsIssued++;
    gDrawKind = rawIndexed ? 3 : !d->gpu ? 5 : d->gpu->ring ? 4 : d->gpu->dynamic ? 2 : 1;
    if (d->gpu && d->gpu->site) gSiteKindDraws[gDrawKind]++, gSiteKindVerts[gDrawKind] += d->gpu->vertex_count;
    if (!rawIndexed && !partSlots && (!mc || (d->gpu && d->gpu->dynamic))) gVertCursor += d->vertex_count; /* raw: counted when copied; particles: their slots */
    DRAW_MARK(7);
    if(sampleStart){gDrawSampleNs+=smg_now_ns()-sampleStart;gDrawSampleCount++;}
    RENDER_AT("rsx: draw issued (vertex cursor, draws)", gVertCursor, gDrawsThisFrame);
}

static uint32_t next_pow2(uint32_t v) {
    uint32_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

/* Non-power-of-two sizes come out wrong on the RSX (sampled as a constant): such a texture goes up resampled, bilinear,
   to the next power of two in each direction. Coordinates are normalized, so the draws' own still fit, and wrapping
   works on it. */
/* Bilinear resize to a power of two in integers (8-bit weights from per-column tables): the float version converted
   between floats and integers four times a texel, which the PPU does through memory, 100 ms for a 288x176 picture
   (the [spike] lines, 2026-11-28). */
static uint8_t* to_pow2(const uint8_t* src, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph) {
    uint8_t* out = (uint8_t*)malloc((size_t)pw * ph * 4);
    if (!out || pw > 4096 || ph > 4096) { free(out); return NULL; }
    static uint32_t xs0[4096], xs1[4096], xw[4096];
    for (uint32_t x = 0; x < pw; x++) {
        const int32_t f = (int32_t)(((2ull * x + 1) * w * 128ull) / pw) - 128; /* (x + 0.5) * w / pw - 0.5, in 1/256 */
        const int32_t x0 = f < 0 ? 0 : f >> 8;
        xs0[x] = (uint32_t)x0 * 4, xs1[x] = (uint32_t)(x0 + 1 < (int32_t)w ? x0 + 1 : (int32_t)w - 1) * 4;
        xw[x] = f < 0 ? 0 : (uint32_t)(f & 255);
    }
    for (uint32_t y = 0; y < ph; y++) {
        const int32_t f = (int32_t)(((2ull * y + 1) * h * 128ull) / ph) - 128;
        const int32_t y0 = f < 0 ? 0 : f >> 8, y1 = y0 + 1 < (int32_t)h ? y0 + 1 : (int32_t)h - 1;
        const uint32_t ty = f < 0 ? 0 : (uint32_t)(f & 255);
        const uint8_t* r0 = src + (size_t)y0 * w * 4;
        const uint8_t* r1 = src + (size_t)y1 * w * 4;
        uint8_t* o = out + (size_t)y * pw * 4;
        for (uint32_t x = 0; x < pw; x++, o += 4) {
            const uint8_t *a = r0 + xs0[x], *b = r0 + xs1[x], *c = r1 + xs0[x], *e = r1 + xs1[x];
            const uint32_t tx = xw[x];
            for (int k = 0; k < 4; k++) {
                const uint32_t top = a[k] * (256 - tx) + b[k] * tx, bottom = c[k] * (256 - tx) + e[k] * tx;
                o[k] = (uint8_t)((top * (256 - ty) + bottom * ty + 32768u) >> 16);
            }
        }
    }
    return out;
}

/* opt npotblit 1 (2026-12-29, default off until compared on the console): a texture whose size is not a power of two
   goes to the staging ring as it is, and the RSX's 2D engine resamples it (bilinear, pixel centres) straight into the
   power-of-two swizzled texture: no to_pow2 on the PPU (36-42 ms for a 400x320 or 480x480 picture, its integer
   multiplies) and no swizzle. One replicated column and row past the edge: the engine reads the clamp the PPU's resize
   makes. opt npotcheck 1: the first 8 also resized on the PPU and compared word by word once the RSX is done. */
int gNpotBlit = 1, gNpotCheck, gNpotOrigin, gNpotInX = 0x7fff, gNpotInY = 0x7fff; /* gNpotOrigin 0: centre, 1: corner; in: 1/16 texel, 0x7fff: from the ratio */
static uint32_t gNpotBlits, gNpotChecks;
static void npot_blit_cmd(uint32_t io, uint32_t pitch, uint32_t inW, uint32_t rows, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph,
                          uint32_t lw, uint32_t lh, uint32_t dstOffset, int origin, int inX, int inY) {
    gcmTransferScale sc;
    memset(&sc, 0, sizeof(sc));
    sc.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE, sc.format = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8, sc.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
    sc.clipX = 0, sc.clipY = 0, sc.clipW = (u16)pw, sc.clipH = (u16)ph;
    sc.outX = 0, sc.outY = 0, sc.outW = (u16)pw, sc.outH = (u16)ph;
    sc.ratioX = (s32)(((uint64_t)w << 20) / pw), sc.ratioY = (s32)(((uint64_t)h << 20) / ph);
    sc.inW = (u16)inW, sc.inH = (u16)rows, sc.pitch = (u16)pitch;
    sc.origin = origin ? GCM_TRANSFER_ORIGIN_CORNER : GCM_TRANSFER_ORIGIN_CENTER, sc.interp = GCM_TRANSFER_INTERPOLATOR_LINEAR;
    /* The engine samples at x * ratio (texel index) from the centre origin; the PPU's resize at (x + 0.5) * ratio - 0.5:
       the start moved by 0.5 * ratio - 0.5 texel (lab154: no fixed offset matched, the shift depends on the ratio).
       0x7fff: that, in 1/16 texel; 0x7ffe (corner origin): the same plus a half texel. */
    if (inX == 0x7fff || inX == 0x7ffe) inX = (int)(-(int)(((8ull * (pw - w)) * 2 + pw) / (2 * pw))) + (inX == 0x7ffe ? 8 : 0);
    if (inY == 0x7fff || inY == 0x7ffe) inY = (int)(-(int)(((8ull * (ph - h)) * 2 + ph) / (2 * ph))) + (inY == 0x7ffe ? 8 : 0);
    sc.offset = io, sc.inX = (u16)inX, sc.inY = (u16)inY;
    gcmTransferSwizzle sw;
    memset(&sw, 0, sizeof(sw));
    sw.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8, sw.width = (u8)lw, sw.height = (u8)lh, sw.offset = dstOffset;
    rsxSetTransferScaleMode(ctx, GCM_TRANSFER_MAIN_TO_LOCAL, GCM_TRANSFER_SWIZZLE);
    rsxSetTransferScaleSwizzle(ctx, &sc, &sw);
    rsxSetWaitForIdle(ctx);
    rsxSetWriteBackendLabel(ctx, UPLOAD_LABEL, ++gUploadTicket);
}
static uint32_t npot_swz_index(uint32_t x, uint32_t y, uint32_t pw, uint32_t ph) { /* the RSX swizzle: x and y bits alternate up to the smaller side */
    uint32_t i = 0, bit = 0, sx = pw, sy = ph, xb = 0, yb = 0;
    while (sx > 1 || sy > 1) {
        if (sx > 1) { i |= ((x >> xb) & 1u) << bit; bit++; xb++; sx >>= 1; }
        if (sy > 1) { i |= ((y >> yb) & 1u) << bit; bit++; yb++; sy >>= 1; }
    }
    return i;
}
static void npot_compare(const char* what, const volatile uint8_t* got, const uint8_t* want, uint32_t bytes, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph) {
    uint32_t differ = 0, over2 = 0, maxd = 0, firstAt = 0xffffffffu, firstGot = 0, firstWant = 0;
    for (uint32_t i = 0; i < bytes; i++) {
        const uint8_t a = got[i], b = want[i];
        const uint32_t d = a > b ? a - b : b - a;
        if (d) { differ++; if (firstAt == 0xffffffffu) firstAt = i, firstGot = a, firstWant = b; }
        if (d > 2) over2++;
        if (d > maxd) maxd = d;
    }
    smg_log("[npot] %s %ux%u -> %ux%u: %u of %u bytes differ (%u by more than 2, most %u); first at byte %u: %u, PPU %u\n",
            what, w, h, pw, ph, differ, bytes, over2, maxd, firstAt, firstGot, firstWant);
    if (pw >= 256) { /* a row of 12 texels' first channel through the picture's middle, both ways, to see the filter's shape */
        char g1[12 * 4 + 1], g2[12 * 4 + 1]; int n1 = 0, n2 = 0;
        const uint32_t y = ph / 2;
        for (uint32_t x = pw / 2; x < pw / 2 + 12; x++) {
            const uint32_t k = npot_swz_index(x, y, pw, ph) * 4;
            n1 += snprintf(g1 + n1, sizeof(g1) - (size_t)n1, " %3u", got[k]);
            n2 += snprintf(g2 + n2, sizeof(g2) - (size_t)n2, " %3u", want[k]);
        }
        smg_log("[npot]   row %u RSX:%s\n[npot]   row %u PPU:%s\n", y, g1, y, g2);
    }
}
static uint64_t gNpotNs;
static int upload_npot_blit(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph) {
    if (gStageOff || gRgbaMips || !rgba || pw > 1024 || ph > 1024 || pw < 4 || ph < 4 || w < 2 || h < 2 || w > pw || h > ph) return 0;
    const uint64_t t0 = smg_now_ns();
    const uint32_t inW = (w + 2) & ~1u, rows = h + 1; /* even, with at least one replicated column; one replicated row */
    const uint32_t pitch = (inW * 4 + 63) & ~63u, sbytes = pitch * rows;
    if (sbytes > STAGE_BYTES / 2) return 0;
    const uint32_t bytes = pw * ph * 4;
    t->pixels = NULL;
    for (uint32_t k = 0; k < gRecycleCount; k++)
        if (gRecycle[k].bytes == bytes) {
            t->pixels = (uint32_t*)gRecycle[k].p;
            gRecycle[k] = gRecycle[--gRecycleCount];
            gRecycleHits++;
            break;
        }
    if (!t->pixels) t->pixels = (uint32_t*)rsxMemalign(128, bytes);
    if (!t->pixels) return 0;
    uint32_t dstOffset = 0, io = 0;
    uint8_t* st = rsxAddressToOffset(t->pixels, &dstOffset) ? NULL : stage_take(sbytes, &io);
    if (!st) { queue_free(t->pixels); t->pixels = NULL; return 0; }
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t* src = rgba + (size_t)(y < h ? y : h - 1) * w * 4;
        uint32_t* row = (uint32_t*)(st + (size_t)y * pitch);
        memcpy(row, src, (size_t)w * 4);
        const uint32_t last = row[w - 1];
        for (uint32_t x = w; x < inW; x++) row[x] = last;
    }
    __asm__ volatile("sync" ::: "memory");
    uint32_t lw = 0, lh = 0;
    while ((1u << lw) < pw) lw++;
    while ((1u << lh) < ph) lh++;
    if (gNpotCheck == 2 && gNpotChecks == 0) {
        /* calibration: the first one blitted every way and compared with the PPU's resize, then the chosen way below */
        uint8_t* ref = to_pow2(rgba, w, h, pw, ph);
        uint8_t* swz = ref ? (uint8_t*)memalign(128, bytes) : NULL;
        if (swz) {
            tex_swizzle_tiled(ref, swz, pw, ph);
            static const int vars[][3] = {{0, 0, 0}, {0, 0x7fff, 0x7fff}, {0, 0x7fff, 0}, {0, 0, 0x7fff}, {1, 0x7ffe, 0x7ffe}};
            for (unsigned v = 0; v < sizeof(vars) / sizeof(vars[0]); v++) {
                npot_blit_cmd(io, pitch, inW, rows, w, h, pw, ph, lw, lh, dstOffset, vars[v][0], vars[v][1], vars[v][2]);
                if (!stage_wait(gUploadTicket)) break;
                char what[48];
                snprintf(what, sizeof(what), "origin %s in %d,%d", vars[v][0] ? "corner" : "centre", vars[v][1] >= 0x7ffe ? 999 : (int16_t)vars[v][1], vars[v][2] >= 0x7ffe ? 999 : (int16_t)vars[v][2]);
                npot_compare(what, (const volatile uint8_t*)t->pixels, swz, bytes, w, h, pw, ph);
            }
        }
        free(swz);
        free(ref);
    }
    npot_blit_cmd(io, pitch, inW, rows, w, h, pw, ph, lw, lh, dstOffset, gNpotOrigin, gNpotInX, gNpotInY);
    gStagedCopies++, gStagedBytes += sbytes;
    {
        if (gStageRecCount == STAGE_RECS) {
            if (!stage_wait(gStageRecs[gStageRecFirst].ticket)) return 0;
            gStageRecFirst = (gStageRecFirst + 1) % STAGE_RECS, gStageRecCount--;
        }
        StageRec* r = &gStageRecs[(gStageRecFirst + gStageRecCount++) % STAGE_RECS];
        r->start = io - gStageIo, r->ticket = gUploadTicket, r->lap = gStageLap;
    }
    gUploads++, gUploadBytes += bytes, gNpotBlits++;
    t->alloc_bytes = bytes;
    memset(&t->image, 0, sizeof(t->image));
    t->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_SWZ;
    t->image.mipmap = 1;
    t->image.dimension = GCM_TEXTURE_DIMS_2D;
    t->image.location = GCM_LOCATION_RSX;
    t->image.depth = 1;
    t->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_R_SHIFT);
    t->image.width = (u16)pw, t->image.height = (u16)ph, t->image.pitch = 0, t->image.offset = dstOffset;
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    gNpotNs += smg_now_ns() - t0;
    if (gNpotCheck && gNpotChecks < 8) {
        gNpotChecks++;
        uint8_t* ref = to_pow2(rgba, w, h, pw, ph);
        uint8_t* swz = ref ? (uint8_t*)memalign(128, bytes) : NULL;
        if (swz && stage_wait(gUploadTicket)) {
            tex_swizzle_tiled(ref, swz, pw, ph);
            npot_compare("check", (const volatile uint8_t*)t->pixels, swz, bytes, w, h, pw, ph);
        }
        free(swz);
        free(ref);
    }
    return 1;
}

/* opt nativelum 1 (2026-12-29, default off until compared): an LA8 record (fonts' sheets, normal-map gradients, fur)
   goes up as the RSX's own two-byte G8B8 texture from the record's texels (no decode to RGBA, half the RSX memory and
   bytes; four 128x2048 font sheets fit the 2 MB ring), swizzled by the RSX. The texel's bytes l, a read as G, B
   (the RSX reads texels big-endian: see upload_any's A8R8G8B8 remap); r = g = b = l, a = a by the remap. opt lumremap 1:
   the other byte order (B = l, G = a). */
int gWrittenFast = 1; /* on since lab166 (Drip Drop A/B in one run: 1.29-1.46 -> 1.04-1.10 ns a pixel, caustic lines unchanged); opt writtenfast (2026-12-29): written materials' hand-tuned pixel stages (ocean_sphere 25 -> 20 instructions) */
int gNativeLum = 1, gLumRemap, gLumCheck, gNativeL8 = 1; /* on since lab164: font text, title logo, title cards identical (lab161-163 shots); RSX swizzle of two-byte texels bit-exact (lumcheck) */
static uint32_t gNativeLumCount, gLumChecks, gNativeL8Count;
static int upload_la8_native(GpuTexture* g, const RTexture* t) {
    const NebulaTexture* rec = t->source && t->source_format == NEBULA_TEXTURE_IMAGE ? nebula_texture_record(t->source) : NULL;
    if (!rec || (rec->layout != NEBULA_TEXTURE_LA8 && rec->layout != NEBULA_TEXTURE_L8) || gStageOff || gRgbaMips) return 0;
    const int one = rec->layout == NEBULA_TEXTURE_L8; /* L8: a linear B8 texture (the RSX's swizzle does not take one-byte texels), r = g = b = a = l */
    const uint32_t w = rec->width, h = rec->height, bpp = one ? 1u : 2u;
    if (w < (one ? 64u : 16u) || h < 4 || w > 4096 || h > 4096 || (w & (w - 1)) || (h & (h - 1))) return 0;
    if (one && !gNativeL8) return 0;
    const uint32_t bytes = w * h * bpp;
    if (t->source_size < NEBULA_TEXTURE_HEADER + bytes || w * bpp * 4 > STAGE_BYTES / 2) return 0;
    const uint8_t* texels = t->source + NEBULA_TEXTURE_HEADER;
    g->pixels = NULL;
    for (uint32_t k = 0; k < gRecycleCount; k++)
        if (gRecycle[k].bytes == bytes) {
            g->pixels = (uint32_t*)gRecycle[k].p;
            gRecycle[k] = gRecycle[--gRecycleCount];
            gRecycleHits++;
            break;
        }
    if (!g->pixels) g->pixels = (uint32_t*)rsxMemalign(128, bytes);
    if (!g->pixels) return 0;
    uint32_t dstOffset = 0;
    if (rsxAddressToOffset(g->pixels, &dstOffset)) { queue_free(g->pixels); g->pixels = NULL; return 0; }
    const uint32_t per = (STAGE_BYTES / 2) / (w * bpp);
    for (uint32_t y0 = 0; y0 < h; y0 += per) {
        const uint32_t rows = h - y0 < per ? h - y0 : per;
        uint32_t io = 0;
        uint8_t* st = stage_take(rows * w * bpp, &io);
        if (!st) { queue_free(g->pixels); g->pixels = NULL; return 0; } /* earlier pieces' copies still land: harmless, the block goes later */
        memcpy(st, texels + (size_t)y0 * w * bpp, (size_t)rows * w * bpp);
        if (one) stage_copy(dstOffset + y0 * w, io, rows * w);
        else stage_swizzle_bpp(dstOffset, io, w, h, y0, rows, 2);
    }
    gUploads++, gUploadBytes += bytes, gNativeLumCount++;
    g->alloc_bytes = bytes;
    memset(&g->image, 0, sizeof(g->image));
    g->image.format = one ? GCM_TEXTURE_FORMAT_B8 | GCM_TEXTURE_FORMAT_LIN : GCM_TEXTURE_FORMAT_G8B8 | GCM_TEXTURE_FORMAT_SWZ;
    g->image.mipmap = 1;
    g->image.dimension = GCM_TEXTURE_DIMS_2D;
    g->image.location = GCM_LOCATION_RSX;
    g->image.depth = 1;
    const uint32_t lum = one || gLumRemap ? GCM_TEXTURE_REMAP_COLOR_B : GCM_TEXTURE_REMAP_COLOR_G, alpha = one || !gLumRemap ? GCM_TEXTURE_REMAP_COLOR_B : GCM_TEXTURE_REMAP_COLOR_G;
    g->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (alpha << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) | (lum << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                     (lum << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) | (lum << GCM_TEXTURE_REMAP_COLOR_R_SHIFT);
    g->image.width = (u16)w, g->image.height = (u16)h, g->image.pitch = one ? w : 0, g->image.offset = dstOffset;
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    if (one) gNativeL8Count++;
    if (!one && gLumCheck && gLumChecks < 6 && stage_wait(gUploadTicket)) {
        /* the RSX's swizzle of two-byte texels against the morton order computed here */
        gLumChecks++;
        const volatile uint16_t* got = (const volatile uint16_t*)g->pixels;
        uint32_t differ = 0;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint16_t want = (uint16_t)(texels[2 * ((size_t)y * w + x)] << 8 | texels[2 * ((size_t)y * w + x) + 1]);
                if (got[npot_swz_index(x, y, w, h)] != want) differ++;
            }
        smg_log("[nativelum] check %ux%u: %u of %u texels differ\n", w, h, differ, w * h);
    }
    return 1;
}

static void rsx_texture_made_inner(RTexture* t);
static void rsx_texture_made(RTexture* t) {
    const uint64_t t0 = smg_now_ns();
    gOneDecodeNs = gOnePow2Ns = 0;
    rsx_texture_made_inner(t);
    const uint64_t dt = smg_now_ns() - t0;
    gSpikeTexNs += dt, gSpikeTexCount++;
    gTexMadeNs += dt, gTexMadeCount++;
    if (dt / 1000u > gSpikeTexBig)
        gSpikeTexBig = (uint32_t)(dt / 1000u), gSpikeTexBigW = t->width, gSpikeTexBigH = t->height,
        gSpikeTexBigDec = (uint32_t)(gOneDecodeNs / 1000u), gSpikeTexBigPow = (uint32_t)(gOnePow2Ns / 1000u),
        gSpikeTexBigFmt = t->source_format;
}
static void rsx_texture_made_inner(RTexture* t) {
    flush_cpu_batch();
    GpuTexture* g = (GpuTexture*)calloc(1, sizeof(GpuTexture));
    if (g && !t->rgba && render_texture_block4(t)) {
        if (upload_dxt1(g, t)) {
            t->backend = g;
            render_forget_cpu_copies(t);
            return;
        }
        if (g->pixels) queue_free(g->pixels);
        memset(g, 0, sizeof(*g));
    }
    if (g && !gL8FastOff && !gRgbaMips && !t->rgba && t->source && t->source_format == NEBULA_TEXTURE_LINEAR_L8 && t->width && t->height &&
        !(t->width & (t->width - 1)) && !(t->height & (t->height - 1)) && t->width <= 4096 && t->height <= 4096 &&
        t->source_size >= t->width * t->height) {
        if (upload_any(g, NULL, t->width, t->height, NULL, t->source)) {
            t->backend = g;
            render_forget_cpu_copies(t);
            return;
        }
        memset(g, 0, sizeof(*g));
    }
    if (g && gNativeLum && !t->rgba && upload_la8_native(g, t)) {
        t->backend = g;
        render_forget_cpu_copies(t);
        return;
    }
    const uint64_t decodeStart = smg_now_ns();
    const int decoded = t->rgba || render_texture_ready(t);
    gOneDecodeNs = smg_now_ns() - decodeStart;
    gTexDecodeNs += gOneDecodeNs;
    if (!decoded) {
        free(g);
        t->backend = NULL;
        return;
    }
    const uint32_t pw = next_pow2(t->width), ph = next_pow2(t->height);
    if (gNpotBlit && g && (pw != t->width || ph != t->height)) {
        const uint64_t b0 = smg_now_ns();
        if (upload_npot_blit(g, t->rgba, t->width, t->height, pw, ph)) {
            gOnePow2Ns = smg_now_ns() - b0;
            gTexPow2Ns += gOnePow2Ns;
            t->backend = g;
            render_forget_cpu_copies(t);
            return;
        }
        memset(g, 0, sizeof(*g));
    }
    const uint64_t pow2Start = smg_now_ns();
    uint8_t* scaled = (pw != t->width || ph != t->height) ? to_pow2(t->rgba, t->width, t->height, pw, ph) : NULL;
    gOnePow2Ns = smg_now_ns() - pow2Start;
    gTexPow2Ns += gOnePow2Ns;
    const int ok = g && (scaled ? upload(g, scaled, pw, ph, NULL) : upload(g, t->rgba, t->width, t->height, t));
    free(scaled);
    if (ok) {
        t->backend = g;
        /* The RSX holds it now: main memory keeps no copy. A replaced texture (render_texture_update) brings its own
           bytes again, so neither the decoded texels nor the source are needed any more. */
        render_forget_cpu_copies(t);
    } else {
        free(g);
        t->backend = NULL;
    }
}

static void rsx_texture_dropped_inner(RTexture* t);
static void rsx_texture_dropped(RTexture* t) {
    const uint64_t t0 = smg_now_ns();
    rsx_texture_dropped_inner(t);
    gTexDropNs += smg_now_ns() - t0;
}
static void rsx_texture_dropped_inner(RTexture* t) {
    flush_cpu_batch();
    GpuTexture* g = (GpuTexture*)t->backend;
    if (!g) return;
    if (g->pool) {
        gPoolUsed[g->pool - 1] = 0, gPoolHolder[g->pool - 1] = NULL; /* a frame-sized target's tiled picture: free for the next */
    } else if (gFreeCount < FREE_QUEUE) {
        gUploadBytes -= g->alloc_bytes;
        gFreeQueue[gFreeCount].p = g->pixels, gFreeQueue[gFreeCount].bytes = g->alloc_bytes;
        gFreeQueue[gFreeCount++].frame = gFrames;
    }
    if (g->depth) queue_free(g->depth);
    free(g);
    t->backend = NULL;
}

/* Test builds draw a known texture at the top left of frame 300 (captured with it): 64x64, red along u, green along
   v, blue in 8x8 checks, opaque; a 256x256 quad, coordinates 0..1, basic program. Checks the upload and sampling. */
#ifndef SMG_TEST_PATTERN_MODE
#define SMG_TEST_PATTERN_MODE 1
#endif
static void test_pattern(void) {
#if defined(SMG_TEST_PATTERN)
    if (gFrames < 200) return;
    static RTexture tex;
    static uint8_t px[64 * 64 * 4];
    if (!tex.backend) {
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                uint8_t* p = px + (y * 64 + x) * 4;
                p[0] = (uint8_t)(x * 4), p[1] = (uint8_t)(y * 4), p[2] = ((x >> 3) ^ (y >> 3)) & 1 ? 255 : 0, p[3] = 255;
            }
        tex.width = tex.height = 64;
        tex.rgba = (uint8_t*)malloc(sizeof(px));
        memcpy(tex.rgba, px, sizeof(px));
        rsx_texture_made(&tex);
        const GpuTexture* g = (const GpuTexture*)tex.backend;
        smg_log("[rsx] test pattern texture: %s, offset 0x%08x\n", g ? "made" : "failed", g ? g->image.offset : 0);
    }
    static RVertex v[6];
    const float q[6][4] = {{0, 0, 0, 0}, {256, 0, 1, 0}, {256, 256, 1, 1}, {0, 0, 0, 0}, {256, 256, 1, 1}, {0, 256, 0, 1}};
    for (int i = 0; i < 6; i++) {
        memset(&v[i], 0, sizeof(v[i]));
        v[i].x = q[i][0], v[i].y = q[i][1], v[i].z = 0.5f, v[i].w = 1.0f;
        v[i].v.color[0] = v[i].v.color[1] = v[i].v.color[2] = v[i].v.color[3] = 1.0f;
        v[i].v.uv[0][0] = q[i][2], v[i].v.uv[0][1] = q[i][3];
    }
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.vertices = v;
    d.vertex_count = 6;
    d.maps[0].texture = &tex;
    d.map_count = 1;
    d.blend.color_write = d.blend.alpha_write = 1;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    const int mode = gDebugMode;
    gDebugMode = SMG_TEST_PATTERN_MODE;
    gTestDraw = 1;
    rsx_draw(&d);
    gTestDraw = 0;
    gDebugMode = mode;
#endif
}

/* The debug overlay (debug.c's lines): a dark box, then the text in kDbgFont from a 16 x 6 glyph atlas, top left. */
static void quad(RVertex* v, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1, const float color[4]) {
    const float q[6][4] = {{x0, y0, s0, t0}, {x1, y0, s1, t0}, {x1, y1, s1, t1}, {x0, y0, s0, t0}, {x1, y1, s1, t1}, {x0, y1, s0, t1}};
    for (int i = 0; i < 6; i++) {
        memset(&v[i], 0, sizeof(v[i]));
        v[i].x = q[i][0], v[i].y = q[i][1], v[i].z = 0.0f, v[i].w = 1.0f;
        memcpy(v[i].v.color, color, 4 * sizeof(float));
        v[i].v.uv[0][0] = q[i][2], v[i].v.uv[0][1] = q[i][3];
    }
}

static RTexture gFontAtlas; /* kDbgFont's 95 glyphs, 16 x 6 cells: the overlay's and the UI's text */
static RTexture* font_atlas(void) {
    RTexture* a = &gFontAtlas;
    if (a->backend) return a;
    {
        enum { AW = 16 * DBG_FONT_W, AH = 6 * DBG_FONT_H };
        uint8_t* px = (uint8_t*)calloc((size_t)AW * AH, 4);
        for (int g = 0; g < 95 && px; g++)
            for (int y = 0; y < DBG_FONT_H; y++)
                for (int x = 0; x < DBG_FONT_W; x++)
                    if (kDbgFont[g][y] & (0x80 >> x)) {
                        uint8_t* p = px + (((size_t)(g / 16) * DBG_FONT_H + y) * AW + (size_t)(g % 16) * DBG_FONT_W + x) * 4;
                        p[0] = p[1] = p[2] = p[3] = 255;
                    }
        a->width = AW, a->height = AH, a->rgba = px;
        rsx_texture_made(a);
    }
    return a->backend ? a : NULL;
}

/* A small UI for screens of the host's own (the first start's setup screen): rectangles with a top-to-bottom gradient
   and text, placed on a 1280x720 canvas scaled to the frame, collected during a frame (render_ui_*) and drawn when it is
   shown, in place of the debug overlay. */
typedef struct UiPrim {
    int text, image;
    float x0, y0, x1, y1, size, s0, t0, s1, t1;
    uint32_t c0, c1, c2, c3;
    int align;
    RTexture* tex;
    char s[96];
} UiPrim;
#define UI_MAX 3072
static UiPrim gUi[UI_MAX];
static int gUiCount;
void render_ui_rect(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom) {
    if (gUiCount == UI_MAX) return;
    UiPrim* u = &gUi[gUiCount++];
    memset(u, 0, sizeof(*u));
    u->x0 = x0, u->y0 = y0, u->x1 = x1, u->y1 = y1, u->c0 = top, u->c1 = bottom;
}
/* `size`: a glyph's height in canvas pixels (the font is 8 x 16); align 0 left of x, 1 centred on x, 2 right of x. */
void render_ui_text(float x, float y, float size, uint32_t rgba, int align, const char* s) {
    if (gUiCount == UI_MAX) return;
    UiPrim* u = &gUi[gUiCount++];
    memset(u, 0, sizeof(*u));
    u->text = 1, u->x0 = x, u->y0 = y, u->size = size, u->c0 = rgba, u->align = align;
    snprintf(u->s, sizeof(u->s), "%s", s);
}
/* The setup screen's own pictures (setup_ui.c): a quad in the OUTPUT's pixels (not the 1280x720 canvas), `tex` (NULL:
   colour only) from s0,t0 to s1,t1, a colour per corner (top-left, top-right, bottom-left, bottom-right; RGBA). */
void render_ui_image(RTexture* tex, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1,
                     uint32_t tl, uint32_t tr, uint32_t bl, uint32_t br) {
    if (gUiCount == UI_MAX) return;
    UiPrim* u = &gUi[gUiCount++];
    memset(u, 0, sizeof(*u));
    u->image = 1, u->tex = tex, u->x0 = x0, u->y0 = y0, u->x1 = x1, u->y1 = y1, u->s0 = s0, u->t0 = t0, u->s1 = s1, u->t1 = t1;
    u->c0 = tl, u->c1 = tr, u->c2 = bl, u->c3 = br;
}
/* The output the UI is drawn on: its pixels and whether the TV is 4:3 (only SD modes can be; HD is always 16:9). */
void render_ui_output(uint32_t* w, uint32_t* h, int* is43) {
    *w = gOutW, *h = gOutH;
    *is43 = gOutH <= 576 && gAspect == VIDEO_ASPECT_4_3;
}
/* Textures of the setup screen's own: up to the RSX now (the rgba is freed), and dropped when the screen ends. */
int render_ui_upload(RTexture* t) { rsx_texture_made(t); return t->backend != NULL; }
void render_ui_drop(RTexture* t) { rsx_texture_dropped(t); }
/* The output mode for now only (0 480, 1 720, 2 1080), not saved: the setup screen shows itself at 1080p and gives the
   saved mode (720p unless changed in the settings) back before the game. Applied at the next frame's start. */
int render_rsx_output_now(int index) {
    static const uint8_t kModes3[3] = {VIDEO_RESOLUTION_480, VIDEO_RESOLUTION_720, VIDEO_RESOLUTION_1080};
    if (index < 0 || index > 2) return 0;
    if (videoGetResolutionAvailability(VIDEO_PRIMARY, kModes3[index], VIDEO_ASPECT_AUTO, 0) != 1) return 0;
    gOutWanted = index;
    return 1;
}
int render_rsx_output_index(void) { return gOutIdx; }
static void rgba_f(uint32_t c, float* f) { f[0] = (c >> 24) / 255.0f, f[1] = (c >> 16 & 255) / 255.0f, f[2] = (c >> 8 & 255) / 255.0f, f[3] = (c & 255) / 255.0f; }
static void ui_draw(void) {
    if (!gUiCount) return;
    RTexture* atlas = font_atlas();
    static RVertex* v;
    static uint32_t cap;
    uint32_t need = 0;
    for (int i = 0; i < gUiCount; i++) need += gUi[i].text ? 6u * (uint32_t)strlen(gUi[i].s) : 6u;
    need += 6;
    if (need > cap) cap = need, v = (RVertex*)realloc(v, sizeof(RVertex) * cap);
    if (!v) { gUiCount = 0; return; }
    const float sx = (float)W / 1280.0f, sy = (float)H / 720.0f;
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.blend.op = 1, d.blend.src = 4, d.blend.dst = 5;
    d.blend.color_write = 1;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    d.site_pixel = 0xFF;
    const int mode = gDebugMode;
    gDebugMode = 1, gTestDraw = 1;
    /* in order, each run of rectangles, of text or of pictures with one texture one draw, so later ones lie over earlier ones */
    for (int i = 0; i < gUiCount;) {
        const int text = gUi[i].text, image = gUi[i].image;
        RTexture* tex = gUi[i].tex;
        uint32_t count = 0;
        for (; i < gUiCount && gUi[i].text == text && gUi[i].image == image && gUi[i].tex == tex; i++) {
            const UiPrim* u = &gUi[i];
            float a[4], b[4];
            rgba_f(u->c0, a), rgba_f(u->c1, b);
            if (image) {
                float c[4], e[4];
                rgba_f(u->c2, c), rgba_f(u->c3, e);
                quad(v + count, u->x0, u->y0, u->x1, u->y1, u->s0, u->t0, u->s1, u->t1, a);
                /* quad's corners: 0 tl, 1 tr, 2 br, 3 tl, 4 br, 5 bl */
                memcpy(v[count + 1].v.color, b, sizeof(b));
                memcpy(v[count + 2].v.color, e, sizeof(e)), memcpy(v[count + 4].v.color, e, sizeof(e));
                memcpy(v[count + 5].v.color, c, sizeof(c));
                count += 6;
                continue;
            }
            if (!text) {
                quad(v + count, u->x0 * sx, u->y0 * sy, u->x1 * sx, u->y1 * sy, 0, 0, 1, 1, a);
                /* the bottom corners (the quad's 3rd, 5th and 6th vertices) take the bottom colour */
                memcpy(v[count + 2].v.color, b, sizeof(b)), memcpy(v[count + 4].v.color, b, sizeof(b)), memcpy(v[count + 5].v.color, b, sizeof(b));
                count += 6;
                continue;
            }
            const float ch = u->size, cw = ch * 0.5f, len = (float)strlen(u->s) * cw;
            float x = u->align == 1 ? u->x0 - len * 0.5f : u->align == 2 ? u->x0 - len : u->x0;
            for (int c = 0; u->s[c]; c++, x += cw) {
                const int g = (unsigned char)u->s[c] - 32;
                if (g <= 0 || g >= 95) continue;
                const float s0 = (float)(g % 16) / 16.0f, t0 = (float)(g / 16) / 6.0f;
                quad(v + count, x * sx, u->y0 * sy, (x + cw) * sx, (u->y0 + ch) * sy, s0, t0, s0 + 1.0f / 16.0f, t0 + 1.0f / 6.0f, a);
                count += 6;
            }
        }
        if (!count || (text && !atlas) || (image && tex && !tex->backend)) continue;
        memset(&d.maps[0], 0, sizeof(d.maps[0]));
        d.vertices = v, d.vertex_count = count, d.map_count = text || (image && tex) ? 1 : 0;
        if (text) d.maps[0].texture = atlas, d.maps[0].linear = 1;
        if (image && tex) d.maps[0].texture = tex, d.maps[0].linear = 1, d.maps[0].min_linear = 1;
        rsx_draw(&d);
    }
    gTestDraw = 0, gDebugMode = mode;
    gUiCount = 0;
}

static void debug_overlay(void) {
    static char lines[36][64]; /* the menu has 22 rows under 4-7 lines of stats */
    int highlight;
    if (gUiCount) { ui_draw(); return; } /* a host screen of its own instead */
    const int n = debug_lines(lines, 36, &highlight);
    if (n == 0) return;
    RTexture* atlasp = font_atlas();
    if (!atlasp) return;
    /* Text a little larger on big screens: a glyph cell of 8x16 at 720 lines, scaled with the height. */
    const float scale = H >= 1000 ? 1.75f : H >= 700 ? 1.25f : 1.0f, cw = DBG_FONT_W * scale, ch = DBG_FONT_H * scale; /* ~35 lines */
    int longest = 0;
    for (int i = 0; i < n; i++) longest = (int)strlen(lines[i]) > longest ? (int)strlen(lines[i]) : longest;
    static RVertex* v;
    static uint32_t cap;
    const uint32_t need = 6u * (uint32_t)(2 + n * 64);
    if (need > cap) cap = need, v = (RVertex*)realloc(v, sizeof(RVertex) * cap);
    if (!v) return;
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.blend.op = 1, d.blend.src = 4, d.blend.dst = 5; /* src alpha, 1 - src alpha */
    d.blend.color_write = 1;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    d.site_pixel = 0xFF;
    const float x0 = 16.0f * scale, y0 = 16.0f * scale;
    /* The box (the white texture), and the chosen row's bar. */
    const float box[4] = {0.0f, 0.0f, 0.0f, 0.6f}, bar[4] = {0.2f, 0.4f, 0.9f, 0.8f};
    uint32_t count = 0;
    quad(v + count, x0 - 6 * scale, y0 - 4 * scale, x0 + longest * cw + 6 * scale, y0 + n * ch + 4 * scale, 0, 0, 1, 1, box), count += 6;
    if (highlight >= 0) quad(v + count, x0 - 6 * scale, y0 + highlight * ch, x0 + longest * cw + 6 * scale, y0 + (highlight + 1) * ch, 0, 0, 1, 1, bar), count += 6;
    d.vertices = v, d.vertex_count = count, d.map_count = 0;
    const int mode = gDebugMode;
    gDebugMode = 1;
    gTestDraw = 1;
    rsx_draw(&d);
    /* The text. */
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    count = 0;
    for (int i = 0; i < n; i++)
        for (int c = 0; lines[i][c]; c++) {
            const int g = (unsigned char)lines[i][c] - 32;
            if (g <= 0 || g >= 95) continue;
            const float s = (float)(g % 16) / 16.0f, tt = (float)(g / 16) / 6.0f;
            quad(v + count, x0 + c * cw, y0 + i * ch, x0 + (c + 1) * cw, y0 + (i + 1) * ch, s, tt, s + 1.0f / 16.0f, tt + 1.0f / 6.0f, white);
            count += 6;
        }
    d.vertices = v, d.vertex_count = count, d.map_count = 1;
    d.maps[0].texture = atlasp, d.maps[0].linear = 0;
    rsx_draw(&d);
    gTestDraw = 0;
    gDebugMode = mode;
}

/* The internal frame scaled onto the output's display buffer (filtered quad, the basic program); the surface is left
   on the display buffer for the overlay. */
static void present_scaled(void) {
    flush_cpu_batch();
    static GpuTexture frame;
    static RTexture frameTex;
    frame.image = (gcmTexture){0};
    frame.image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    frame.image.mipmap = 1;
    frame.image.dimension = GCM_TEXTURE_DIMS_2D;
    frame.image.location = GCM_LOCATION_RSX;
    frame.image.depth = 1;
    frame.image.width = (u16)gFrameW, frame.image.height = (u16)gFrameH, frame.image.pitch = gFramePitch;
    frame.image.offset = gColorOffset[gCurrent];
    frame.image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                        (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                        (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                        (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                        (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    frameTex.width = gFrameW, frameTex.height = gFrameH, frameTex.backend = &frame;
    W = gOutW, H = gOutH;
    gSurfaceOffset = gDispOffset[gCurrent], gSurfacePitch = gOutPitch;
    gTargetDepthOffset = gDispDepthOffset, gTargetDepthPitch = gOutPitch;
    set_surface();
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    static RVertex v[6];
    const float white[4] = {1, 1, 1, 1};
    quad(v, 0.0f, 0.0f, (float)W, (float)H, 0.0f, 0.0f, 1.0f, 1.0f, white);
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.vertices = v, d.vertex_count = 6, d.map_count = 1;
    d.maps[0].texture = &frameTex, d.maps[0].linear = 1, d.maps[0].min_linear = 1;
    d.blend.color_write = d.blend.alpha_write = 1;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    d.site_pixel = 0xFF;
    const int mode = gDebugMode;
    gDebugMode = 1;
    gTestDraw = 1;
    gInOverlay = 1; /* not one of the frame's draws (the draw finder) */
    rsx_draw(&d);
    gInOverlay = 0;
    gTestDraw = 0;
    gDebugMode = mode;
    flush_cpu_batch();
}

/* opt rendersample 1 (2026-12-29, diagnostics): a thread reads the renderer's step (RENDER_AT) every 0.5 ms; a spike
   line then names the steps the frame spent its time in. */
#include <sys/thread.h>
static struct { const char* what; uint32_t n, a, b; } gSamples[64];
static struct { const char* what; const char* svc; uint32_t n; } gStalls[16];
static struct { const char* what; uint32_t n; } gStallOut[8], gStallLoad[8];
static uint32_t gStallSound;
static void sampler_main(void* arg) {
    (void)arg;
    for (;;) {
        sysUsleep(500);
        if (!gRenderSample) { sysUsleep(20000); continue; }
        if (gSampleReset) { memset(gSamples, 0, sizeof(gSamples)); memset(gStalls, 0, sizeof(gStalls)); memset(gStallOut, 0, sizeof(gStallOut)); memset(gStallLoad, 0, sizeof(gStallLoad)); gStallSound = 0; gSampleReset = 0; }
        const char* w = gRenderWhere;
        uint32_t k;
        for (k = 0; k < 64 && gSamples[k].what && gSamples[k].what != w; k++) {}
        if (k < 64) gSamples[k].what = w, gSamples[k].n++, gSamples[k].a = gRenderWhereA, gSamples[k].b = gRenderWhereB;
        /* the render thread not moving since the last sample: what the game thread last asked the host for */
        static uint32_t sSteps;
        const uint32_t steps = gRenderSteps;
        if (steps == sSteps) {
            extern const char* volatile gSvcLast;
            extern volatile int gInSoundFrame;
            extern volatile const char* gOutState;
            extern volatile const char* gLoadState;
            const char* g = gSvcLast;
            if (gInSoundFrame) gStallSound++;
            if (gOutState) for (k = 0; k < 8 && gStallOut[k].what && gStallOut[k].what != (const char*)gOutState; k++) {}
            if (k < 8) gStallOut[k].what = (const char*)gOutState, gStallOut[k].n++;
            for (k = 0; k < 8 && gStallLoad[k].what && gStallLoad[k].what != (const char*)gLoadState; k++) {}
            if (k < 8) gStallLoad[k].what = (const char*)gLoadState, gStallLoad[k].n++;
            for (k = 0; k < 16 && gStalls[k].what && (gStalls[k].what != w || gStalls[k].svc != g); k++) {}
            if (k < 16) gStalls[k].what = w, gStalls[k].svc = g, gStalls[k].n++;
        }
        sSteps = steps;
    }
}
static void sampler_line(void) {
    static int started;
    if (!started) { static sys_ppu_thread_t t; started = 1; sysThreadCreate(&t, sampler_main, NULL, 500, 16 * 1024, 0, (char*)"smg-sample"); return; }
    char line[1800];
    int n = snprintf(line, sizeof(line), "[spike-steps]");
    for (int pass = 0; pass < (gRenderSample == 2 ? 14 : 6); pass++) {
        uint32_t best = 0, bk = 99;
        for (uint32_t k = 0; k < 64; k++) if (gSamples[k].what && gSamples[k].n > best) best = gSamples[k].n, bk = k;
        if (bk == 99) break;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %.1f ms %s [%u, %u];", best * 0.5, gSamples[bk].what, gSamples[bk].a, gSamples[bk].b);
        gSamples[bk].n = 0;
        if (n > (int)sizeof(line) - 80) break;
    }
    smg_log("%s\n", line);
    n = snprintf(line, sizeof(line), "[spike-stalls] render thread not moving:");
    for (int pass = 0; pass < 5; pass++) {
        uint32_t best = 0, bk = 99;
        for (uint32_t k = 0; k < 16; k++) if (gStalls[k].what && gStalls[k].n > best) best = gStalls[k].n, bk = k;
        if (bk == 99) break;
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %.1f ms at %s, game thread's last host call %s;", best * 0.5, gStalls[bk].what,
                      gStalls[bk].svc ? gStalls[bk].svc : "?");
        gStalls[bk].n = 0;
        if (n > (int)sizeof(line) - 120) break;
    }
    smg_log("%s\n", line);
    n = snprintf(line, sizeof(line), "[spike-stalls] meanwhile: a game sound frame running %.1f ms; sound output", gStallSound * 0.5);
    for (uint32_t k = 0; k < 8 && gStallOut[k].what; k++) n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %.1f ms,", gStallOut[k].what, gStallOut[k].n * 0.5);
    n += snprintf(line + n, sizeof(line) - (size_t)n, "; sound loader");
    for (uint32_t k = 0; k < 8 && gStallLoad[k].what; k++) n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %.1f ms,", gStallLoad[k].what, gStallLoad[k].n * 0.5);
    smg_log("%s\n", line);
}

static void rsx_show(uint32_t frame) {
    if (gSpikeFrameStart) {
        const uint64_t dt = smg_now_ns() - gSpikeFrameStart;
        static uint32_t sSpikes;
        if (dt > 25000000ull && sSpikes < 200) { /* 40 ms until 2026-12-29: a 37.7 ms frame went unexplained */
            sSpikes++;
            smg_log("[spike] render frame %u %.1f ms: textures made %.1f ms (%u, slowest %.1f ms %ux%u layout %u: decoding %.1f, resizing %.1f), meshes copied %.1f ms (%u), "
                    "the rest %.1f ms (frame start: CPU batch %.1f, encoder finish %.1f, waiting for the RSX's frame %.1f; program loads %.1f ms, %u; command ring full %.1f ms)\n", gFrames, dt / 1e6, gSpikeTexNs / 1e6, gSpikeTexCount, gSpikeTexBig / 1e3, gSpikeTexBigW,
                    gSpikeTexBigH, gSpikeTexBigFmt, gSpikeTexBigDec / 1e3, gSpikeTexBigPow / 1e3, gSpikeMeshNs / 1e6, gSpikeMeshCount, (dt - gSpikeTexNs - gSpikeMeshNs) / 1e6,
                    gSpikeBatchNs / 1e6, gSpikeEncNs / 1e6, gSpikeFlipNs / 1e6, gSpikeProgNs / 1e6, gSpikeProgCount, gFragWaitFrameNs / 1e6);
            if (gRenderSample) sampler_line();
        }
    }
    bloom_release(); /* a hold the frame never drew its bloom for: the scene's surface again */
    bloom_service();
    flush_cpu_batch();
    enc_finish(); /* the frame's rows and material constants are the core's again after this */
    if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
    (void)frame;
    test_pattern();
    gDbg.draws = gDrawsThisFrame, gDbg.vertices = gVertCursor;
    render_rsx_pass_stamp(10, 0, 0);
    if (gScaled) present_scaled(); /* the frame onto the output's buffer; the overlay after, at the output's size */
    gInOverlay = 1;
    debug_overlay();
    gInOverlay = 0;
    flush_cpu_batch();
    if (gScaled) {
        W = gFrameW, H = gFrameH, gTargetDepthPitch = 0;
        gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    }
    skin_async_check(gSkinTailAt[(gFrames + 1) & 1]); /* the previous frame's jobs */
    gSkinTailAt[gFrames & 1] = skin_async_tail();
    gpuprof_end();
    if (gLabStamps) lab_stamp((gFrames & 7) * 2 + 1);
    rsxSetWriteBackendLabel(ctx, FRAME_LABEL, gFrames); /* written once the RSX has drawn this frame */
    if (gNumBuf == 3) {
        gcmSetWaitFlip(ctx); /* the flip before is shown: the buffer the next frame draws into is off the screen */
        if (gcmSetFlip(ctx, gCurrent) == 0) {
            mesh_async_fence(); rsxFlushBuffer(ctx);
            gFlipPending = 1;
        }
        gFb3Frames++;
    } else if (gcmSetFlip(ctx, gCurrent) == 0) {
        gcmSetWaitFlip(ctx);
        mesh_async_fence(); rsxFlushBuffer(ctx);
        gFlipPending = 1;
    }
    if (gSwapReady) {
        /* the next frame's picture: not one of the last two shown (the RSX waits for the one before each flip), not one the
           pool's targets hold; of the five that leaves one */
        gFinalBefore = gLastFinal, gLastFinal = (uint32_t)gCurrent;
        int next = -1;
        for (int i = 0; i < 5 && next < 0; i++)
            if ((uint32_t)i != gLastFinal && (uint32_t)i != gFinalBefore && i != gPoolId[0] && i != gPoolId[1]) next = i;
        gCurrent = next >= 0 ? next : 0;
    } else {
        gCurrent = (gCurrent + 1) % gNumBuf;
    }
}

/* Caller has stopped command production. Poll the existing frame fence with a
   deadline; no new wait-flip command and no unbounded rsxFinish on the exit path. */
int render_rsx_shutdown(void) {
    flush_cpu_batch();
    if (!ctx) return 1;
    gcmSetFlipHandler(NULL);
    mesh_async_fence(); rsxFlushBuffer(ctx);
    if (!gFrameLabel || !gFrames) return 1;
    const uint64_t until = sysGetSystemTime() + 500000;
    while ((int32_t)(*gFrameLabel - gFrames) < 0) {
        if (sysGetSystemTime() >= until) return 0;
        usleep(1000);
    }
    return 1;
}

/* RSX memory this backend holds, for the log. */
void render_rsx_stats(char* out, unsigned size) {
    static uint64_t lastRateUs;
    static uint32_t lastCompleted;
    const uint64_t rateUs = sysGetSystemTime();
    const uint32_t completed = gFrameLabel ? *gFrameLabel : 0;
    if (lastRateUs && rateUs > lastRateUs)
        smg_log("[rsx-rate] %.1f completed render fps over %.2f s (%u frames); vsync %d\n",
            (double)(uint32_t)(completed - lastCompleted) * 1e6 / (double)(rateUs - lastRateUs),
            (double)(rateUs - lastRateUs) / 1e6, (uint32_t)(completed - lastCompleted), gVsync);
    lastRateUs = rateUs, lastCompleted = completed;
    smg_log("[rsx] pixel programs since the last report: %u site vertex, %u no CPU vertex, %u site pixel, %u not in the pack, "
            "%u load failed, %u loaded\n", gProgNotes[0], gProgNotes[1], gProgNotes[2], gProgNotes[3], gProgNotes[4], gProgNotes[5]);
    for (int w = 0; w < 5; w++)
        for (int k = 0; k < 4 && gProgFirst[w][k]; k++) smg_log("[rsx]   reason %d: %016llx\n", w, (unsigned long long)gProgFirst[w][k]);
    memset(gProgNotes, 0, sizeof(gProgNotes));
    smg_log("[rsx] vertex programs on the RSX: %u meshes kept (%u KB uploaded in all), %u vertices this frame\n", gMeshCopyCount,
            gMeshUploadKB, gGpuVertices);
    smg_log("[state-cache] state %u sent/%u skipped, textures %u sent/%u skipped, constants %u/%u rows uploaded\n",
        gStateSent, gStateSkipped, gTextureSent, gTextureSkipped, gConstSent, gConstSeen);
    gStateSent = gStateSkipped = gTextureSent = gTextureSkipped = gConstSent = gConstSeen = 0;
    smg_log("[hybrid-cache] %u KB of %u KB, %u hits, %u misses, %u evictions\n",
            gInputBytes >> 10, INPUT_CACHE_BYTES >> 10, gInputHits, gInputMisses, gInputEvictions);
    gInputHits = gInputMisses = gInputEvictions = 0;
    smg_log("[submission] vertex binds %u sent/%u skipped; CPU stream %llu/%llu KB written\n",
        gVertexBindSent,gVertexBindSkipped,(unsigned long long)(gStreamNewBytes>>10),(unsigned long long)(gStreamOldBytes>>10));
    gVertexBindSent=gVertexBindSkipped=0;gStreamOldBytes=gStreamNewBytes=0;
    smg_log("[backend-cost] %u sampled draws %.3f ms CPU each (inclusive); command callbacks %.2f ms total %.3f ms max; probe encode %.2f ms total; frame fence %.2f ms total\n",
        gDrawSampleCount,gDrawSampleCount?(double)gDrawSampleNs/1e6/gDrawSampleCount:0,
        (double)gSysCallbackNs/1e6,(double)gSysCallbackMaxNs/1e6,(double)gProbeEncodeNs/1e6,(double)gGpuWaitUs/1000);
    skin_async_stats();
    { extern void smg_rays_stats(void); smg_rays_stats(); }
    enc_stats();
    { extern void smg_pose_stats(void); smg_pose_stats(); }
    smg_log("[skin-draws] %u skinned draws %u vertices placed by the skinning SPU\n", gSkinDraws, gSkinVertices);
    if (gBloomHolds || gBloomNormals || gBloomSimples || gBloomRefused)
        smg_log("[bloom] %u holds, %u normal and %u simple blooms drawn, %u refused; %u fills cleared; %u passes, %.3f ms of the render thread a bloom\n", gBloomHolds, gBloomNormals, gBloomSimples, gBloomRefused,
                gBloomFillsCleared, gBloomPasses, (gBloomNormals + gBloomSimples) ? (double)gBloomPpuNs / 1e6 / (gBloomNormals + gBloomSimples) : 0.0);
    gBloomHolds = gBloomNormals = gBloomSimples = gBloomRefused = 0, gBloomPasses = 0, gBloomPpuNs = 0, gBloomFillsCleared = 0;
    gSkinDraws = gSkinVertices = 0;
    smg_log("[vp-cache] %u program switches without upload, %u uploads, %u wraps of the 512 slots\n",gVpSwitches,gVpUploads,gVpResets);
    gVpSwitches=gVpUploads=gVpResets=0;
    if(gDrawSampleCount){const double n_=gDrawSampleCount*1e3;smg_log("[draw-cost] per sampled draw (us): program %.1f, mesh lookup %.1f, skinned placement %.1f, vertex program bind %.1f, constants %.1f, attributes/CPU vertices %.1f, textures+scissor %.1f, submit %.1f\n",
        gDrawCostNs[0]/n_,gDrawCostNs[1]/n_,gDrawCostNs[2]/n_,gDrawCostNs[3]/n_,gDrawCostNs[4]/n_,gDrawCostNs[5]/n_,gDrawCostNs[6]/n_,gDrawCostNs[7]/n_);}
    memset(gDrawCostNs,0,sizeof(gDrawCostNs));
    gDrawSampleNs=gSysCallbackNs=gSysCallbackMaxNs=gProbeEncodeNs=0;gDrawSampleCount=0;
    smg_log("[fragment-bind] %u full %u address-only %u skipped since report\n",gFragmentBindSent,gFragmentBindAddress,gFragmentBindSkipped);
    gFragmentBindSent=gFragmentBindAddress=gFragmentBindSkipped=0;
    smg_log("[mesh-stream] static vertices %llu/%llu KB; indices %llu/%llu KB uploaded since report\n",
        (unsigned long long)(gGpuPackedBytes>>10),(unsigned long long)(gGpuLegacyBytes>>10),
        (unsigned long long)(gGpuIndexBytes>>10),(unsigned long long)(gGpuLegacyIndexBytes>>10));
    gGpuPackedBytes=gGpuLegacyBytes=gGpuIndexBytes=gGpuLegacyIndexBytes=0;
    smg_log("[vertex-plans] %u programs %u KB metadata (128 KB cap)\n",gVertexPlanCount,gVertexPlanBytes>>10);
    smg_log("[draw-merge] %u logical draws (%u vertices) appended; %u unindexed groups submitted since report\n",gCpuBatchMerged,gCpuBatchMergedVertices,gCpuBatchGroups);
    gCpuBatchMerged=gCpuBatchMergedVertices=gCpuBatchGroups=0;
    spu_jobs_stats();
    fp_cache_stats();
    smg_log("[upload] %u copies by the RSX (%.1f MB), %u written by the PPU, %u ring wraps; %.2f ms PPU preparing uploads; %u L8 textures in one pass, %u swizzled by tiles; %u waits for the RSX's copies, %.2f ms; %u textures made %.2f ms (decoding %.2f, resizing %.2f, RSX allocations %.2f ms), drops %.2f ms, %u RSX frees %.2f ms; %u blocks reused; %u resized by the RSX (%.2f ms); %u swizzled by the RSX; %u LA8 as G8B8 (%u L8 as linear B8); overflow %u copies %.1f MB, %u blocks taken, %u refused, held %u KB; %u meshes (%u vertices) copied as words\n",
            gStagedCopies,(double)gStagedBytes/1048576.0,gDirectCopies,gStageWraps,(double)gUploadPrepNs/1e6,gL8Fast,gSwizTiled,gStageWaits,(double)gStageWaitNs/1e6,
            gTexMadeCount,(double)gTexMadeNs/1e6,(double)gTexDecodeNs/1e6,(double)gTexPow2Ns/1e6,(double)gTexAllocNs/1e6,(double)gTexDropNs/1e6,gTexFrees,(double)gTexFreeNs/1e6,gRecycleHits,gNpotBlits,(double)gNpotNs/1e6,gSwizRsxCount,gNativeLumCount,gNativeL8Count,gOverUses,(double)gOverBytes/1048576.0,gOverAllocs,gOverFails,gOverSize>>10,gFetchWordsMeshes,gFetchWordsVertices);
    gTexMadeCount=gTexFrees=gRecycleHits=gNpotBlits=gSwizRsxCount=gNativeLumCount=gNativeL8Count=0;gOverUses=gOverAllocs=gOverFails=0;gFetchWordsMeshes=gFetchWordsVertices=0;
    smg_log("[mesh-copy] %u copies, %u vertices %u indices: places %.2f ms, vertices %.2f, indices %.2f, table %.2f\n", gMcCount, gMcVerts, gMcIdx,
            (double)gMcAllocNs/1e6, (double)gMcVertNs/1e6, (double)gMcIndexNs/1e6, (double)gMcTableNs/1e6);
    gMcAllocNs=gMcVertNs=gMcIndexNs=gMcTableNs=0;gMcCount=gMcVerts=gMcIdx=0;gOverBytes=0;gNpotNs=0;
    { char vb[256]; vram_stats(vb, sizeof(vb)); smg_log("%s\n", vb); }gTexMadeNs=gTexAllocNs=gTexDropNs=gTexFreeNs=gTexDecodeNs=gTexPow2Ns=0;
    gStagedCopies=gDirectCopies=gStageWraps=0;gL8Fast=0;gSwizTiled=0;gStageWaits=0;gStageWaitNs=0;gStagedBytes=0;gUploadPrepNs=0;
    smg_log("[written] %u draws with a written material's own pixel stage, %u vertices through its PPU vertex stage, %u draws %u vertices through its RSX vertex program\n",
            gWrittenDraws, gWrittenVertices, gWrittenGpuDraws, gWrittenGpuVertices);
    gWrittenDraws = 0, gWrittenVertices = 0, gWrittenGpuDraws = 0, gWrittenGpuVertices = 0;
    smg_log("[raw-ring] %u ring draws (%u records) read by the RSX as written, %u placed instead (identity matrix), %u left out (four coordinate sets, no room on that route); %.1f MB through 16-byte stores; %u from main memory, %u found it full\n",
            gRawDraws, gRawVertices, gRawFallbacks, gTex3Left, (double)gVecStoreBytes / 1048576.0, gRawMainDraws, gRawMainFull);
    if (gRawBatchStarted)
        smg_log("[raw-batch] %u batches started, %u draws joined them, %u drawn\n", gRawBatchStarted, gRawBatchJoined, gRawBatchFlushes);
    gRawBatchStarted = gRawBatchJoined = gRawBatchFlushes = 0;
    if (gRawMergeSeen)
        smg_log("[raw-merge] %u raw ring draws counted: %u could join the raw draw before them; kept apart by their rows %u, pixel rows %u, "
                "state %u, program or layout %u\n", gRawMergeSeen, gRawMergeable, gRawMergeRows, gRawMergePixel, gRawMergeState, gRawMergeOther);
    gRawMergeSeen = gRawMergeable = gRawMergeRows = gRawMergePixel = gRawMergeState = gRawMergeOther = 0;
    gTex3Left = 0;
    gRawDraws = gRawVertices = gRawFallbacks = 0, gVecStoreBytes = 0;
    {
        extern uint32_t gDxtEncoded, gDxtEncodedKB, gDxtEncodeUs, gWideVertices, gSiteMeshDraws, gSiteSkipped, gTargetsFreed;
        smg_log("[dxt] %u textures uploaded compressed (%u KB); %u encoded from RGBA at registration (%u KB, %.1f ms); "
                "%u widened corners, %u site-mesh draws (%u left out: no RSX program), %u targets freed since report\n", gDxtUploads, gDxtBytes >> 10, gDxtEncoded, gDxtEncodedKB,
                gDxtEncodeUs / 1000.0, gWideVertices, gSiteMeshDraws, gSiteSkipped, gTargetsFreed);
        gDxtUploads = gDxtBytes = 0, gDxtEncoded = gDxtEncodedKB = gDxtEncodeUs = 0, gWideVertices = gSiteMeshDraws = gSiteSkipped = gTargetsFreed = 0;
        extern uint32_t gDxtSpuBlocks, gDxtSpuLaunches, gDxtSpuBusy, gDxtCheckGood, gDxtCheckBad;
        extern uint64_t gDxtSpuNs;
        smg_log("[dxt-spu] %u blocks encoded by the SPU workers in %u launches (%.1f ms waited on the game thread); %u levels on the PPU "
                "(pool busy); check: %u levels the same, %u different\n", gDxtSpuBlocks, gDxtSpuLaunches, gDxtSpuNs / 1e6, gDxtSpuBusy, gDxtCheckGood, gDxtCheckBad);
        extern uint64_t gDxtSpuCompute, gDxtSpuDma;
        if (gDxtSpuCompute | gDxtSpuDma) smg_log("[dxt-spu] SPU time summed over the workers: encoding %.1f ms, waiting on DMA %.1f ms\n", gDxtSpuCompute / 79800.0, gDxtSpuDma / 79800.0);
        gDxtSpuCompute = gDxtSpuDma = 0;
        gDxtSpuBlocks = gDxtSpuLaunches = gDxtSpuBusy = gDxtCheckGood = gDxtCheckBad = 0, gDxtSpuNs = 0;
        extern uint32_t gWarmMade, gWarmNs;
        smg_log("[warm] %u textures made before their first draw (%.1f ms); %u mesh copies waited for a later frame since report\n",
                gWarmMade, gWarmNs / 1000.0, gMeshDeferred);
        gWarmMade = gWarmNs = 0, gMeshDeferred = 0;
    }
    smg_log("[arena] %u meshes into shared vertex buffers, %u on their own; attribute binds %u sent %u skipped\n", gArenaHits, gArenaMisses,
            gVertexBindSent, gVertexBindSkipped);
    gArenaHits = gArenaMisses = 0;
    smg_log("[material-fix] waterfall %u river %u refraction %u glare-mask %u sun %u draws\n",gMaterialFixDraws[0],gMaterialFixDraws[1],gMaterialFixDraws[2],gMaterialFixDraws[3],gMaterialFixDraws[4]);
    smg_log("[screen-copy] %u draws read a screen copy by the pixel's screen place\n",gScreenPicks);gScreenPicks=0;
    smg_log("[projected] %u draws of projected-texgen vertex programs sent to the CPU (debug \"Projected texgen\")\n",gProjCpuDraws);gProjCpuDraws=0;
    memset(gMaterialFixDraws,0,sizeof(gMaterialFixDraws));
    smg_log("[authored-mips] %u original image levels uploaded since report; %u textures made with mip levels (rgbamips %d), %u of them streamed; %u draws' textures read with the cook's levels (enhmips %d); %u projected pairs joined (pcfix %d)\n",gAuthoredMipLevels,gRgbaMipTextures,gRgbaMips,gMipStreamed,gEnhReads,gEnhMips,gPcPairs,gPcFix);gAuthoredMipLevels=0;gRgbaMipTextures=0;gMipStreamed=0;gEnhReads=0;
    smg_log("[particles] %u simple fast draws, %u by their case's program (%u slim, %u band since boot), %u full draws since report\n",gParticleFast,gParticleCase,gParticleSlim,gPartBandDraws,gParticleFull);
    smg_log("[part-rsx] %u draws %u particles %u corners expanded by the RSX, %.2f ms PPU (rows and constants); %u refused since report\n",
            gPartRsxDraws, gPartRsxCount, gPartRsxVerts, (double)gPartRsxNs / 1e6, gPartRsxRefusals);
    gPartRsxDraws = gPartRsxCount = gPartRsxVerts = gPartRsxRefusals = 0, gPartRsxNs = 0;
    { extern void render_part_report(void); render_part_report(); }
    gParticleFast=gParticleFull=gParticleCase=gParticleSlim=0;
    if (gSwapReady && (gSwapCount || gSwapFallback)) smg_log("[takeswap] %u frames taken without a copy, %u copied (not a pool picture)\n", gSwapCount, gSwapFallback);
    gSwapCount = gSwapFallback = 0;
    smg_log("[screen-probe] %u queued %u completed %u skipped since report\n",gProbeQueued,gProbeCompleted,gProbeSkipped);
    gProbeQueued=gProbeCompleted=gProbeSkipped=0;
    smg_log("[flat-gpu] %u draws, %u vertices transformed from cached geometry since last report\n", gFlatDraws, gFlatVertices);
    gFlatDraws = gFlatVertices = 0;
    smg_log("[flat-animated] %u draws %u vertices via SPU/CPU placement and RSX flat shader since report\n",gFlatAnimatedDraws,gFlatAnimatedVertices);
    gFlatAnimatedDraws=gFlatAnimatedVertices=0;
    smg_log("[hybrid] %u draws, %u vertices placed then RSX-shaded, %.2f ms draw-time placement/upload since last report (batch prep separate)\n",
            gHybridDraws, gHybridVertices, (double)gHybridNs / 1e6);
    gHybridDraws = gHybridVertices = 0, gHybridNs = 0;
    smg_log("[rsx] command buffer: %u system callbacks; own ring %u wraps, %u waits\n", gSysCallbacks, gRingWraps, gRingWaits);
    smg_log("[zcull] %s: %u state changes with it on, %u invalidations since report; frame pitch %u, tiled %d\n", gZcBound ? (gZcullOff ? "bound, off" : "bound") : "not bound", gZcDraws, gZcInvalidates, gFramePitch, gTiled);
    gZcDraws = gZcInvalidates = 0;
    particle_census_report();
    flat_census_report();
    {
        static const char* const kn[8] = {"kept", "mesh", "placed mesh", "ring as written", "ring placed", "PPU vertices", "merged", "left out"};
        { extern int gNearClip; extern uint32_t gNearClipDraws, gSplitCutTris, gSplitKeptTris, gSplitMiss, gSplitOffscreen; smg_log("[nearclip] %u draws cut at the near plane by the PPU since report (nearclip %d); split: %u triangles cut on the PPU, %u on the RSX, %u off screen, %u classify misses\n", gNearClipDraws, gNearClip, gSplitCutTris, gSplitKeptTris, gSplitOffscreen, gSplitMiss); gNearClipDraws = 0, gSplitCutTris = 0, gSplitKeptTris = 0, gSplitOffscreen = 0; }
        smg_log("[site-kinds] site meshes since report: as written %u draws %u vertices; placed %u draws %u vertices; other %u draws\n", gSiteKindDraws[3], gSiteKindVerts[3],
                gSiteKindDraws[4], gSiteKindVerts[4], gSiteKindDraws[0] + gSiteKindDraws[1] + gSiteKindDraws[2] + gSiteKindDraws[5]);
        memset(gSiteKindDraws, 0, sizeof(gSiteKindDraws)), memset(gSiteKindVerts, 0, sizeof(gSiteKindVerts));
        char b[640];
        int at = 0;
        for (int k = 0; k < 8; k++)
            if (gKindDrawsRsx[k]) at += snprintf(b + at, sizeof(b) - (size_t)at, "%s%s %u draws %u vertices %.2f ms (%.1f us each)", at ? "; " : "", kn[k], gKindDrawsRsx[k],
                                                 gKindVertsRsx[k], (double)gKindNsRsx[k] / 1e6, (double)gKindNsRsx[k] / 1e3 / gKindDrawsRsx[k]);
        smg_log("[draw-kinds] over the timed frames since report (one in eight): %s\n", b);
        memset(gKindNsRsx, 0, sizeof(gKindNsRsx)), memset(gKindDrawsRsx, 0, sizeof(gKindDrawsRsx)), memset(gKindVertsRsx, 0, sizeof(gKindVertsRsx));
    }
    { extern uint32_t gMemoHits, gMemoKept;
      smg_log("[kept-draws] %u draws sent from their kept copy (%u with the backend's plan too), %u copies kept, %u plans made since report\n", gMemoHits, gPlanDraws, gMemoKept, gPlanMade);
      smg_log("[kept-runs] %u runs of kept draws in a row, %u draws of other kinds between them (%u kept draws)\n", gPlanRuns, gPlanOthers, gPlanDraws);
      gMemoHits = gMemoKept = 0, gPlanDraws = gPlanMade = 0, gPlanRuns = gPlanOthers = 0; }
    smg_log("[stencil] %u draws left out since report: they only zero a stencil that is zero, or draw only where it is set while it is zero\n", gStencilSkipped);
    gStencilSkipped = 0;
    { extern uint32_t gCopySkipped, gCopyMade, gCopyLate;
      smg_log("[fx] %u effect draws through their own case's program (blur: %u pairs of reads at most); frame copies: %u made, %u left out (nothing read them), %u made late\n",
              gFxDraws, gFxPairsMost, gCopyMade, gCopySkipped, gCopyLate);
      gFxDraws = 0, gCopyMade = gCopySkipped = 0; }
    { extern uint32_t gDepthClearsSkipped, gClearFills; smg_log("[depth-clear] %u depth clears left out (nothing after them reads depth); %u flat fills of alpha zero left out\n", gDepthClearsSkipped, gClearFills); gDepthClearsSkipped = gClearFills = 0;
      extern uint32_t gStencilBoxCut, gStencilBoxSkip, gStencilBoxWhole; smg_log("[stencil-box] %u stencil-tested draws cut to the box the stencil was written in, %u left out (nothing written), %u writes anywhere\n", gStencilBoxCut, gStencilBoxSkip, gStencilBoxWhole); gStencilBoxCut = gStencilBoxSkip = gStencilBoxWhole = 0;
      extern uint32_t gReadersCulled; smg_log("[copy-readers] %u off-screen readers of frame copies not counted\n", gReadersCulled); gReadersCulled = 0;
      smg_log("[bloom-box] %u blooms over the glow box (mean %u Kpx), %u with nothing glowing left out\n", gBloomBoxUsed, gBloomBoxUsed ? gBloomBoxArea / gBloomBoxUsed : 0, gBloomBoxEmpty); gBloomBoxUsed = gBloomBoxEmpty = gBloomBoxArea = 0;
      extern uint32_t gGlowWhy[6]; smg_log("[glow] whole-screen boxes: two holds %u, a clear %u, a loading pass %u, an unknown box %u, no end %u\n", gGlowWhy[1], gGlowWhy[2], gGlowWhy[3], gGlowWhy[4], gGlowWhy[5]); memset(gGlowWhy, 0, sizeof(gGlowWhy)); }
    smg_log("[rsx] waits for the RSX: %u frames, %.2f ms a frame on average\n", gGpuWaitFrames,
            gGpuWaitFrames ? (double)gGpuWaitUs / 1000.0 / (double)gGpuWaitFrames : 0.0);
    gGpuWaitUs = 0, gGpuWaitFrames = 0;
    snprintf(out, size, "rsx: %u uploads (%u KB), %u frees pending, program area %u KB of %u, %u vertices; at %s %u %u", gUploads,
             gUploadBytes >> 10, gFreeCount, gFpCursor >> 10, FP_RING >> 10, gVertCursor, gRenderWhere, gRenderWhereA, gRenderWhereB);
}

/* ---- texture targets: a colour surface each in RSX memory, sampled like any texture ---------------------------- */

int gTargetDepthOwn; /* debug: each texture target its own depth buffer (as before 2026-11-28) */
static void* gSharedDepth;
static size_t gSharedDepthBytes;
static uint32_t gSharedDepthOffset, gSharedDepthPitch;
/* Frame-sized texture targets in tiled memory. The game copies the frame into a target for its refracting materials (a
   full-screen pass, 1.9 ms at 1080p into a linear picture; a plain fill of the tiled frame takes 0.43 ms) and draws its
   effects through frame-sized targets. Two frame-sized pictures and the targets' shared depth buffer are made once at the
   start as tiled regions (tiles 3, 4 and 5; bound then, never under a frame in flight); a target of the frame's size takes
   a free one, others and later ones the linear memory as before. A changed internal size (debug) leaves the pool unused.
   USRDIR/no_tile1080 or opt targettileoff 1 (targets made after it): linear for all. */
int gTargetTileOff;
static uint32_t* gPoolBuf[TARGET_POOL];
static uint32_t gPoolOffset[TARGET_POOL], gPoolW, gPoolH, gPoolPitch, gPoolTaken;
/* TAKE_FRAME without a copy (opt takeswap 1, 2026-12-30): the game's "the frame so far is the target now, the next draw
   fills a new picture" (the water camera, Mario's frame ripple) took a full-screen copy (1.05 ms at 1080p) before its
   full-screen draw. The frame's picture and the pool picture the target holds are alike (frame size, pitch, tile), so
   they change places: the target samples what the frame drew, the frame goes on in the target's old picture. Both pool
   pictures are display buffers 3 and 4 from the start, so a frame that ends in one flips it; the next frame draws into
   the one picture left free. Only with three colour buffers shown as they are (not scaled) and both pool pictures. */
static void swap_ready_check(int made) {
    if (gSwapReady || gScaled || gNumBuf != 3 || made != TARGET_POOL || gOutPitch != gPoolPitch) return;
    for (int i = 0; i < TARGET_POOL; i++)
        if (gcmSetDisplayBuffer((uint32_t)(3 + i), gPoolOffset[i], gOutPitch, gOutW, gOutH) != 0) {
            smg_log("[rsx] takeswap: display buffer %d refused\n", 3 + i);
            return;
        }
    for (int i = 0; i < TARGET_POOL; i++)
        gColorBuf[3 + i] = gDispBuf[3 + i] = gPoolBuf[i], gColorOffset[3 + i] = gDispOffset[3 + i] = gPoolOffset[i], gPoolId[i] = (uint8_t)(3 + i);
    for (int i = 0; i < 5; i++) gSwapOrigBuf[i] = gColorBuf[i], gSwapOrigOff[i] = gColorOffset[i];
    gLastFinal = (uint32_t)(gCurrent + gNumBuf - 1) % (uint32_t)gNumBuf, gFinalBefore = (uint32_t)(gCurrent + gNumBuf - 2) % (uint32_t)gNumBuf;
    gSwapReady = 1;
    smg_log("[rsx] takeswap ready: five display buffers (3 colour, 2 pool)\n");
}
/* Before the buffers are freed or remade (rsx_resize): each picture back where it was made. */
static void swap_reset(void) {
    if (!gSwapReady) return;
    uint32_t* bufs[5];
    uint32_t offs[5];
    for (int i = 0; i < 5; i++) bufs[i] = gSwapOrigBuf[i], offs[i] = gSwapOrigOff[i];
    for (int i = 0; i < 5; i++) gColorBuf[i] = gDispBuf[i] = bufs[i], gColorOffset[i] = gDispOffset[i] = offs[i];
    for (int k = 0; k < TARGET_POOL; k++) {
        gPoolBuf[k] = bufs[3 + k], gPoolOffset[k] = offs[3 + k], gPoolId[k] = (uint8_t)(3 + k);
        if (gPoolHolder[k]) gPoolHolder[k]->pixels = bufs[3 + k], gPoolHolder[k]->image.offset = offs[3 + k];
    }
    gCurrent = 0, gSwapReady = 0;
    smg_log("[rsx] takeswap off (resize): pictures back in place\n");
}
static void target_pool_make(void) {
    const uint32_t pitch = frame_pitch(gFrameW);
    if (gTilePitchOff || gcmGetTiledPitchSize(pitch) != pitch) return;
    const uint32_t bytes = frame_bytes(gFrameW, gFrameH);
    int made = 0;
    for (int i = 0; i < TARGET_POOL; i++) {
        gPoolBuf[i] = (uint32_t*)rsxMemalign(65536, bytes);
        if (!gPoolBuf[i] || rsxAddressToOffset(gPoolBuf[i], &gPoolOffset[i]) ||
            gcmSetTileInfo((uint8_t)(3 + i), GCM_LOCATION_RSX, gPoolOffset[i], bytes, pitch, GCM_COMPMODE_DISABLED, 0, 0) != 0 || gcmBindTile((uint8_t)(3 + i)) != 0) {
            if (gPoolBuf[i]) rsxFree(gPoolBuf[i]);
            gPoolBuf[i] = NULL;
            break;
        }
        made++;
    }
    if (made) gPoolW = gFrameW, gPoolH = gFrameH, gPoolPitch = pitch;
    swap_ready_check(made);
    const size_t dbytes = ((size_t)pitch * ((gFrameH + 63u) & ~63u) + 65535u) & ~(size_t)65535u;
    void* depth = rsxMemalign(65536, dbytes);
    uint32_t doff = 0;
    int depthTiled = 0;
    if (depth && !rsxAddressToOffset(depth, &doff)) {
        depthTiled = gcmSetTileInfo(5, GCM_LOCATION_RSX, doff, (uint32_t)dbytes, pitch, GCM_COMPMODE_DISABLED, 0, 3) == 0 && gcmBindTile(5) == 0;
        gSharedDepth = depth, gSharedDepthBytes = dbytes, gSharedDepthOffset = doff, gSharedDepthPitch = pitch;
    } else if (depth) rsxFree(depth);
    smg_log("[rsx] tiled targets: %d frame-sized pictures %ux%u (pitch %u), shared depth %s\n", made, gFrameW, gFrameH, pitch, depthTiled ? "tiled" : depth ? "linear" : "not made");
}
/* A target's picture let go: back to the pool, or freed once the frames in flight are done. */
static void target_pixels_free(GpuTexture* g) {
    if (g->pool) gPoolUsed[g->pool - 1] = 0, gPoolHolder[g->pool - 1] = NULL, g->pool = 0;
    else if (g->pixels) queue_free(g->pixels);
    g->pixels = NULL;
}
static GpuTexture* target_picture(RTexture* target, uint32_t w, uint32_t h) {
    if (w > gFrameW) w = gFrameW; /* the depth buffer is the frame's */
    if (h > gFrameH) h = gFrameH;
    GpuTexture* g = (GpuTexture*)target->backend;
    if (g && g->image.width == w && g->image.height == h) return g;
    if (g && g->cap_w >= w && g->cap_h >= h) {
        /* A smaller size in the memory it has: a target that switches between sizes every frame (1080p: 1920x1080
           and 512x512, 16 MB a switch) cut the RSX's memory into pieces until textures and fonts no longer fitted
           (2026-11-28). */
        g->image.width = (u16)w, g->image.height = (u16)h;
        return g;
    }
    if (g) {
        if (g->cap_w > w) w = g->cap_w; /* grown: never back below what it held */
        if (g->cap_h > h) h = g->cap_h;
        target_pixels_free(g);
        if (g->depth) queue_free(g->depth);
        free(g);
    }
    target->backend = NULL;
    g = (GpuTexture*)calloc(1, sizeof(GpuTexture));
    int slot = -1;
    if (g && !gTargetTileOff && gPoolW && w == gPoolW && h == gPoolH && gFrameW == gPoolW && gFrameH == gPoolH)
        for (int i = 0; i < TARGET_POOL && slot < 0; i++)
            if (gPoolBuf[i] && !gPoolUsed[i]) slot = i;
    const uint32_t pitch = slot >= 0 ? gPoolPitch : (w * 4 + 63) & ~63u;
    if (slot >= 0) g->pixels = gPoolBuf[slot], g->pool = (uint32_t)slot + 1, gPoolUsed[slot] = 1, gPoolTaken++;
    if (!g || (slot < 0 && !(g->pixels = (uint32_t*)rsxMemalign(128, (size_t)pitch * h)))) {
        free(g);
        return NULL;
    }
    g->depth_pitch = (w * 4 + 63) & ~63u;
    const size_t depth_bytes = ((size_t)g->depth_pitch * ((h + 63u) & ~63u) + 65535u) & ~(size_t)65535u;
    if (!gTargetDepthOwn) {
        /* One depth buffer at the frame's size for every target (each pass clears or draws its own; none keeps depth
           for a later pass): at 1080p the eight full-screen targets of a scene held 64 MB of depth each their own,
           half the RSX's memory with their colour (2026-11-28). Debug: each target its own depth again. */
        const uint32_t spitch = (gFrameW * 4 + 63) & ~63u;
        const size_t sbytes = ((size_t)spitch * ((gFrameH + 63u) & ~63u) + 65535u) & ~(size_t)65535u;
        if (gSharedDepth && gSharedDepthBytes < sbytes) gSharedDepth = NULL; /* the frame grew: a new one (the old leaks once) */
        if (!gSharedDepth) {
            gSharedDepth = rsxMemalign(65536, sbytes);
            gSharedDepthBytes = gSharedDepth ? sbytes : 0;
            if (gSharedDepth) rsxAddressToOffset(gSharedDepth, &gSharedDepthOffset), gSharedDepthPitch = spitch;
        }
        if (gSharedDepth) {
            g->depth = NULL, g->depth_offset = gSharedDepthOffset, g->depth_pitch = gSharedDepthPitch;
            smg_log("[rsx] target %ux%u: shared depth\n", w, h);
            goto depth_done;
        }
    }
    g->depth = rsxMemalign(65536, depth_bytes);
    if (!g->depth || rsxAddressToOffset(g->depth, &g->depth_offset)) {
        if (g->depth) rsxFree(g->depth);
        if (g->pool) gPoolUsed[g->pool - 1] = 0, gPoolHolder[g->pool - 1] = NULL; else rsxFree(g->pixels);
        free(g);
        return NULL;
    }
    smg_log("[rsx] target %ux%u: isolated depth %u KB\n", w, h, (unsigned)(depth_bytes >> 10));
depth_done:
    g->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    g->image.mipmap = 1;
    g->image.dimension = GCM_TEXTURE_DIMS_2D;
    g->image.location = GCM_LOCATION_RSX;
    g->image.depth = 1;
    /* The surface's own ARGB: each channel from itself. */
    g->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                     (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT);
    g->image.width = (u16)w;
    g->image.height = (u16)h;
    g->image.pitch = pitch;
    g->cap_w = w, g->cap_h = h;
    rsxAddressToOffset(g->pixels, &g->image.offset);
    if (g->pool) gPoolHolder[g->pool - 1] = g;
    target->backend = g;
    target->width = w, target->height = h;
    return g;
}

/* The game's bloom (below): its state, which the target passes keep. */
int gBloomOff;
int gBloomWii = 1; /* opt bloomwii 0: the chain at a quarter of the frame (Nebula PC: 480x270 at 1080p, 4x the work); 1: at
   an eighth from 900 lines up (240x135 at 1080p, the size the Wii ran it at: 160x114), the frame boxed down in two exact steps */
int gBloomHalves = 0; /* opt bloomhalves 0: the frame boxed 4 x 4 at once (four taps over four rows of a linear picture: 1.45 ms
   at 1080p, the texture cache defeated); 1: halved three times, each pixel one bilinear tap at its 2 x 2 block's corner */
int gBloomArena = 1; /* opt bloomarena 0 (at the next resize): the small targets each their own untiled memory; 1: one
   tiled arena (tile 7, 2048-byte rows) holds them stacked. Untiled, the RSX writes them slowly: the 480x270 box pass took 1.2 ms,
   a 960x540 halving 2 ms (KoopaBattleVs1, 2026-12-21) */
int gBloomClear = 1; /* opt bloomclear 0: the game's black fill after the hold drawn as it asks (a blended quad: the picture read and written); 1: a clear instead */
int gBloomSum = 1;   /* opt bloomsum 0: the frame adds both levels (two reads a pixel); 1: level 2 added into level 1 first, the frame reads one */
int gBloomStage = 99; /* debug: opt bloomstage n: the chain stops after stage n (0 the hold only, 1 down, 2 box, 3 level 1, 4 level 2) */
static volatile int gBloomAsked;
static int gBloomReady, gBloomFailed;
static uint32_t* gBloomBuf;
static uint32_t gBloomOffset, gBloomW, gBloomH;
static int rsx_target_begin(RTexture* target, uint32_t w, uint32_t h) {
    flush_cpu_batch();
    GpuTexture* g = target_picture(target, w, h);
    if (!g) return 0;
    gSurfaceOffset = g->image.offset, gSurfacePitch = g->image.pitch;
    gTargetDepthOffset = g->depth_offset, gTargetDepthPitch = g->depth_pitch;
    W = g->image.width, H = g->image.height;
    if (gProfFlight.frame == gFrames && gProfFlight.count) gProfFlight.p[gProfFlight.count - 1].w = (uint16_t)W, gProfFlight.p[gProfFlight.count - 1].h = (uint16_t)H;
    set_surface();
    gDrawingTarget = 1;
    invalidate_draw_cache(); /* the scene's alpha rules differ from a target's */
    return 1;
}

static void rsx_target_end(void) {
    flush_cpu_batch();
    gTargetDepthPitch = 0;
    gDrawingTarget = 0;
    invalidate_draw_cache();
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE); /* what was drawn is sampled next */
    W = gFrameW, H = gFrameH;
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    if (gBloomHeld) gSurfaceOffset = gBloomOffset; /* the game is drawing its glowing models: they go on into the bloom's picture */
    set_surface();
}

/* ---- The game's bloom (BloomEffect, BloomEffectSimple), as Nebula draws it (game_bloom.hlsl, game_bloom_shape.h) ----
   Without it (the option said no bloom until 2026-12-21) the game still drew its glowing models, straight into the scene:
   flat colour where a glow belongs (the castle's windows solid pink, 2026-12-21 Decomp Room captures). Normal: at the hold
   the frame's colour goes to the bloom's own picture (the scene's depth kept), cleared black; the game draws the glowing
   models there; then that picture is boxed down to a quarter, selected by the game's threshold, blurred by the rings'
   Gaussians at two levels and added over the scene. Simple: the same chain from the scene itself. Debug: opt bloomoff 1
   (the option says no bloom again, as before). */
enum { BL_WORK, BL_BOXTMP, BL_MASK, BL_H0, BL_H1, BL_H2, BL_LEVEL1, BL_L2IN, BL_LEVEL2, BL_HALF, BL_COUNT };
static RTexture gBloomTex[BL_COUNT];
int render_rsx_bloom_option(void) {
    gBloomAsked = 1;
    return !gBloomOff && gBloomReady && gBloomW == gFrameW && gBloomH == gFrameH;
}
/* The chain's size at this frame size (game_bloom_shape.h shape_of, with gBloomWii's eighth from 900 lines up). */
static void bloom_shape(uint32_t fw, uint32_t fh, uint32_t* f_, uint32_t* w1_, uint32_t* h1_, uint32_t* n_) {
    float scale = (float)fh / (float)NEBULA_AUTHORED_LINES;
    if (scale < 1.0f) scale = 1.0f;
    uint32_t f = scale <= 8.0f ? 4u : ((uint32_t)ceilf(scale) + 1u) / 2u;
    if (gBloomWii && f == 4u && fh >= 900u) f = 8u;
    const uint32_t w1 = (fw + f - 1) / f, h1 = (fh + f - 1) / f;
    uint32_t n = (h1 + 227u) / 228u; if (n < 2) n = 2;
    *f_ = f, *w1_ = w1, *h1_ = h1, *n_ = n;
}
/* The small targets stacked in one tiled block (tile 7): rows of 2048 bytes, each target at its own first row. */
static uint32_t gArenaF; static int gArenaOn;
static void bloom_arena(void) {
    static void* sBuf;
    static GpuTexture sG[BL_COUNT];
    static int sTiled;
    for (int i = 0; i < BL_COUNT; i++)
        if (gBloomTex[i].backend >= (void*)&sG[0] && gBloomTex[i].backend <= (void*)&sG[BL_COUNT - 1]) gBloomTex[i].backend = NULL;
    if (sTiled) gcmUnbindTile(7), sTiled = 0;
    if (sBuf) queue_free(sBuf), sBuf = NULL;
    gArenaOn = gBloomArena;
    if (!gBloomArena) return;
    uint32_t f, w1, h1, n;
    bloom_shape(gFrameW, gFrameH, &f, &w1, &h1, &n);
    gArenaF = f;
    const uint32_t w2 = (w1 + n - 1) / n, h2 = (h1 + n - 1) / n, pitch = 2048u;
    uint32_t dims[BL_COUNT][2] = {{0}};
    dims[BL_WORK][0] = w1, dims[BL_WORK][1] = h1;
    if (f == 8u) dims[BL_BOXTMP][0] = 2u * w1, dims[BL_BOXTMP][1] = 2u * h1;
    dims[BL_MASK][0] = dims[BL_H0][0] = dims[BL_H1][0] = dims[BL_H2][0] = dims[BL_LEVEL1][0] = w1;
    dims[BL_MASK][1] = dims[BL_H0][1] = dims[BL_H1][1] = dims[BL_H2][1] = dims[BL_LEVEL1][1] = h1;
    dims[BL_L2IN][0] = dims[BL_LEVEL2][0] = w2, dims[BL_L2IN][1] = dims[BL_LEVEL2][1] = h2;
    uint32_t rows = 0;
    for (int i = 0; i < BL_COUNT; i++) {
        if (dims[i][0] * 4u > pitch) { smg_log("[bloom] a target %u wide does not fit the arena's rows: untiled targets\n", dims[i][0]); return; }
        rows += (dims[i][1] + 7u) & ~7u;
    }
    const uint32_t bytes = (rows * pitch + 0xFFFFu) & ~0xFFFFu;
    uint32_t off;
    sBuf = rsxMemalign(65536, bytes);
    if (!sBuf || rsxAddressToOffset(sBuf, &off) != 0) { smg_log("[bloom] no room for the arena (%u KB): untiled targets\n", bytes >> 10); sBuf = NULL; return; }
    sTiled = gcmSetTileInfo(7, GCM_LOCATION_RSX, off, bytes, pitch, GCM_COMPMODE_DISABLED, 0, 0) == 0 && gcmBindTile(7) == 0;
    uint32_t row = 0;
    for (int i = 0; i < BL_COUNT; i++) {
        if (!dims[i][0]) continue;
        GpuTexture* g = &sG[i];
        memset(g, 0, sizeof(*g));
        g->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
        g->image.mipmap = 1, g->image.dimension = GCM_TEXTURE_DIMS_2D, g->image.location = GCM_LOCATION_RSX, g->image.depth = 1;
        g->image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                         (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                         (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT) | (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                         (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) | (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT);
        g->image.width = (u16)dims[i][0], g->image.height = (u16)dims[i][1], g->image.pitch = pitch;
        g->image.offset = off + row * pitch;
        g->depth_offset = gDepthOffset, g->depth_pitch = gDepthPitch; /* never tested nor written: the passes draw without depth */
        g->cap_w = 0x7FFFFFFF, g->cap_h = 0x7FFFFFFF; /* never grown: a larger ask than the shape gave would be a bug */
        if (gBloomTex[i].backend) { /* the untiled one it had */
            GpuTexture* old = (GpuTexture*)gBloomTex[i].backend;
            target_pixels_free(old);
            if (old->depth) queue_free(old->depth);
            free(old);
        }
        gBloomTex[i].backend = g, gBloomTex[i].width = dims[i][0], gBloomTex[i].height = dims[i][1];
        row += (dims[i][1] + 7u) & ~7u;
    }
    smg_log("[bloom] the small targets in one block: %u KB, %u rows of %u bytes%s\n", bytes >> 10, rows, pitch, sTiled ? ", tiled" : "");
}
/* The render thread, between frames: the bloom's picture at the frame's size once the game has asked for it. */
static void bloom_service(void) {
    if (!gBloomAsked || gBloomFailed || gBloomOff) return;
    if (gBloomReady && gBloomW == gFrameW && gBloomH == gFrameH) return;
    if (gBloomBuf) queue_free(gBloomBuf), gBloomBuf = NULL, gBloomReady = 0;
    gBloomBuf = (uint32_t*)rsxMemalign(65536, frame_bytes(gFrameW, gFrameH));
    if (!gBloomBuf || rsxAddressToOffset(gBloomBuf, &gBloomOffset) != 0) {
        gBloomFailed = 1;
        smg_log("[bloom] no room for the bloom's picture (%ux%u): the game's glow stays off\n", gFrameW, gFrameH);
        return;
    }
    /* tiled like the frame (tile 6: 0-1 the frame, 2 its depth, 3-5 the target pool): the glowing models and the black
       fill under them draw at the frame's speed */
    static int sTiled;
    if (sTiled) gcmUnbindTile(6), sTiled = 0;
    sTiled = gcmSetTileInfo(6, GCM_LOCATION_RSX, gBloomOffset, frame_bytes(gFrameW, gFrameH), gFramePitch, GCM_COMPMODE_DISABLED, 0, 0) == 0 &&
             gcmBindTile(6) == 0;
    gBloomW = gFrameW, gBloomH = gFrameH, gBloomReady = 1;
    sGlowDirtyState = 2; /* a new picture: all of it cleared at the next hold */
    bloom_arena();
    smg_log("[bloom] the bloom's picture made: %ux%u, %u KB%s\n", gBloomW, gBloomH, (unsigned)(frame_bytes(gFrameW, gFrameH) >> 10), sTiled ? ", tiled" : "");
}
static void bloom_hold(void) {
    if (!render_rsx_bloom_option() || gDrawingTarget || gBloomHeld) { gBloomRefused++; return; }
    flush_cpu_batch();
    gSurfaceOffset = gBloomOffset, gSurfacePitch = gFramePitch;
    set_surface();
    /* the game fills the picture black next (BloomEffect::preDraw, MR::fillScreen): a blended quad over all of it, the
       picture read and written (~0.8 ms at 1080p); a clear writes only (rsx_draw takes the fill's place, gBloomFillNext) */
    gBloomHeld = 1, gBloomHolds++, gBloomFillNext = gBloomClear;
}
/* The scene's surface again (the glowing models' picture is read now, or the frame ends without the bloom). */
static void bloom_release(void) {
    if (!gBloomHeld) return;
    flush_cpu_batch();
    gBloomHeld = 0;
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    set_surface();
}
/* One of the chain's passes: `fp` over the whole of `target` (NULL: the frame), sampling maps[0..1], constants rows. */
static void bloom_pass(RTexture* target, uint32_t w, uint32_t h, const uint8_t* fp, uint32_t fpSize, RTexture* t0, RTexture* t1,
                       const float (*rows)[4], uint32_t rowCount, int add) {
    if (target) {
        if (!rsx_target_begin(target, w, h)) return;
    }
    if (sBloomPassClear) {
        flush_cpu_batch();
        rsxSetColorMask(ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
        rsxSetScissor(ctx, 0, 0, (u16)W, (u16)H), gScissorValid = 0;
        rsxSetClearColor(ctx, 0);
        rsxClearSurface(ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
        invalidate_draw_cache();
    }
    static RVertex v[6];
    const float white[4] = {1, 1, 1, 1};
    quad(v, 0.0f, 0.0f, (float)W, (float)H, 0.0f, 0.0f, 1.0f, 1.0f, white);
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.vertices = v, d.vertex_count = 6, d.map_count = t1 ? 2 : 1;
    d.maps[0].texture = t0, d.maps[0].linear = 1, d.maps[0].min_linear = 1;
    if (t1) d.maps[1].texture = t1, d.maps[1].linear = 1, d.maps[1].min_linear = 1;
    d.pixel_rows = rows, d.pixel_row_count = rowCount;
    d.blend.color_write = 1, d.blend.alpha_write = target != NULL;
    if (add) d.blend.op = NEBULA_BLEND_ADD, d.blend.src = NEBULA_FACTOR_ONE, d.blend.dst = NEBULA_FACTOR_ONE;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    if (sBloomPassBoxOn) memcpy(d.scissor, sBloomPassBox, sizeof(d.scissor));
    d.site_pixel = 0xFF;
    gHostFp = (const rsxFragmentProgram*)fp, gHostFpSize = fpSize;
    gTestDraw = 1, gInOverlay = 1;
    rsx_draw(&d);
    gTestDraw = 0, gInOverlay = 0;
    gHostFp = NULL;
    gBloomPasses++;
    flush_cpu_batch();
    if (target) {
        /* the next pass is another of the chain's targets: no switch back to the frame in between */
        gDrawingTarget = 0, gTargetDepthPitch = 0;
        rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE); /* what was drawn is sampled next */
    }
}
/* A normalised Gaussian of `sigma` texels as bilinear pairs into rows[1..8] (rows[0].w the centre's weight), as Nebula's. */
static int bloom_gauss_rows(float rows[9][4], float sigma) {
    memset(rows, 0, sizeof(float) * 36);
    int radius = (int)ceilf(3.0f * sigma);
    if (radius > 32) radius = 32;
    const float k = -0.5f / (sigma * sigma > 1e-4f ? sigma * sigma : 1e-4f);
    float total = 1.0f;
    float o[16], wt[16];
    int n = 0;
    for (int i = 1; i <= radius && n < 16; i += 2) {
        const float w0 = expf(k * i * i), w1 = i + 1 <= radius ? expf(k * (i + 1) * (i + 1)) : 0.0f;
        o[n] = (float)i + w1 / (w0 + w1), wt[n] = w0 + w1, total += 2.0f * (w0 + w1), n++;
    }
    rows[0][3] = 1.0f / total;
    for (int j = 0; j < n; j++) rows[1 + j / 2][(j & 1) * 2] = o[j], rows[1 + j / 2][(j & 1) * 2 + 1] = wt[j] / total;
    return n;
}
/* The Gaussian program with room for `pairs`, and its constant rows. */
static void bloom_gauss_pass(RTexture* target, uint32_t w, uint32_t h, RTexture* src, float rows[9][4], int pairs, int add) {
    const uint8_t* fp = pairs <= 4 ? smg_bloom_gauss4_fpo : pairs <= 8 ? smg_bloom_gauss8_fpo : pairs <= 12 ? smg_bloom_gauss12_fpo : smg_bloom_gauss16_fpo;
    const uint32_t size = pairs <= 4 ? sizeof(smg_bloom_gauss4_fpo) : pairs <= 8 ? sizeof(smg_bloom_gauss8_fpo) : pairs <= 12 ? sizeof(smg_bloom_gauss12_fpo) : sizeof(smg_bloom_gauss16_fpo);
    const uint32_t count = pairs <= 4 ? 3 : pairs <= 8 ? 5 : pairs <= 12 ? 7 : 9;
    bloom_pass(target, w, h, fp, size, src, NULL, (const float (*)[4])rows, count, add);
}
static RTexture* bloom_source_texture(uint32_t offset) {
    static GpuTexture g;
    static RTexture t;
    g.image = (gcmTexture){0};
    g.image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    g.image.mipmap = 1, g.image.dimension = GCM_TEXTURE_DIMS_2D, g.image.location = GCM_LOCATION_RSX, g.image.depth = 1;
    g.image.width = (u16)gFrameW, g.image.height = (u16)gFrameH, g.image.pitch = gFramePitch, g.image.offset = offset;
    g.image.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                    (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) | (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) | (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) | (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    t.width = gFrameW, t.height = gFrameH, t.backend = &g;
    return &t;
}
static void bloom_apply(uint32_t kind, uint32_t a, uint32_t b) {
    const int normal = kind == NEBULA_PASS_BLOOM_NORMAL;
    if (normal && !gBloomHeld) { gBloomRefused++; return; }
    if (!normal && !render_rsx_bloom_option()) { gBloomRefused++; return; }
    const uint32_t source = normal ? gBloomOffset : gColorOffset[gCurrent];
    bloom_release();
    if (gDrawingTarget) return;
    if (gBloomStage < 0) return; /* debug: the hold, the fill and the glowing models only */
    const uint32_t fw = gFrameW, fh = gFrameH;
    /* game_bloom_shape.h shape_of / widths_of */
    float scale = (float)fh / (float)NEBULA_AUTHORED_LINES;
    if (scale < 1.0f) scale = 1.0f;
    uint32_t f, w1, h1, n;
    bloom_shape(fw, fh, &f, &w1, &h1, &n);
    if (gBloomArena != gArenaOn || (gBloomArena && f != gArenaF)) bloom_arena(); /* a switch changed the shape: the arena again */
    const uint32_t w2 = (w1 + n - 1) / n, h2 = (h1 + n - 1) / n;
    const float box = 4.0f * scale / (float)f;
    const uint32_t threshold = a & 0xFFu, intensity = a >> 24;
    const uint32_t tap1 = normal ? (a >> 8) & 0xFFu : (a >> 16) & 0xFFu, tap2 = (a >> 16) & 0xFFu, channel = normal ? 0u : (a >> 8) & 0xFFu;
    float ring = 1.0f; memcpy(&ring, &b, 4);
    if (!(ring > 0.0f && ring < 16.0f)) ring = 1.0f;
    const float ring_x = normal ? ring : 1.0f, ring_y = normal ? 1.0f : ring;
    #define TENT(d) ((d) * (d) / 6.0f)
    #define BOXV(m, d) (((m) * (m) - 1.0f) / 12.0f * (d) * (d))
    #define SIG(v, d) fmaxf(sqrtf(fmaxf((v), 0.0f)) / (d), 0.25f)
    #define SPREAD(r, ax) (0.5f * ((r) * (ax)) * ((r) * (ax)))
    const float qx = 1.0f / 160.0f, qy = 1.0f / 114.0f, ex = 1.0f / 80.0f, ey = 1.0f / 57.0f;
    const float d1x = (float)f / (float)fw, d1y = (float)f / (float)fh, d2x = d1x * n, d2y = d1y * n, mm = (float)n;
    float sx1[3] = {0}, sy1[3] = {0}, sx2[3] = {0}, sy2[3] = {0};
    static const float r1[2] = {0.01f, 0.02f}, r2[3] = {0.04f, 0.07f, 0.09f};
    if (normal) {
        for (int i = 0; i < 2; i++) sx1[i] = SIG(SPREAD(r1[i], ring_x) + 2.0f * TENT(qx) - TENT(d1x), d1x), sy1[i] = SIG(SPREAD(r1[i], ring_y) + 2.0f * TENT(qy) - TENT(d1y), d1y);
        for (int i = 0; i < 3; i++) {
            sx2[i] = SIG(SPREAD(r2[i], ring_x) + BOXV(2.0f, qx) + 2.0f * TENT(ex) + TENT(d1x) - BOXV(mm, d1x) - TENT(d2x), d2x);
            sy2[i] = SIG(SPREAD(r2[i], ring_y) + BOXV(2.0f, qy) + 2.0f * TENT(ey) + TENT(d1y) - BOXV(mm, d1y) - TENT(d2y), d2y);
        }
    } else {
        sx1[0] = SIG(SPREAD(0.009f, ring_x) + BOXV(2.0f, qx) + 2.0f * TENT(ex) - TENT(d1x), d1x);
        sy1[0] = SIG(SPREAD(0.009f, ring_y) + BOXV(2.0f, qy) + 2.0f * TENT(ey) - TENT(d1y), d1y);
    }
    const int blurs1 = normal ? 2 : 1;
    static float rows[9][4];
    /* The glowing models' box (render_core glow_scan): nothing drawn, nothing to add; else the down-sampling of the
       frame-sized picture and the add over the frame only round the box (the reach of every blur added). */
    const int boxed = normal && !gBloomBoxOff && gGlowState != 2;
    if (boxed && gGlowState == 0) { gBloomBoxEmpty++; return; }
    int addBox[4] = {0, 0, (int)fw, (int)fh};
    if (boxed) {
        int r1 = 0, r2 = 0;
        for (int i = 0; i < 3; i++) {
            const float m1 = fmaxf(sx1[i], sy1[i]), m2 = fmaxf(sx2[i], sy2[i]);
            int a1 = (int)ceilf(3.0f * m1), a2 = (int)ceilf(3.0f * m2);
            if (a1 > 32) a1 = 32;
            if (a2 > 32) a2 = 32;
            if (a1 > r1) r1 = a1;
            if (a2 > r2) r2 = a2;
        }
        const int reach = (int)f * (r1 + 4) + (int)(f * n) * (r2 + 4);
        addBox[0] = (int)floorf(gGlowBox[0]) - reach, addBox[1] = (int)floorf(gGlowBox[1]) - reach;
        addBox[2] = (int)ceilf(gGlowBox[2]) + reach, addBox[3] = (int)ceilf(gGlowBox[3]) + reach;
        if (addBox[0] < 0) addBox[0] = 0;
        if (addBox[1] < 0) addBox[1] = 0;
        if (addBox[2] > (int)fw) addBox[2] = (int)fw;
        if (addBox[3] > (int)fh) addBox[3] = (int)fh;
        if (addBox[2] <= addBox[0] || addBox[3] <= addBox[1]) { gBloomBoxEmpty++; return; }
        gBloomBoxUsed++, gBloomBoxArea += (uint32_t)((addBox[2] - addBox[0]) * (addBox[3] - addBox[1]) / 1024);
    }
    /* the first pass (from the frame-sized picture): its target cleared, then drawn only under the box */
#define FIRST_BOX(tw, th)                                                                                          \
    do {                                                                                                           \
        if (boxed) {                                                                                               \
            sBloomPassClear = 1, sBloomPassBoxOn = 1;                                                              \
            sBloomPassBox[0] = (int)floorf(gGlowBox[0] * (float)(tw) / (float)fw) - 2;                            \
            sBloomPassBox[1] = (int)floorf(gGlowBox[1] * (float)(th) / (float)fh) - 2;                            \
            sBloomPassBox[2] = (int)ceilf(gGlowBox[2] * (float)(tw) / (float)fw) + 2;                             \
            sBloomPassBox[3] = (int)ceilf(gGlowBox[3] * (float)(th) / (float)fh) + 2;                             \
        }                                                                                                          \
    } while (0)
#define FIRST_DONE() (sBloomPassClear = 0, sBloomPassBoxOn = 0)
    render_rsx_pass_stamp(12, 0, 0);
    /* down: f x f source pixels (f = 4: four bilinear taps one pixel off the block's centre) */
    memset(rows, 0, sizeof(rows));
    if (f == 8u && gBloomHalves) {
        rows[0][0] = rows[0][1] = 0.0f;
        FIRST_BOX(w1 * 4u, h1 * 4u);
        bloom_pass(&gBloomTex[BL_HALF], w1 * 4u, h1 * 4u, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), bloom_source_texture(source), NULL, rows, 1, 0);
        FIRST_DONE();
        bloom_pass(&gBloomTex[BL_BOXTMP], w1 * 2u, h1 * 2u, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), &gBloomTex[BL_HALF], NULL, rows, 1, 0);
        bloom_pass(&gBloomTex[BL_WORK], w1, h1, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), &gBloomTex[BL_BOXTMP], NULL, rows, 1, 0);
    } else if (f == 8u) {
        /* 4 x 4 (four bilinear taps one pixel off the block's centre), then 2 x 2 (one tap at the block's corner) */
        rows[0][0] = 1.0f / (float)fw, rows[0][1] = 1.0f / (float)fh;
        FIRST_BOX(w1 * 2u, h1 * 2u);
        bloom_pass(&gBloomTex[BL_BOXTMP], w1 * 2u, h1 * 2u, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), bloom_source_texture(source), NULL, rows, 1, 0);
        FIRST_DONE();
        rows[0][0] = rows[0][1] = 0.0f;
        bloom_pass(&gBloomTex[BL_WORK], w1, h1, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), &gBloomTex[BL_BOXTMP], NULL, rows, 1, 0);
    } else {
        rows[0][0] = (float)(f / 4u) / (float)fw, rows[0][1] = (float)(f / 4u) / (float)fh;
        FIRST_BOX(w1, h1);
        bloom_pass(&gBloomTex[BL_WORK], w1, h1, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), bloom_source_texture(source), NULL, rows, 1, 0);
        FIRST_DONE();
    }
    if (gBloomStage < 1) { rsx_target_end(); return; }
    render_rsx_pass_stamp(13, 0, 0);
    /* the selection box both ways (four bilinear taps; box <= 3 texels up to 1368 lines) and the threshold */
    {
        memset(rows, 0, sizeof(rows));
        float t = box > 1.0f ? (box - 1.0f) / box : 0.0f;
        if (t > 0.6667f) t = 0.6667f;
        rows[0][0] = t / (float)w1, rows[0][1] = t / (float)h1;
        rows[1][0] = (float)threshold, rows[1][1] = channel == 0 ? 1.0f : 0.0f;
        if (channel >= 1 && channel <= 3) rows[2][channel - 1] = 1.0f;
        bloom_pass(&gBloomTex[BL_MASK], w1, h1, smg_bloom_box_fpo, sizeof(smg_bloom_box_fpo), &gBloomTex[BL_WORK], NULL, rows, 3, 0);
    }
    if (gBloomStage < 2) { rsx_target_end(); return; }
    render_rsx_pass_stamp(14, 0, 0);
    /* level 1: the rings' Gaussians across, then down summed (adding: the 8-bit picture clamps as Nebula's saturate) */
    for (int i = 0; i < blurs1; i++) {
        const int np = bloom_gauss_rows(rows, sx1[i]);
        rows[0][0] = 1.0f / (float)w1, rows[0][1] = 0.0f, rows[0][2] = 1.0f;
        bloom_gauss_pass(&gBloomTex[BL_H0 + i], w1, h1, &gBloomTex[BL_MASK], rows, np, 0);
    }
    const float k1 = (normal ? 6.0f : 8.0f) * (float)tap1 / 255.0f;
    for (int i = 0; i < blurs1; i++) {
        const int np = bloom_gauss_rows(rows, sy1[i]);
        rows[0][0] = 0.0f, rows[0][1] = 1.0f / (float)h1, rows[0][2] = k1;
        bloom_gauss_pass(&gBloomTex[BL_LEVEL1], w1, h1, &gBloomTex[BL_H0 + i], rows, np, i > 0);
    }
    if (gBloomStage < 3) { rsx_target_end(); return; }
    render_rsx_pass_stamp(15, 0, 0);
    if (normal) {
        memset(rows, 0, sizeof(rows));
        rows[0][0] = (float)(n / 2u - 1u + (n & 1u)) * 0.0f; /* n = 2: one tap at the 2 x 2 block's corner */
        bloom_pass(&gBloomTex[BL_L2IN], w2, h2, smg_bloom_down_fpo, sizeof(smg_bloom_down_fpo), &gBloomTex[BL_LEVEL1], NULL, rows, 1, 0);
        for (int i = 0; i < 3; i++) {
            const int np = bloom_gauss_rows(rows, sx2[i]);
            rows[0][0] = 1.0f / (float)w2, rows[0][1] = 0.0f, rows[0][2] = 1.0f;
            bloom_gauss_pass(&gBloomTex[BL_H0 + i], w2, h2, &gBloomTex[BL_L2IN], rows, np, 0);
        }
        const float k2 = 12.0f * (float)tap2 / 255.0f;
        for (int i = 0; i < 3; i++) {
            const int np = bloom_gauss_rows(rows, sy2[i]);
            rows[0][0] = 0.0f, rows[0][1] = 1.0f / (float)h2, rows[0][2] = k2;
            bloom_gauss_pass(&gBloomTex[BL_LEVEL2], w2, h2, &gBloomTex[BL_H0 + i], rows, np, i > 0);
        }
    }
    if (gBloomStage < 4) { rsx_target_end(); return; }
    render_rsx_pass_stamp(16, 0, 0);
    if (!gBloomSum) {
        W = gFrameW, H = gFrameH;
        gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
        set_surface();
    }
    /* over the scene, adding */
    memset(rows, 0, sizeof(rows));
    const float I = (float)intensity / 255.0f;
    if (gBloomSum) {
        if (normal) { /* level 2 added into level 1 (bilinear: level 2 is half its size), as the frame would add them */
            rows[0][0] = 0.0f, rows[0][1] = 1.0f, rows[0][2] = -1.0f;
            bloom_pass(&gBloomTex[BL_LEVEL1], w1, h1, smg_bloom_add_fpo, sizeof(smg_bloom_add_fpo), &gBloomTex[BL_LEVEL2], &gBloomTex[BL_LEVEL2], rows, 1, 1);
        }
        W = gFrameW, H = gFrameH;
        gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
        set_surface();
        rows[0][0] = I, rows[0][1] = 0.0f, rows[0][2] = 0.5f / 255.0f;
        if (boxed) memcpy(sBloomPassBox, addBox, sizeof(addBox)), sBloomPassBoxOn = 1;
        bloom_pass(NULL, fw, fh, smg_bloom_add1_fpo, sizeof(smg_bloom_add1_fpo), &gBloomTex[BL_LEVEL1], NULL, rows, 1, 1);
        sBloomPassBoxOn = 0;
    } else {
        rows[0][0] = I, rows[0][1] = normal ? I : 0.0f, rows[0][2] = 0.5f / 255.0f;
        if (boxed) memcpy(sBloomPassBox, addBox, sizeof(addBox)), sBloomPassBoxOn = 1;
        bloom_pass(NULL, fw, fh, smg_bloom_add_fpo, sizeof(smg_bloom_add_fpo), &gBloomTex[BL_LEVEL1], &gBloomTex[normal ? BL_LEVEL2 : BL_LEVEL1], rows, 1, 1);
    }
    sBloomPassBoxOn = 0;
    if (normal) gBloomNormals++; else gBloomSimples++;
    #undef FIRST_BOX
    #undef FIRST_DONE
    #undef TENT
    #undef BOXV
    #undef SIG
    #undef SPREAD
}
void render_rsx_bloom(uint32_t kind, uint32_t a, uint32_t b) {
    const uint64_t t = smg_now_ns();
    if (kind == NEBULA_PASS_BLOOM_HOLD) bloom_hold();
    else bloom_apply(kind, a, b);
    gBloomPpuNs += smg_now_ns() - t;
}

/* render_core's TAKE_FRAME: 1 when the target now holds the frame's picture (no copy), 0 to copy as before. */
int render_rsx_take(RTexture* target, uint32_t w, uint32_t h) {
    if (!gTakeSwap || !gSwapReady || gBloomHeld || gInOverlay || w != gFrameW || h != gFrameH) return 0;
    GpuTexture* g = target_picture(target, w, h);
    if (!g || !g->pool || g->pool > TARGET_POOL || gPoolHolder[g->pool - 1] != g || g->image.pitch != gFramePitch ||
        g->image.width != gFrameW || g->image.height != gFrameH) {
        gSwapFallback++;
        return 0;
    }
    flush_cpu_batch();
    const int k = (int)g->pool - 1;
    const uint32_t was = (uint32_t)gCurrent, next = gPoolId[k];
    g->pixels = gColorBuf[was], g->image.offset = gColorOffset[was];
    gPoolBuf[k] = gColorBuf[was], gPoolOffset[k] = gColorOffset[was], gPoolId[k] = (uint8_t)was;
    gCurrent = (int)next;
    W = gFrameW, H = gFrameH, gTargetDepthPitch = 0;
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = gFramePitch;
    set_surface();
    invalidate_draw_cache();
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    gSwapCount++;
    return 1;
}
static int gCopyFromPrev; /* render_rsx_copy_prev: the last frame's picture, not this one's */
static uint32_t prev_buf(void) { /* the last frame's buffer */
    return gSwapReady ? gLastFinal : (uint32_t)(gCurrent + gNumBuf - 1) % (uint32_t)gNumBuf;
}
/* The frame so far into the target: a quad over it, sampling the frame's surface. */
static void rsx_copy_frame(RTexture* target, uint32_t w, uint32_t h) {
    flush_cpu_batch();
    static GpuTexture frame;
    static RTexture frameTex;
    frame.image = (gcmTexture){0};
    frame.image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    frame.image.mipmap = 1;
    frame.image.dimension = GCM_TEXTURE_DIMS_2D;
    frame.image.location = GCM_LOCATION_RSX;
    frame.image.depth = 1;
    frame.image.width = (u16)gFrameW, frame.image.height = (u16)gFrameH, frame.image.pitch = gFramePitch;
    frame.image.offset = gColorOffset[gCopyFromPrev ? prev_buf() : (uint32_t)gCurrent];
    if (!rsx_target_begin(target, w, h)) return;
    frame.image.remap = ((GpuTexture*)target->backend)->image.remap;
    frameTex.width = gFrameW, frameTex.height = gFrameH, frameTex.backend = &frame;
    rsxInvalidateTextureCache(ctx, GCM_INVALIDATE_TEXTURE);
    static RVertex v[6];
    const float white[4] = {1, 1, 1, 1};
    quad(v, 0.0f, 0.0f, (float)W, (float)H, 0.0f, 0.0f, 1.0f, 1.0f, white);
    RDraw d;
    memset(&d, 0, sizeof(d));
    d.vertices = v, d.vertex_count = 6, d.map_count = 1;
    d.maps[0].texture = &frameTex, d.maps[0].linear = 1;
    d.blend.color_write = d.blend.alpha_write = 1;
    d.scissor[2] = (int)W, d.scissor[3] = (int)H;
    d.site_pixel = 0xFF;
    const int mode = gDebugMode;
    gDebugMode = 1;
    gTestDraw = 1;
    rsx_draw(&d);
    gTestDraw = 0;
    gDebugMode = mode;
    rsx_target_end();
    /* [copy] what the screen copies hold (the lake's bottom samples one): the target, and some of its texels as the
       copy of two frames ago left them (the RSX has finished those) */
    {
        static uint32_t sLast;
        const GpuTexture* g = (const GpuTexture*)target->backend;
        if (g && g->pixels && gFrames - sLast >= 600) {
            sLast = gFrames;
            const uint32_t pw = g->image.pitch ? g->image.pitch / 4 : g->image.width;
            const volatile uint32_t* px = (const volatile uint32_t*)g->pixels;
            smg_log("[copy] frame %u: %ux%u (asked %ux%u, frame %ux%u), pitch %u, remap 0x%x, channels %u; texels (1/4,1/4) %08x "
                    "(1/2,1/2) %08x (3/4,3/4) %08x (1/2,7/8) %08x\n", gFrames, g->image.width, g->image.height, w, h, gFrameW, gFrameH,
                    g->image.pitch, (unsigned)g->image.remap, target->channels, px[(g->image.height / 4) * pw + g->image.width / 4],
                    px[(g->image.height / 2) * pw + g->image.width / 2], px[(g->image.height * 3 / 4) * pw + g->image.width * 3 / 4],
                    px[(g->image.height * 7 / 8) * pw + g->image.width / 2]);
        }
    }
}

/* A frame copy that was left out and is read after all (render_core.c): the last frame's whole picture into the target. */
void render_rsx_copy_prev(RTexture* target, uint32_t w, uint32_t h) {
    if (!w || !h) w = gFrameW, h = gFrameH;
    gCopyFromPrev = 1;
    rsx_copy_frame(target, w, h);
    gCopyFromPrev = 0;
}

static const RBackend kRsx = {NULL, rsx_frame_begin, rsx_clear, rsx_draw, rsx_texture_made, rsx_show, rsx_texture_dropped, 1, rsx_gpu_ready,
                               rsx_meshes_dropped, rsx_target_begin, rsx_target_end, rsx_copy_frame, rsx_resize, rsx_prepare_begin, rsx_prepare_gpu, rsx_prepare_end, rsx_probe, rsx_probe_results, rsx_prepare_particles, rsx_prepared_particles,rsx_prepare_reset,1};
const RBackend* render_rsx_backend(void) { return &kRsx; }
