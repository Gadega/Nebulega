from pathlib import Path
import tempfile,runpy,subprocess,re,shutil
r=Path('~/smg-ps3/nebula-ps3');n=r.parent/'ref/nebula'
original=tempfile.TemporaryDirectory;folders=[]
class Keep:
 def __init__(self,*a,**kw):self.name=tempfile.mkdtemp(prefix='smg-async-protocol-');folders.append(Path(self.name))
 def __enter__(self):return self.name
 def __exit__(self,*args):return False
tempfile.TemporaryDirectory=Keep
try:ns=runpy.run_path(str(r/'tools/check_expanded_workers.py'))
finally:tempfile.TemporaryDirectory=original
d=folders[0]
for f in list(d.glob('*.h'))+list((d/'sys').glob('*.h')):f.write_text('#pragma once\n'+f.read_text())
prefix=ns['test'].split('int main(int argc,char **argv) {')[0]
old=(n/'native/petari/src/Game/Render/Clip.cpp.before_async_animation').read_text()
def fun(text,start,end):return text[text.index(start):text.index(end,text.index(start))]
integer=fun(old,'    f32 integerHermite(','\n    f32 evaluateKeys(')
keys=fun(old,'    f32 evaluateKeys(','\n}  // namespace').replace('const NebulaClipTrack& rTrack','const NebulaClipTrack rTrack')
value=fun(old,'f32 Clip::value(','\nf32 Clip::rotation(')
value=value.replace('f32 Clip::value(const NebulaClipTrack& rTrack, f32 rest) const','static f32 ref_value(const NebulaClipTrack rTrack,f32 rest,const float *base,float sampleFrame,float nearest)')
value=value.replace('values()','base').replace('mFrame','sampleFrame').replace('cNum_value_f1','nearest')
value=re.sub(r'static_cast< (?:int|u32) >\(([^()]*)\)',r'(unsigned)(\1)',value)
geometry=(n/'native/math/include/nebula_geometry.hpp').read_text()
hermite=fun(geometry,'inline f32 hermiteInterpolation(','\ninline f32 fastReciprocal(').replace('inline f32','static f32')
quat=fun(geometry,'inline void eulerRadiansToQuat(','\ninline f32 hermiteInterpolation(').replace('inline void eulerRadiansToQuat','static void ref_quat')
transform=(n/'native/petari/src/Game/Render/Transform.cpp.before_async_animation').read_text()
a=transform.index('void Skeleton::translateRotateMtx(f32 rx');b=transform.index('\nvoid textureMtx(',a)
matrix=transform[a:b].replace('void Skeleton::translateRotateMtx','static void ref_matrix')
code=prefix+'\n#include "nebula_types.h"\n#include "nebula_math.h"\n#include "'+str(r/'host/spu_jobs.c')+'"\n'+hermite+integer+keys+value+quat+matrix+r'''
static unsigned char clipData[200000] __attribute__((aligned(128)));
static NebulaClipHeader *make_clip(unsigned joints) {
 memset(clipData,0,sizeof(clipData));NebulaClipHeader *h=(void*)clipData;
 h->kind=0;h->tracks_at=64;h->targets_at=64+joints*9*sizeof(NebulaClipTrack);h->values_at=h->targets_at;h->first_count=joints;h->frames=8;
 NebulaClipTrack *tracks=(void*)(clipData+64);float *values=(void*)(clipData+h->values_at);unsigned cursor=0;
 for(unsigned i=0;i<joints*9;i++) {
  unsigned type=i%6;NebulaClipTrack *t=tracks+i;t->at=cursor;t->integer_keys=(i/6)&1;
  if(type==0){t->count=0;continue;}
  if(type==1){t->count=1;t->stride=3;values[cursor++]=.1f+(i%3==0?1:0);continue;}
  if(type<=3){t->count=8;t->stride=type==2?1:2;for(unsigned k=0;k<8;k++)values[cursor++]=(float)(k+i%3)*.03f;continue;}
  t->count=4;t->stride=type==4?3:4;
  for(unsigned k=0;k<4;k++){values[cursor++]=(float)k;values[cursor++]=.1f*k+(i%3==0?1:0);values[cursor++]=.02f;if(t->stride==4)values[cursor++]=-.03f;}
 }
 h->value_count=cursor;h->size=h->values_at+cursor*4;return h;
}
int main(int argc,char **argv) {
 if(argc>1)limit=atoi(argv[1]);if(argc>2)inject=atoi(argv[2]);
 _Static_assert(sizeof(AnimationInput)==288,"animation input");_Static_assert(sizeof(AnimationPose)==112,"animation pose");
 static float raw[2][514*22],rows[24],dest[2][514*22],expected[2][514*22];
 for(unsigned k=0;k<24;k++)rows[k]=rnd();
 for(unsigned d=0;d<2;d++)for(unsigned i=0;i<513;i++){
  for(unsigned k=0;k<22;k++)raw[d][i*22+k]=rnd();uint32_t dm=0;memcpy(raw[d]+i*22+3,&dm,4);
  worker_place(raw[d]+i*22,expected[d]+i*22,rows,1);
 }
 memset(dest,0xcd,sizeof(dest));
 int queued[2];for(unsigned k=0;k<2;k++)queued[k]=spu_batch_add(raw[k],513,(const float(*)[4])rows,1,dest[k]);
 static ParticleContext context[8];static float source[8][8*10][4];
 static unsigned char particleDest[8][8*6*228] __attribute__((aligned(128)));ParticleRequest requests[8];
 for(unsigned i=0;i<8;i++){
  context[i].verts=6;context[i].matrix[0][0]=context[i].matrix[1][1]=context[i].matrix[2][2]=1;
  context[i].projection[0][0]=context[i].projection[1][1]=context[i].projection[2][2]=context[i].projection[3][3]=1;
  context[i].viewport[2]=1280;context[i].viewport[3]=720;
  for(unsigned j=0;j<48;j++){context[i].pp[j][0]=rnd();context[i].pp[j][1]=rnd();context[i].pp[j][3]=1;context[i].st[j][0]=rnd();context[i].st[j][1]=rnd();}
  for(unsigned j=0;j<80;j++)for(unsigned k=0;k<4;k++)source[i][j][k]=rnd();
  requests[i]=(ParticleRequest){context+i,source[i],8,10,particleDest[i],228};
 }
 memset(particleDest,0xcd,sizeof(particleDest));unsigned mask=spu_prepare_dispatch(requests,8);
 if(queued[0]){
  assert(preparePending&&poolOwner==1&&renderDepth==0);
  unsigned char sentinel[sizeof(dest)];memset(sentinel,0xcd,sizeof(sentinel));assert(!memcmp(dest,sentinel,sizeof(dest)));
  AnimationPose before;memset(&before,0xcd,sizeof(before));NebulaClipHeader *h=make_clip(64);
  assert(!smg_animation_pose(h,.75f,1,.5f,0,before.transform,before.quat));assert(poolOwner==1);
 }
 if(argc>3)spu_jobs_disable(1);
 if(queued[0]&&inject==4&&argc<=3){sysThreadYield();assert(animation_claim()&&prepareReady&&poolOwner==2);active=1;memset(jobs,0xa5,sizeof(jobs));unsigned got=spu_prepare_finish();assert(got==255&&active==1&&poolOwner==2);active=0;__atomic_store_n(&poolOwner,0,__ATOMIC_RELEASE);}
 mask=spu_prepare_finish();assert(!spu_prepare_pending());
 if(argc>3)spu_jobs_disable(0);
 for(unsigned k=0;k<2;k++)if(queued[k])assert(!memcmp(dest[k],expected[k],513*88));
 if(limit>0 && (!inject||inject==4))assert(mask==255);
 else assert(!mask);
 for(unsigned k=0;k<8;k++)if(mask&(1u<<k))for(unsigned p=0;p<8;p++){
  ParticleOutput reference[48];worker_particle(context+k,source[k]+p*10,reference);
  for(unsigned v=0;v<6;v++)assert(!memcmp(particleDest[k]+(p*6+v)*228,reference+v,228));
 }
 assert(!preparePending&&renderDepth==0&&poolOwner==0);
 if(!disabled) {
  __atomic_store_n(&poolOwner,2,__ATOMIC_RELEASE);
  assert(!spu_batch_add(raw[0],513,(const float(*)[4])rows,1,dest[0]));
  __atomic_store_n(&poolOwner,0,__ATOMIC_RELEASE);
 }
 if(limit>0&&(!inject||inject==4)){
  memset(dest[0],0xcd,sizeof(dest[0]));assert(spu_batch_add(raw[0],513,(const float(*)[4])rows,1,dest[0]));
  spu_jobs_disable(1);spu_prepare_dispatch(NULL,0);assert(!preparePending&&poolOwner==0&&!memcmp(dest[0],expected[0],513*88));spu_jobs_disable(0);
 }
 unsigned checked=0;
 NebulaClipHeader *h=make_clip(64);smg_animation_forget(h);
 for(unsigned epoch=2;epoch<20;epoch++){
  float frame=(float)(epoch%5)*.5f-.25f;float nearest=epoch%2?.5f:.25f;
  NebulaClipTrack *tracks=(void*)(clipData+h->tracks_at);const float *values=(void*)(clipData+h->values_at);
  for(unsigned joint=0;joint<64;joint++) {
   float actual[9],expected[9];Quaternion rotation,wanted;
   int ok=smg_animation_pose(h,frame,epoch,nearest,joint,actual,(float*)&rotation);
   if(limit>0&&(!inject||inject==4))assert(ok);else {assert(!ok);continue;}
   for(unsigned axis=0;axis<3;axis++){
    expected[axis]=ref_value(tracks[joint*9+axis*3],1,values,frame,nearest);
    expected[axis+3]=ref_value(tracks[joint*9+axis*3+1],0,values,frame,nearest);
    expected[axis+6]=ref_value(tracks[joint*9+axis*3+2],0,values,frame,nearest);
   }
   if(memcmp(actual,expected,36)){for(unsigned k=0;k<9;k++)fprintf(stderr,"mismatch epoch%u joint%u field%u frame%g: %.9g vs %.9g\n",epoch,joint,k,frame,actual[k],expected[k]);abort();}ref_quat(expected[3],expected[4],expected[5],&wanted);
   assert(!memcmp(&rotation,&wanted,16));
   float matrix[3][4],ref[3][4];ref_matrix(expected[3],expected[4],expected[5],expected[6],expected[7],expected[8],ref);
   if(smg_animation_matrix(expected[3],expected[4],expected[5],&matrix[0][0])){matrix[0][3]=expected[6];matrix[1][3]=expected[7];matrix[2][3]=expected[8];assert(!memcmp(matrix,ref,48));}
   checked++;
  }
 }
 if(checked){
  float before[9],after[9];Quaternion q;assert(smg_animation_pose(h,.75f,100,.5f,1,before,(float*)&q));
  float *values=(void*)(clipData+h->values_at);values[0]+=.25f;smg_animation_forget(h);
  assert(smg_animation_pose(h,.75f,100,.5f,1,after,(float*)&q));
  assert(!smg_animation_pose(h,0.0f/0.0f,100,.5f,1,after,(float*)&q));
  h=make_clip(1);smg_animation_forget(h);assert(!smg_animation_pose(h,.75f,100,.5f,0,after,(float*)&q));
 }
 printf("Async chains/ownership/fallback and %u exact animation joint poses passed:workers%d fault%d\n",checked,limit,inject);
}
'''
(d/'async.c').write_text(code)
subprocess.run(['clang','-O2','-ffp-contract=off','-fno-pie','-no-pie','-fsanitize=undefined','-fno-strict-aliasing','-I'+str(d),'-I'+str(r/'host'),'-I'+str(n/'native/include'),'-I'+str(n/'native/math/include'),str(d/'async.c'),str(d/'worker.c'),'-lm','-o',str(d/'async')],check=True)
for workers,fault in [(5,4),(3,4),(1,4),(0,0),(5,1),(5,2),(5,3)]:subprocess.run([str(d/'async'),str(workers),str(fault)],check=True)
subprocess.run([str(d/'async'),'5','4','disable-in-flight'],check=True)
if Path(__file__).resolve()!=r/'tools/check_async_animation.py':shutil.copy2(__file__,r/'tools/check_async_animation.py')



