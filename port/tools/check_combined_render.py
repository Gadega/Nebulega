from pathlib import Path
import re,subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3'
s=(r/'host/render_rsx.c').read_text()
def fn(name):
    m=re.search(r'^static (?:void|uint32_t) '+name+r'\([^\n]*\) \{',s,re.M)
    assert m,name
    return s[m.start():s.index('\n}\n',m.start())+3]
gcm=(Path('/usr/local/ps3dev/ppu/include/rsx/gcm_sys.h')).read_text()
a=gcm.index('typedef struct _gcmTexture');texture=gcm[a:gcm.index('} gcmTexture;',a)+len('} gcmTexture;')]
a=s.index('typedef struct TextureBinding');b=s.index('\n}',s.index('static void invalidate_draw_cache',a))+3
cache=s[a:b]
a=s.index('typedef struct GpuTexture');gpu=s[a:s.index('} GpuTexture;',a)+len('} GpuTexture;')]
constants='''GCM_FALSE GCM_TRUE GCM_NEVER GCM_ALWAYS GCM_EQUAL GCM_NOTEQUAL GCM_KEEP GCM_INCR GCM_DECR GCM_ZERO GCM_ONE GCM_SRC_COLOR GCM_ONE_MINUS_SRC_COLOR GCM_SRC_ALPHA GCM_ONE_MINUS_SRC_ALPHA GCM_DST_ALPHA GCM_ONE_MINUS_DST_ALPHA GCM_DST_COLOR GCM_ONE_MINUS_DST_COLOR GCM_FUNC_REVERSE_SUBTRACT GCM_FUNC_ADD GCM_COLOR_MASK_B GCM_COLOR_MASK_G GCM_COLOR_MASK_R GCM_COLOR_MASK_A GCM_TEXTURE_REPEAT GCM_TEXTURE_MIRRORED_REPEAT GCM_TEXTURE_CLAMP_TO_EDGE GCM_TEXTURE_LINEAR GCM_TEXTURE_NEAREST GCM_TEXTURE_LINEAR_MIPMAP_LINEAR GCM_TEXTURE_NEAREST_MIPMAP_NEAREST GCM_TEXTURE_LINEAR_MIPMAP_NEAREST GCM_TEXTURE_NEAREST_MIPMAP_LINEAR GCM_TEXTURE_MAX_ANISO_1 GCM_TEXTURE_ZFUNC_LESS GCM_TEXTURE_CONVOLUTION_QUINCUNX'''.split()
defs='\n'.join(f'#define {name} {1<<i if name.startswith("GCM_COLOR_MASK") else i}' for i,name in enumerate(constants))
code=r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <math.h>
#include "render.h"
typedef uint8_t u8;typedef uint16_t u16;typedef uint32_t u32;
'''+defs+'\n'+texture+'\n'+gpu+r'''
typedef union { float f; uint32_t u; } Value;
typedef struct { uint32_t index; uint8_t is_internal; Value values[4]; } rsxProgramConst;
typedef struct { uint32_t const_off,num_const; } rsxVertexProgram;
typedef void gcmContextData;
static void flush_cpu_batch(void){}
static unsigned bindCalls;
static uint32_t actualBindings[16][6];
static void rsxBindVertexArrayAttrib(void *c,unsigned i,unsigned f,unsigned o,unsigned st,unsigned sz,unsigned t,unsigned l) {
    uint32_t v[6]={f,o,st,sz,t,l};assert(i<16);memcpy(actualBindings[i],v,sizeof(v));bindCalls++;
}
static void* ctx=(void*)1;
'''+cache+r'''
static unsigned calls,blocks;
static unsigned depth,depthFunc,depthWrite,stencil,stencilFunc,stencilOp,blend,equation,src,dst,mask;
static TextureBinding actualTexture[8];
static float registers[468][4];
static void rsxSetDepthTestEnable(void* c,unsigned v){calls++;depth=v;}
static void rsxSetDepthFunc(void* c,unsigned v){calls++;depthFunc=v;}
static void rsxSetDepthWriteEnable(void* c,unsigned v){calls++;depthWrite=v;}
static void rsxSetStencilTestEnable(void* c,unsigned v){calls++;stencil=v;}
static void rsxSetStencilFunc(void* c,unsigned f,unsigned r,unsigned m){calls++;stencilFunc=f;}
static void rsxSetStencilMask(void* c,unsigned v){calls++;}
static void rsxSetStencilOp(void* c,unsigned a,unsigned b,unsigned d){calls++;stencilOp=d;}
static void rsxSetBlendEnable(void* c,unsigned v){calls++;blend=v;}
static void rsxSetBlendEquation(void* c,unsigned a,unsigned b){calls++;assert(a==b);equation=a;}
static void rsxSetBlendFunc(void* c,unsigned a,unsigned b,unsigned x,unsigned y){calls++;assert(a==x&&b==y);src=a;dst=b;}
static void rsxSetColorMask(void* c,unsigned v){calls++;mask=v;}
static void rsxLoadVertexProgramParameterBlock(void* c,unsigned first,unsigned count,const float* values){
    assert(first+count<=468);memcpy(registers[first],values,count*16);blocks++;
}
static void rsxTextureControl(void* c,unsigned u,unsigned enabled,unsigned min,unsigned max,unsigned aniso){actualTexture[u].min_lod=min;actualTexture[u].max_lod=max;actualTexture[u].anisotropy=aniso;}
static void rsxLoadTexture(void* c,unsigned u,const gcmTexture* image){actualTexture[u].image=*image;}
static void rsxTextureWrapMode(void* c,unsigned u,unsigned a,unsigned b,unsigned d,unsigned e,unsigned f,unsigned g){actualTexture[u].wrap_s=a;actualTexture[u].wrap_t=b;}
static void rsxTextureFilter(void* c,unsigned u,unsigned bias,unsigned min,unsigned mag,unsigned conv){actualTexture[u].lod_bias=bias;actualTexture[u].min_filter=min;actualTexture[u].mag_filter=mag;}
'''+fn('gcm_factor')+fn('gcm_wrap')+fn('apply_draw_state')+fn('upload_vertex_constants')+fn('bind_cached_texture')+r'''
int main(void) {
    RDraw d={0};
    for(unsigned i=0;i<10000;++i) {
        d.depth_test=i&1;d.depth_func=(i>>1)&7;d.depth_write=(i>>4)&1;
        d.stencil_test=(i>>5)&3;d.stencil_op=(i>>7)&3;
        d.blend.op=i%3;d.blend.src=i%10;d.blend.dst=(i+3)%10;
        d.blend.color_write=(i>>3)&1;d.blend.alpha_write=(i>>4)&1;
        apply_draw_state(&d);unsigned before=calls;apply_draw_state(&d);assert(before==calls);
        assert(depth==!!d.depth_test && depthWrite==(d.depth_test&&d.depth_write));
        if(d.depth_test)assert(depthFunc==GCM_NEVER+(d.depth_func&7));
        assert(stencil==!!d.stencil_test);
        if(d.stencil_test){unsigned tests[]={GCM_ALWAYS,GCM_ALWAYS,GCM_EQUAL,GCM_NOTEQUAL},ops[]={GCM_KEEP,GCM_INCR,GCM_DECR,GCM_ZERO};assert(stencilFunc==tests[d.stencil_test]&&stencilOp==ops[d.stencil_op]);}
        assert(blend==!!d.blend.op);
        if(d.blend.op)assert(equation==(d.blend.op==2?GCM_FUNC_REVERSE_SUBTRACT:GCM_FUNC_ADD)&&src==(d.blend.op==2?GCM_ONE:gcm_factor(d.blend.src))&&dst==(d.blend.op==2?GCM_ONE:gcm_factor(d.blend.dst)));
        assert(mask==((d.blend.color_write?GCM_COLOR_MASK_B|GCM_COLOR_MASK_G|GCM_COLOR_MASK_R:0)|(d.blend.alpha_write?GCM_COLOR_MASK_A:0)));
        invalidate_draw_cache();before=calls;apply_draw_state(&d);assert(calls>before);
    }
    struct { rsxVertexProgram vp;rsxProgramConst cs[4]; } program={0},other;
    program.vp.const_off=(uint8_t*)program.cs-(uint8_t*)&program;program.vp.num_const=4;
    program.cs[0].index=0;program.cs[0].is_internal=1;program.cs[0].values[0].f=3;
    program.cs[1].index=3;program.cs[1].values[0].u=0;
    program.cs[2].index=4;program.cs[2].values[0].u=1;
    program.cs[3].index=7;program.cs[3].values[0].u=99;
    float rows[2][4]={{1,2,3,4},{5,6,7,8}};RGpuMesh gm={0};gm.rows=rows;gm.row_count=2;
    upload_vertex_constants(&program.vp,&gm);assert(gConstSent==4&&blocks==3);
    assert(registers[0][0]==3&&!memcmp(registers[3],rows[0],16)&&!memcmp(registers[4],rows[1],16)&&registers[7][0]==0);
    upload_vertex_constants(&program.vp,&gm);assert(gConstSent==4&&blocks==3);
    rows[1][2]=99;upload_vertex_constants(&program.vp,&gm);assert(gConstSent==5&&registers[4][2]==99);
    other=program;upload_vertex_constants(&other.vp,&gm);assert(gConstSent==5);
    invalidate_draw_cache();upload_vertex_constants(&other.vp,&gm);assert(gConstSent==9);
    GpuTexture t={0};t.image.width=64;t.image.height=32;t.image.mipmap=7;t.image.offset=128;
    RMap map={0};map.linear=1;map.wrap_s=1;
    bind_cached_texture(0,&map,&t,1);assert(gTextureSent==1&&actualTexture[0].max_lod==0&&actualTexture[0].min_filter==GCM_TEXTURE_LINEAR);
    bind_cached_texture(0,&map,&t,1);assert(gTextureSent==1&&gTextureSkipped==1);
    map.filter_valid=1;map.min_linear=1;map.mip_filter=2;map.max_lod=5;
    bind_cached_texture(0,&map,&t,1);assert(gTextureSent==2&&actualTexture[0].max_lod==1280&&actualTexture[0].min_filter==GCM_TEXTURE_LINEAR_MIPMAP_LINEAR);
    bind_cached_texture(0,&map,&t,0);assert(gTextureSent==2); /* depth state does not change authored sampling */
    map.mip_filter=0;map.max_lod=0;bind_cached_texture(0,&map,&t,1);
    assert(actualTexture[0].max_lod==0&&actualTexture[0].min_filter==GCM_TEXTURE_LINEAR); /* waterfall */
    map.min_linear=0;map.mip_filter=1;map.min_lod=1.5f;map.max_lod=9;map.lod_bias=-.5f;
    bind_cached_texture(0,&map,&t,1);assert(actualTexture[0].min_lod==384&&actualTexture[0].max_lod==1536);
    assert(actualTexture[0].min_filter==GCM_TEXTURE_NEAREST_MIPMAP_NEAREST&&actualTexture[0].mag_filter==GCM_TEXTURE_LINEAR&&actualTexture[0].lod_bias==8064);
    map.mip_filter=2;bind_cached_texture(0,&map,&t,1);assert(actualTexture[0].min_filter==GCM_TEXTURE_NEAREST_MIPMAP_LINEAR);
    map.min_linear=1;map.mip_filter=1;bind_cached_texture(0,&map,&t,1);assert(actualTexture[0].min_filter==GCM_TEXTURE_LINEAR_MIPMAP_NEAREST);
    t.image.offset+=128;bind_cached_texture(0,&map,&t,0);assert(actualTexture[0].image.offset==256);
    unsigned sent=gTextureSent;invalidate_draw_cache();bind_cached_texture(0,&map,&t,0);assert(gTextureSent==sent+1);
    t.image.mipmap=1;bind_cached_texture(0,&map,&t,1);assert(actualTexture[0].min_lod==0&&actualTexture[0].max_lod==0&&actualTexture[0].min_filter==GCM_TEXTURE_LINEAR);
    puts("State cache: 10000 state transitions/repeats and invalidations passed; dirty constants, shader switches, texture changes and authored water/base-only/min-mag/mip-filter/LOD/bias state passed");
}
'''
texture_test=r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "texture_layout.h"
int main(void) {
    const unsigned known[8]={0,1,4,5,2,3,6,7};
    for(unsigned i=0;i<8;++i)assert(tex_morton(i%4,i/4,4,2)==known[i]);
    for(unsigned w=1;w<=256;w*=2)for(unsigned h=1;h<=256;h*=2) {
        size_t n=w*h,bytes=n*4;uint8_t* src=malloc(bytes),*reference=malloc(bytes),*seen=calloc(n,1);uint32_t* packed=malloc(bytes);
        for(size_t i=0;i<bytes;++i)src[i]=(i*31+i/7)&255;
        tex_swizzle_rgba(src,packed,w,h);
        for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x){unsigned at=tex_morton(x,y,w,h);assert(at<n&&!seen[at]);seen[at]=1;assert(!memcmp((uint8_t*)packed+at*4,src+(y*w+x)*4,4));}
        unsigned levels=tex_mip_count(w,h),mw=w,mh=h;size_t expectedBytes=0;
        for(unsigned level=0;level<levels;++level){expectedBytes+=(size_t)mw*mh*4;mw=mw>1?mw/2:1;mh=mh>1?mh/2:1;}
        assert(tex_mip_bytes(w,h,levels)==expectedBytes);
        unsigned nw=w>1?w/2:1,nh=h>1?h/2:1;
        for(unsigned y=0;y<nh;++y)for(unsigned x=0;x<nw;++x)for(unsigned c=0;c<4;++c){
            unsigned sum=0;for(unsigned dy=0;dy<2;++dy)for(unsigned dx=0;dx<2;++dx)sum+=src[(((h>1?2*y+dy:0)*w)+(w>1?2*x+dx:0))*4+c];
            reference[(y*nw+x)*4+c]=(sum+2)/4;
        }
        tex_downsample_rgba(src,w,h);assert(!memcmp(src,reference,(size_t)nw*nh*4));
        free(src);free(reference);free(seen);free(packed);
    }
    puts("Texture layout: known Morton vector, 81 rectangular power-of-two permutations, exact base bytes, mip sizes and in-place mip averages passed");
}
'''
with tempfile.TemporaryDirectory(prefix='smg-combined-check-') as folder:
    d=Path(folder)
    for name,source in [('state',code),('texture',texture_test)]:
        path=d/(name+'.c');path.write_text(source);exe=d/name
        subprocess.run(['clang','-O2','-std=c11','-I'+str(r/'host'),'-I'+str(r.parent/'ref/nebula/native/include'),str(path),'-o',str(exe)],check=True)
        subprocess.run([str(exe)],check=True)
