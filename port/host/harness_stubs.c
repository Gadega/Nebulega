/* BE harness only: the PS3 host's SPU animation hooks, answering "not handled" so the game's own CPU path runs. */
#include <stdint.h>
typedef struct NebulaClipHeader NebulaClipHeader;
int smg_animation_pose(const NebulaClipHeader* c, float f, uint32_t n, float v, uint32_t j, float* o, float* r) {
    (void)c; (void)f; (void)n; (void)v; (void)j; (void)o; (void)r; return 0;
}
void smg_animation_forget(const NebulaClipHeader* c) { (void)c; }
int smg_animation_matrix(float x, float y, float z, float* d) { (void)x; (void)y; (void)z; (void)d; return 0; }
int gNoMips, gNoCaches; /* render_rsx.c on the PS3 */
int gVpCacheOff;
int gSkinOff;
int skin_async_ready(void) { return 0; }
int gGlareTest;
