from pathlib import Path
import subprocess,tempfile
r=Path.home()/'smg-ps3/nebula-ps3';n=r.parent/'ref/nebula'
h=(n/'native/petari/include/Game/Render/Model.hpp').read_text();a=h.index('class ItemBuffer {');b=h.index('// The buffers joint',a)
decl=h[a:b].replace('private:','public:')
s=(n/'native/petari/src/Game/Render/Model.cpp').read_text();a=s.index('ItemBuffer::ItemBuffer()');b=s.index('\nvoid ItemBuffer::sort()',a);actual=s[a:b].replace('new MergeSlot[room]','(failMergeAlloc ? nullptr : new MergeSlot[room])')
o=(n/'native/petari/src/Game/Render/Model.cpp.before_merge_index').read_text();a=o.index('ItemBuffer::ItemBuffer()');b=o.index('\nvoid ItemBuffer::sort()',a);reference=o[a:b]
# Z-sort uses external camera state; group test covers material and non-sort insertion.
for name in ['actual','reference']:
 text=locals()[name];a=text.index('int ItemBuffer::entryZSort(');b=text.index('int ItemBuffer::entryNonSort(',a);locals()[name]=text[:a]+text[b:]
code=r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <vector>
static bool failMergeAlloc;
typedef uint32_t u32;typedef uint64_t u64;typedef float Mtx[3][4];typedef float(*MtxPtr)[4];
#define NEBULA_NONE32 0xffffffffu
struct NebulaTexture{u64 image_id;};
struct ResTIMG{NebulaTexture rec;const void*image()const{return &rec;}};
static const NebulaTexture*nebula_texture_record(const void*p){return (const NebulaTexture*)p;}
struct ModelData{ResTIMG img;const ResTIMG*getTexture(u32){return &img;}};
struct Material{ModelData data;u32 getTextureIndex(unsigned){return 0;}ModelData*getModelData(){return &data;}};
struct MeshEntry{MeshEntry*mNext=nullptr;unsigned id;void drawClear(){mNext=nullptr;}};
struct MaterialEntry{
 enum:u32{cAlone=1u<<31};u32 mMaterialID=0;Material mat;MeshEntry mesh,*first=&mesh;
 bool isAlone()const{return (mMaterialID&cAlone)!=0;}Material*getMaterial(){return &mat;}
 MeshEntry*getFirstMeshEntry(){return first;}void drawClear(){}
 bool isSame(const MaterialEntry*o)const{return mMaterialID==o->mMaterialID&&(mMaterialID>>31)==0;}
 void addMeshEntry(MeshEntry*m){m->mNext=first;first=m;}
};
"""+'namespace actual {\n'+decl+actual+'\n}\nnamespace reference {\n'+decl+reference+'\n}\n'+r"""
static unsigned seed=819;static unsigned rnd(){seed=seed*1664525u+1013904223u;return seed;}
int main(){
 actual::ItemBuffer a;reference::ItemBuffer b;unsigned merges=0;
 for(unsigned frame=0;frame<100;frame++){
  a.frameInit();b.frameInit();std::vector<MaterialEntry>x(2000),y(2000);
  for(unsigned i=0;i<2000;i++){
   failMergeAlloc=(frame%5==0);unsigned id=rnd()%600,image=rnd()%17;if(i%31==0)id|=MaterialEntry::cAlone;
   x[i].mMaterialID=y[i].mMaterialID=id;x[i].mat.data.img.rec.image_id=y[i].mat.data.img.rec.image_id=image;
   x[i].mesh.id=y[i].mesh.id=i;
   if(i%47==0){assert(a.entryNonSort(&x[i])==b.entryNonSort(&y[i]));}
   else{int ra=a.entryMatSort(&x[i]),rb=b.entryMatSort(&y[i]);assert(ra==rb);merges+=!ra;}
   assert(a.mEntryCount==b.mEntryCount);
   // First-match and mesh order exactly match the original forward scan.
   for(unsigned k=0;k<a.mEntryCount;k++){
    assert(a.mEntries[k].mKey==b.mEntries[k].mKey);
    MeshEntry*pa=a.mEntries[k].mEntry->first,*pb=b.mEntries[k].mEntry->first;
    while(pa&&pb){assert(pa->id==pb->id);pa=pa->mNext;pb=pb->mNext;}assert(!pa&&!pb);
   }
   if(i%137==0){a.invalidateMerge();} // same invalidation performed before sorting
  }
 }
 printf("Material grouping:200000 exact insert/merge operations, first-match/mesh ordering, growth/allocation fallback, alone/non-sort entries and reset; %u merges passed\n",merges);
}
"""
with tempfile.TemporaryDirectory(prefix='smg-merge-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run(['clang++','-O2','-std=c++17','-DNEBULA_PS3=1',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
