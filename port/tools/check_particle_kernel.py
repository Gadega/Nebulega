from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';h=r/'host'
old=(h/'render_core.c.before_particle_reuse').read_text();a=old.index('static void particle_chunk(');b=old.index('\n\n\nstatic void prepare_item',a)
reference=old[a:b].replace('particle_chunk','reference_chunk')
code='#include "particle_job.h"\n#include "'+str(h/'render_core.c')+'"\n#include <assert.h>\n#include <stdio.h>\n'+reference+r"""
static unsigned seed=98;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static float rf(){return (float)(int)(rnd()>>8)/16777216.0f-.5f;}
int main(){
 float instances[60][4],m[3][4];NebulaFrameList l={0};l.instance_rows=instances;
 NebulaFrameItem it={0};Proj p={0};PartDraw d={0};d.l=&l;d.it=&it;d.p=&p;d.m=m;d.per=12;
 RVertex a[4*48],b[4*48];unsigned vertices=0;
 for(unsigned trial=0;trial<20000;trial++){
  for(unsigned i=0;i<60;i++)for(unsigned k=0;k<4;k++)instances[i][k]=rf();
  for(unsigned i=0;i<3;i++)for(unsigned k=0;k<4;k++)m[i][k]=rf();
  for(unsigned i=0;i<4;i++)for(unsigned k=0;k<4;k++)p.m[i][k]=rf();
  p.vx=rf();p.vy=rf();p.vw=1280;p.vh=720;
  for(unsigned i=0;i<5;i++){
   uint32_t words[4]={rnd(),rnd(),trial%4,0};memcpy(instances[i*12+9],words,16);
  }
  d.verts=3*(1+trial%16);particle_corners(&d,rnd()%150,rnd()%32);
  memset(a,0xa5,sizeof(a));memset(b,0xa5,sizeof(b));
  ParticleContext context={0};context.verts=d.verts;
  memcpy(context.matrix,m,48);memcpy(context.projection,p.m,64);
  context.viewport[0]=p.vx;context.viewport[1]=p.vy;context.viewport[2]=p.vw;context.viewport[3]=p.vh;
  for(unsigned v=0;v<d.verts;v++){memcpy(context.pp[v],d.pp[v],16);memcpy(context.st[v],d.st[v],8);}
  ParticleOutput worker[48];
  for(unsigned i=0;i<4;i++){
   worker_particle(&context,instances+(i+1)*12,worker);
   for(unsigned v=0;v<d.verts;v++)memcpy(a+i*d.verts+v,worker+v,sizeof(RVertex));
  }
  reference_chunk(&d,1,4,b);
  assert(!memcmp(a,b,sizeof(a)));vertices+=4*d.verts;
 }
 printf("SPU particle kernel:%u complete vertices byte-match the original across coordinate modes, crossed quads, partial quads and draw offsets\n",vertices);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-particle-reuse-') as tmp:
 p=Path(tmp);(p/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(h),'-I'+str(r.parent/'ref/nebula/native/include'),str(p/'test.c'),'-lm','-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
