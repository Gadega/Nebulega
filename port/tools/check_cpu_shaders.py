from pathlib import Path
import re, subprocess, tempfile

r=Path.home()/'smg-ps3/nebula-ps3'
def run(*args):
    subprocess.run(args,cwd=r,check=True)
with tempfile.TemporaryDirectory(prefix='smg-shaders-') as d:
    d=Path(d)
    old=subprocess.check_output(['git','show','HEAD:host/shader_rt.h'],cwd=r,text=True)
    (d/'reference_rt.h').write_text(old.replace('namespace sh {','namespace reference_sh {').replace('sh::','reference_sh::').replace('shader_vertex_program','reference_vertex_program').replace('shader_pixel_program','reference_pixel_program'))
    src=(r/'programs/programs_vs.cpp').read_text()
    ids=re.findall(r'\{(0x[0-9a-f]+ull),',src)
    ref=src.replace('"shader_rt.h"','"reference_rt.h"').replace('namespace sh {','namespace reference_sh {').replace('using namespace sh;','using namespace reference_sh;').replace('sh::','reference_sh::').replace('shader_vertex_program','reference_vertex_program')
    (d/'reference.cpp').write_text(ref)
    code=r'''
#include <cstdio>
#include <cmath>
#include <cstring>
#include "reference_rt.h"
#include "shader_rt.h"
#include "shader_bridge.cpp"
namespace reference_sh { Rows gRows; }
extern "C" sh::VertexProgram actual_vertex_program(uint64_t);
static unsigned lookups;
extern "C" sh::VertexProgram shader_vertex_program(uint64_t id) {
    ++lookups;
    return actual_vertex_program(id);
}
static uint32_t rng=42;
static float randomf() { rng=rng*1664525u+1013904223u; return float(rng>>8)*(2.0f/16777215.0f)-1.0f; }
int main() {
    const uint64_t ids[]={IDS};
    float rows[512][4], material[32][4];
    unsigned checked=0, failures=0;
    double maxError=0;
    for(unsigned fixture=0;fixture<16;++fixture) {
        for(auto& row:rows) for(float& v:row) v=randomf();
        for(auto& row:material) for(float& v:row) v=randomf();
        rows[400][0]=float(fixture%9);
        ShRows bound={}; bound.rows=rows; bound.world_base=192; bound.light_base=400;
        for(int k=0;k<4;++k) bound.projection[k][k]=1;
        sh_bind(&bound);
        reference_sh::gRows.rows=reinterpret_cast<const reference_sh::float4*>(rows);
        reference_sh::gRows.matrix_base=0; reference_sh::gRows.world_base=192; reference_sh::gRows.light_base=400;
        for(int k=0;k<4;++k) reference_sh::gRows.projection[k]=reference_sh::float4(bound.projection[k][0],bound.projection[k][1],bound.projection[k][2],bound.projection[k][3]);
        for(uint64_t id:ids) {
            ShIn input={};
            for(float& v:input.pos) v=randomf()*20;
            for(float& v:input.nrm) v=randomf();
            input.draw_matrix=fixture%32;
            for(float& v:input.color0) v=randomf()*0.5f+0.5f;
            for(float& v:input.color1) v=randomf()*0.5f+0.5f;
            for(auto& uv:input.uv) for(float& v:uv) v=randomf();
            reference_sh::In in;
            in.pos=reference_sh::float3(input.pos[0],input.pos[1],input.pos[2]);
            in.nrm=reference_sh::float3(input.nrm[0],input.nrm[1],input.nrm[2]);
            in.draw_matrix=input.draw_matrix;
            in.color0=reference_sh::float4(input.color0[0],input.color0[1],input.color0[2],input.color0[3]);
            in.color1=reference_sh::float4(input.color1[0],input.color1[1],input.color1[2],input.color1[3]);
            for(int k=0;k<8;++k) in.uv[k]=reference_sh::float2(input.uv[k][0],input.uv[k][1]);
            reference_sh::Out expected={}; RVarying actual={};
            auto vp=reference_vertex_program(id);
            vp(in,reinterpret_cast<const reference_sh::float4*>(material),expected);
            unsigned before=lookups;
            if(!sh_has_vertex(id) || !sh_vertex(id,&input,material,&actual) || !sh_vertex(id,&input,material,&actual) || lookups!=before+1) return 2;
            // lit_light is a legacy scalar left uninitialized by shaders which
            // do not output it. Compare all initialized vector outputs.
            const float *a=reinterpret_cast<const float*>(&actual), *b=reinterpret_cast<const float*>(&expected);
            for(unsigned k=0;k<offsetof(RVarying,lit_light)/sizeof(float);++k) {
                if(a[k]==b[k] || (std::isnan(a[k]) && std::isnan(b[k]))) continue;
                double error=std::fabs(double(a[k])-b[k]);
                double limit=2e-5*(1+std::fabs(double(b[k])));
                if(error>maxError) maxError=error;
                if(!std::isfinite(error) || error>limit) {
                    if(failures++<8) std::printf("mismatch %llx fixture %u field %u: %.9g / %.9g\n",(unsigned long long)id,fixture,k,a[k],b[k]);
                }
            }
            ++checked;
        }
    }
    unsigned before=lookups;
    ShIn input={}; RVarying out={};
    if(sh_has_vertex(0) || sh_has_vertex(0) || sh_vertex(0,&input,material,&out) || lookups!=before+1) return 3;
    std::printf("Compared %u shader fixtures; %u mismatches; max absolute error %.9g; dispatch cache and missing-ID checks passed\n",checked,failures,maxError);
    return failures?1:0;
}
'''.replace('IDS',','.join(ids))
    (d/'check.cpp').write_text('#include <cstddef>\n'+code)
    common=['clang++','-O2','-std=c++17','-DSH_NO_PIXEL','-I'+str(d),'-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include')]
    run(*common,'-c',str(d/'reference.cpp'),'-o',str(d/'reference.o'))
    run(*common,'-Dshader_vertex_program=actual_vertex_program','-c',str(r/'programs/programs_vs.cpp'),'-o',str(d/'candidate.o'))
    run(*common,str(d/'check.cpp'),str(d/'reference.o'),str(d/'candidate.o'),'-o',str(d/'check'))
    run(str(d/'check'))
