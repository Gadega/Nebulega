from pathlib import Path
import re, subprocess, tempfile, sys, struct
r=Path.home()/'smg-ps3/nebula-ps3'
def run(*args): subprocess.run(args,cwd=r,check=True)
with tempfile.TemporaryDirectory(prefix='smg-flat-') as folder:
    d=Path(folder)
    shader=(r/'host/shaders/flat.vcg').read_text()
    shader=re.sub(r'\s*:\s*(POSITION|COLOR0|TEXCOORD0)\b','',shader)
    shader=shader.replace('uniform ','').replace('out float4 ','float4& ').replace('void main(', 'void flat_main(')
    (d/'shader.inc').write_text(shader)
    (d/'reference.c').write_text('#include "'+str(r/'host/render_core.c')+'"\n'+r'''
void reference_flat(const ShIn* in, float (*matrices)[4], const float (*projectionRows)[4],
                    const float* viewport, const float* color, int hasColor, RVertex* out) {
    gRows=matrices;
    Pipeline pipeline={0};
    pipeline.desc.vertex=pipeline.desc.pixel=NEBULA_PROGRAM_SITE | (uint64_t)NEBULA_SHADER_FLAT_COLOR << 1;
    Proj p={0}; memcpy(p.m,projectionRows,sizeof(p.m));
    p.vx=viewport[0]; p.vy=viewport[1]; p.vw=viewport[2]; p.vh=viewport[3];
    shade_vertex(in,0,&pipeline,(const float(*)[4])color,(const float(*)[4])color,hasColor,0,1,&p,out);
}
''')
    (d/'test.cpp').write_text(r'''
#include <cstdio>
#include <cmath>
#include "render.h"
#include "shader_rt.h"
using namespace sh;
#include "shader.inc"
extern "C" void reference_flat(const ShIn*,float(*)[4],const float(*)[4],const float*,const float*,int,RVertex*);
extern "C" int sh_vertex(uint64_t,const ShIn*,const float(*)[4],RVarying*) { return 0; }
static unsigned seed=1;
static float rnd() { seed=1664525u*seed+1013904223u; return float(seed>>8)*(2.f/16777215.f)-1.f; }
int main() {
    unsigned bad=0;
    for(unsigned fixture=0;fixture<20000;++fixture) {
        ShIn in={}; float m[6][4],p[4][4]={},color[4],view[4];
        for(auto& row:m) for(float& v:row) v=rnd()*0.5f;
        for(int k=0;k<3;++k) { in.pos[k]=rnd(); m[k][k]+=1; }
        m[2][3]+=4;
        for(float& v:in.color0) v=rnd()*0.5f+0.5f;
        for(float& v:in.uv[0]) v=rnd();
        for(float& v:color) v=rnd()*0.5f+0.5f;
        p[0][0]=1.2f; p[1][1]=1.7f; p[2][2]=0.15f; p[2][3]=0.1f;
        if(fixture&2) p[3][2]=1; else p[3][3]=1;
        float w=fixture&4?1920:1280,h=fixture&4?1080:720;
        view[0]=(rnd()+1)*w*.1f;view[1]=(rnd()+1)*h*.1f;
        view[2]=w*(.5f+.25f*(rnd()+1));view[3]=h*(.5f+.25f*(rnd()+1));
        RVertex expected={}; reference_flat(&in,m,p,view,color,fixture&1,&expected);
        for(unsigned k=0;k<4;++k) rc[k]=float4(p[k][0],p[k][1],p[k][2],p[k][3]);
        rc[4]=float4(view[2]/w,view[3]/h,(2*view[0]+view[2])/w-1,1-(2*view[1]+view[3])/h);
        rc[6]=float4(color[0],color[1],color[2],color[3]);rc[7]=float4(fixture&1?1.f:0.f);
        for(unsigned k=0;k<3;++k) rc[18+k]=float4(m[k][0],m[k][1],m[k][2],m[k][3]);
        float4 pos,c,uv;
        flat_main(float3(in.pos[0],in.pos[1],in.pos[2]),float4(in.color0[0],in.color0[1],in.color0[2],in.color0[3]),float2(in.uv[0][0],in.uv[0][1]),pos,c,uv);
        // Compare final NDC and viewport mapping after the same depth clamp.
        float actual[10]={pos.x/pos.w,pos.y/pos.w,clamp(pos.z/pos.w,-1.f,1.f),pos.w,c.x,c.y,c.z,c.w,uv.x,uv.y};
        float ref[10]={expected.x/w*2-1,1-expected.y/h*2,expected.z*2-1,1/expected.w,
            expected.v.color[0],expected.v.color[1],expected.v.color[2],expected.v.color[3],expected.v.uv[0][0],expected.v.uv[0][1]};
        for(unsigned k=0;k<10;++k)
            if(std::fabs(actual[k]-ref[k])>2e-5f*(1+std::fabs(ref[k]))) {
                if(bad++<5) std::printf("fixture %u field %u: %.8g vs %.8g\n",fixture,k,actual[k],ref[k]);
            }
    }
    std::printf("Flat shader: 20000 fixtures vs actual CPU fallback; %u mismatches\n",bad);
    return bad?1:0;
}
''')
    inc=['-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),'-I'+str(d)]
    run('clang','-O2','-ffunction-sections','-fdata-sections',*inc,'-c',str(d/'reference.c'),'-o',str(d/'reference.o'))
    run('clang++','-O2','-std=c++17','-Wl,--gc-sections',*inc,str(d/'test.cpp'),str(d/'reference.o'),'-lm','-o',str(d/'check'))
    run(str(d/'check'))
sys.path.insert(0,str(r/'tools'))
from pack_vprograms import strip
blob=strip((r/'host/shaders/flat.vpo').read_bytes())
header=struct.unpack_from('>HHHHHHIIIIIHH',blob)
rows=[]
for i in range(header[4]):
    off=header[7]+i*28
    _,reg,typ,internal,count,_=struct.unpack_from('>IIBBBB',blob,off)
    if not internal: rows.append(struct.unpack_from('>I',blob,off+12)[0])
assert set(rows)=={0,1,2,3,4,6,7,18,19,20},rows
print('Packed shader metadata: expected projection, viewport, color-selector and matrix rows verified')
