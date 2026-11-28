#ifndef NEBULA_PS3_ANIMATION_HOST_H
#define NEBULA_PS3_ANIMATION_HOST_H
#include <nebula_clip.h>
#ifdef __cplusplus
extern "C" {
#endif
int smg_animation_pose(const NebulaClipHeader*,float,uint32_t,float,uint32_t,float*,float*);
void smg_animation_forget(const NebulaClipHeader*);
int smg_animation_matrix(float,float,float,float*);
#ifdef __cplusplus
}
#endif
#endif
