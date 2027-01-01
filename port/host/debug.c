/* The debug menu (debug.h): R3 opens and closes it (when Settings > General > Debug menu is on). Its first page lists
   categories; up and down choose, Cross or Right opens one, Circle goes back (and closes from the list). In a category,
   Cross or left and right change a row. The renderer draws its lines over the frame (render_rsx.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "debug.h"
#include "render.h"
#include "ps3_pad.h"
#include "ps3_move.h"

DebugState gDbg = {.shake = 3}; /* the performance overlay starts off (menu: Performance overlay, or opt stats 1) */
void render_memo_forget(void); /* render_core.c: kept draws are worked out again */

int render_rsx_debug_mode(void);
int render_rsx_video_next(int which);           /* render_rsx.c: 0 output, 1 internal resolution */
int render_rsx_video_now(int which);
void render_rsx_video_set_next(int which, int value);
void render_rsx_set_debug_mode(int mode);
void smg_log(const char* fmt, ...);
uint64_t smg_now_ns(void);
void debug_memory_report(void);            /* host.c */
uint32_t debug_warp_count(void);           /* host.c: the galaxy table */
uint32_t debug_warp_stars(uint32_t i);
const char* debug_warp_name(uint32_t i, uint32_t star);
void debug_warp_go(uint32_t i, uint32_t star);
void debug_room_go(void);                  /* host.c: the Decomp Room (tools/decomp_room.py) */
int debug_room_ready(void);
extern float gVolMaster, gVolMusic, gVolEffects; /* audio.c */

static uint32_t gWarpGalaxy, gWarpStarSel = 1;
extern int gWrittenOff; /* render_core.c: Nebula's written materials' own stages */
int gMovieVideoOff; /* movie.c: the movies' pictures decoded (0) or black (1) */
extern int gCrystalTest, gCrystalVp, gVpCacheOff, gTccTest, gCopyAlphaOne, gPcFix;
extern int gRefractMode, gProjOnRsx, gNoMips; /* render_rsx.c: how the water's screen-copy reads find their place */
extern int gRingGpuOff, gGpuOff;
extern int gCullOff, gCullMulti, gCullLog;
extern int gWrittenGpuOff;
extern int gRsxClipsOff;
extern int gVectorStoresOff; /* render_rsx.c: vertex writes a float at a time */
extern int gHybridWorldOff;
extern int gRawRingOff, gArenaOff; /* render_core.c, render_rsx.c */
extern int gRawGameOff, gRawGameAll, gDepthClearKeep, gClearFillKeep;
extern int gDxtOff, gDxtMipsOff, gRawColourOff, gSiteCpuOn, gReportScreen, gSceneAlphaOld, gChannelsOff, gCullMode, gTargetDepthOwn, gDepthRangeOff, gWarmOff, gMeshBudgetOff;
extern uint32_t gReportCount; /* render_core.c, render_rsx.c: compressed textures (new uploads) */
extern int gWaterWposOff; /* render_rsx.c */ /* render_core.c: world-row skinned meshes on the CPU */ /* render_core.c: the CPU cuts triangles at the near plane again */ /* render_rsx.c: written materials' vertex stages on the PPU */ /* render_core.c: off-screen meshes drawn too */ /* render_core.c: ring draws' vertex programs on the CPU */

static const char* const kModes[] = {"normal", "basic shader", "basic, no textures", "white textures"};

/* The draw finder: candidates [lo, hi) of the frame's draws; [lo, mid) hidden. Right or Cross: "what I look for went"
   (it is among the hidden), Left: "it is still there" (among the shown). One left: its programs on the overlay and in
   smg.log ([find]); another press ends it. Hold the camera still: the order of draws must not change between steps. */
static struct { int on; uint32_t lo, hi, total, found_at, verts; uint64_t pixel, vertex; } gFind;
static uint32_t find_mid(void) { return gFind.hi - gFind.lo > 1 ? gFind.lo + (gFind.hi - gFind.lo) / 2 : gFind.hi; }
int debug_find_hidden(uint32_t at, uint64_t pixel, uint64_t vertex, uint32_t vertices) {
    if (!gFind.on) return 0;
    if (at == gFind.lo) gFind.pixel = pixel, gFind.vertex = vertex, gFind.verts = vertices, gFind.found_at = at;
    return at >= gFind.lo && at < find_mid();
}
void debug_find_frame(uint32_t draws) { gFind.total = draws; }
static void find_step(int step) {
    if (!gFind.on) {
        gFind.on = 1, gFind.lo = 0, gFind.hi = gFind.total;
    } else if (gFind.hi - gFind.lo <= 1) {
        gFind.on = 0;
        smg_log("[find] ended\n");
        return;
    } else if (step > 0) {
        gFind.hi = find_mid();
    } else {
        gFind.lo = find_mid();
    }
    if (gFind.hi - gFind.lo <= 1)
        smg_log("[find] draw %u of %u: pixel %016llx vertex %016llx, %u vertices\n", gFind.lo, gFind.total,
                (unsigned long long)gFind.pixel, (unsigned long long)gFind.vertex, gFind.verts);
    else
        smg_log("[find] candidates %u-%u, hiding %u-%u\n", gFind.lo, gFind.hi - 1, gFind.lo, find_mid() - 1);
}

/* ---- the debug menu: categories of rows ---- */
enum { IT_WARP_GALAXY, IT_WARP_STAR, IT_WARP_GO, IT_ROOM, IT_STATS, IT_FPS, IT_PACING, IT_WRITTEN, IT_RINGGPU, IT_CULL, IT_WRITTENGPU, IT_RSXCLIP, IT_VECSTORE, IT_HYBWORLD, IT_RAWRING, IT_WATERWPOS, IT_ARENA, IT_DXT, IT_DXTMIPS, IT_RAWCOLOUR, IT_SITECPU, IT_SCENEALPHA, IT_CHANNELS, IT_CULL_FACES, IT_TDEPTH, IT_DRANGE, IT_WARM, IT_MESHBUDGET, IT_MOVIEPIC, IT_REFRACT, IT_PROJ, IT_WORLDROWS, IT_MIPS, IT_MODE, IT_3D, IT_2D,
       IT_DUMP, IT_SHOT, IT_MEMORY, IT_FIND, IT_REPORT, IT_SHAKE_METER, IT_MOVE_AIM, IT_QUIT };
typedef struct { const char* name; int items[16]; int count; } DebugCat;
static const DebugCat kCats[] = {
    {"Warp", {IT_WARP_GALAXY, IT_WARP_STAR, IT_WARP_GO, IT_ROOM}, 4},
    {"Performance", {IT_STATS, IT_FPS, IT_PACING}, 3},
    {"Graphics", {IT_DXT, IT_DXTMIPS, IT_RAWRING, IT_RAWCOLOUR, IT_WATERWPOS, IT_SITECPU, IT_WRITTENGPU, IT_RSXCLIP, IT_VECSTORE, IT_HYBWORLD, IT_RINGGPU, IT_CULL, IT_WRITTEN, IT_MODE, IT_3D, IT_2D}, 16},
    {"Graphics 2", {IT_CULL_FACES, IT_DRANGE, IT_TDEPTH, IT_WARM, IT_MESHBUDGET, IT_SCENEALPHA, IT_CHANNELS, IT_ARENA, IT_MOVIEPIC, IT_REFRACT, IT_PROJ, IT_MIPS}, 12},
    {"Tools", {IT_REPORT, IT_SHOT, IT_MEMORY}, 3},
    {"Input", {IT_SHAKE_METER, IT_MOVE_AIM}, 2},
    {"Quit to the XMB", {IT_QUIT}, 1},
};
#define CAT_COUNT ((int)(sizeof(kCats) / sizeof(kCats[0])))
static int gCat = -1; /* -1: the list of categories */
int gDebugEnabled;    /* Settings > General > Debug menu */

static void change(int item, int step) {
    render_memo_forget(); /* a switch may change how a draw is worked out */
    switch (item) {
    case IT_WARP_GALAXY: {
        const uint32_t n = debug_warp_count();
        gWarpGalaxy = (gWarpGalaxy + n + (uint32_t)(step > 0 ? 1 : n - 1)) % n;
        gWarpStarSel = 1;
        break;
    }
    case IT_WARP_STAR: {
        const uint32_t n = debug_warp_stars(gWarpGalaxy);
        if (n) gWarpStarSel = (gWarpStarSel - 1 + n + (uint32_t)(step > 0 ? 1 : n - 1)) % n + 1;
        break;
    }
    case IT_WARP_GO: if (step > 0) debug_warp_go(gWarpGalaxy, gWarpStarSel), gDbg.menu_open = 0; break;
    case IT_ROOM: if (step > 0 && debug_room_ready()) debug_room_go(), gDbg.menu_open = 0; break;
    case IT_STATS: gDbg.show_stats ^= 1; break;
    case IT_FPS: gDbg.fps_mode = (gDbg.fps_mode + FPS_MODES + step) % FPS_MODES; break;
    case IT_PACING: gDbg.pacing = (gDbg.pacing + PACING_MODES + step) % PACING_MODES; break;
    case IT_WRITTEN: gWrittenOff ^= 1; break;
    case IT_MOVIEPIC: gMovieVideoOff ^= 1; break;
    case IT_REFRACT: gRefractMode = (gRefractMode + 1) % 3; break;
    case IT_PROJ: gProjOnRsx ^= 1; break;
    case IT_MIPS: gNoMips ^= 1; break;
    case IT_RINGGPU: gRingGpuOff ^= 1; break;
    case IT_CULL: gCullOff ^= 1; break;
    case IT_WRITTENGPU: gWrittenGpuOff ^= 1; break;
    case IT_RSXCLIP: gRsxClipsOff ^= 1; break;
    case IT_VECSTORE: gVectorStoresOff ^= 1; break;
    case IT_RAWRING: gRawRingOff ^= 1; break;
    case IT_WATERWPOS: gWaterWposOff ^= 1; break;
    case IT_ARENA: gArenaOff ^= 1; break;
    case IT_DXT: gDxtOff ^= 1; break;
    case IT_DXTMIPS: gDxtMipsOff ^= 1; break;
    case IT_RAWCOLOUR: gRawColourOff ^= 1; break;
    case IT_SITECPU: gSiteCpuOn ^= 1; break;
    case IT_SCENEALPHA: gSceneAlphaOld ^= 1; break;
    case IT_CHANNELS: gChannelsOff ^= 1; break;
    case IT_CULL_FACES: gCullMode = (gCullMode + 3 + step) % 3; break;
    case IT_TDEPTH: gTargetDepthOwn ^= 1; break;
    case IT_DRANGE: gDepthRangeOff ^= 1; break;
    case IT_WARM: gWarmOff ^= 1; break;
    case IT_MESHBUDGET: gMeshBudgetOff ^= 1; break;
    case IT_HYBWORLD: gHybridWorldOff ^= 1; break;
    case IT_MODE: render_rsx_set_debug_mode((render_rsx_debug_mode() + 4 + step) % 4); break;
    case IT_3D: gDbg.hide_3d ^= 1; break;
    case IT_2D: gDbg.hide_2d ^= 1; break;
    case IT_DUMP: if (step > 0) gDbg.dump_draws = 1, smg_log("[debug] the next frame's draws follow\n"); break;
    case IT_SHOT: if (step > 0) gDbg.screenshot = 1; break;
    case IT_MEMORY: if (step > 0) debug_memory_report(); break;
    case IT_FIND: find_step(step); break;
    case IT_REPORT: if (step > 0) gReportScreen = 2; break;
    case IT_MOVE_AIM: move_set_aim_mode(move_aim_mode() + step); break;
    case IT_QUIT: if (step > 0) gDbg.quit = 1; break;
    default: break;
    }
}

/* The switches by name, for the lab's routes ("opt <name> <value>", host.c lab_command): the same variables the rows
   above change. New switches go here too, so every one can be A/B-tested in one run. */
extern int gPartCpu, gPartFreq, gPartCheck, gSnowVecOff, gSnowCheck, gSnowBatchOff; /* render_core.c, render_rsx.c; SnowFloor.cpp */
int gReduceExact; /* nebula_math.h: the large-angle reduction */
extern int gL8FastOff, gStageWaitAll, gStageOver, gTexRecycleOff, gVramBottomUp, gDecodeSlow, gGlareDump, gSwizTileOff, gAsyncReadOff, gPeekCacheOff, gTexRegLock, gNativeLum, gLumRemap, gLumCheck, gNativeL8, gWrittenFast, gFetchWordsOff, gFetchCheck, gRenderSample, gDumpBoot, gMeshSpu, gMeshSpuWork, gFetchPrefetchOff, gFetchZeroOff, gSwizRsx, gSwizCheck, gNpotBlit, gNpotCheck, gNpotOrigin, gNpotInX, gNpotInY, gPartialPageOff, gPageCheck, gBgmNames;
extern int gPartBand, gRawMain, gRawPrefetch, gRawBatch;
extern int gZClip, gNearClip, gNearClipMax, gNearRatio, gStreamZRaw, gSeaVp, gSeaTest, gRotSign, gBubbleView, gPartRing, gAlphaSkip, gMirrorCull, gMirrorView, gTexPunch, gSkinOff, gMarkFunc, gTexgenScale, gBlockProbe, gZoneOff, gZcullOff, gFxOff, gCopySkipOff, gTexUpdLock, gPartCaseOff, gRgbaMips, gMipStreamOff, gBigHeap, gEnhMips, gRingFast, gShowMesh, gUvProbe, gUvScale, gRowsOff, gLookupOff, gTargetTileOff, gCullAll, gVpTest, gStencilSkipOff, gSmtPrio, gPaletteCpu, gRingFlatOff, gMemoOff, gPlanOff, gRingK, gRingNoStep, gPartSlim, gPartFix, gWcamFast, gTakeSwap; /* render_rsx.c, render_core.c */
extern int gBloomOff, gBloomStage, gBloomWii, gBloomClear, gBloomSum, gBloomHalves, gBloomArena; /* render_rsx.c */
extern int gRaysOff, gRaysCheck, gShadowGravOff, gLightKeepOff, gRaysAlone, gRayKeepOff; /* ray_async.c */
extern int gEncOn; /* render_rsx.c: kept draws encoded by an SPU */
extern int gBusPpu; /* audio.c: the bus stage on the PPU */
extern int gRowsPpu; /* render_core.c: the frame's matrix rows made on the PPU */
extern int gSkinKeepOff; /* render_core.c */
extern int gBowlRsx, gPartTestGen; /* render_rsx.c */
extern int gDxtSpu, gDxtCheck, gDxtVec, gGpuDrawsAll;
int nebula_ps3_plant_draws; /* WaterPlant.cpp: opt plantdraws 1, a draw a plant (the original) */
int nebula_ps3_snow_draws; /* MarineSnow.cpp: opt snowdraws 0 one draw in all, 2 a draw a cell, 1 a draw a flake (the original) */ /* spu_jobs.c, render_core.c */
extern int gPrioMode; /* host.c: the render thread's priority (render_priority_step) */
extern int gPoseOff; /* pose_async.c: clips sampled ahead by an SPU */
extern int gShadowClipOff, gStencilBoxOff, gCopyCullKeep, gBloomBoxOff, gBloomClearBox; /* game: MarioShadow.cpp, the shadow polygons whole */
extern int gSessionProbeDump, gSessionProbe[2], gSessionShotEvery, gSessionShotMax, gSessionShot[2], gSessionAnims, gSessionShotAnim, gSessionShotFrom, gSessionProbeAnim, gSessionProbeSkip[2];
extern int gSessionSteps, gSessionFirst, gSessionLast, gSessionHud, gMixDouble, gPoseLateOwn; /* session.c: a play session's schedule and overlay */
static const struct { const char* name; int* v; } kOpts[] = {
    {"sessionsteps", &gSessionSteps}, {"sessionfirst", &gSessionFirst}, {"sessionlast", &gSessionLast}, {"sessionhud", &gSessionHud}, {"mixdouble", &gMixDouble}, {"poselateown", &gPoseLateOwn}, {"sessionprobe", &gSessionProbe[0]}, {"sessionprobe2", &gSessionProbe[1]}, {"probedump", &gSessionProbeDump}, {"sessionshot", &gSessionShot[0]}, {"sessionshot2", &gSessionShot[1]}, {"sessionshotevery", &gSessionShotEvery}, {"sessionshotmax", &gSessionShotMax}, {"sessionshotfrom", &gSessionShotFrom}, {"sessionanims", &gSessionAnims}, {"sessionshotanim", &gSessionShotAnim}, {"sessionprobeanim", &gSessionProbeAnim}, {"sessionprobeskip", &gSessionProbeSkip[0]}, {"sessionprobe2skip", &gSessionProbeSkip[1]},
    {"shadowclipoff", &gShadowClipOff}, {"stencilboxoff", &gStencilBoxOff}, {"copycullkeep", &gCopyCullKeep}, {"bloomboxoff", &gBloomBoxOff}, {"bloomclearbox", &gBloomClearBox},
    {"written", &gWrittenOff}, {"moviepic", &gMovieVideoOff}, {"refract", &gRefractMode}, {"crystaltest", &gCrystalTest}, {"crystalvp", &gCrystalVp}, {"tcc", &gTccTest}, {"copyalpha", &gCopyAlphaOne}, {"pcfix", &gPcFix}, {"vpcacheoff", &gVpCacheOff}, {"projrsx", &gProjOnRsx},
    {"nomips", &gNoMips}, {"ringgpuoff", &gRingGpuOff}, {"gpuoff", &gGpuOff}, {"culloff", &gCullOff}, {"cullmulti", &gCullMulti}, {"culllog", &gCullLog}, {"writtengpuoff", &gWrittenGpuOff},
    {"rsxclipsoff", &gRsxClipsOff}, {"vecstoresoff", &gVectorStoresOff}, {"hybworldoff", &gHybridWorldOff},
    {"rawringoff", &gRawRingOff}, {"rawgameoff", &gRawGameOff}, {"rawgameall", &gRawGameAll}, {"depthclearkeep", &gDepthClearKeep}, {"clearfillkeep", &gClearFillKeep}, {"arenaoff", &gArenaOff}, {"dxtoff", &gDxtOff}, {"dxtmipsoff", &gDxtMipsOff},
    {"rawcolouroff", &gRawColourOff}, {"sitecpu", &gSiteCpuOn}, {"scenealphaold", &gSceneAlphaOld},
    {"channelsoff", &gChannelsOff}, {"cullmode", &gCullMode}, {"tdepthown", &gTargetDepthOwn},
    {"drangeoff", &gDepthRangeOff}, {"warmoff", &gWarmOff}, {"meshbudgetoff", &gMeshBudgetOff},
    {"waterwposoff", &gWaterWposOff}, {"partband", &gPartBand}, {"rawmain", &gRawMain}, {"rawprefetch", &gRawPrefetch}, {"rawbatch", &gRawBatch}, {"texpunch", &gTexPunch}, {"zculloff", &gZcullOff}, {"fxoff", &gFxOff}, {"texupdlock", &gTexUpdLock}, {"partcaseoff", &gPartCaseOff}, {"partcpu", &gPartCpu}, {"partfreq", &gPartFreq}, {"partcheck", &gPartCheck}, {"snowvecoff", &gSnowVecOff}, {"snowcheck", &gSnowCheck}, {"snowbatchoff", &gSnowBatchOff}, {"reduceexact", &gReduceExact}, {"rgbamips", &gRgbaMips}, {"mipstreamoff", &gMipStreamOff}, {"bigheap", &gBigHeap}, {"enhmips", &gEnhMips}, {"ringfast", &gRingFast}, {"ringk", &gRingK}, {"ringnostep", &gRingNoStep}, {"partslim", &gPartSlim}, {"partfix", &gPartFix}, {"wcamfast", &gWcamFast}, {"takeswap", &gTakeSwap}, {"showmesh", &gShowMesh}, {"uvprobe", &gUvProbe}, {"uvscale", &gUvScale}, {"zoneoff", &gZoneOff}, {"blockprobe", &gBlockProbe}, {"texgenscale", &gTexgenScale}, {"markfunc", &gMarkFunc}, {"skinoff", &gSkinOff}, {"l8fastoff", &gL8FastOff}, {"stagewaitall", &gStageWaitAll}, {"stageover", &gStageOver}, {"texrecycleoff", &gTexRecycleOff}, {"vrambottomup", &gVramBottomUp}, {"decodeslow", &gDecodeSlow}, {"glaredump", &gGlareDump}, {"swiztileoff", &gSwizTileOff}, {"asyncreadoff", &gAsyncReadOff}, {"partialpageoff", &gPartialPageOff}, {"pagecheck", &gPageCheck}, {"bgmnames", &gBgmNames}, {"peekcacheoff", &gPeekCacheOff}, {"texreglock", &gTexRegLock}, {"npotblit", &gNpotBlit}, {"nativelum", &gNativeLum}, {"lumremap", &gLumRemap}, {"lumcheck", &gLumCheck}, {"nativel8", &gNativeL8}, {"writtenfast", &gWrittenFast}, {"fetchwordsoff", &gFetchWordsOff}, {"fetchcheck", &gFetchCheck}, {"rendersample", &gRenderSample}, {"dumpboot", &gDumpBoot}, {"meshspu", &gMeshSpu}, {"meshspuwork", &gMeshSpuWork}, {"fetchprefetchoff", &gFetchPrefetchOff}, {"fetchzerooff", &gFetchZeroOff}, {"swizrsx", &gSwizRsx}, {"swizcheck", &gSwizCheck}, {"npotcheck", &gNpotCheck}, {"npotorigin", &gNpotOrigin}, {"npotinx", &gNpotInX}, {"npotiny", &gNpotInY}, {"rowsoff", &gRowsOff}, {"lookupoff", &gLookupOff}, {"targettileoff", &gTargetTileOff}, {"cullall", &gCullAll}, {"vptest", &gVpTest}, {"stencilskipoff", &gStencilSkipOff}, {"smtprio", &gSmtPrio}, {"palettecpu", &gPaletteCpu}, {"ringflatoff", &gRingFlatOff}, {"partring", &gPartRing}, {"mirrorcull", &gMirrorCull}, {"alphaskip", &gAlphaSkip}, {"mirrorview", &gMirrorView}, {"bubbleview", &gBubbleView}, {"rotsign", &gRotSign}, {"seatest", &gSeaTest}, {"nearclip", &gNearClip}, {"nearclipmax", &gNearClipMax}, {"nearratio", &gNearRatio}, {"streamzraw", &gStreamZRaw}, {"seavp", &gSeaVp}, {"zclip", &gZClip}, {"memooff", &gMemoOff}, {"planoff", &gPlanOff}, {"raysoff", &gRaysOff}, {"bloomoff", &gBloomOff}, {"bloomstage", &gBloomStage}, {"bloomwii", &gBloomWii}, {"bloomclear", &gBloomClear}, {"bloomhalves", &gBloomHalves}, {"bloomarena", &gBloomArena}, {"bloomsum", &gBloomSum}, {"raykeepoff", &gRayKeepOff}, {"bowlrsx", &gBowlRsx}, {"parttestgen", &gPartTestGen}, {"dxtspu", &gDxtSpu}, {"dxtcheck", &gDxtCheck}, {"dxtvec", &gDxtVec}, {"snowdraws", &nebula_ps3_snow_draws}, {"plantdraws", &nebula_ps3_plant_draws}, {"gpudrawsall", &gGpuDrawsAll}, {"skinkeepoff", &gSkinKeepOff}, {"rowsppu", &gRowsPpu}, {"busppu", &gBusPpu}, {"prio", &gPrioMode}, {"raysalone", &gRaysAlone}, {"lightkeepoff", &gLightKeepOff}, {"shadowgravoff", &gShadowGravOff}, {"poseoff", &gPoseOff}, {"enc", &gEncOn}, {"rayscheck", &gRaysCheck}, {"copyskipoff", &gCopySkipOff}, {"hide3d", &gDbg.hide_3d}, {"hide2d", &gDbg.hide_2d}, {"stats", &gDbg.show_stats},
};
int debug_opt(const char* name, int value, int set) {
    for (unsigned k = 0; k < sizeof(kOpts) / sizeof(kOpts[0]); k++)
        if (!strcmp(name, kOpts[k].name)) {
            if (set) *kOpts[k].v = value, render_memo_forget(); /* kept draws were worked out under the old switches */
            return *kOpts[k].v;
        }
    return -1;
}
void debug_opt_list(char* out, unsigned size) {
    unsigned at = 0;
    out[0] = 0;
    for (unsigned k = 0; k < sizeof(kOpts) / sizeof(kOpts[0]) && at + 40 < size; k++)
        at += (unsigned)snprintf(out + at, size - at, "%s%s=%d", k ? " " : "", kOpts[k].name, *kOpts[k].v);
}

static void settings_load(void);
int debug_input(uint32_t buttons, uint32_t pressed) {
    (void)buttons;
    settings_load();
    if ((pressed & PS3_L3) && gDebugEnabled) { /* L3 (debug menu enabled): the test matrix where the player stands (render_rsx.c) */
        extern void render_rsx_capture_matrix(const char* tag);
        static int shots;
        char tag[16];
        snprintf(tag, sizeof(tag), "l3_%d", ++shots);
        render_rsx_capture_matrix(tag);
    }
    if (pressed & PS3_R3) { /* R3 alone opens and closes it (R3 is no game button) */
        if (!gDebugEnabled && !gDbg.menu_open) return 0;
        gDbg.menu_open ^= 1;
        gCat = -1, gDbg.menu_row = 0;
        return 1;
    }
    if (!gDbg.menu_open) return 0;
    const int rows = gCat < 0 ? CAT_COUNT : kCats[gCat].count;
    if (pressed & PS3_UP) gDbg.menu_row = (gDbg.menu_row + rows - 1) % rows;
    if (pressed & PS3_DOWN) gDbg.menu_row = (gDbg.menu_row + 1) % rows;
    if (gCat < 0) {
        if (pressed & (PS3_CROSS | PS3_RIGHT)) gCat = gDbg.menu_row, gDbg.menu_row = 0;
        else if (pressed & PS3_CIRCLE) gDbg.menu_open = 0;
    } else {
        const int item = kCats[gCat].items[gDbg.menu_row % kCats[gCat].count];
        if (pressed & (PS3_CROSS | PS3_RIGHT)) change(item, 1);
        if (pressed & PS3_LEFT) change(item, -1);
        if (pressed & PS3_CIRCLE) gDbg.menu_row = gCat, gCat = -1;
    }
    return 1;
}

/* The first 600 frames after each stage starts (host.c debug_warp_begin): how the warp-in plays, in one [warp] line. */
static struct { int on; char stage[40]; uint32_t frames, over17, over20, over33; double sum, game, render; float worst; } gWarp;
void debug_warp_begin(const char* stage) {
    memset(&gWarp, 0, sizeof(gWarp));
    gWarp.on = 1;
    snprintf(gWarp.stage, sizeof(gWarp.stage), "%s", stage);
}
static void warp_frame(float frame_ms, float game_ms, float render_ms) {
    if (!gWarp.on) return;
    gWarp.frames++, gWarp.sum += frame_ms, gWarp.game += game_ms, gWarp.render += render_ms;
    if (frame_ms > gWarp.worst) gWarp.worst = frame_ms;
    gWarp.over17 += frame_ms > 17.5f, gWarp.over20 += frame_ms > 20.0f, gWarp.over33 += frame_ms > 33.4f;
    if (gWarp.frames == 600) {
        smg_log("[warp] %s, first 600 frames: frame %.1f ms mean, %.1f worst; over 17.5 ms %u, over 20 %u, over 33 %u; game %.1f render %.1f ms mean\n",
                gWarp.stage, gWarp.sum / 600.0, (double)gWarp.worst, gWarp.over17, gWarp.over20, gWarp.over33, gWarp.game / 600.0, gWarp.render / 600.0);
        gWarp.on = 0;
    }
}
void debug_frame(float frame_ms, float game_ms, float render_ms) {
    /* Smoothed over about half a second. */
    const float k = 0.06f;
    gDbg.frame_ms += (frame_ms - gDbg.frame_ms) * k;
    gDbg.game_ms += (game_ms - gDbg.game_ms) * k;
    gDbg.render_ms += (render_ms - gDbg.render_ms) * k;
    gDbg.fps = gDbg.frame_ms > 0.0f ? 1000.0f / gDbg.frame_ms : 0.0f;
    warp_frame(frame_ms, game_ms, render_ms);
}

#include "setup_screen.h"
int debug_lines(char (*out)[64], int max, int* highlight) {
    if (setup_active) { *highlight = -1; return setup_lines(out, max); } /* the first start's screen */
    int n = 0;
    *highlight = -1;
#define LINE(...) (n < max ? snprintf(out[n++], 64, __VA_ARGS__) : 0)
    {
        int session_lines(char (*out)[64], int max); /* session.c: a play session's galaxy, time left, countdowns */
        n += session_lines(out, max);
    }
    if (gDbg.show_stats || gDbg.menu_open) {
        LINE("%.1f fps shown  (game %.1f steps/s)", gDbg.shown_ms > 0.0f ? 1000.0f / gDbg.shown_ms : 0.0f, gDbg.fps);
        LINE("frame %.1f ms  (game %.1f, render %.1f)", gDbg.frame_ms, gDbg.game_ms, gDbg.render_ms);
        LINE("render: shade %.1f  assemble %.1f  rsx %.1f ms", gDbg.shade_ms, gDbg.assemble_ms, gDbg.backend_ms);
        LINE("draws %u  vertices %u  dropped %u  free %u MB", gDbg.draws, gDbg.vertices, gDbg.dropped, gDbg.mem_free_kb >> 10);
        if (n < max) n += move_status_lines(out + n, gDbg.menu_open ? 1 : max - n);
    }
    if (gDbg.menu_open) {
        LINE("");
        if (gCat < 0) {
            LINE("DEBUG MENU  (Cross: open, Circle/R3: close)");
            const int first = n;
            for (int c = 0; c < CAT_COUNT; c++) LINE("%s%s", kCats[c].name, kCats[c].count > 1 ? "  >" : "");
            *highlight = first + gDbg.menu_row;
        } else {
            LINE("DEBUG > %s  (Circle: back)", kCats[gCat].name);
            const int first = n;
            for (int r = 0; r < kCats[gCat].count; r++) {
                switch (kCats[gCat].items[r]) {
                case IT_WARP_GALAXY: LINE("Galaxy  < %s >", debug_warp_name(gWarpGalaxy, 0)); break;
                case IT_WARP_STAR: LINE("Star    < %u of %u: %.36s >", gWarpStarSel, debug_warp_stars(gWarpGalaxy), debug_warp_name(gWarpGalaxy, gWarpStarSel)); break;
                case IT_WARP_GO: LINE("Warp now!"); break;
                case IT_ROOM: LINE("%s", debug_room_ready() ? "Decomp Room (test objects)" : "Decomp Room: not for this game.pak"); break;
                case IT_STATS: LINE("Stats overlay      %s", gDbg.show_stats ? "on" : "off"); break;
                case IT_FPS: LINE("Frame rate         < %s >", gDbg.fps_mode == FPS_30 ? "30 (half rate)" : gDbg.fps_mode == FPS_60_NO_VSYNC ? "60, no vsync" : gDbg.fps_mode == FPS_UNCAPPED ? "uncapped (fast)" : "60 (vsync)"); break;
                case IT_PACING: { static const char* const k[PACING_MODES] = {"game 60, skip late", "game 60, drop late", "locked (old)"};
                    LINE("Frame pacing       < %s >", k[gDbg.pacing % PACING_MODES]); break; }
                case IT_WRITTEN: LINE("Written materials  %s", gWrittenOff ? "off (old fallback)" : "on"); break;
                case IT_MOVIEPIC: LINE("Movie pictures     %s", gMovieVideoOff ? "off (black)" : "decoded"); break;
                case IT_MIPS: LINE("Mipmaps            %s", gNoMips ? "off (full detail)" : "on"); break;
                case IT_PROJ: LINE("Projected texgen   %s", gProjOnRsx ? "RSX (old)" : "CPU"); break;
                case IT_REFRACT: LINE("Water screen copy  %s", gRefractMode == 0 ? "screen position" : gRefractMode == 1 ? "screen, flipped" : "game coords (old)"); break;
                case IT_RAWRING: LINE("Water vertices     %s", gRawRingOff ? "PPU placed (old)" : "direct"); break;
                case IT_WATERWPOS: LINE("Water screen reads %s", gWaterWposOff ? "projection (old)" : "pixel position"); break;
                case IT_ARENA: LINE("Shared vertex buf. %s", gArenaOff ? "off (new meshes)" : "on"); break;
                case IT_DXT: LINE("Compressed textures %s", gDxtOff ? "off: RGBA (next galaxy)" : "on (DXT1)"); break;
                case IT_DXTMIPS: LINE("Texture mip levels %s", gDxtMipsOff ? "off (next galaxy)" : "disc's own"); break;
                case IT_RAWCOLOUR: LINE("Water colours      %s", gRawColourOff ? "PPU placed (old)" : "direct (bytes)"); break;
                case IT_SITECPU: LINE("Slow site meshes   %s", gSiteCpuOn ? "drawn (PPU, slow)" : "left out"); break;
                case IT_SCENEALPHA: LINE("Scene alpha        %s", gSceneAlphaOld ? "kept (old)" : "as on PC (none)"); break;
                case IT_CHANNELS: LINE("Target channels    %s", gChannelsOff ? "colour only (old)" : "as the pass asks"); break;
                case IT_CULL_FACES: LINE("Face culling     < %s >", gCullMode == 1 ? "as the game" : gCullMode == 2 ? "flipped" : "off (old)"); break;
                case IT_TDEPTH: LINE("Target depth       %s", gTargetDepthOwn ? "own each (old)" : "shared"); break;
                case IT_DRANGE: LINE("View depth ranges  %s", gDepthRangeOff ? "ignored (old)" : "as the game sets"); break;
                case IT_WARM: LINE("Textures ready     %s", gWarmOff ? "at first draw (old)" : "before first draw"); break;
                case IT_MESHBUDGET: LINE("New meshes         %s", gMeshBudgetOff ? "all at once (old)" : "4 ms a frame"); break;
                case IT_VECSTORE: LINE("Vertex writes      %s", gVectorStoresOff ? "4-byte (old)" : "16-byte"); break;
                case IT_HYBWORLD: LINE("Skinned world-row  %s", gHybridWorldOff ? "PPU (old)" : "RSX"); break;
                case IT_RSXCLIP: LINE("Near-plane clipping %s", gRsxClipsOff ? "PPU (old)" : "RSX"); break;
                case IT_WRITTENGPU: LINE("Material vertices  %s", gWrittenGpuOff ? "PPU (old)" : "RSX"); break;
                case IT_CULL: LINE("Off-screen culling %s", gCullOff ? "off" : "on"); break;
                case IT_RINGGPU: LINE("Small draws        %s", gRingGpuOff ? "PPU (old)" : "RSX"); break;
                case IT_MODE: LINE("Render mode        < %s >", kModes[render_rsx_debug_mode() & 3]); break;
                case IT_3D: LINE("3D (perspective)   %s", gDbg.hide_3d ? "hidden" : "drawn"); break;
                case IT_2D: LINE("2D (layouts)       %s", gDbg.hide_2d ? "hidden" : "drawn"); break;
                case IT_DUMP: LINE("Log this frame's draws to smg.log"); break;
                case IT_REPORT: LINE("Report what's on screen (X): %u saved", gReportCount); break;
                case IT_SHOT: LINE("Save a screenshot (USRDIR)"); break;
                case IT_MEMORY: LINE("Log a memory report"); break;
                case IT_FIND:
                    if (!gFind.on) LINE("Find a draw (hides halves)");
                    else if (gFind.hi - gFind.lo > 1) LINE("Find: hide %u-%u of %u-%u >gone <there", gFind.lo, find_mid() - 1, gFind.lo, gFind.hi - 1);
                    else LINE("Found #%u p%016llx", gFind.lo, (unsigned long long)gFind.pixel);
                    break;
                case IT_SHAKE_METER: {
                    float lin = 0.0f, rate = 0.0f;
#if defined(__PPU__)
                    ps3_pad_shake_levels(&lin, &rate);
#endif
                    static float sPeak;
                    sPeak = lin > sPeak ? lin : sPeak * 0.97f;
                    LINE("Shake meter  %.2f g  (spin setting %s)", sPeak, gDbg.shake ? "on" : "off");
                    break;
                }
                case IT_MOVE_AIM: LINE("Move aim           < %s >", move_aim_name(move_aim_mode())); break;
                case IT_QUIT: LINE("Quit to the XMB (Cross)"); break;
                }
            }
            *highlight = first + gDbg.menu_row;
        }
    }
#undef LINE
    return n;
}

/* ---- the game's Settings menu (file select, pause menu): the PS3 host's settings, shown in the game's own windows ----
   The game draws NebulaSettingsView and sends the pointer's input (settings_input); the DualShock reaches it here
   (settings_pad) while it is open: up and down rows, left and right values, L1 and R1 pages, Triangle applies the
   resolution, Circle or START closes. Resolution waits for Apply; the rest changes at once. Kept in USRDIR/settings.cfg. */
#include "nebula_game_api.h"
#define SETTINGS_CFG "/dev_hdd0/game/SMGP00001/USRDIR/settings.cfg"
enum { PG_GENERAL, PG_DISPLAY, PG_CONTROLS, PG_COUNT };
enum { R_HEAD, R_MASTER, R_MUSIC, R_EFFECTS, R_HEAD_EXP, R_DEBUG, R_MOVE,      /* general */
       R_OUT, R_INT, R_FPS, R_STATS,                                         /* display (after a heading) */
       R_SHAKE, R_SENS, R_RUMBLE, R_HEAD_STICK, R_LSTICK, R_RSTICK };                                          /* controls (after a heading) */
static const int kPageRows[PG_COUNT][8] = {
    {R_HEAD, R_MASTER, R_MUSIC, R_EFFECTS, R_HEAD_EXP, R_DEBUG, R_MOVE, -1},
    {R_HEAD, R_OUT, R_INT, R_FPS, R_STATS, -1},
    {R_HEAD, R_SHAKE, R_SENS, R_RUMBLE, R_HEAD_STICK, R_LSTICK, R_RSTICK, -1},
};
static const char* const kSetPages[PG_COUNT] = {"GENERAL", "DISPLAY", "CONTROLS"};
static struct {
    int open, page, selected;
    uint32_t revision;
    int pendOut, pendInt;     /* resolution waiting for Apply (-1 none) */
    int applied;              /* frames left of "applied" */
    char values[8][48];
    NebulaSettingsRow rows[8];
} gSet = {.pendOut = -1, .pendInt = -1};
int gRumbleOff;               /* host.c: no rumble on the DS3 */
static int gVol[3] = {10, 10, 10}; /* master, music, effects: 0-10 */
static int gShakeOn = 1, gShakeSens = 3;
int gStickSens[2] = {5, 5}; /* host.c: the left stick's and the right stick's (pointer), 1-10, 5 as the game's */
static uint64_t gPulseUntil;

static void volumes_apply(void) {
    float* const dst[3] = {&gVolMaster, &gVolMusic, &gVolEffects};
    for (int k = 0; k < 3; k++) { const float v = gVol[k] / 10.0f; *dst[k] = v * v; } /* loudness feels squared */
}
static void shake_apply(void) { gDbg.shake = gShakeOn ? gShakeSens : 0; }
static void settings_save(void) {
    FILE* f = fopen(SETTINGS_CFG, "wb");
    if (!f) return;
    fprintf(f, "master=%d\nmusic=%d\neffects=%d\ndebug=%d\nshake=%d\nsens=%d\nrumble=%d\nfps=%d\noverlay=%d\nlstick=%d\nrstick=%d\n", gVol[0], gVol[1],
            gVol[2], gDebugEnabled, gShakeOn, gShakeSens, !gRumbleOff, gDbg.fps_mode, gDbg.show_stats, gStickSens[0], gStickSens[1]);
    fclose(f);
}
static void settings_load(void) {
    static int done;
    if (done) return;
    done = 1;
    FILE* f = fopen(SETTINGS_CFG, "rb");
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            char* eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            const int v = atoi(eq + 1);
            if (!strcmp(line, "master")) gVol[0] = v;
            else if (!strcmp(line, "music")) gVol[1] = v;
            else if (!strcmp(line, "effects")) gVol[2] = v;
            else if (!strcmp(line, "debug")) gDebugEnabled = v != 0;
            else if (!strcmp(line, "shake")) gShakeOn = v != 0;
            else if (!strcmp(line, "sens")) gShakeSens = v;
            else if (!strcmp(line, "rumble")) gRumbleOff = v == 0;
            else if (!strcmp(line, "fps")) gDbg.fps_mode = v;
            else if (!strcmp(line, "overlay")) gDbg.show_stats /* saved as "stats" before 0.3.0, when it started on: that one is ignored */ = v != 0;
            else if (!strcmp(line, "lstick")) gStickSens[0] = v;
            else if (!strcmp(line, "rstick")) gStickSens[1] = v;
        }
        fclose(f);
    }
    for (int k = 0; k < 3; k++) gVol[k] = gVol[k] < 0 ? 0 : gVol[k] > 10 ? 10 : gVol[k];
    gShakeSens = gShakeSens < 1 ? 1 : gShakeSens > 5 ? 5 : gShakeSens;
    for (int k = 0; k < 2; k++) gStickSens[k] = gStickSens[k] < 1 ? 1 : gStickSens[k] > 10 ? 10 : gStickSens[k];
    if (gDbg.fps_mode < 0 || gDbg.fps_mode >= FPS_MODES) gDbg.fps_mode = FPS_60;
    volumes_apply();
    shake_apply();
}

static int set_count(int page) { int n = 0; while (n < 8 && kPageRows[page][n] >= 0) n++; return n; }
static int set_id(int row) { return row >= 0 && row < set_count(gSet.page) ? kPageRows[gSet.page][row] : -1; }
static int set_heading(int id) { return id == R_HEAD || id == R_HEAD_EXP || id == R_HEAD_STICK; }
static int set_enabled(int id) { return !set_heading(id) && !(id == R_SENS && !gShakeOn); }
static void set_first(void) {
    gSet.selected = 0;
    while (gSet.selected < set_count(gSet.page) && !set_enabled(set_id(gSet.selected))) gSet.selected++;
}
static void set_move(int step) {
    const int n = set_count(gSet.page);
    int r = gSet.selected;
    for (int k = 0; k < n; k++) {
        r = (r + n + step) % n;
        if (set_enabled(set_id(r))) break;
    }
    gSet.selected = r;
}
static int pending(void) { return (gSet.pendOut >= 0) + (gSet.pendInt >= 0); }
static void set_apply(void) {
    if (gSet.pendOut >= 0) render_rsx_video_set_next(0, gSet.pendOut);
    if (gSet.pendInt >= 0) render_rsx_video_set_next(1, gSet.pendInt);
    if (pending()) gSet.applied = 120;
    gSet.pendOut = gSet.pendInt = -1;
}
static void set_change_id(int id, int step, int absolute) {
    if (step > 1) step = 1;
    if (step < -1) step = -1;
    switch (id) {
    case R_MASTER: case R_MUSIC: case R_EFFECTS: {
        int* v = &gVol[id - R_MASTER];
        *v = absolute >= 0 ? absolute : *v + step;
        *v = *v < 0 ? 0 : *v > 10 ? 10 : *v;
        volumes_apply();
        break;
    }
    case R_DEBUG: gDebugEnabled ^= 1; if (!gDebugEnabled) gDbg.menu_open = 0; break;
    case R_MOVE: move_set_next_start(!move_next_start()); break;
    case R_OUT: {
        const int cur = gSet.pendOut >= 0 ? gSet.pendOut : render_rsx_video_next(0);
        gSet.pendOut = (cur + 3 + step) % 3;
        if (gSet.pendOut == render_rsx_video_next(0)) gSet.pendOut = -1;
        break;
    }
    case R_INT: {
        const int cur = gSet.pendInt >= 0 ? gSet.pendInt : render_rsx_video_next(1);
        gSet.pendInt = (cur + 6 + step) % 6;
        if (gSet.pendInt == render_rsx_video_next(1)) gSet.pendInt = -1;
        break;
    }
    case R_FPS: gDbg.fps_mode = (gDbg.fps_mode + FPS_MODES + step) % FPS_MODES; break;
    case R_STATS: gDbg.show_stats ^= 1; break;
    case R_SHAKE: gShakeOn ^= 1; shake_apply(); break;
    case R_SENS:
        if (!gShakeOn) return;
        gShakeSens = absolute >= 0 ? absolute + 1 : gShakeSens + step;
        gShakeSens = gShakeSens < 1 ? 1 : gShakeSens > 5 ? 5 : gShakeSens;
        shake_apply();
        break;
    case R_LSTICK: case R_RSTICK: {
        int* v = &gStickSens[id - R_LSTICK];
        *v = absolute >= 0 ? absolute + 1 : *v + step;
        *v = *v < 1 ? 1 : *v > 10 ? 10 : *v;
        break;
    }
    case R_RUMBLE:
        gRumbleOff ^= 1;
#if defined(__PPU__)
        if (!gRumbleOff) ps3_pad_rumble(200), gPulseUntil = smg_now_ns() + 1000000000ull; /* a second's buzz: it works */
        else ps3_pad_rumble(0), gPulseUntil = 0;
#endif
        break;
    default: return;
    }
    settings_save();
}
static void set_close(void) { gSet.open = 0, gSet.pendOut = gSet.pendInt = -1; } /* leaving drops what was not applied */
void settings_action(uint32_t action, int32_t arg) {
    settings_load();
    switch (action) {
    case NEBULA_SETTINGS_OPEN: gSet.open = 1, gSet.page = 0, set_first(); break;
    case NEBULA_SETTINGS_CLOSE: set_close(); break;
    case NEBULA_SETTINGS_SELECT_PAGE: if (arg >= 0 && arg < PG_COUNT) gSet.page = arg, set_first(); break;
    case NEBULA_SETTINGS_SELECT_ROW: if (set_enabled(set_id(arg))) gSet.selected = arg; break;
    case NEBULA_SETTINGS_CHANGE: set_change_id(set_id(gSet.selected), arg, -1); break;
    case NEBULA_SETTINGS_PRESS: set_change_id(set_id(gSet.selected), 1, -1); break;
    case NEBULA_SETTINGS_SET_VALUE: set_change_id(set_id(gSet.selected), 0, arg); break;
    case NEBULA_SETTINGS_APPLY: set_apply(); break;
    case NEBULA_SETTINGS_REVERT: gSet.pendOut = gSet.pendInt = -1; break;
    default: break;
    }
    gSet.revision++;
}
int settings_open(void) { return gSet.open; }
/* Each input read: the rumble test's end. */
void settings_tick(void) {
#if defined(__PPU__)
    if (gPulseUntil && smg_now_ns() >= gPulseUntil) gPulseUntil = 0, ps3_pad_rumble(0);
#endif
    if (gSet.applied > 0 && --gSet.applied == 0) gSet.revision++;
}
void settings_pad(uint32_t pressed) {
    if (!gSet.open || !pressed) return;
    if (pressed & PS3_UP) set_move(-1);
    if (pressed & PS3_DOWN) set_move(1);
    if (pressed & PS3_LEFT) set_change_id(set_id(gSet.selected), -1, -1);
    if (pressed & (PS3_RIGHT | PS3_CROSS)) set_change_id(set_id(gSet.selected), 1, -1);
    if (pressed & PS3_TRIANGLE) set_apply();
    if (pressed & PS3_L1) gSet.page = (gSet.page + PG_COUNT - 1) % PG_COUNT, set_first();
    if (pressed & PS3_R1) gSet.page = (gSet.page + 1) % PG_COUNT, set_first();
    if (pressed & (PS3_CIRCLE | PS3_START)) set_close();
    gSet.revision++;
}
static const char* set_row(int id, char* value, uint32_t* flags, const char** help, uint16_t* steps, uint16_t* at) {
    static const char* const kOut[3] = {"480p", "720p", "1080p"};
    static const char* const kInt[6] = {"Same as output", "640x360", "848x480", "960x540", "1280x720", "1920x1080"};
    static const char* const kFps[FPS_MODES] = {"60", "30", "60 without vsync", "Uncapped"};
    const uint32_t base = NEBULA_SETTINGS_ROW_LABEL_NAME | NEBULA_SETTINGS_ROW_NAME;
    *flags = base | NEBULA_SETTINGS_ROW_CHANGES, *help = "", *steps = *at = 0;
    value[0] = 0;
    switch (id) {
    case R_HEAD:
        *flags = NEBULA_SETTINGS_ROW_HEADING | NEBULA_SETTINGS_ROW_LABEL_NAME;
        return gSet.page == PG_GENERAL ? "Sound" : gSet.page == PG_DISPLAY ? "Resolution and frame rate" : "Spin and rumble";
    case R_HEAD_EXP: *flags = NEBULA_SETTINGS_ROW_HEADING | NEBULA_SETTINGS_ROW_LABEL_NAME; return "Experimental";
    case R_HEAD_STICK: *flags = NEBULA_SETTINGS_ROW_HEADING | NEBULA_SETTINGS_ROW_LABEL_NAME; return "Sticks";
    case R_LSTICK: case R_RSTICK: {
        const int v = gStickSens[id - R_LSTICK];
        sprintf(value, "%d%s", v, v == 5 ? " (normal)" : "");
        *flags |= NEBULA_SETTINGS_ROW_SLIDER, *steps = 9, *at = (uint16_t)(v - 1);
        *help = id == R_LSTICK ? "How far Mario moves for a small push of the left stick: 1 the least, 10 the most."
                               : "How fast the right stick moves the pointer: 1 the slowest, 10 the fastest.";
        return id == R_LSTICK ? "Left stick sensitivity" : "Right stick (pointer) sensitivity";
    }
    case R_MASTER: case R_MUSIC: case R_EFFECTS: {
        const int v = gVol[id - R_MASTER];
        sprintf(value, "%d", v);
        *flags |= NEBULA_SETTINGS_ROW_SLIDER, *steps = 10, *at = (uint16_t)v;
        *help = id == R_MASTER ? "All of the game's sound." : id == R_MUSIC ? "The music." : "Everything that is not music: effects, voices, ambience.";
        return id == R_MASTER ? "Volume" : id == R_MUSIC ? "Music" : "Sound effects";
    }
    case R_DEBUG:
        sprintf(value, "%s (experimental)", gDebugEnabled ? "On" : "Off");
        *flags |= NEBULA_SETTINGS_ROW_SHARED; /* shown red */
        *help = "Press R3 in game to open the debug menu: warps, performance and tools.";
        return "Debug menu (R3)";
    case R_MOVE:
        sprintf(value, "%s (experimental)", move_next_start() ? "On" : "Off");
        *flags |= NEBULA_SETTINGS_ROW_SHARED;
        *help = "The PlayStation Move as the Wii Remote, the DualShock 3 as the Nunchuk. Applies at the next start.";
        return "PS Move mode";
    case R_OUT: {
        const int v = gSet.pendOut >= 0 ? gSet.pendOut : render_rsx_video_next(0);
        sprintf(value, "%s%s", kOut[v % 3], gSet.pendOut >= 0 ? "  *" : ""); /* 1080p no longer marked experimental (0.3.0: proven on hardware) */
        *help = "The picture sent to the TV. Press Triangle to apply.";
        return "Output resolution";
    }
    case R_INT: {
        const int v = gSet.pendInt >= 0 ? gSet.pendInt : render_rsx_video_next(1);
        sprintf(value, "%s%s", kInt[v % 6], gSet.pendInt >= 0 ? "  *" : "");
        *help = "The size the game is drawn at, then scaled to the output. Lower is faster. Press Triangle to apply.";
        return "Internal resolution";
    }
    case R_FPS: sprintf(value, "%s", kFps[gDbg.fps_mode % FPS_MODES]); *help = "Frames shown each second."; return "Frame rate";
    case R_STATS: sprintf(value, "%s", gDbg.show_stats ? "On" : "Off"); *help = "Frame times and memory in the corner."; return "Performance overlay";
    case R_SHAKE: sprintf(value, "%s", gShakeOn ? "On" : "Off"); *help = "Shake the DualShock 3 to spin. Square always spins."; return "Shake to spin";
    case R_SENS:
        sprintf(value, "%d %s", gShakeSens, gShakeSens == 1 ? "(heaviest)" : gShakeSens == 5 ? "(lightest)" : "");
        *flags = base | NEBULA_SETTINGS_ROW_SLIDER | (gShakeOn ? NEBULA_SETTINGS_ROW_CHANGES : 0); /* grey while shake is off */
        *steps = 4, *at = (uint16_t)(gShakeSens - 1);
        *help = gShakeOn ? "How hard a shake must be: 1 the heaviest, 5 the lightest." : "Turn Shake to spin on to change it.";
        return "Shake to spin sensitivity";
    case R_RUMBLE: sprintf(value, "%s", gRumbleOff ? "Off" : "On"); *help = "The DualShock 3's vibration."; return "Rumble";
    }
    return "";
}
void settings_fill(NebulaSettingsView* view) {
    memset(view, 0, sizeof(*view));
    settings_load();
    if (!gSet.open) return;
    const int n = set_count(gSet.page);
    const char* help = "";
    for (int r = 0; r < n; r++) {
        const char* h;
        uint32_t flags;
        uint16_t steps, at;
        gSet.rows[r].label = set_row(kPageRows[gSet.page][r], gSet.values[r], &flags, &h, &steps, &at);
        gSet.rows[r].value = gSet.values[r], gSet.rows[r].flags = flags;
        gSet.rows[r].slider_steps = steps, gSet.rows[r].slider_at = at;
        if (r == gSet.selected) help = h;
    }
    view->open = 1, view->page = (uint32_t)gSet.page, view->page_count = PG_COUNT, view->pages = kSetPages;
    view->controls_page = PG_COUNT; /* none */
    view->input = NEBULA_SETTINGS_INPUT_PLAYSTATION;
    view->revision = gSet.revision + 1;
    view->total_rows = (uint32_t)n, view->rows = gSet.rows;
    view->selected = (uint32_t)gSet.selected;
    view->help = help;
    if (pending()) view->status = NEBULA_SETTINGS_STATUS_PENDING, view->status_number = pending();
    else if (gSet.applied > 0) view->status = NEBULA_SETTINGS_STATUS_APPLIED;
    else view->status = NEBULA_SETTINGS_STATUS_HELP;
}
