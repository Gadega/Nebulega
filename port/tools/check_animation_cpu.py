from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula'
s=(n/'native/petari/src/Game/Render/Model.cpp').read_text()
a=s.index('void ItemBuffer::sort()');b=s.index('\nvoid ItemBuffer::draw()',a)
actual=s[a:b]
old=(n/'native/petari/src/Game/Render/Model.cpp.before_sort_fast').read_text();a=old.index('void ItemBuffer::sort()');b=old.index('\nvoid ItemBuffer::draw()',a)
reference=old[a:b].replace('ItemBuffer::sort','ItemBuffer::reference')
code=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <algorithm>
#include <vector>
#include <limits>
#include <chrono>
typedef uint32_t u32;typedef uint64_t u64;typedef float f32;
#include "nebula_clip_span.h"
struct ItemBuffer {
 struct Entry {u64 mKey;uintptr_t mEntry;};
 Entry *mEntries,*mScratch;u32 mEntryCount;void sort();void reference();void invalidateMerge(){}
};
"""+actual+reference+r"""
static unsigned seed=1729;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
static unsigned old_span(const float*keys,unsigned n,unsigned stride,float frame){
 unsigned i=0;while(n>1){unsigned half=n>>1;if(frame>=keys[(i+half)*stride]){i+=half;n-=half;}else n=half;}return i;
}
int main(){
 std::vector<float> keys(4*512);unsigned checks=0;
 for(unsigned sample=0;sample<10000;sample++) {
  unsigned n=2+rnd()%510,stride=3+(sample&1);float time=-(float)(rnd()%15);
  for(unsigned k=0;k<n;k++){time+=(rnd()%4)*.25f;keys[k*stride]=time;}
  // Loops, reverse playback, jumps, exact keys, duplicates and same-address reload.
  for(unsigned step=0;step<128;step++){
   float frame=step%4==0?keys[(rnd()%n)*stride]:step%4==1?(float)step*.1f:step%4==2?time-(float)step*.1f:(float)(int)(rnd()%500)/7;
   assert(nebula_clip_span(keys.data(),n,stride,frame)==old_span(keys.data(),n,stride,frame));checks++;
  }
  float nan=std::numeric_limits<float>::quiet_NaN();assert(nebula_clip_span(keys.data(),n,stride,nan)==old_span(keys.data(),n,stride,nan));
 }
 for(unsigned test=0;test<5000;test++) {
  unsigned n=test<20?test:rnd()%2048;
  std::vector<ItemBuffer::Entry>a(n),b(n),sa(n),sb(n);
  for(unsigned i=0;i<n;i++){
   u64 key=test%5==0?0:test%5==1?i:test%5==2?n-i:rnd()%31;
   a[i]=b[i]={key<<32,i+1};
  }
  ItemBuffer x={a.data(),sa.data(),n},y={b.data(),sb.data(),n};x.sort();y.reference();
  for(unsigned i=0;i<n;i++)assert(x.mEntries[i].mKey==y.mEntries[i].mKey&&x.mEntries[i].mEntry==y.mEntries[i].mEntry);
  for(unsigned i=0;i<n;i++){x.mEntries[i].mKey&=0xffffffff00000000ull;y.mEntries[i].mKey&=0xffffffff00000000ull;}
  x.sort();y.reference(); // repeated draw semantics retained, including equal-key reversal
  for(unsigned i=0;i<n;i++)assert(x.mEntries[i].mKey==y.mEntries[i].mKey&&x.mEntries[i].mEntry==y.mEntries[i].mEntry);
 }
 printf("Animation: %u exact temporal-span comparisons;10000 exact draw-sort/repeated-draw queues passed\n",checks);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-animation-cpu-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run(['clang++','-O2','-std=c++17','-DNEBULA_PS3=1','-I'+str(n/'native/include'),str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
