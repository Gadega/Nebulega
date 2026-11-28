from pathlib import Path
import subprocess,tempfile
r=Path('~/smg-ps3/nebula-ps3')
with tempfile.TemporaryDirectory(prefix='smg-water-flat-') as tmp:
 d=Path(tmp)
 code=r'''#include "'''+str(r/'host/render_core.c')+'''"
#include <assert.h>
#include <stdio.h>
void smg_log(const char *fmt,...){}
uint64_t smg_now_ns(void){return 0;}
uint64_t gRenderNs;DebugState gDbg;
void sh_bind(const ShRows*r){}
int sh_has_vertex(uint64_t id){return 0;}
int sh_vertex(uint64_t a,const ShIn*b,const float(*c)[4],RVarying*d){return 0;}
void render_program_note(int why,uint64_t id){}
static unsigned drawCalls,prepares,checked;
static const NebulaFrameList *currentList;
static const NebulaFrameItem *currentItem;
static int gpu_ready(uint64_t v,uint64_t p){return v==(NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_FLAT_COLOR<<1)&&p==0;}
static void verify_gpu(const RGpuMesh*g) {
 assert(g && g->dynamic && g->pose_matrices==gBlockMatrices[0]);
 float raw[128][22],placed[128][22];
 for(unsigned i=0;i<128;i++)g->fetch(g->ctx,i,raw[i]);
 if(g->place_batch)g->place_batch(g->ctx,raw[0],128,placed[0]);else gpu_place_batch(g->ctx,raw[0],128,placed[0]);
 for(unsigned i=0;i<128;i++) {
  unsigned dm;memcpy(&dm,raw[i]+3,4);if(dm>=gBlockMatrices[0])dm=0;
  float (*m)[4]=gRows+dm*6;
  for(int row=0;row<3;row++){
   float expected=m[row][0]*raw[i][0]+m[row][1]*raw[i][1]+m[row][2]*raw[i][2]+m[row][3];
   assert(placed[i][row]==expected);
  }
  checked++;
 }
}
static void draw(const RDraw*d){verify_gpu(d->gpu);assert(d->gpu->rows[7][0]==1);assert(d->gpu->rows[6][0]==.2f);drawCalls++;}
static void prepare(const RGpuMesh*g){verify_gpu(g);prepares++;}
int main(void) {
 static unsigned char blob[8192];NebulaModelHeader *h=(void*)blob;
 h->mesh_count=1;h->meshes_at=128;
 NebulaModelMesh *mesh=(void*)(blob+128);mesh->single_matrix=NEBULA_MODEL_NONE;mesh->vertex_count=128;
 mesh->index_count=3;mesh->index_bytes=2;mesh->positions_at=512;mesh->attributes_at=2048;mesh->matrices_at=5504;mesh->indices_at=6500;
 for(unsigned i=0;i<128;i++) {
  float pos[3]={i*.1f,i*.2f,-20-i*.3f};memcpy(blob+512+i*12,pos,12);
  unsigned dm=i%9;if(i%13==0)dm=0xffffffff;memcpy(blob+5504+i*4,&dm,4);
 }
 Model model={blob};gModels=&model;gModelsCount=1;
 NebulaLayoutInput inputs[1]={{NEBULA_INPUT_COLOR0,1,2,12,24}};
 Pipeline pipeline={0};pipeline.desc.vertex=pipeline.desc.pixel=NEBULA_PROGRAM_SITE|(uint64_t)NEBULA_SHADER_FLAT_COLOR<<1;
 pipeline.desc.input_count=1;pipeline.inputs=inputs;gPipelines=&pipeline;gPipelinesCount=1;
 float rows[64][4]={0},color[1][4]={{.2f,.4f,.6f,.8f}};gRows=rows;gEmptyLights=48;
 uint32_t blockAt=0,matrices=1;gBlockRows=&blockAt;gBlockMatrices=&matrices;
 NebulaFrameView view={0};view.orthographic=1;view.terms[0]=view.terms[2]=1;view.terms[4]=.01f;view.viewport[2]=view.viewport[3]=NEBULA_FRAME_UNITS;
 NebulaFrameBlock block={0};NebulaFrameConstants constants={0};constants.slot=NONE32;constants.rows=color;constants.pixel_rows=1;
 NebulaFrameItem item={0};item.pipeline=1;item.mesh=MESH_BASE;item.light_set=NONE32;
 NebulaFrameList l={0};l.block_count=l.view_count=l.constants_count=1;l.blocks=&block;l.views=&view;l.constants=&constants;l.items=&item;
 RBackend backend={0};backend.draw=draw;backend.gpu_ready=gpu_ready;backend.prepare_gpu=prepare;gB=&backend;gWidth=1280;gHeight=720;
 for(unsigned fixture=0;fixture<256;fixture++) {
  matrices=1+fixture%8;
  for(unsigned j=0;j<48;j++)for(int c=0;c<4;c++)rows[j][c]=(float)((j*17+c*11+fixture)%93)/32;
  prepare_item(&l,&item);draw_item(&l,&item);
 }
 assert(drawCalls==256&&prepares==256&&checked==65536);
 puts("Actual core: 256 animated flat draw/preparation fixtures route to SPU/RSX; 65536 vertices match CPU placement, including invalid matrix indices");
 unsigned char texture[512]={0};NebulaTexture *t=(void*)texture;
 memcpy(t->magic,NEBULA_TEXTURE_MAGIC,8);t->version=NEBULA_TEXTURE_VERSION;t->width=t->height=4;t->levels=2;t->layout=NEBULA_TEXTURE_RGBA8;
 memset(texture+64,16,64);memset(texture+128,231,16);
 RTexture rt={0};rt.source=texture;rt.source_size=144;rt.source_format=NEBULA_TEXTURE_IMAGE;
 uint8_t *decoded=render_texture_decode_level(&rt,1);assert(decoded);for(int k=0;k<16;k++)assert(decoded[k]==231);free(decoded);
 assert(!render_texture_decode_level(&rt,2));rt.source_size=143;assert(!render_texture_decode_level(&rt,1));rt.source_size=144;
 t->layout=NEBULA_TEXTURE_L8;memset(texture+64,10,16);memset(texture+80,177,4);rt.source_size=84;
 decoded=render_texture_decode_level(&rt,1);assert(decoded);for(int k=0;k<16;k++)assert(decoded[k]==177);free(decoded);
 t->layout=NEBULA_TEXTURE_LA8;memset(texture+64,0,40);for(int k=0;k<4;k++){texture[96+k*2]=40+k;texture[97+k*2]=200+k;}rt.source_size=104;
 decoded=render_texture_decode_level(&rt,1);assert(decoded);for(int k=0;k<4;k++){assert(decoded[k*4]==40+k&&decoded[k*4+3]==200+k);}free(decoded);
 t->layout=NEBULA_TEXTURE_BLOCK4;memset(texture+64,0,16);texture[64]=0;texture[65]=0xf8;texture[72]=0xe0;texture[73]=7;rt.source_size=80;
 decoded=render_texture_decode_level(&rt,1);assert(decoded);for(int k=0;k<4;k++)assert(decoded[k*4]==0&&decoded[k*4+1]==255&&decoded[k*4+2]==0&&decoded[k*4+3]==255);free(decoded);
 puts("Authored mip decode: RGBA8/L8/LA8/BC1 original levels and alpha preserved; truncated/out-of-range levels rejected");
}
'''
 # DebugState spelling follows debug.h's concrete type.
 debug=(r/'host/debug.h').read_text()
 import re
 match=re.search(r'extern\s+(\w+)\s+gDbg',debug);assert match
 code=code.replace('DebugState gDbg;',match[1]+' gDbg;')
 (d/'check.c').write_text(code)
 subprocess.run(['clang','-O2','-ffp-contract=off','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'check.c'),'-lm','-o',str(d/'check')],check=True)
 subprocess.run([str(d/'check')],check=True)
