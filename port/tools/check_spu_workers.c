#include <stdio.h>
#include <string.h>
#include <math.h>
#include "spu_jobs.h"
int main(void) {
 _Static_assert(sizeof(WorkerJob)==128,"DMA packet");
 float rows[256*24],in[22],out[22];
 for(int i=0;i<256*24;i++)rows[i]=(float)((i*17)%113-56)/32;
 for(unsigned k=0;k<100000;k++) {
  unsigned matrices=1+k%256,dm=k%3==0?0xffffffffu:k%300;
  for(int j=0;j<22;j++)in[j]=(float)((k*13+j*31)%997-498)/128;
  memcpy(in+3,&dm,4);worker_place(in,out,rows,matrices);
  unsigned m=dm>=matrices?0:dm;
  for(int r=0;r<3;r++) {
   const float *a=rows+m*24+r*4,*b=a+12;
   float pos=a[0]*in[0]+a[1]*in[1]+a[2]*in[2]+a[3];
   float nrm=b[0]*in[4]+b[1]*in[5]+b[2]*in[6];
   if(out[r]!=pos||out[r+4]!=nrm)return 1;
  }
  if(out[3]!=0||out[7]!=0||memcmp(out+8,in+8,56))return 2;
 }
 puts("100000 shared-kernel vertex cases passed; packet 128 bytes");return 0;
}