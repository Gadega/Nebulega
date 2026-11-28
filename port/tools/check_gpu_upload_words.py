from pathlib import Path
import tempfile,subprocess,re,shutil
r=Path('~/smg-ps3/nebula-ps3');sdk=Path('/usr/local/ps3dev')
with tempfile.TemporaryDirectory(prefix='smg-upload-words-') as tmp:
 d=Path(tmp)
 wrapper='#include <stdint.h>\n#include <string.h>\n#include "gpu_input.h"\nvoid smg_gpu_upload_test(const GpuInputPlan*p,const float*src,float*dst){gpu_input_pack(p,src,dst);}\n'
 (d/'ppu.c').write_text(wrapper)
 subprocess.run([str(sdk/'ppu/bin/ppu-gcc'),'-O2','-std=gnu11','-I'+str(r/'host'),'-S',str(d/'ppu.c'),'-o',str(d/'ppu.s')],check=True)
 assembly=(d/'ppu.s').read_text()
 old=r/'host/gpu_input.h.before_word_upload_fix'
 if old.exists():
  (d/'old.c').write_text(wrapper.replace('"gpu_input.h"','"'+str(old)+'"'))
  subprocess.run([str(sdk/'ppu/bin/ppu-gcc'),'-O2','-std=gnu11','-S',str(d/'old.c'),'-o',str(d/'old.s')],check=True)
  assert re.search(r'\bbl\s+\.?memcpy\b',(d/'old.s').read_text())
  print('Previous PPU upload emitted a variable-size memcpy call at compact attribute offsets',flush=True)
 assert not re.search(r'\bbl\s+\.?memcpy\b',assembly),assembly
 assert re.search(r'\bstw[xu]?\b',assembly),assembly
 for line in assembly.splitlines():
  if re.search(r'\b(?:std|stdu|stdx|stdux|stvx|stvxl|stxvd2x)\b',line):
   assert re.search(r'\(1\)\s*$',line),f'non-stack wide store: {line}'
 shutil.copy2(d/'ppu.s',r/'build-ps3/gpu-upload-word-stores.s')
 print('Actual PPU GCC -O2 upload:word stores present,no memcpy calls,no non-stack wide/vector stores',flush=True)
 code=wrapper+r'''
#include <assert.h>
#include <stdio.h>
int main(void){
 static float input[64],out[2048],expected[2048];unsigned checks=0;
 const unsigned attrib[8]={0,1,2,3,4,8,9,10},source[8]={0,3,4,8,12,16,18,20},sizes[8]={3,1,3,4,4,2,2,2};
 for(unsigned m=0;m<256;m++)for(unsigned misalign=0;misalign<4;misalign++){
  uint32_t mask=0;for(unsigned k=0;k<8;k++)if(m&(1u<<k))mask|=1u<<attrib[k];
  GpuInputPlan plan;gpu_input_plan(mask,0,&plan);
  memset(out,0xa5,sizeof(out));memcpy(expected,out,sizeof(out));
  for(unsigned i=0;i<37;i++){
   for(unsigned k=0;k<22;k++){uint32_t bits=(i*22+k)*2654435761u;memcpy(input+misalign+k,&bits,4);}
   float *actual=out+misalign+i*plan.floats,*ref=expected+misalign+i*plan.floats;
   unsigned at=0;
   for(unsigned k=0;k<8;k++)if(mask&(1u<<attrib[k])){memcpy(ref+at,input+misalign+source[k],sizes[k]*4);at+=sizes[k];}
   smg_gpu_upload_test(&plan,input+misalign,actual);checks++;
  }
  assert(!memcmp(out,expected,sizeof(out)));
 }
 printf("%u packed vertices:256 masks,0/4/8/12-byte alignments,37 successive vertex strides,NaN bit patterns and buffer guards passed\n",checks);
}
'''
 (d/'test.c').write_text(code)
 subprocess.run(['clang','-O2','-std=c11','-fsanitize=address,undefined','-I'+str(r/'host'),str(d/'test.c'),'-o',str(d/'test')],check=True)
 subprocess.run([str(d/'test')],check=True)
if Path(__file__).resolve()!=r/'tools/check_gpu_upload_words.py':shutil.copy2(__file__,r/'tools/check_gpu_upload_words.py')
