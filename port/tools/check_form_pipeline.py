from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula';src=n/'native/petari/src/Game/Render/FrameList.cpp'
def function(p):
 s=p.read_text();a=s.index('    u32 formPipeline(');b=s.index('\n    bool pixelLit()',a);return s[a:b]
actual=function(src);original=function(src.with_suffix('.cpp.before_form_warm'))
fixture=r"""
struct SitePipeline{u64 mKey=0;u32 mState=0,mPipeline=0;};
struct Record{NebulaPipelineDesc desc;std::vector<NebulaLayoutInput> inputs;};
static std::map<std::pair<u64,u32>,SitePipeline> entries;static std::vector<Record> registered;
static SitePipeline&siteEntry(u64 key,u32 state){return entries[{key,state}];}
static NebulaLayoutInput *layoutRoom(u32,u32 n){static NebulaLayoutInput room[64];assert(n<=64);return room;}
static u32 registerPipeline(void*,const NebulaPipelineDesc*d,const NebulaLayoutInput*in){Record r;r.desc=*d;r.inputs.assign(in,in+d->input_count);registered.push_back(r);return registered.size();}
struct TestHost{void *user;u32(*pipeline_register)(void*,const NebulaPipelineDesc*,const NebulaLayoutInput*);};
static TestHost *host(){static TestHost h={nullptr,registerPipeline};return &h;}
enum{cLayoutRoomBuild};
"""
code=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <vector>
#include <map>
#include "nebula_game_api.h"
#include "nebula_model.h"
typedef uint64_t u64;typedef uint32_t u32;typedef uint16_t u16;typedef uint8_t u8;
"""+'namespace actual {\n'+fixture+actual+'\n}\nnamespace original {\n'+fixture+original+'\n}\n'+r"""
static unsigned seed=88;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
int main(){
 static NebulaLayoutInput templates[128][24];static u8 forms[128][24];
 for(unsigned k=0;k<128;k++)for(unsigned i=0;i<24;i++){
  templates[k][i].semantic=i;templates[k][i].stream=rnd()%4;templates[k][i].format=rnd()%3;
  templates[k][i].offset=rnd()%128;templates[k][i].stride=rnd()%256;forms[k][i]=rnd()%24;
 }
 for(unsigned op=0;op<100000;op++){
  unsigned k=(op/5)%128,n=k%25,fn=(k*7)%25,state=k%9,stride=k*4;
  u64 vertex=0xf123400000000000ull+k,pixel=0x8765000000000000ull+k*7;
  NebulaLayoutInput inputs[24];u8 semantic[24];memcpy(inputs,templates[k],sizeof(inputs));memcpy(semantic,forms[k],sizeof(semantic));
  if(op%11==0)inputs[0].offset^=op;
  if(op%13==0)inputs[1].format^=1; // full content mutation despite unchanged old key
  if(op%17==0&&fn)semantic[0]^=3;
  u32 a=actual::formPipeline(vertex,pixel,semantic,fn,state,inputs,n,stride);
  u32 b=original::formPipeline(vertex,pixel,semantic,fn,state,inputs,n,stride);assert(a==b);
  // Repeat exact current content while using the same scratch storage.
  assert(actual::formPipeline(vertex,pixel,semantic,fn,state,inputs,n,stride)==b);
 }
 assert(actual::registered.size()==original::registered.size());
 for(unsigned k=0;k<actual::registered.size();k++){
  const auto&a=actual::registered[k];const auto&b=original::registered[k];
  assert(!memcmp(&a.desc,&b.desc,sizeof(a.desc))&&a.inputs.size()==b.inputs.size());
  if(!a.inputs.empty())assert(!memcmp(a.inputs.data(),b.inputs.data(),a.inputs.size()*sizeof(NebulaLayoutInput)));
 }
 printf("Form pipelines:200000 old/new IDs and%zu registered descriptors/layouts match; scratch mutation, hash aliases, zero/oversized layouts and warm collisions passed\n",actual::registered.size());
}
"""
with tempfile.TemporaryDirectory(prefix='smg-form-cache-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run(['clang++','-O2','-std=c++17','-DNEBULA_PS3=1','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(n/'native/include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
