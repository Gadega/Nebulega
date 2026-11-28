from pathlib import Path
import subprocess,tempfile,shutil
r=Path('~/smg-ps3/nebula-ps3');s=(r/'host/render_rsx.c').read_text()
a=s.index('static const float* varying_field');b=s.index('#include "vertex_stream.h"',a);vary=s[a:b]
a=s.index('#include "draw_batch.h"');b=s.index('/* Debugging modes:',a);helper=s[a:b]
code=r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "render.h"
#undef RENDER_AT
#define RENDER_AT(a,b,c) ((void)0)
#define GCM_TYPE_TRIANGLES 3
#define VERTEX_FLOATS 44
static void *ctx;static unsigned W=1280,H=720,gDebugMode,gVertCursor;
static uint64_t gStreamOldBytes,gStreamNewBytes;
static void rsxDrawVertexArray(void*,unsigned,unsigned,unsigned);
'''+vary+'\n#include "vertex_stream.h"\n'+helper+r'''
static unsigned submitted,vertices,expectedCount;
static float expectTag[100000],expectPixel[100000];
static void rsxDrawVertexArray(void*c,unsigned primitive,unsigned first,unsigned count){
 assert(primitive==3&&first==0);submitted++;
 for(unsigned i=0;i<count;i++){
  const float *v=gCpuBatchBase+(size_t)i*gCpuBatchPlan.floats;
  assert(vertices<expectedCount);assert(v[gCpuBatchPlan.offset[8]]==expectTag[vertices]);
  assert(gCpuBatchKey.pixel[0][0]==expectPixel[vertices]);vertices++;
 }
}
static void begin(const RDraw*d,const uint8_t*layout,float*ring){
 draw_batch_key(&gCpuBatchKey,d,W,H,gDebugMode);make_stream_plan(layout,&gCpuBatchPlan);
 gCpuBatchBase=ring+(size_t)gVertCursor*44;assert(((uintptr_t)gCpuBatchBase&15)==0&&!(gCpuBatchPlan.floats&3));
 for(unsigned i=0;i<d->vertex_count;i++)pack_stream_vertex(d->vertices+i,W,H,&gCpuBatchPlan,gCpuBatchBase+(size_t)i*gCpuBatchPlan.floats);
 gCpuBatchVertices=d->vertex_count;gVertCursor+=d->vertex_count;
}
int main(void){
 float *ring=aligned_alloc(128,131072*44*4);assert(ring);RVertex v[24]={0};
 RTexture textures[2]={0};textures[0].width=textures[1].width=64;textures[0].height=textures[1].height=64;
 float rows[2][4]={{1,0,0,0},{0}},lights[2][4]={{1}};
 RDraw d={0};d.vertices=v;d.vertex_count=6;d.map_count=1;d.maps[0].texture=textures;
 d.pixel_program=1;d.pixel_rows=rows;d.pixel_row_count=2;d.light_rows=lights;d.light_row_count=2;d.scissor[2]=1280;d.scissor[3]=720;
 uint8_t layout[24]={1,8,3,0,0xff};
 for(unsigned draw=0;draw<10000;draw++){
  if(draw%200==0){flush_cpu_batch();gVertCursor=0;memset(ring,0xa5,131072*44*4);}
  if(draw%17==0)d.pixel_program=1+(draw/17)%2;
  if(draw%23==0)rows[0][0]=(float)(draw%31);
  if(draw%29==0)d.maps[0].texture=textures+(draw/29)%2;
  if(draw%31==0)d.blend.src=(draw/31)%10;
  if(draw%37==0)d.scissor[0]=(draw/37)%16;
  if(draw%43==0)lights[0][0]=(float)(draw%7);
  if(draw%47==0)d.depth_write^=1;
  if(draw%53==0)d.stencil_op=(d.stencil_op+1)%4;
  if(draw%59==0)d.maps[0].lod_bias+=(float).125;
  if(draw%61==0)gDebugMode=(gDebugMode+1)%4;
  d.vertex_count=3*(1+draw%4);
  for(unsigned i=0;i<d.vertex_count;i++){
   memset(v+i,0,sizeof(*v));v[i].x=(float)i;v[i].y=(float)draw;v[i].w=1;
   v[i].v.color[0]=(float)expectedCount;expectTag[expectedCount]=(float)expectedCount;expectPixel[expectedCount]=rows[0][0];expectedCount++;
  }
  if(!append_cpu_batch(&d)){flush_cpu_batch();begin(&d,layout,ring);}
  if(draw%67==0)flush_cpu_batch(); /* target/probe/texture boundary */
 }
 flush_cpu_batch();assert(vertices==expectedCount);assert(gCpuBatchMerged>5000&&submitted<5000);
 DrawBatchKey key;d.vertex_count=3;draw_batch_key(&key,&d,W,H,gDebugMode);assert(draw_batch_matches(&key,&d,W,H,gDebugMode));
 d.indices=(void*)1;assert(!draw_batch_matches(&key,&d,W,H,gDebugMode));d.indices=NULL;
 d.gpu=(void*)1;assert(!draw_batch_eligible(&d));d.gpu=NULL;
 d.pixel_row_count=129;assert(!draw_batch_eligible(&d));d.pixel_row_count=2;
 textures[(d.maps[0].texture==textures)?0:1].width++;assert(!draw_batch_matches(&key,&d,W,H,gDebugMode));
 printf("10000 ordered CPU draws,%u exact vertex/state records,%u merged draws;shader/texture/constants/lights/blend/scissor/stencil/debug changes and flush boundaries passed\n",vertices,gCpuBatchMerged);free(ring);
}
'''
with tempfile.TemporaryDirectory(prefix='smg-draw-merge-') as folder:
 d=Path(folder);(d/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-fsanitize=address,undefined','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'test.c'),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
# Every boundary flushes before changing state or publishing the frame fence.
for signature in ['rsx_frame_begin','rsx_texture_made','rsx_texture_dropped','rsx_probe','rsx_resize','rsx_show','rsx_target_begin','rsx_target_end','rsx_copy_frame','render_rsx_shutdown','invalidate_draw_cache']:
 import re
 match=re.search(r'^(?:static )?(?:void|int) '+signature+r'\([^\n]*\) \{',s,re.M);assert match,signature
 assert 'flush_cpu_batch();' in s[match.end():match.end()+80],signature
assert 'flush_cpu_batch();\n    rsxSetWriteBackendLabel(ctx, FRAME_LABEL' in s
print('Actual frame/target/copy/probe/texture/clear/resize/shutdown flush boundaries checked')
if Path(__file__).resolve()!=r/'tools/check_draw_merge.py':shutil.copy2(__file__,r/'tools/check_draw_merge.py')
