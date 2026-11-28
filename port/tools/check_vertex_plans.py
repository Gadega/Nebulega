from pathlib import Path
import runpy,tempfile,subprocess,shutil
r=Path('~/smg-ps3/nebula-ps3')
ns=runpy.run_path(str(r/'tools/check_combined_render.py'))
code=ns['code'].split('int main(void) {')[0]
code=code.replace('static void upload_vertex_constants(', 'static void*test_malloc(size_t);\nstatic void upload_vertex_constants(',1)
code=code.replace('plan=malloc(bytes);','plan=test_malloc(bytes);')
code+=r'''
static unsigned failAlloc,allocCalls;
static void*test_malloc(size_t n){allocCalls++;return failAlloc?NULL:malloc(n);}
static unsigned seed=17;static unsigned rnd(void){seed=seed*1664525u+1013904223u;return seed;}
int main(void){
 struct Program {rsxVertexProgram vp;rsxProgramConst cs[512];};
 struct Program *programs=calloc(800,sizeof(*programs));assert(programs);
 float rows[64][4],expected[468][4]={0};RGpuMesh mesh={0};mesh.rows=rows;
 for(unsigned p=0;p<800;p++){
  programs[p].vp.num_const=512;programs[p].vp.const_off=(uint8_t*)programs[p].cs-(uint8_t*)&programs[p];
  for(unsigned i=0;i<512;i++){
   rsxProgramConst *c=programs[p].cs+i;c->index=rnd()%512;c->is_internal=rnd()%2;
   for(unsigned k=0;k<4;k++)c->values[k].u=rnd();
   if(!c->is_internal)c->values[0].u=rnd()%100;
  }
 }
 for(unsigned t=0;t<4000;t++){
  unsigned p=t<800?t:rnd()%800;mesh.row_count=rnd()%65;
  for(unsigned i=0;i<64;i++)for(unsigned j=0;j<4;j++){uint32_t bits=rnd();memcpy(&rows[i][j],&bits,4);}
  failAlloc=t%5==0;upload_vertex_constants(&programs[p].vp,&mesh);
  for(unsigned i=0;i<512;i++){
   rsxProgramConst *c=programs[p].cs+i;if(c->index>=468)continue;
   float zero[4]={0};const void *value=zero;
   if(c->is_internal)value=c->values;else if(c->values[0].u<mesh.row_count)value=rows[c->values[0].u];
   memcpy(expected[c->index],value,16);
  }
  assert(!memcmp(registers,expected,sizeof(expected)));
  assert(gVertexPlanCount<=512&&gVertexPlanBytes<=128*1024);
 }
 assert(gVertexPlanCount>64&&allocCalls>gVertexPlanCount);
 printf("4000 constant uploads across800 immutable programs:metadata collisions,allocation failures,128KB cap,duplicate registers,invalid rows and raw NaN bits passed;plans %u,bytes %u\n",gVertexPlanCount,gVertexPlanBytes);
 free(programs);
}
'''
with tempfile.TemporaryDirectory(prefix='smg-vplans-') as folder:
 d=Path(folder);(d/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-std=gnu11','-fsanitize=address,undefined','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'test.c'),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
if Path(__file__).resolve()!=r/'tools/check_vertex_plans.py':shutil.copy2(__file__,r/'tools/check_vertex_plans.py')

