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
#include "shaders/basic_shaders.h"
#include "shaders/particle_fast_shaders.h"
#include "shaders/material_fixes.h"
#include "shaders/written_shaders.h"
#include "nebula_frame_list.h" /* NebulaLayoutInput: raw ring draws */
#include "nebula_model.h"      /* NEBULA_INPUT_* */
#include "nebula_cooked_texture.h" /* BLOCK4 records uploaded as DXT1 */
static void queue_free(void* p);
/* [spike] render-side: what a frame over 25 ms spent on first uses (textures made, meshes copied) */
int gMeshBudgetOff;          /* debug: every new mesh copied when first drawn, however long (as before) */
int gMeshUnlimitedFrames;    /* frames left with no copy budget (render_core.c sets it when a stage starts) */
uint32_t gMeshDeferred;
static uint64_t gSpikeTexNs, gSpikeMeshNs, gSpikeFrameStart;
static uint32_t gSpikeTexCount, gSpikeMeshCount, gSpikeTexBig, gSpikeTexBigW, gSpikeTexBigH;

static float gDepthNear = 0.0f, gDepthFar = 1.0f; /* the viewport's depth range now (apply_depth_range) */
int gCullMode = 1;        /* face culling: 1 as the game asks, 2 winding flipped, 0 off (as before 2026-11-28) */
int gSceneAlphaOld = 1;   /* the scene keeps and writes alpha (default again: the PC rule broke the waterfall and others, 2026-11-28); 0 the PC rule */
static int gDrawingTarget; /* a texture target is open */
extern int gWrittenOff;            /* render_core.c: debug menu "Written materials" */
extern uint32_t gWrittenVertices;  /* render_core.c */
static uint32_t gWrittenDraws;
#include "shaders/glare_test.h"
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
static gcmContextData* ctx;
static void* gHost;
static uint32_t W, H;
static uint32_t* gColorBuf[2];
static uint32_t gColorOffset[2];
static uint32_t* gDepthBuf;
static uint32_t gDepthOffset, gDepthPitch;
static int gCurrent; /* the buffer being drawn */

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
static struct { void* p; uint32_t frame; } gFreeQueue[FREE_QUEUE];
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
#ifndef SMG_GPU_TIMESTAMPS
#define SMG_GPU_TIMESTAMPS 0
#endif
enum { GPU_PROFILE_MAX=384, GPU_REPORT_BASE=128 };
static struct {uint64_t vertex,pixel,ns;uint32_t mesh,vertices,blend;} gGpuProfile[GPU_PROFILE_MAX];
static uint32_t gGpuProfileFrame,gGpuProfileCount;
static int gGpuProfileActive;
static void gpu_profile_poll(void) {
 if(!SMG_GPU_TIMESTAMPS)return;
 if(!gGpuProfileFrame || !gFrameLabel || (int32_t)(*gFrameLabel-gGpuProfileFrame)<0)return;
 for(uint32_t i=0;i<gGpuProfileCount;i++) {
  uint64_t start=gcmGetTimeStamp(GPU_REPORT_BASE+i*2),end=gcmGetTimeStamp(GPU_REPORT_BASE+i*2+1);
  gGpuProfile[i].ns=end>=start?end-start:0;
 }
 for(unsigned rank=0;rank<8 && rank<gGpuProfileCount;rank++) {
  uint32_t best=rank;
  for(uint32_t j=rank+1;j<gGpuProfileCount;j++)if(gGpuProfile[j].ns>gGpuProfile[best].ns)best=j;
  if(best!=rank){unsigned char temp[sizeof(gGpuProfile[0])];memcpy(temp,&gGpuProfile[rank],sizeof(temp));memcpy(&gGpuProfile[rank],&gGpuProfile[best],sizeof(temp));memcpy(&gGpuProfile[best],temp,sizeof(temp));}
  smg_log("[gpu-draw] sampled frame %u rank %u: %.3f ms mesh %08x v%016llx p%016llx vertices %u blend %u\n",
   gGpuProfileFrame,rank+1,(double)gGpuProfile[rank].ns/1e6,gGpuProfile[rank].mesh,
   (unsigned long long)gGpuProfile[rank].vertex,(unsigned long long)gGpuProfile[rank].pixel,gGpuProfile[rank].vertices,gGpuProfile[rank].blend);
 }
 gGpuProfileFrame=gGpuProfileCount=0;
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
    if (!gSurfacePitch) gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = W * 4;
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
    if (gStageHead + bytes > STAGE_BYTES) {
        /* The ring wraps: every copy staged so far must be done. */
        rsxFlushBuffer(ctx);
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
    }
    uint8_t* p = gStage + gStageHead;
    *io = gStageIo + gStageHead;
    gStageHead += bytes;
    return p;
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
    rsxSetWaitForIdle(ctx);
    rsxSetWriteBackendLabel(ctx, UPLOAD_LABEL, ++gUploadTicket);
    gStagedCopies++, gStagedBytes += bytes;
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
static int upload(GpuTexture* t, const uint8_t* rgba, uint32_t w, uint32_t h, const RTexture* source) {
#ifndef SMG_LINEAR_TEXTURES
/* 0: power-of-two textures swizzled (the RSX's texture cache reads them far better than linear ones). Linear did not
   change the Sun's glare on the console; the water's trouble was the mip chains (SMG_TEXTURE_MIPS), kept off. */
#define SMG_LINEAR_TEXTURES 0
#endif
#ifndef SMG_TEXTURE_MIPS
#define SMG_TEXTURE_MIPS 0
#endif
    int pot = !SMG_LINEAR_TEXTURES && w && h && !(w & (w - 1)) && !(h & (h - 1));
    uint8_t* level = pot ? (uint8_t*)malloc((size_t)w * h * 4) : NULL;
    if (pot && !level) pot = 0;
    uint32_t levels = pot && SMG_TEXTURE_MIPS ? tex_mip_count(w, h) : 1;
    uint32_t pitch = pot ? 0 : (w * 4 + 63) & ~63u;
    RENDER_AT("rsx: texture upload (w, h)", w, h);
    if (gUploads < 64 || w * h >= 512 * 512) {
        const uint8_t* c = rgba + ((size_t)(h / 2) * w + w / 2) * 4;
        smg_log("[rsx] texture %ux%u %s, centre rgba %u %u %u %u, corner %u %u %u %u\n", w, h, pot ? "swizzled" : "linear", c[0], c[1], c[2], c[3],
                rgba[0], rgba[1], rgba[2], rgba[3]);
    }
    uint32_t bytes = pot ? (uint32_t)tex_mip_bytes(w, h, levels) : pitch * h;
    RENDER_AT("rsx: texture, RSX memory (w, h)", w, h);
    t->pixels = (uint32_t*)rsxMemalign(128, bytes);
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
        free(level);
        return 0;
    }
    gUploads++;
    gUploadBytes += bytes;
    t->alloc_bytes = bytes;
    const uint64_t prepStart = smg_now_ns();
    uint32_t dstOffset = 0, stageIo = 0;
    uint8_t* staged = rsxAddressToOffset(t->pixels, &dstOffset) ? NULL : stage_take(bytes, &stageIo);
    if (staged) {
        if (pot) {
            memcpy(level, rgba, (size_t)w * h * 4);
            uint32_t mw = w, mh = h;
            size_t offset = 0;
            for (uint32_t mip = 0; mip < levels; ++mip) {
                uint8_t* authored = mip && source && source->width==w && source->height==h ? render_texture_decode_level(source,mip) : NULL;
                if(authored) {memcpy(level,authored,(size_t)mw*mh*4);free(authored);gAuthoredMipLevels++;}
                tex_swizzle_cached(level, (uint32_t*)(staged + offset), mw, mh);
                offset += (size_t)mw * mh * 4;
                if (mip + 1 < levels) tex_downsample_rgba(level, mw, mh);
                mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
            }
        } else {
            for (uint32_t y = 0; y < h; ++y) memcpy(staged + (size_t)y * pitch, rgba + (size_t)y * w * 4, w * 4);
        }
        stage_copy(dstOffset, stageIo, bytes);
    } else if (pot && !gStageOff && bytes > STAGE_BYTES / 2) {
        /* Too big for the staging ring at once (a 512x2048 texture is 4 MB): swizzled in cached memory, then copied by the
           RSX in pieces through the ring. Written into RSX memory by the PPU a word at a time it took 100-270 ms (the
           [spike] lines, 2026-11-28). */
        uint8_t* whole = (uint8_t*)memalign(128, bytes);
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
            free(whole);
        } else goto direct_pot;
    } else if (pot) {
    direct_pot:
        gDirectCopies++;
        memcpy(level, rgba, (size_t)w * h * 4);
        uint32_t mw = w, mh = h;
        size_t offset = 0;
        for (uint32_t mip = 0; mip < levels; ++mip) {
            uint8_t* authored = mip && source && source->width==w && source->height==h ? render_texture_decode_level(source,mip) : NULL;
            if(authored) {memcpy(level,authored,(size_t)mw*mh*4);free(authored);gAuthoredMipLevels++;}
            tex_swizzle_rgba(level, (volatile uint32_t*)((uint8_t*)t->pixels + offset), mw, mh);
            offset += (size_t)mw * mh * 4; /* packed levels have no inter-level padding */
            if (mip + 1 < levels) tex_downsample_rgba(level, mw, mh);
            mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1;
        }
    } else {
        gDirectCopies++;
        for (uint32_t y = 0; y < h; ++y)
            memcpy((uint8_t*)t->pixels + y * pitch, rgba + (size_t)y * w * 4, w * 4);
    }
    gUploadPrepNs += smg_now_ns() - prepStart;
    free(level);
    memset(&t->image, 0, sizeof(t->image));
    t->image.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | (pot ? GCM_TEXTURE_FORMAT_SWZ : GCM_TEXTURE_FORMAT_LIN);
    t->image.mipmap = (uint8_t)levels;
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
static uint32_t gDxtUploads, gDxtBytes;
static int upload_dxt1(GpuTexture* t, const RTexture* source) {
    const NebulaTexture* rec = nebula_texture_record(source->source);
    if (!rec) return 0;
    const uint32_t w = rec->width, h = rec->height;
    const int dxt5 = rec->layout == 0x83u; /* LAYOUT_DXT5 (render_core.c encode_record): 16-byte blocks */
    const uint32_t block = dxt5 ? 16u : 8u;
    uint32_t levels = (gDxtMipsOff || (rec->flags & NEBULA_TEXTURE_GENERATED_LEVELS)) ? 1 : rec->levels;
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
static int gNo1080 = 1; /* Default to 720p; debug menu can still select 1080p. */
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
static uint32_t frame_bytes(uint32_t w, uint32_t h) { return (w * 4u * ((h + 31u) & ~31u) + 0xFFFFu) & ~0xFFFFu; }
static void tile_frame(void) {
    for (int i = 0; i < 3; i++) gcmUnbindTile((uint8_t)i);
    gTiled = 0;
    const uint32_t pitch = W * 4u;
    if (gcmGetTiledPitchSize(pitch) != pitch) {
        smg_log("[rsx] frame %ux%u left linear (pitch %u is no tiled pitch)\n", W, H, pitch);
        return;
    }
    const uint32_t bytes = frame_bytes(W, H);
    int ok = 1;
    for (int i = 0; i < 2; i++)
        ok &= gcmSetTileInfo((uint8_t)i, GCM_LOCATION_RSX, gColorOffset[i], bytes, pitch, GCM_COMPMODE_DISABLED, 0, 0) == 0 &&
              gcmBindTile((uint8_t)i) == 0;
    ok &= gcmSetTileInfo(2, GCM_LOCATION_RSX, gDepthOffset, (gDepthPitch * ((H + 63u) & ~63u) + 0xFFFFu) & ~0xFFFFu, gDepthPitch,
                         GCM_COMPMODE_DISABLED, 0, 2) == 0 &&
          gcmBindTile(2) == 0;
    gTiled = ok;
    smg_log("[rsx] frame %ux%u tiled: %s\n", W, H, ok ? "colour and depth" : "FAILED (left as set)");
}
static void wait_for_flip(void);
static const uint16_t kInternal[6][2] = {{0, 0}, {640, 360}, {848, 480}, {960, 540}, {1280, 720}, {1920, 1080}};
static int gOutIdx = 1, gIntIdx = 0;       /* this start's */
static int gOutNext = -1, gIntNext = -1;   /* the file's (the next start's) */
static int gScaled;                        /* internal size != output size */
static uint32_t gOutW, gOutH, gDispOffset[2];
static uint32_t* gDispBuf[2];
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
    rsxFlushBuffer(ctx);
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
            uint32_t* depth = (uint32_t*)rsxMemalign(65536, (res.width * 4 * ((res.height + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
            uint32_t off[2], doff;
            if (!disp[0] || !disp[1] || !depth || rsxAddressToOffset(disp[0], &off[0]) || rsxAddressToOffset(disp[1], &off[1]) ||
                rsxAddressToOffset(depth, &doff)) {
                if (disp[0]) rsxFree(disp[0]);
                if (disp[1]) rsxFree(disp[1]);
                if (depth) rsxFree(depth);
                smg_log("[rsx] output %ux%u: no RSX memory\n", res.width, res.height);
            } else {
                memset(&cfg, 0, sizeof(cfg));
                cfg.resolution = kOutModes[ow], cfg.format = VIDEO_BUFFER_FORMAT_XRGB, cfg.pitch = res.width * 4, cfg.aspect = gAspect;
                if (videoConfigure(VIDEO_PRIMARY, &cfg, NULL, 0) != 0) {
                    rsxFree(disp[0]), rsxFree(disp[1]), rsxFree(depth);
                    smg_log("[rsx] output %ux%u: videoConfigure refused\n", res.width, res.height);
                } else {
                    for (int i = 0; i < 2; i++) {
                        memset(disp[i], 0, res.width * res.height * 4);
                        gcmSetDisplayBuffer(i, off[i], res.width * 4, res.width, res.height);
                        if (gDispBuf[i] && gDispBuf[i] != gColorBuf[i]) rsxFree(gDispBuf[i]);
                        gDispBuf[i] = disp[i], gDispOffset[i] = off[i];
                    }
                    if (gDispDepth) rsxFree(gDispDepth);
                    gDispDepth = depth, gDispDepthOffset = doff;
                    gOutW = res.width, gOutH = res.height, gOutIdx = ow, gResNow = ow;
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
                uint32_t* depth = (uint32_t*)rsxMemalign(65536, (aw * 4 * ((ah + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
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
                gDepthBuf = depth, gDepthOffset = doff, gDepthPitch = aw * 4;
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
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = W * 4, gTargetDepthPitch = 0;
    invalidate_draw_cache();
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

static s32 ring_callback(gcmContextData* c, u32 count) {
    gcmControlRegister volatile* ctrl = gcmGetControlRegister();
    uint32_t* start = c->current;
    if (start + count + RING_SPARE > gRingEnd) {
        /* The end: a jump to the ring's start, which the RSX takes when it gets there. */
        *start = gRingBeginOff | 0x20000000u; /* RSX_METHOD_FLAG_JUMP */
        __asm__ volatile("sync" ::: "memory");
        ctrl->put = gRingBeginOff;
        start = gRingBegin;
        gRingWraps++;
    } else {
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
static s32 sys_callback_wrap(gcmContextData* c, u32 count) {
    RENDER_AT("rsx: system command buffer callback (current, count)", (uint32_t)(uintptr_t)c->current, count);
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
    int o = 1, i = 0;
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "output=", 7)) o = atoi(line + 7);
            if (!strncmp(line, "internal=", 9)) i = atoi(line + 9);
        }
        fclose(f);
    }
    gOutNext = o >= 0 && o <= 2 ? o : 1, gIntNext = i >= 0 && i <= 5 ? i : 0;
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
    /* Prefer 720p for the frame budget; retain the display mode if unavailable. */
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
    cfg.pitch = res.width * 4;
    cfg.aspect = state.displayMode.aspect;
    if (videoConfigure(0, &cfg, NULL, 0) != 0) {
        if (mode == state.displayMode.resolution || videoGetResolution(state.displayMode.resolution, &res) != 0) return 0;
        cfg.resolution = state.displayMode.resolution, cfg.pitch = res.width * 4; /* 1080p refused: the TV's mode */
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
        if (gcmSetDisplayBuffer(i, gDispOffset[i], gOutW * 4, gOutW, gOutH) != 0) return 0;
    }
    if (gScaled) {
        gDispDepth = (uint32_t*)rsxMemalign(65536, (gOutW * 4 * ((gOutH + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
        if (!gDispDepth || rsxAddressToOffset(gDispDepth, &gDispDepthOffset)) return 0;
    }
    smg_log("[rsx] output %ux%u, drawn at %ux%u%s\n", gOutW, gOutH, W, H, gScaled ? " (scaled by the RSX at each flip)" : "");
    gDepthPitch = W * 4;
    gDepthBuf = (uint32_t*)rsxMemalign(65536, (gDepthPitch * ((H + 63) & ~63u) + 0xFFFF) & ~0xFFFFu);
    if (!gDepthBuf || rsxAddressToOffset(gDepthBuf, &gDepthOffset)) return 0;
    smg_log("[rsx] colour buffers at offsets 0x%08x, 0x%08x; depth at 0x%08x (pitch %u)\n", gColorOffset[0], gColorOffset[1], gDepthOffset, gDepthPitch);
    tile_frame();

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
    const uint32_t c = gColorBuf[i] ? gColorBuf[i][(gFrameH / 2) * gFrameW + 20] : 0;
    const uint32_t d = gDispBuf[i] ? gDispBuf[i][(gOutH / 2) * gOutW + 20] : 0;
    smg_log("[xmb-rsx] %s %u: frame %u, label %u, drawn px %08x, shown-buffer px %08x (want ~ 1a1340), tiled %d, %s\n", when,
            n, gFrames, gFrameLabel ? *gFrameLabel : 0, c, d, gTiled, g);
}
static void xmb_default_states(void);
static void xmb_restore(void) {
    wait_frame_done(gFrames); /* nothing in flight while tiles and display buffers are set again */
    int ok = 1;
    for (int i = 0; i < 2; i++) ok &= gcmSetDisplayBuffer(i, gDispOffset[i], gOutW * 4, gOutW, gOutH) == 0;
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
    flush_cpu_batch();
    wait_for_flip(); /* the frame before last is done: its vertex region and freed textures are free again */
    xmb_watch();
    movie_service();
    if (gVsync != gWantVsync) gVsync = gWantVsync, gcmSetFlipMode(gVsync ? GCM_FLIP_VSYNC : GCM_FLIP_HSYNC);
    capture_step();
    poll_probes();
    gpu_profile_poll();
    gFrames++;
    gGpuProfileActive = SMG_GPU_TIMESTAMPS && !gGpuProfileFrame && gFrames % 600 == 300;
    if(gGpuProfileActive){gGpuProfileFrame=gFrames;gGpuProfileCount=0;}
    RENDER_AT("rsx: freeing (frame, queued)", gFrames, gFreeCount);
    for (uint32_t i = 0; i < gFreeCount;) {
        if (gFrames - gFreeQueue[i].frame >= 2) {
            rsxFree(gFreeQueue[i].p);
            gFreeQueue[i] = gFreeQueue[--gFreeCount];
        } else {
            i++;
        }
    }
    gVertCursor = 0;
    gIndexCursor = 0;
    gSkinRowsUsed = 0, gSkinLabels = 0;
    input_frees_step(0);
    W = gFrameW, H = gFrameH;
    gTargetDepthPitch = 0;
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = W * 4;
    gFpCursor = 0;
    gDrawsThisFrame = 0;
    debug_find_frame(gFindIndex);
    gFindIndex = 0;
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
    rsxSetZMinMaxControl(ctx, GCM_FALSE, GCM_TRUE, GCM_FALSE);
    gGpuVertices = 0;
}

static void rsx_clear(uint32_t rgba, int color, int depth) {
    invalidate_draw_cache();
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
static void apply_draw_state(const RDraw* d) {
    apply_depth_range(d);
    const uint8_t src = scene_factor(d->blend.src), dst = scene_factor(d->blend.dst);
    const int alphaWrite = d->blend.alpha_write && (gSceneAlphaOld || gDrawingTarget);
    const uint32_t keys[3] = {
        (uint32_t)d->depth_test | (uint32_t)d->depth_func << 8 | (uint32_t)d->depth_write << 16 |
            (uint32_t)d->stencil_test << 24 | (uint32_t)d->stencil_op << 28,
        (uint32_t)d->blend.op | (uint32_t)src << 8 | (uint32_t)dst << 16,
        (uint32_t)d->blend.color_write | (uint32_t)alphaWrite << 8 | (uint32_t)(gCullMode ? d->cull : 0) << 16 | (uint32_t)gCullMode << 20
    };
    for (uint32_t group = 0; group < 3; ++group) {
        if (!gNoCaches && (gDrawValid & (1u << group)) && gDrawKeys[group] == keys[group]) { gStateSkipped++; continue; }
        gStateSent++;
        if (group == 0) {
            rsxSetDepthTestEnable(ctx, d->depth_test ? GCM_TRUE : GCM_FALSE);
            if (d->depth_test) rsxSetDepthFunc(ctx, GCM_NEVER + (d->depth_func & 7u));
            rsxSetDepthWriteEnable(ctx, d->depth_test && d->depth_write ? GCM_TRUE : GCM_FALSE);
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
        } else {
            rsxSetColorMask(ctx, (d->blend.color_write ? GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R : 0) |
                (alphaWrite ? GCM_COLOR_MASK_A : 0));
            /* Face culling as the game asks (NEBULA_CULL_BACK 1, FRONT 2). Until 2026-11-28 the RSX drew both faces of
               everything: Matter Splatter's stencil volumes (front faces add, back faces take) cancelled out, so its dark
               fill covered the screen; closed see-through objects blended twice; every back face cost fill. The RSX
               measures winding from the upper-left corner as D3D does (RPCS3's notes), and the game's front is clockwise
               there. Debug: 1 as the game, 2 the winding flipped, 0 off. */
            const uint8_t cull = gCullMode ? d->cull : 0;
            if (cull == 1 || cull == 2) {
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

static const ProgramEntry* find_program(uint64_t id) {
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

static void bind_fragment(const rsxFragmentProgram *fp,uint32_t offset) {
    if(!gNoCaches && gFragmentBound==fp) {
        if(gFragmentOffset==offset){gFragmentBindSkipped++;return;}
        rsxUpdateFragmentProgramLocation(ctx,offset,GCM_LOCATION_RSX);
        gFragmentBindAddress++;
    } else {
        rsxLoadFragmentProgramLocation(ctx,(rsxFragmentProgram*)fp,offset,GCM_LOCATION_RSX);
        gFragmentBindSent++;
    }
    gFragmentBound=fp;gFragmentOffset=offset;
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
#include "fp_cache.h"

/* The draw's copy of a program (`fp`, `size` bytes as cgcomp wrote it) in this frame's ring, constants written in
   (m[k] the draw's pixel rows, lights[k] its light rows, sheet its first map's size): 1, or 0 with no room. */
static int load_program_blob(const rsxFragmentProgram* fp, uint32_t size, const RDraw* d) {
    if(cached_fragment(fp,size,d))return 1;
    const uint32_t ucode_size = size - fp->ucode_off;
    if (gFpCursor + ucode_size + 64 > FP_RING) return 0;
    uint8_t* code = gFpRing[gFrames & 1] + gFpCursor;
    memcpy(code, (const uint8_t*)fp + fp->ucode_off, ucode_size);
    const rsxProgramConst* consts = (const rsxProgramConst*)((const uint8_t*)fp + fp->const_off);
    static const float kZero[4];
    for (uint32_t c = 0; c < fp->num_const; c++) {
        if (consts[c].index == 0xffffffffu) continue;
        const char* name = (const char*)fp + consts[c].name_off;
        const float* v = kZero;
        if (name[0] == 'm' && name[1] == '[') {
            uint32_t k = (uint32_t)atoi(name + 2);
            if (k < d->pixel_row_count) v = d->pixel_rows[k];
        } else if (strncmp(name, "lights[", 7) == 0) {
            uint32_t k = (uint32_t)atoi(name + 7);
            if (k < d->light_row_count) v = d->light_rows[k];
        } else if (strcmp(name, "screen") == 0) {
            static float s[4];
            s[0] = 1.0f / (float)W, s[1] = 1.0f / (float)H, s[2] = (float)W, s[3] = (float)H; /* the surface drawn to */
            v = s;
        } else if (strcmp(name, "wscreen") == 0) {
            static float s[4];
            s[0] = 1.0f / (float)W, s[1] = 1.0f / (float)H, s[2] = gWaterWposOff ? 0.0f : 1.0f, s[3] = 0.0f;
            v = s;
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
int gGlareTest; /* debug menu: 0 off; 1 mask, 2 uv1, 3 strength, 4 texture 0 of the Sun's glare as opaque colours */
static int load_program(const ProgramEntry* e, const RDraw* d) {
    const uint8_t *code=NULL;uint32_t size=0,which=0;
    if (e->id == 0x99265d76e8ece1efull && gGlareTest) {
        static const unsigned char* const kTest[4] = {smg_glare_mask, smg_glare_uv1, smg_glare_strength, smg_glare_tex0};
        static const uint32_t kSize[4] = {sizeof(smg_glare_mask), sizeof(smg_glare_uv1), sizeof(smg_glare_strength), sizeof(smg_glare_tex0)};
        const int k = (gGlareTest - 1) & 3;
        return load_program_blob((const rsxFragmentProgram*)kTest[k], kSize[k], d);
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
    case 0x99265d76e8ece1efull:code=smg_glare_line_exact;size=sizeof(smg_glare_line_exact);which=3;break;
    case 0xd21bc1528a941fb6ull:code=smg_sun_material;size=sizeof(smg_sun_material);which=4;break;
    }
    if(code){gMaterialFixDraws[which]++;return load_program_blob((const rsxFragmentProgram*)code,size,d);}
    return load_program_blob((const rsxFragmentProgram*)(gPack + e->offset), e->size, d);
}

static const ProgramEntry* find_vprogram(uint64_t id) {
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
static const rsxVertexProgram* written_vp(uint64_t vertex_program) {
    if (gWrittenGpuOff || gWrittenOff || !(vertex_program & NEBULA_PROGRAM_SITE)) return NULL;
    const uint32_t shader = (uint32_t)((vertex_program & ~NEBULA_PROGRAM_SITE) >> 1);
    for (unsigned k = 0; k < sizeof(kWrittenVp) / sizeof(kWrittenVp[0]); k++)
        if (kWrittenVp[k].blob && kWrittenVp[k].shader == shader) return (const rsxVertexProgram*)kWrittenVp[k].blob;
    return NULL;
}
int render_rsx_written_rows(uint64_t vertex_program) {
    if (!written_vp(vertex_program)) return -1; /* the same answer the draw will get (debug switches included) */
    const uint32_t shader = (uint32_t)((vertex_program & ~NEBULA_PROGRAM_SITE) >> 1);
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
#define INPUT_CACHE_BYTES (2u << 20)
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
        gFreeQueue[gFreeCount].p = p;
        gFreeQueue[gFreeCount++].frame = gFrames;
    } else {
        rsxFree(p); /* the queue is full: at once (rare) */
    }
}

static void arena_release(int a); /* below: shared vertex buffers */
static void rsx_meshes_dropped(uint32_t first, uint32_t count) {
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
    RENDER_AT("rsx: mesh copy, filling (vertices, indices)", g->vertex_count, g->index_count);
    float tmp[GPU_VERTEX_FLOATS];
    const uint64_t prepStart = smg_now_ns();
    RENDER_AT("rsx: packed vertex upload (stride, count)",plan.floats*4,g->vertex_count);
    {
        /* Through the staging ring and the RSX's DMA (see stage_take); written by the PPU only without it. */
        uint32_t dst = 0, io = 0;
        float* sv = (!g->dynamic && vbytes && !rsxAddressToOffset(v, &dst)) ? (float*)stage_take((uint32_t)vbytes, &io) : NULL;
        float* out = sv ? sv : v;
        for (uint32_t i = 0; !g->dynamic && i < g->vertex_count; i++) {
            g->fetch(g->ctx, i, tmp);
            gpu_input_pack(&plan,tmp,out+(size_t)i*plan.floats); /* ordered writes, no RSX readback */
        }
        if (sv) stage_copy(dst, io, (uint32_t)vbytes);
        else if (!g->dynamic) gDirectCopies++;
    }
    RENDER_AT("rsx: mesh index upload (bytes, count)",index16?2:4,g->index_count);
    {
        uint32_t dst = 0, io = 0;
        uint8_t* si = (ibytes && !rsxAddressToOffset(ix, &dst)) ? stage_take((uint32_t)ibytes, &io) : NULL;
        for (uint32_t i = 0; i < g->index_count; i++) {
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
    gMeshUploads++;
    gMeshUploadKB += (uint32_t)(((g->dynamic ? 0 : vbytes) + ibytes) >> 10);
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
static uint32_t gRawDraws, gRawVertices, gRawFallbacks;
int gRawColourOff; /* debug: colour-reading materials keep the placed route (float colours) */
static float* gConstAttr;
static uint32_t gConstAttrOffset;

#include "draw_batch.h"
static DrawBatchKey gCpuBatchKey;
static StreamPlan gCpuBatchPlan;
static float *gCpuBatchBase;
static uint32_t gCpuBatchVertices,gCpuBatchGroups,gCpuBatchMerged,gCpuBatchMergedVertices;
static void flush_cpu_batch(void) {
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
        const uint32_t* src = px + (size_t)(H - 1 - 2 * y) * W; /* bottom-up */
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
    wait_frame_done(gFrames), save_bmp(gColorBuf[gCurrent ^ 1], name);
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
        wait_frame_done(gFrames), save_bmp(gColorBuf[gCurrent ^ 1], name);
        gDbg.screenshot = 0;
    }
#if defined(SMG_TEST_SECONDS) && SMG_TEST_SECONDS > 0
    /* Test builds save the picture at frames 300 and 600 by themselves (USRDIR/smg_frame<n>.bmp). */
    if (gFrames == 301 || gFrames == 601) {
        char name[32];
        snprintf(name, sizeof(name), "smg_frame%u", gFrames - 1);
        wait_frame_done(gFrames), save_bmp(gColorBuf[gCurrent ^ 1], name);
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
        wait_frame_done(gFrames), save_bmp(gColorBuf[gCurrent ^ 1], name);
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
static void bind_cached_texture(uint32_t u, const RMap* map, const GpuTexture* t, int depthTest) {
        TextureBinding key;
        memset(&key, 0, sizeof(key));
        key.image = t->image;
        if (!gChannelsOff && map->texture && map->texture->channels && t != &gWhite) {
            /* A target read as its pass asked (NebulaTargetChannels): alpha in every channel, red in every channel, or
               colour with alpha one. Matter Splatter's mask is drawn into alpha only and read this way (2026-11-28: read
               as colour it was zero, the whole world masked out). */
            const uint32_t ch = map->texture->channels, from = ch == 1 ? GCM_TEXTURE_REMAP_COLOR_A : GCM_TEXTURE_REMAP_COLOR_R;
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
        const int useMips = !gNoMips && map->filter_valid && map->mip_filter && t->image.mipmap > 1;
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
        }
        float bias=map->filter_valid && isfinite(map->lod_bias)?map->lod_bias:0;
        if(bias<-16)bias=-16;
        if(bias>15.996f)bias=15.996f;
        key.lod_bias=(uint32_t)((int32_t)(bias*256.0f))&0x1fffu;
        key.anisotropy=GCM_TEXTURE_MAX_ANISO_1; /* preserve established sampling cost */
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

static void rsx_draw(const RDraw* d) {
    gCurPixel = d->pixel_program;
    if (!gInOverlay && debug_find_hidden(gFindIndex++, d->pixel_program, d->source_vertex, d->vertex_count)) return;
    if (gRefractMode == 3 && d->pixel_program == 0x3cfbd10ca5507e11ull) return; /* debug: the waterfall's streak layer hidden */
    if (!gTestDraw && gDrawsThisFrame++ >= SMG_DRAW_LIMIT && SMG_DRAW_LIMIT) return;
    if (d->vertex_count == 0 || gVertCursor + d->vertex_count > MAX_VERTICES) return;
    if (d->indices && gIndexCursor + d->index_count > MAX_INDICES) return;
    const uint64_t sampleStart=((++gDrawSampleSerial&31u)==0)?smg_now_ns():0;
    if(!SMG_GPU_TIMESTAMPS && append_cpu_batch(d)) {
        if (gDbg.dump_draws == 1) smg_log("[rsx-draw] p%016llx merged into the previous draw's batch (%u vertices)\n", (unsigned long long)d->pixel_program, d->vertex_count);
        if(sampleStart){gDrawSampleNs+=smg_now_ns()-sampleStart;gDrawSampleCount++;}
        RENDER_AT("rsx: effect triangles batched (vertices, draws)",gCpuBatchVertices,gCpuBatchMerged);return;
    }
    flush_cpu_batch();
    uint64_t mark_ = sampleStart;

    /* The pixel program and where its varyings go; without one, the colour times map 0. */
    static const uint8_t kBasic[24] = {1, 8, 3, 0, 0xFF};
    const ProgramEntry* prog = d->pixel_program && (gDebugMode == 0 || gDebugMode == 3) ? find_program(d->pixel_program) : NULL;
#if defined(SMG_GPU_TEST_VP)
    if (d->gpu) prog = NULL; /* debugging: the basic program shows the test's colour */
#endif
    if (d->pixel_program && !prog) render_program_note(3, d->pixel_program);
    const uint8_t* layout = prog ? prog->layout : kBasic;
    if (prog && !load_program(prog, d)) render_program_note(4, d->pixel_program), prog = NULL, layout = kBasic;
    else if (prog) render_program_note(5, d->pixel_program);
    /* Written shaders the backend has: text (font_text.hlsl), particles (particle.hlsl). */
    int written = 0;
    if (!prog && d->site_pixel == NEBULA_SHADER_FONT_TEXT && d->pixel_row_count >= 3 && gDebugMode == 0)
        written = load_program_blob((const rsxFragmentProgram*)smg_font_fpo, sizeof(smg_font_fpo), d);
    static const uint8_t kParticle[24] = {1, 8, 2, 9, 3, 0, 4, 1, 0, 2, 0xFF}; /* prm, env, uv0, uv1, clip position */
    if (!prog && d->site_pixel == NEBULA_SHADER_PARTICLE && d->pixel_row_count >= 23 && gDebugMode == 0) {
        const int variant = particle_fast_variant(d->pixel_rows, d->pixel_row_count);
        if(variant>=0) {
            written=load_program_blob((const rsxFragmentProgram*)smg_particle_fast[variant],smg_particle_fast_size[variant],d);
            gParticleFast++;
        } else {
            written = load_program_blob((const rsxFragmentProgram*)smg_particle_fpo, sizeof(smg_particle_fpo), d);
            gParticleFull++;
        }
        if (written) layout = kParticle;
    }
    /* Nebula's written materials (shaders/written, tools/written_materials.py): their pixel stage, the varyings
       their vertex stage left (render_core.c): colour, second colour, coordinates 0-3. */
    static uint8_t kWrittenLayout[24];
    if (!prog && !written && !gWrittenOff && d->site_pixel != 0xFF && gDebugMode == 0) {
        for (unsigned k = 0; k < sizeof(kWrittenFp) / sizeof(kWrittenFp[0]); k++) {
            const WrittenFp* w = &kWrittenFp[k];
            if (w->shader != d->site_pixel) continue;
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
    if (d->pixel_program == 0x99265d76e8ece1efull) {
        /* The Sun's glare: once, the bytes the RSX samples for each of its maps go to USRDIR (smg_glare_map<u>.bin: the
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
                static uint8_t copy[256 * 1024];
                const uint32_t n = t->alloc_bytes < sizeof(copy) ? t->alloc_bytes : (uint32_t)sizeof(copy);
                for (uint32_t k = 0; k < n; k += 4) memcpy(copy + k, (const uint8_t*)t->pixels + k, 4); /* word reads of RSX memory */
                fwrite(copy, 1, n, f);
                fclose(f);
                smg_log("[glare] map %u: %ux%u format 0x%02x pitch %u mipmap %u remap 0x%08x, %u bytes saved to %s\n", u, t->image.width,
                        t->image.height, t->image.format, t->image.pitch, t->image.mipmap, t->image.remap, n, path);
            }
        }
    }
    apply_draw_state(d);

    GpuMeshCopy* mc = NULL;
    int rawIndexed = 0; /* a raw ring draw: 1 in order, 2 indexed */
    uint32_t rawIndexOffset = 0;
    GpuMeshCopy dynamicCopy;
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
            (const rsxVertexProgram*)(gVPack + ve->offset);
#endif
        if (wvp) gWrittenGpuDraws++, gWrittenGpuVertices += d->gpu->vertex_count;
        /* A ring draw the RSX reads as the game wrote it: its records and indices copied in bulk, attributes from its
           layout, the vertex program places it (no per-vertex PPU work). Only inputs among the eight the RSX path binds. */
        /* Only written materials whose vertex stage ignores the vertex colours (the water track's water_road: Loopdeeswoop's
           ~520 ring draws, 38k vertices a frame, 12.7 ms of PPU placement otherwise). The game's own programs (the HUD's
           layout panes among them) broke on this route on the console (2026-11-27: white, misplaced dialog boxes) and
           keep the placed route; colours stay off it (the RSX's byte order for them is unproven). */
        /* Colour-reading written materials too (Loopdeeswoop's ocean_ring: ~200 ring draws a frame during the race, 27 ms of
           PPU placement), their colours bound as the game's bytes (R, G, B, A in memory order); debug: off (placed). */
        if (d->gpu->raw && wvp && (!gRawColourOff || !written_vp_colour(d->gpu->vertex_program)) && (vp->input_mask & ~0x71Fu) == 0) {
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
            if (gConstAttr && slots <= MAX_VERTICES - gVertCursor && (!indexed || icur + count + 4 <= MAX_INDICES)) {
                float* out = gVerts[gFrames & 1] + (size_t)gVertCursor * VERTEX_FLOATS;
                rsx_store_any(out, d->gpu->raw, bytes);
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
                upload_vertex_constants(vp, d->gpu);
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
                        bind_vertex_attrib(ctx, attributes[k], 0, vo, d->gpu->raw_stride, 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                    } else if (found >= 0 && (fmt != 2 || !gRawColourOff)) {
                        const uint32_t size = fmt == 0 ? 3 : fmt == 1 ? 2 : 4;
                        bind_vertex_attrib(ctx, attributes[k], 0, vo + li[found].offset, d->gpu->raw_stride, size,
                                           fmt == 2 ? GCM_VERTEX_DATA_TYPE_U8 : GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                    } else {
                        /* Absent: the PPU path's defaults (colour 0 white, the rest zero), every vertex the same. */
                        bind_vertex_attrib(ctx, attributes[k], 0, gConstAttrOffset + (k == 3 ? 16u : 0u), 0, 4,
                                           GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                    }
                }
                gRawDraws++, gRawVertices += d->gpu->raw_count;
                rawIndexed = indexed ? 2 : 1, rawIndexOffset = io;
                goto raw_bound;
            }
        }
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
                        queued = 1;
                    }
                }
            }
            if (!queued) {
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
            dynamicCopy = *mc;
            if (rsxAddressToOffset(out, &dynamicCopy.vertex_offset)) return;
            mc = &dynamicCopy;
            if(flatSite){gFlatAnimatedDraws++;gFlatAnimatedVertices+=d->gpu->vertex_count;}
            gHybridDraws++, gHybridVertices += d->gpu->vertex_count;
            gHybridNs += smg_now_ns() - t;
        }

        DRAW_MARK(2);
        if (flatSite) gFlatDraws++, gFlatVertices += d->vertex_count;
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
        upload_vertex_constants(vp, d->gpu);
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
    if(SMG_GPU_TIMESTAMPS && gGpuProfileActive && gGpuProfileCount<GPU_PROFILE_MAX && !gTestDraw) {
        profileSlot=(int)gGpuProfileCount++;
        gGpuProfile[profileSlot].vertex=d->source_vertex;gGpuProfile[profileSlot].pixel=d->source_pixel;
        gGpuProfile[profileSlot].mesh=d->mesh_key;gGpuProfile[profileSlot].vertices=d->vertex_count;
        gGpuProfile[profileSlot].blend=d->blend.op;
        rsxSetTimeStamp(ctx,GPU_REPORT_BASE+profileSlot*2);
    }
    /* The arrays are bound at this draw's own vertices: they start at 0 (the cursor was counted twice). */
    if (rawIndexed == 2) {
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, rawIndexOffset, d->gpu->vertex_count, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        gGpuVertices += d->gpu->vertex_count;
    } else if (rawIndexed == 1) {
        rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, d->gpu->vertex_count);
        gGpuVertices += d->gpu->vertex_count;
    } else if (mc) {
        RENDER_AT("rsx: mesh indexed submit (offset, count)", mc->index_offset, d->gpu->index_count);
        rsxDrawIndexArray(ctx, GCM_TYPE_TRIANGLES, mc->index_offset, d->gpu->index_count, mc->index_type, GCM_LOCATION_RSX);
        gGpuVertices += d->gpu->vertex_count;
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
    } else {
        RENDER_AT("rsx: array submit (first, count)", 0, d->vertex_count);
        if(!SMG_GPU_TIMESTAMPS && draw_batch_eligible(d)) {
            draw_batch_key(&gCpuBatchKey,d,W,H,gDebugMode);
            gCpuBatchBase=gVerts[gFrames&1]+(size_t)gVertCursor*VERTEX_FLOATS;
            gCpuBatchVertices=d->vertex_count;
        } else rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLES, 0, d->vertex_count);
    }
    if(SMG_GPU_TIMESTAMPS && profileSlot>=0)rsxSetTimeStamp(ctx,GPU_REPORT_BASE+profileSlot*2+1);
    if (!rawIndexed && (!mc || (d->gpu && d->gpu->dynamic))) gVertCursor += d->vertex_count; /* raw: counted when copied */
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

static void rsx_texture_made_inner(RTexture* t);
static void rsx_texture_made(RTexture* t) {
    const uint64_t t0 = smg_now_ns();
    rsx_texture_made_inner(t);
    const uint64_t dt = smg_now_ns() - t0;
    gSpikeTexNs += dt, gSpikeTexCount++;
    if (dt / 1000u > gSpikeTexBig) gSpikeTexBig = (uint32_t)(dt / 1000u), gSpikeTexBigW = t->width, gSpikeTexBigH = t->height;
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
    if (!t->rgba && !render_texture_ready(t)) {
        free(g);
        t->backend = NULL;
        return;
    }
    const uint32_t pw = next_pow2(t->width), ph = next_pow2(t->height);
    uint8_t* scaled = (pw != t->width || ph != t->height) ? to_pow2(t->rgba, t->width, t->height, pw, ph) : NULL;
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

static void rsx_texture_dropped(RTexture* t) {
    flush_cpu_batch();
    GpuTexture* g = (GpuTexture*)t->backend;
    if (!g) return;
    if (gFreeCount < FREE_QUEUE) {
        gUploadBytes -= g->alloc_bytes;
        gFreeQueue[gFreeCount].p = g->pixels;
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
    frame.image.width = (u16)gFrameW, frame.image.height = (u16)gFrameH, frame.image.pitch = gFrameW * 4;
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
    gSurfaceOffset = gDispOffset[gCurrent], gSurfacePitch = gOutW * 4;
    gTargetDepthOffset = gDispDepthOffset, gTargetDepthPitch = gOutW * 4;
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

static void rsx_show(uint32_t frame) {
    if (gSpikeFrameStart) {
        const uint64_t dt = smg_now_ns() - gSpikeFrameStart;
        static uint32_t sSpikes;
        if (dt > 40000000ull && sSpikes < 200) {
            sSpikes++;
            smg_log("[spike] render frame %u %.1f ms: textures made %.1f ms (%u, slowest %.1f ms %ux%u), meshes copied %.1f ms (%u), "
                    "the rest %.1f ms\n", gFrames, dt / 1e6, gSpikeTexNs / 1e6, gSpikeTexCount, gSpikeTexBig / 1e3, gSpikeTexBigW,
                    gSpikeTexBigH, gSpikeMeshNs / 1e6, gSpikeMeshCount, (dt - gSpikeTexNs - gSpikeMeshNs) / 1e6);
        }
    }
    flush_cpu_batch();
    if(gPreparedAsync){gPreparedParticleMask=spu_prepare_finish();gPreparedAsync=0;}
    (void)frame;
    test_pattern();
    gDbg.draws = gDrawsThisFrame, gDbg.vertices = gVertCursor;
    if (gScaled) present_scaled(); /* the frame onto the output's buffer; the overlay after, at the output's size */
    gInOverlay = 1;
    debug_overlay();
    gInOverlay = 0;
    flush_cpu_batch();
    if (gScaled) {
        W = gFrameW, H = gFrameH, gTargetDepthPitch = 0;
        gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = W * 4;
    }
    skin_async_check(gSkinTailAt[(gFrames + 1) & 1]); /* the previous frame's jobs */
    gSkinTailAt[gFrames & 1] = skin_async_tail();
    rsxSetWriteBackendLabel(ctx, FRAME_LABEL, gFrames); /* written once the RSX has drawn this frame */
    if (gcmSetFlip(ctx, gCurrent) == 0) {
        gcmSetWaitFlip(ctx);
        rsxFlushBuffer(ctx);
        gFlipPending = 1;
    }
    gCurrent ^= 1;
}

/* Caller has stopped command production. Poll the existing frame fence with a
   deadline; no new wait-flip command and no unbounded rsxFinish on the exit path. */
int render_rsx_shutdown(void) {
    flush_cpu_batch();
    if (!ctx) return 1;
    rsxFlushBuffer(ctx);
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
    smg_log("[skin-draws] %u skinned draws %u vertices placed by the skinning SPU\n", gSkinDraws, gSkinVertices);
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
    smg_log("[upload] %u copies by the RSX (%.1f MB), %u written by the PPU, %u ring wraps; %.2f ms PPU preparing uploads\n",
            gStagedCopies,(double)gStagedBytes/1048576.0,gDirectCopies,gStageWraps,(double)gUploadPrepNs/1e6);
    gStagedCopies=gDirectCopies=gStageWraps=0;gStagedBytes=0;gUploadPrepNs=0;
    smg_log("[written] %u draws with a written material's own pixel stage, %u vertices through its PPU vertex stage, %u draws %u vertices through its RSX vertex program\n",
            gWrittenDraws, gWrittenVertices, gWrittenGpuDraws, gWrittenGpuVertices);
    gWrittenDraws = 0, gWrittenVertices = 0, gWrittenGpuDraws = 0, gWrittenGpuVertices = 0;
    smg_log("[raw-ring] %u ring draws (%u records) read by the RSX as written, %u placed instead (identity matrix); %.1f MB through 16-byte stores\n",
            gRawDraws, gRawVertices, gRawFallbacks, (double)gVecStoreBytes / 1048576.0);
    gRawDraws = gRawVertices = gRawFallbacks = 0, gVecStoreBytes = 0;
    {
        extern uint32_t gDxtEncoded, gDxtEncodedKB, gDxtEncodeUs, gWideVertices, gSiteMeshDraws, gSiteSkipped, gTargetsFreed;
        smg_log("[dxt] %u textures uploaded compressed (%u KB); %u encoded from RGBA at registration (%u KB, %.1f ms); "
                "%u widened corners, %u site-mesh draws (%u left out: no RSX program), %u targets freed since report\n", gDxtUploads, gDxtBytes >> 10, gDxtEncoded, gDxtEncodedKB,
                gDxtEncodeUs / 1000.0, gWideVertices, gSiteMeshDraws, gSiteSkipped, gTargetsFreed);
        gDxtUploads = gDxtBytes = 0, gDxtEncoded = gDxtEncodedKB = gDxtEncodeUs = 0, gWideVertices = gSiteMeshDraws = gSiteSkipped = gTargetsFreed = 0;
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
    smg_log("[authored-mips] %u original image levels uploaded since report\n",gAuthoredMipLevels);gAuthoredMipLevels=0;
    smg_log("[particles] %u simple fast draws, %u full draws since report\n",gParticleFast,gParticleFull);
    gParticleFast=gParticleFull=0;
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
        queue_free(g->pixels);
        if (g->depth) queue_free(g->depth);
        free(g);
    }
    target->backend = NULL;
    g = (GpuTexture*)calloc(1, sizeof(GpuTexture));
    const uint32_t pitch = (w * 4 + 63) & ~63u;
    if (!g || !(g->pixels = (uint32_t*)rsxMemalign(128, (size_t)pitch * h))) {
        free(g);
        return NULL;
    }
    g->depth_pitch = pitch;
    const size_t depth_bytes = ((size_t)pitch * ((h + 63u) & ~63u) + 65535u) & ~(size_t)65535u;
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
        rsxFree(g->pixels);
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
    target->backend = g;
    target->width = w, target->height = h;
    return g;
}

static int rsx_target_begin(RTexture* target, uint32_t w, uint32_t h) {
    flush_cpu_batch();
    GpuTexture* g = target_picture(target, w, h);
    if (!g) return 0;
    gSurfaceOffset = g->image.offset, gSurfacePitch = g->image.pitch;
    gTargetDepthOffset = g->depth_offset, gTargetDepthPitch = g->depth_pitch;
    W = g->image.width, H = g->image.height;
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
    gSurfaceOffset = gColorOffset[gCurrent], gSurfacePitch = W * 4;
    set_surface();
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
    frame.image.width = (u16)gFrameW, frame.image.height = (u16)gFrameH, frame.image.pitch = gFrameW * 4;
    frame.image.offset = gColorOffset[gCurrent];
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

static const RBackend kRsx = {NULL, rsx_frame_begin, rsx_clear, rsx_draw, rsx_texture_made, rsx_show, rsx_texture_dropped, 1, rsx_gpu_ready,
                               rsx_meshes_dropped, rsx_target_begin, rsx_target_end, rsx_copy_frame, rsx_resize, rsx_prepare_begin, rsx_prepare_gpu, rsx_prepare_end, rsx_probe, rsx_probe_results, rsx_prepare_particles, rsx_prepared_particles,rsx_prepare_reset};
const RBackend* render_rsx_backend(void) { return &kRsx; }
