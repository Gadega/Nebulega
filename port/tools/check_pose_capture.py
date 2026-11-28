from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula';base=n/'native/petari/src/Game/Render'
def fn(s,name):
 a=s.index(name);b=s.index('\n}',a)+2;return s[a:b]
actual=(base/'Model.cpp').read_text();old=(base/'Model.cpp.before_pose_material').read_text()
fixture=r"""
class Model;
struct ModelPose{Mtx*mJoints=nullptr;u32*mFlags=nullptr;u32 mJointRoom=0,mJointCount=0;Mtx mView,mBase;u32 mRole,mCalcMode;Vec mBaseScale;const Model*mWriter;ModelPose*mNormalFrom;u32 mStamp=0;};
namespace ModelSys{Mtx mViewMtx;u32 mViewRole;}
class Model{public:Vec mBaseScale;u32 mode;u32 getMtxCalcMode(){return mode;}void capturePose(ModelPose*,const Mtx*,u32,const u8*,const f32(*)[4]);};
static void growPose(ModelPose*p,u32 n){if(p->mJointRoom<n){delete[]p->mJoints;delete[]p->mFlags;p->mJoints=new Mtx[n];p->mFlags=new u32[n/32+1];p->mJointRoom=n;}p->mJointCount=n;}
"""
code=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "nebula_types.h"
#include "nebula_math.h"
#include "nebula_pose_flags.h"
"""+'namespace actual{\n'+fixture+fn(actual,'void Model::capturePose(')+'\n}\nnamespace original{\n'+fixture+fn(old,'void Model::capturePose(')+'\n}\n'+r"""
static unsigned seed=32;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
int main(){
 static Mtx joints[2048],base;static u8 flags[2048];actual::Model a;original::Model b;actual::ModelPose x;original::ModelPose y;
 for(unsigned trial=0;trial<10000;trial++){
  unsigned count=trial<65?trial:rnd()%2049;for(unsigned i=0;i<count;i++){
   flags[i]=trial%5?rnd()>>24:0;for(unsigned r=0;r<3;r++)for(unsigned c=0;c<4;c++){uint32_t bits=rnd();memcpy(&joints[i][r][c],&bits,4);}
  }
  for(unsigned r=0;r<3;r++)for(unsigned c=0;c<4;c++){float v=(float)(int)rnd();base[r][c]=v;actual::ModelSys::mViewMtx[r][c]=original::ModelSys::mViewMtx[r][c]=v;}
  a.mBaseScale=b.mBaseScale={(float)trial,1,2};a.mode=b.mode=trial%3;actual::ModelSys::mViewRole=original::ModelSys::mViewRole=trial%7;
  const u8*source=trial%7?flags:nullptr;a.capturePose(&x,joints,count,source,base);b.capturePose(&y,joints,count,source,base);
  assert(x.mJointCount==y.mJointCount&&x.mJointRoom==y.mJointRoom&&x.mStamp==y.mStamp);
  if(count)assert(!memcmp(x.mJoints,y.mJoints,count*sizeof(Mtx))&&!memcmp(x.mFlags,y.mFlags,(count/32+1)*4));
  assert(!memcmp(x.mView,y.mView,sizeof(Mtx))&&!memcmp(x.mBase,y.mBase,sizeof(Mtx))&&!memcmp(&x.mBaseScale,&y.mBaseScale,sizeof(Vec)));
  assert(x.mWriter==&a&&y.mWriter==&b&&!x.mNormalFrom&&!y.mNormalFrom&&x.mCalcMode==y.mCalcMode&&x.mRole==y.mRole);
 }
 delete[]x.mJoints;delete[]x.mFlags;delete[]y.mJoints;delete[]y.mFlags;
 puts("Pose capture:10000 actual old/new captures with zero/growing/shrinking joints, null/nonboolean scale flags, matrices and metadata match");
}
"""
with tempfile.TemporaryDirectory(prefix='smg-pose-capture-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run(['clang++','-O2','-std=c++17','-DNEBULA_PS3=1','-ffp-contract=off','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(n/'native/include'),'-I'+str(n/'native/math/include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
