from pathlib import Path
import subprocess,tempfile,re
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula';base=n/'native/petari'
header=(base/'include/Game/Render/Material.hpp').read_text()
a=header.index('struct CoordMatrixInfo');b=header.index('// A material\'s slot',a)
types=header[a:b];classAt=types.index('class CoordMatrix {');shared=types[:classAt];clazz=types[classAt:]
def fn(source,name):
 a=source.index(name);b=source.index('\n}',a)+2;return source[a:b]
mat=(base/'src/Game/Render/Material.cpp').read_text();trans=(base/'src/Game/Render/Transform.cpp').read_text()
oldmat=(base/'src/Game/Render/Material.cpp.before_pose_material').read_text();oldtrans=(base/'src/Game/Render/Transform.cpp.before_pose_material').read_text()
tunables=re.findall(r'NEBULA_TUNABLE_NAMED\(f32, (cNum_calc_\w+),[^\n]*, ([^)]+)\);',mat)+re.findall(r'NEBULA_TUNABLE_NAMED\(f32, (cNum_textureMtx\w+),[^\n]*, ([^)]+)\);',trans)
def variant(material,transform,optimized):
 result='\n'.join('static float '+key+'='+value+';' for key,value in tunables)+'\n'
 result+=clazz+'\nstatic unsigned srtCalls;\n'
 result+='void textureMtx(const TextureTransform&,const Vec&,Mtx);void textureMtxOld(const TextureTransform&,const Vec&,Mtx);void textureMtxMaya(const TextureTransform&,Mtx);void textureMtxMayaOld(const TextureTransform&,Mtx);void projConcat(Mtx,Mtx,Mtx);\n'
 if optimized:result+=fn(transform,'void textureMtxTunables(')+'\n'
 a=transform.index('void textureMtx(');body=transform[a:]
 body=re.sub(r'(void textureMtx\w*\([^\n]*\) \{)',r'\1\n    srtCalls++;',body)
 result+=body+fn(material,'CoordMatrix::CoordMatrix()')+'\n'+fn(material,'void CoordMatrix::calc()')+'\n'
 result+='static float* tuning[]={'+','.join('&'+key for key,value in tunables)+'};\n'
 return result
code=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <new>
#include "nebula_types.h"
#define NEBULA_TEST_PPU_VMX 1
#include "nebula_math.h"
#include "nebula_frame_list.h"
#include "nebula_pose_flags.h"
struct TextureTransform{f32 mScaleX,mScaleY,mRotation,mTranslationX,mTranslationY;};
"""+shared+'namespace actual {\n'+variant(mat,trans,True)+'}\nnamespace original {\n'+variant(oldmat,oldtrans,False)+'}\n'+r"""
static unsigned seed=798;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (float)(int)(rnd()>>8)/16777216.0f-.5f;}
int main(){
 static unsigned char bytes[4112];static uint32_t packed[132],expected[132];
 for(unsigned trial=0;trial<20000;trial++){
  unsigned count=rnd()%4097,offset=rnd()%16;for(unsigned i=0;i<count;i++)bytes[i+offset]=trial%5?rnd()>>24:0;
  memset(packed,0xa5,sizeof(packed));memcpy(expected,packed,sizeof(packed));
  const u8*source=trial%7?bytes+offset:nullptr;unsigned words=count/32+1;
  memset(expected+1,0,words*4);if(source)for(unsigned i=0;i<count;i++)expected[1+i/32]|=(u32)(source[i]!=0)<<(i%32);
  nebula_pack_pose_flags(source,count,packed+1);assert(!memcmp(packed,expected,sizeof(packed)));
 }
 static actual::CoordMatrix a[1024];static original::CoordMatrix b[1024];
 for(unsigned k=0;k<1024;k++){
  CoordMatrixInfo info={0};info.mInfo=k%12|((k&1)?128:0);info.mCenter={rf(),rf(),rf()};
  info.mSRT={rf(),rf(),rf()*100,rf(),rf()};for(unsigned i=0;i<4;i++)for(unsigned j=0;j<4;j++)info.mEffectMtx[i][j]=rf();
  a[k].mInfo=b[k].mInfo=info;
 }
 for(unsigned trial=0;trial<100000;trial++){
  unsigned k=(trial/7)%1024;
  if(trial%13==0){unsigned which=rnd()%16;*actual::tuning[which]=*original::tuning[which]=rf();}
  if(trial%17==0){unsigned row=rnd()%3,col=rnd()%4;a[k].getMtx()[row][col]=b[k].getMtx()[row][col]=rf();}
  if(trial%19==0){a[k].mInfo.mSRT.mTranslationX=b[k].mInfo.mSRT.mTranslationX=rf();}
  if(trial%23==0){a[k].mInfo.mSRT.mScaleX=b[k].mInfo.mSRT.mScaleX=-0.0f;}
  if(trial%29==0){unsigned row=rnd()%4,col=rnd()%4;a[k].mInfo.mEffectMtx[row][col]=b[k].mInfo.mEffectMtx[row][col]=rf();}
  if(trial%31==0){a[k].mInfo.mInfo=b[k].mInfo.mInfo=(trial%12)|((trial&1)?128:0);}
  if(trial%997==0){a[k].~CoordMatrix();b[k].~CoordMatrix();new(a+k)actual::CoordMatrix();new(b+k)original::CoordMatrix();}
  a[k].calc();b[k].calc();assert(!memcmp(a[k].getMtx(),b[k].getMtx(),sizeof(Mtx)));
  a[k].calc();b[k].calc();assert(!memcmp(a[k].getMtx(),b[k].getMtx(),sizeof(Mtx)));
 }
 assert(actual::srtCalls<original::srtCalls);
 unsigned before=actual::srtCalls;
 a[0].mInfo.mInfo=b[0].mInfo.mInfo=CoordMatrixMode_Projmap;
 for(unsigned i=0;i<1000;i++){
  a[0].mInfo.mEffectMtx[i%4][(i/4)%4]=b[0].mInfo.mEffectMtx[i%4][(i/4)%4]=rf();
  a[0].calc();b[0].calc();assert(!memcmp(a[0].getMtx(),b[0].getMtx(),sizeof(Mtx)));
 }
 assert(actual::srtCalls-before<=1); // effect/camera changes must not redo unchanged SRT

 for(unsigned trial=0;trial<100000;trial++){
  float left[3][4],right[4][4],x[3][4],y[3][4];for(unsigned i=0;i<3;i++)for(unsigned j=0;j<4;j++)left[i][j]=rf();
  for(unsigned i=0;i<4;i++)for(unsigned j=0;j<4;j++)right[i][j]=rf();
  actual::projConcat(left,right,x);original::projConcat(left,right,y);assert(!memcmp(x,y,sizeof(x)));
  memcpy(x,left,sizeof(x));memcpy(y,left,sizeof(y));actual::projConcat(x,right,x);original::projConcat(y,right,y);assert(!memcmp(x,y,sizeof(x)));
 }
 printf("Pose/material:20000 exact flag buffers,201000 exact coordinate calculations,200000 vector projected concats passed; actual SRT calls %u vs original %u; mutable tunables/direct edits/reused addresses/collisions covered\n",actual::srtCalls,original::srtCalls);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-pose-material-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run(['clang++','-O2','-std=c++17','-DNEBULA_PS3=1','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(n/'native/include'),'-I'+str(n/'native/math/include'),str(p/'test.cpp'),'-lm','-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
