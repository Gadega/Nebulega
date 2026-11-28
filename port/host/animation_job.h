/* Contiguous animation packets: division/key selection stay on the PPU.
   SPU arithmetic preserves the authored Hermite operation ordering. */
#ifndef SMG_ANIMATION_JOB_H
#define SMG_ANIMATION_JOB_H
#include <stdint.h>
typedef struct AnimationTrackPacket {float t,delta,duration,a,b,tan_a,tan_b;uint32_t mode;} AnimationTrackPacket;
typedef struct AnimationInput {AnimationTrackPacket track[9];} AnimationInput;
typedef struct AnimationPose {float transform[9],quat[4],matrix[12];uint32_t flags,pad[2];} AnimationPose;
static inline float worker_animation_track(const AnimationTrackPacket *p) {
 if(!p->mode)return p->a;
 float t=p->t,squared=t*t;
 if(p->mode==2) {
  float delta=(p->b-p->a)-p->duration*p->tan_a;
  float value=((p->tan_b*p->duration+p->a)-p->b)-delta;
  float end=squared*value;value=p->duration*p->tan_a+end;
  value=value*t+p->a;value=delta*squared+value;return value-end;
 }
 float twice=t+t,ff27=squared-t,ff30=p->a-p->b;
 float ff26=twice*ff27-squared,ff25=p->tan_a*ff27+p->tan_a;
 ff26=ff26*ff30+p->a;ff25=p->tan_b*ff27+ff25;
 ff25=t*p->tan_a-ff25;return ff26-p->delta*ff25;
}
static inline int animation_angle(float x) {
 uint32_t u;__builtin_memcpy(&u,&x,4);u&=0x7fffffff;
 return x>-128.0f&&x<128.0f&&(!u||u>=0x00800000u);
}
static inline void worker_animation_sincos(float x,float *sine,float *cosine) {
 float q=x*0.63661977f;int32_t n=(int32_t)(q+(q>=0?0.5f:-0.5f));
 float r=((x-(float)n*1.5703125f)-(float)n*0.00048375130f)-(float)n*7.5497901e-8f;
 float r2=r*r;
 float s=r+r*r2*(-0.16666654f+r2*(0.0083321608f+r2*-0.00019515296f));
 float c=1.0f+r2*(-0.5f+r2*(0.041666418f+r2*(-0.0013888397f+r2*0.000024760495f)));
 switch(n&3){case 0:*sine=s;*cosine=c;break;case 1:*sine=c;*cosine=-s;break;
 case 2:*sine=-s;*cosine=-c;break;default:*sine=-c;*cosine=s;break;}
}
static inline void worker_animation(const AnimationInput *input,AnimationPose *out) {
 __builtin_memset(out,0,sizeof(*out));float values[9];
 for(unsigned k=0;k<9;k++)values[k]=worker_animation_track(&input->track[k]);
 for(unsigned k=0;k<3;k++){out->transform[k]=values[k*3];out->transform[3+k]=values[k*3+1];out->transform[6+k]=values[k*3+2];}
 out->flags=1;float x=values[1],y=values[4],z=values[7];
 if(!animation_angle(x)||!animation_angle(y)||!animation_angle(z))return;
 float sx,sy,sz,cx,cy,cz;
 worker_animation_sincos(x*.5f,&sx,&cx);worker_animation_sincos(y*.5f,&sy,&cy);worker_animation_sincos(z*.5f,&sz,&cz);
 float cyz=cy*cz,syz=sy*sz;
 out->quat[3]=cx*cyz+sx*syz;out->quat[0]=sx*cyz-cx*syz;
 out->quat[1]=cz*(cx*sy)+sz*(sx*cy);out->quat[2]=sz*(cx*cy)-cz*(sx*sy);
 worker_animation_sincos(x,&sx,&cx);worker_animation_sincos(y,&sy,&cy);worker_animation_sincos(z,&sz,&cz);
 float *m=out->matrix;m[8]=-sy;m[0]=cz*cy;m[4]=sz*cy;m[9]=cy*sx;m[10]=cy*cx;
 float a=cx*sz,b=sx*cz;m[1]=b*sy-a;m[6]=a*sy-b;
 a=sx*sz;b=cx*cz;m[2]=b*sy+a;m[5]=a*sy+b;
 m[3]=values[2];m[7]=values[5];m[11]=values[8];out->flags=7;
}
#ifndef __SPU__
static inline void animation_copy_words(void *dest,const void *source,uint32_t words) {
 typedef uint32_t AnimationWord __attribute__((__may_alias__));
 volatile AnimationWord *out=(volatile AnimationWord*)dest;
 for(uint32_t i=0;i<words;i++){uint32_t word;__builtin_memcpy(&word,(const char*)source+i*4,4);out[i]=word;}
}
#endif
#endif
