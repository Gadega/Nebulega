from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3'
backend=(r/'host/render_rsx.c').read_text()
struct=backend[backend.index('typedef struct GpuMeshCopy {'):backend.index('} GpuMeshCopy;')+len('} GpuMeshCopy;')]
helper=backend[backend.index('#define INPUT_CACHE_BYTES'):backend.index('static GpuMeshCopy* mesh_copy_find')]
test='''#include "'''+str(r/'host/render_core.c')+'''"
#include <assert.h>
#include <stdio.h>
'''+struct+'''
static GpuMeshCopy* gMeshCopies;
static uint32_t gMeshCopyCap,gFrames;
'''+helper+r'''
static unsigned rng=1;
static float randomf(void) { rng=rng*1664525u+1013904223u;return (float)(rng>>8)*(2.0f/16777215.0f)-1; }
static unsigned fetchCalls;
static void countFetch(const void* ctx,uint32_t i,float* out) { fetchCalls++;for(unsigned k=0;k<GPU_VERTEX_FLOATS;++k)out[k]=(float)(i+k); }
int main(void) {
    uint8_t file[12288]={0};
    NebulaModelMesh mesh={0};mesh.positions_at=64;mesh.attributes_at=2048;mesh.matrices_at=6144;mesh.further_at=8192;mesh.further_stride=20;
    NebulaLayoutInput layout[]={
        {NEBULA_INPUT_NORMAL,1,0,0,24},{NEBULA_INPUT_COLOR0,1,2,12,24},
        {NEBULA_INPUT_COORD0,1,1,16,24},{NEBULA_INPUT_COLOR1,3,2,16,20},
        {NEBULA_INPUT_COORD0+1,3,1,0,20},{NEBULA_INPUT_COORD0+2,3,1,8,20}
    };
    Pipeline pipeline={0};pipeline.desc.input_count=6;pipeline.inputs=layout;
    GpuFetch f={0};f.file=file;f.mesh=&mesh;f.pl=&pipeline;f.own_matrix=1;f.usable=1;f.preskin=1;
    float raw[128][GPU_VERTEX_FLOATS],rows[384][4];gRows=rows;
    for(unsigned i=0;i<128;++i) {
        float pos[3],attr[6],extra[5];uint32_t matrix=i%40;
        if(i%17==0)matrix=0xffffffffu;
        for(unsigned k=0;k<3;++k)pos[k]=randomf();
        for(unsigned k=0;k<6;++k)attr[k]=randomf();
        for(unsigned k=0;k<5;++k)extra[k]=randomf();
        memcpy(file+64+i*12,pos,12);memcpy(file+2048+i*24,attr,24);
        memcpy(file+6144+i*4,&matrix,4);memcpy(file+8192+i*20,extra,20);
        gpu_fetch(&f,i,raw[i]);
        uint32_t decoded;memcpy(&decoded,raw[i]+3,4);assert(decoded==matrix);
    }
    for(unsigned pose=0;pose<256;++pose) {
        for(unsigned j=0;j<384;++j)for(unsigned k=0;k<4;++k)rows[j][k]=randomf();
        f.usable=1+pose%32;f.matrix_base=(pose&1)?192:0;
        for(unsigned i=0;i<128;++i) {
            const uint8_t* streams[]={file+64+i*12,file+2048+i*24,file+6144+i*4,file+8192+i*20};
            ShIn in;gather_inputs(streams,&pipeline,&in);
            uint32_t dm=rd_u32(streams[2]);if(dm>=f.usable)dm=0;
            float expected[GPU_VERTEX_FLOATS]={0},actual[GPU_VERTEX_FLOATS];const float(*m)[4]=rows+f.matrix_base+dm*6;
            for(unsigned j=0;j<3;++j) {
                expected[j]=m[j][0]*in.pos[0]+m[j][1]*in.pos[1]+m[j][2]*in.pos[2]+m[j][3];
                expected[j+4]=m[j+3][0]*in.nrm[0]+m[j+3][1]*in.nrm[1]+m[j+3][2]*in.nrm[2];
            }
            memcpy(expected+8,in.color0,16);memcpy(expected+12,in.color1,16);memcpy(expected+16,in.uv,24);
            gpu_place(&f,raw[i],actual);
            assert(memcmp(expected,actual,sizeof(expected))==0);
            gpu_place_batch(&f,raw[i],1,actual);
            assert(memcmp(expected,actual,sizeof(expected))==0);
        }
    }
    float batch[128][GPU_VERTEX_FLOATS], single[GPU_VERTEX_FLOATS];
    gpu_place_batch(&f,raw[0],128,batch[0]);
    for(unsigned i=0;i<128;++i) { gpu_place(&f,raw[i],single);assert(memcmp(single,batch[i],sizeof(single))==0); }
    puts("32768 cached vertex/pose cases matched fresh decoding, including changed matrix counts and invalid-index clamp");
    GpuMeshCopy entries[4]={0};gMeshCopies=entries;gMeshCopyCap=4;
    for(unsigned i=0;i<4;++i)entries[i].key=i+1;
    RGpuMesh gm={0};gm.vertex_count=10000;gm.fetch=countFetch;
    gFrames=1;assert(mesh_inputs(entries,&gm));assert(fetchCalls==10000);
    gFrames=2;assert(mesh_inputs(entries+1,&gm));assert(fetchCalls==20000);
    gFrames=3;assert(mesh_inputs(entries,&gm));assert(fetchCalls==20000);
    gFrames=4;assert(mesh_inputs(entries+2,&gm));assert(entries[0].inputs && !entries[1].inputs);
    assert(gInputEvictions==1 && gInputBytes<=INPUT_CACHE_BYTES);
    gm.vertex_count=INPUT_CACHE_BYTES/(GPU_VERTEX_FLOATS*sizeof(float))+1;assert(!mesh_inputs(entries+3,&gm));
    for(unsigned i=0;i<4;++i)drop_inputs(entries+i);
    assert(gInputBytes==0);
    puts("Cache hit reuse, 2 MB cap, LRU eviction, oversized fallback and cleanup checks passed");
}
'''
with tempfile.TemporaryDirectory(prefix='smg-input-cache-') as folder:
    d=Path(folder);(d/'check.c').write_text(test)
    subprocess.run(['clang','-O2','-ffunction-sections','-fdata-sections','-Wl,--gc-sections','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'check.c'),'-lm','-o',str(d/'check')],check=True)
    subprocess.run([str(d/'check')],check=True)
