#ifndef SMG_PARTICLE_FAST_H
#define SMG_PARTICLE_FAST_H
/* Proven constant alpha passes only; dynamic material behavior uses full shader. */
static inline int particle_fast_variant(const float (*m)[4],unsigned count) {
 if(count<23 || m[19][3]!=0 || !(m[21][2]==0 || m[21][2]==8))return -1;
 float mode=m[21][0],alpha=m[21][1],a=m[22][0],b=m[22][1],logic=m[22][2];
 if(!(mode>=0 && mode<=5) || (int)mode!=mode || !(alpha==0 || alpha==1))return -1;
 int always=(logic==0 && a==7 && b==7) || (logic==1 && (a==7 || b==7)) ||
  (logic==2 && ((a==0 && b==7)||(a==7 && b==0))) ||
  (logic==3 && ((a==0 && b==0)||(a==7 && b==7)));
 return always?((int)mode*4+(int)alpha*2+(m[21][2]==8)):-1;
}
#endif
