from pathlib import Path
import subprocess,tempfile,struct,re
r=Path('~/smg-ps3/nebula-ps3');h=r/'host';math=Path('~/smg-ps3/ref/nebula/native/math/include/nebula_math.h')
with tempfile.TemporaryDirectory(prefix='smg-cpu-redesign-') as tmp:
 d=Path(tmp)
 types='''#include <stdint.h>
typedef float f32;typedef double f64;typedef int8_t s8;typedef uint8_t u8;typedef int16_t s16;typedef uint16_t u16;typedef int32_t s32;typedef uint32_t u32;typedef int64_t s64;typedef uint64_t u64;
'''
 wrapper='''
void test_concat(const float(*a)[4],const float(*b)[4],float(*out)[4]){NebulaMtxConcat(a,b,out);}
void test_array(const float(*a)[4],const float(*b)[4],float(*out)[4],unsigned n){NebulaMtxArrayConcat(a,b,out,n);}
void test_scale(const float(*a)[4],float(*out)[4],float x,float y,float z){NebulaMtxApplyScale(a,out,x,y,z);}
'''
 (d/'actual.c').write_text(types+'#define NEBULA_TEST_PPU_VMX 1\n#include "'+str(math)+'"\n'+wrapper)
 (d/'reference.c').write_text(types+'#include "'+str(math.with_suffix('.h.before_cpu_redesign'))+'"\n'+wrapper.replace('test_','ref_'))
 (d/'math.c').write_text(r'''#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
void test_concat(const float(*)[4],const float(*)[4],float(*)[4]);void ref_concat(const float(*)[4],const float(*)[4],float(*)[4]);
void test_array(const float(*)[4],const float(*)[4],float(*)[4],unsigned);void ref_array(const float(*)[4],const float(*)[4],float(*)[4],unsigned);
void test_scale(const float(*)[4],float(*)[4],float,float,float);void ref_scale(const float(*)[4],float(*)[4],float,float,float);
static unsigned rng=17;static float rnd(){rng=rng*1664525u+1013904223u;return (float)(int)(rng>>16)/1024-32;}
int main(){
 float storage[4][128];unsigned cases=0;
 for(unsigned t=0;t<100000;t++) {
  float (*a)[4]=(void*)(storage[0]+(t&3)),(*b)[4]=(void*)(storage[1]+((t>>2)&3));
  float (*out)[4]=(void*)(storage[2]+((t>>4)&3)),(*ref)[4]=(void*)(storage[3]+((t>>6)&3));
  for(int j=0;j<12;j++)((float*)a)[j]=rnd();for(int j=0;j<96;j++)((float*)b)[j]=rnd();
  test_concat(a,b,out);ref_concat(a,b,ref);assert(!memcmp(out,ref,48));cases++;
  float acopy[3][4],bcopy[3][4];memcpy(acopy,a,48);memcpy(bcopy,b,48);
  test_concat(acopy,bcopy,acopy);assert(!memcmp(acopy,ref,48));memcpy(acopy,a,48);
  test_concat(acopy,bcopy,bcopy);assert(!memcmp(bcopy,ref,48));cases+=2;
  float x=rnd(),y=rnd(),z=rnd();test_scale(a,out,x,y,z);ref_scale(a,ref,x,y,z);assert(!memcmp(out,ref,48));
  memcpy(acopy,a,48);test_scale(acopy,acopy,x,y,z);assert(!memcmp(acopy,ref,48));cases+=2;
  unsigned n=t%9;test_array(a,b,out,n);ref_array(a,b,ref,n);assert(!memcmp(out,ref,n*48));cases+=n;
  float inplace[24][4];memcpy(inplace,b,n*48);test_array(a,inplace,inplace,n);assert(!memcmp(inplace,ref,n*48));cases+=n;
 }
 printf("PPU vector algorithms: %u exact finite matrix/scale/array cases; aliases and 4/8/12-byte alignment passed\n",cases);
}''')
 subprocess.run(['clang','-O2','-ffp-contract=off',str(d/'actual.c'),str(d/'reference.c'),str(d/'math.c'),'-lm','-o',str(d/'math')],check=True)
 subprocess.run([str(d/'math')],check=True)
 # Run actual cache + original fallback patcher on compiled shader metadata.
 rsx=(h/'render_rsx.c').read_text();patch=rsx[rsx.index('static void patch_value('):rsx.index('static void bind_fragment(')]
 legacy=rsx[rsx.index('static int load_program_blob('):rsx.index('\nstatic int load_program(',rsx.index('static int load_program_blob('))]
 legacy=legacy.replace('bind_fragment(fp,offset);','rsxLoadFragmentProgramLocation(ctx,(rsxFragmentProgram*)fp,offset,GCM_LOCATION_RSX);')
 legacy=legacy.replace('load_program_blob','legacy_fragment').replace('    if(cached_fragment(fp,size,d))return 1;','')
 header=Path('/usr/local/ps3dev/ppu/include/rsx/rsx_program.h').read_text()
 structs=header[header.index('typedef struct rsx_fp'):header.index('} rsxProgramConst;')+len('} rsxProgramConst;')]
 names=['3cfbd10ca5507e11','c6c870633469b505','056bbfd4e15b15ae','80d064f4ae9e67c1']
 arrays=[]
 for i,name in enumerate(names):
  blob=bytearray((r/f'programs/cg/p{name}.fpo').read_bytes());fields=struct.unpack_from('>6H4I4H',blob)
  nc,co=fields[4],fields[7];struct.pack_into('<6H4I4H',blob,0,*fields)
  for j in range(nc):
   at=co+j*28;v=struct.unpack_from('>IIBBBB4I',blob,at);struct.pack_into('<IIBBBB4I',blob,at,*v)
   if v[1]!=0xffffffff:
    n=struct.unpack_from('>I',blob,v[1])[0];table=struct.unpack_from('>'+str(n+1)+'I',blob,v[1]);struct.pack_into('<'+str(n+1)+'I',blob,v[1],*table)
  arrays.append('static unsigned char shader%d[]={%s};'%(i,','.join(map(str,blob))))
 code=r'''#include "render.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
typedef uint8_t u8;typedef uint16_t u16;typedef uint32_t u32;typedef float f32;
'''+structs+r'''
#define GCM_LOCATION_RSX 0
#define GCM_INVALIDATE_TEXTURE 1
#define FP_RING (2u<<20)
static void *ctx;static uint32_t gFrames=1,label;static volatile uint32_t *gFrameLabel=&label;
static unsigned char *gFpRing[2];static unsigned gFpCursor;
static struct {void *p;unsigned size,offset,live;} allocations[16384];
static unsigned allocCount,boundOffset,failAlloc;static unsigned char *boundCode;
void *rsxMemalign(unsigned align,unsigned n){if(failAlloc)return NULL;void*p;assert(!posix_memalign(&p,align,n));allocations[allocCount]=(typeof(allocations[0])){p,n,(allocCount+1)*65536,1};allocCount++;return p;}
void rsxFree(void*p){for(unsigned i=0;i<allocCount;i++)if(allocations[i].p==p&&allocations[i].live){allocations[i].live=0;free(p);return;}assert(0);}
int rsxAddressToOffset(void*p,unsigned *off){for(unsigned i=0;i<allocCount;i++)if(allocations[i].p==p&&allocations[i].live){*off=allocations[i].offset;return 0;}assert(0);return -1;}
void rsxLoadFragmentProgramLocation(void*c,rsxFragmentProgram*f,unsigned off,unsigned loc){boundOffset=off;boundCode=NULL;for(unsigned i=0;i<allocCount;i++)if(allocations[i].live&&allocations[i].offset==off)boundCode=allocations[i].p;assert(boundCode);}
void rsxInvalidateTextureCache(void*c,unsigned mode){assert(mode==1);}
uint64_t smg_now_ns(void){return 0;}void smg_log(const char *fmt,...){}
'''+patch+'\n#include "fp_cache.h"\n'+legacy+'\n'+'\n'.join(arrays)+r'''
static unsigned char *programs[]={shader0,shader1,shader2,shader3};
static float rows[128][4],lights[33][4];
static void check(unsigned id,RDraw *d) {
 rsxFragmentProgram *fp=(void*)programs[id];unsigned sizes[]={sizeof(shader0),sizeof(shader1),sizeof(shader2),sizeof(shader3)};
 unsigned size=sizes[id];gFpCursor=0;assert(legacy_fragment(fp,size,d));
 unsigned char expected[4096];unsigned n=size-fp->ucode_off;assert(n<sizeof(expected));memcpy(expected,boundCode,n);
 assert(cached_fragment(fp,size,d));assert(!memcmp(expected,boundCode,n));
}
int main(){
 gFpRing[0]=rsxMemalign(64,FP_RING);gFpRing[1]=rsxMemalign(64,FP_RING);
 RTexture texture={0};texture.width=128;texture.height=256;
 RDraw d={0};d.pixel_rows=rows;d.pixel_row_count=128;d.light_rows=lights;d.light_row_count=33;d.map_count=1;d.maps[0].texture=&texture;
 for(unsigned t=0;t<6000;t++) {
  for(int j=0;j<128;j++)for(int k=0;k<4;k++)rows[j][k]=(float)((t%32)*17+j*13+k)/32;
  for(int j=0;j<33;j++)for(int k=0;k<4;k++)lights[j][k]=(float)(j*7+k);
  check(t%4,&d);
 }
 assert(gFpCacheHits>5900 && gFpCacheMisses==32);
 check(0,&d);unsigned before=gFpCacheHits;rows[120][0]=999;check(0,&d);assert(gFpCacheHits==before+1); /* unused rows do not key */
 unsigned nan=0x7fc01234;memcpy(&rows[0][0],&nan,4);check(0,&d);check(0,&d); /* raw NaN payload keys */
 /* Fill cache with in-flight variants. Admission must fail, never free them. */
 unsigned gotFallback=0;
 for(unsigned i=0;i<FP_VARIANTS+32;i++) {
  rows[0][0]=(float)(10000+i);if(!cached_fragment((void*)shader0,sizeof(shader0),&d))gotFallback++;
 }
 assert(gotFallback && gFpCacheEvictions==0 && gFpVariantCount==FP_VARIANTS);
 gFrames=2;label=1;rows[0][0]=90000;assert(cached_fragment((void*)shader0,sizeof(shader0),&d));assert(gFpCacheEvictions==1);
 assert(gFpCodeBytes<=FP_CODE_BUDGET && gFpKeyBytes<=FP_KEY_BUDGET);
 failAlloc=1;rows[0][0]=90001;assert(!cached_fragment((void*)shader0,sizeof(shader0),&d));failAlloc=0;
 printf("Fragment cache:6000 real compiled-water/flare variants byte-match original patcher; %u hits, immutable in-flight code, fence-safe eviction and allocation fallback passed\n",gFpCacheHits);
}
'''
 (d/'cache.c').write_text(code)
 subprocess.run(['cc','-std=gnu11','-O2','-I'+str(h),'-I'+str(r.parent/'ref/nebula/native/include'),str(d/'cache.c'),'-o',str(d/'cache')],check=True)
 subprocess.run([str(d/'cache')],check=True)
