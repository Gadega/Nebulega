from pathlib import Path
import runpy,tempfile,subprocess,shutil
r=Path('~/smg-ps3/nebula-ps3');ns=runpy.run_path(str(r/'tools/check_particle_preparation.py'))
code=ns['code'].split('int main(){')[0]
old='uint32_t spu_prepare_dispatch(const ParticleRequest*r,uint32_t n){spu_batch_flush();return spu_particle_batch(r,n);}\nuint32_t spu_prepare_finish(void){return 0;}int spu_prepare_pending(void){return 0;}'
new=r'''static const ParticleRequest *asyncRequests;static unsigned asyncCount,asyncPending,asyncResult,waitCalls;
uint32_t spu_prepare_dispatch(const ParticleRequest*r,uint32_t n){spu_batch_flush();asyncRequests=r;asyncCount=n;asyncPending=1;asyncResult=0;return n?(1u<<n)-1:0;}
uint32_t spu_prepare_finish(void){if(asyncPending){waitCalls++;asyncResult=spu_particle_batch(asyncRequests,asyncCount);asyncPending=0;}return asyncResult;}
int spu_prepare_pending(void){return asyncPending;}'''
assert old in code;code=code.replace(old,new)
s=(r/'host/render_rsx.c').read_text();a=s.index('static const float *prepared_mesh(');b=s.index('\nstatic void rsx_draw(',a)
code+=s[a:b]+r'''
int main(){
 static float source[8*10][4];ParticleContext context={0};context.verts=6;context.viewport[2]=1280;context.viewport[3]=720;
 for(unsigned i=0;i<4;i++)context.projection[i][i]=1;
 for(unsigned i=0;i<3;i++)context.matrix[i][i]=1;
 for(unsigned i=0;i<80;i++)for(unsigned k=0;k<4;k++)source[i][k]=(float)(i+k)*.01f;
 for(unsigned i=0;i<48;i++){context.pp[i][0]=(float)i;context.pp[i][1]=(float)i*.5f;context.pp[i][3]=1;context.st[i][0]=.25f;context.st[i][1]=.75f;}
 RVertex saved[8*6];float geomSaved[16*22];RGpuMesh g={0};g.key=19;g.pipeline=2;g.vertex_count=16;
 rsx_prepare_reset();
 for(unsigned window=0;window<6;window++){
  rsx_prepare_begin();
  if(window){
   unsigned waits=waitCalls;g.prepare_id=window;
   const float *previous=prepared_mesh(&g);assert(previous&&!memcmp(previous,geomSaved,sizeof(geomSaved)));assert(waitCalls==waits);
   const RVertex *particles=rsx_prepared_particles((window-1)*16+1,0,8);assert(particles&&!memcmp(particles,saved,sizeof(saved)));assert(waitCalls==waits);
  }
  gPreparedDraw[0]=(PreparedDraw){window+1,19,2,16,0};gPreparedCount=1;gPreparedUsed=16;
  for(unsigned k=0;k<16*22;k++)gPrepared[k]=(float)(window*1000+k);
  for(unsigned k=0;k<16;k++)rsx_prepare_particles(window*16+k+1,&context,source,8,10);
  rsx_prepare_end();assert(asyncPending&&gPreparedAsync);
  if(window){
   unsigned waits=waitCalls;g.prepare_id=window;
   assert(prepared_mesh(&g)&&rsx_prepared_particles((window-1)*16+1,0,8));assert(waitCalls==waits&&asyncPending);
  }
  unsigned waits=waitCalls;g.prepare_id=window+1;
  const float *current=prepared_mesh(&g);assert(current&&waitCalls==waits+1&&!asyncPending);
  memcpy(geomSaved,current,sizeof(geomSaved));const RVertex *particles=rsx_prepared_particles(window*16+1,0,8);assert(particles);
  memcpy(saved,particles,sizeof(saved));assert(!rsx_prepared_particles(window*16+1,8,1));
  source[0][0]+=.1f;
 }
 rsx_prepare_reset();assert(!prepared_mesh(&g)&&!rsx_prepared_particles(81,0,8));
 /* A reused item ID on a new pass must never find a previous-view result. */
 rsx_prepare_begin();for(unsigned k=0;k<16;k++)rsx_prepare_particles(k+1,&context,source,8,10);rsx_prepare_end();
 assert(rsx_prepared_particles(1,0,8));rsx_prepare_reset();assert(!rsx_prepared_particles(1,0,8));
 printf("Two prepared result banks:six windows preserve geometry/particles while next jobs are pending;only requested current results wait;pass/target resets prevent reused-ID hits\n");
 free(gPrepared);free(gPreviousPrepared);free(gPreparedParticles);free(gPreviousParticles);
}
'''
with tempfile.TemporaryDirectory(prefix='smg-lookahead-') as folder:
 d=Path(folder);(d/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'test.c'),'-lm','-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
if Path(__file__).resolve()!=r/'tools/check_lookahead.py':shutil.copy2(__file__,r/'tools/check_lookahead.py')
