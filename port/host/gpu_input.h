/* Immutable per-pipeline static GPU streams; dynamic SPU streams retain 22 floats. */
#ifndef SMG_GPU_INPUT_H
#define SMG_GPU_INPUT_H
typedef struct GpuInputPlan {uint8_t offset[8],floats;} GpuInputPlan;
static void gpu_input_plan(uint32_t mask,int dynamic,GpuInputPlan *p) {
    static const uint8_t attrib[8]={0,1,2,3,4,8,9,10};
    static const uint8_t source[8]={0,3,4,8,12,16,18,20};
    static const uint8_t sizes[8]={3,1,3,4,4,2,2,2};
    memset(p,0xff,sizeof(*p));p->floats=dynamic?22:0;
    for(unsigned k=0;k<8;k++)if(mask&(1u<<attrib[k])) {
        p->offset[k]=dynamic?source[k]:p->floats;
        if(!dynamic)p->floats+=sizes[k];
    }
    /* Every drawable program has position, but keep allocation nonzero. */
    if(!p->floats)p->floats=1;
}
static void gpu_input_pack(const GpuInputPlan *p,const float *src,float *dst) {
    static const uint8_t source[8]={0,3,4,8,12,16,18,20};
    static const uint8_t sizes[8]={3,1,3,4,4,2,2,2};
    /* A compact attribute or the next vertex may be only 4-byte aligned.
       Newlib memcpy can use unaligned 64-bit stores, which hang on RSX local
       memory. Volatile word stores must remain word stores in the PPU binary. */
    volatile uint32_t *words=(volatile uint32_t*)dst;
    for(unsigned k=0;k<8;k++)if(p->offset[k]!=0xff) {
        for(unsigned j=0;j<sizes[k];j++) {
            uint32_t word;
            memcpy(&word,src+source[k]+j,sizeof(word));
            words[p->offset[k]+j]=word;
        }
    }
}
#endif
