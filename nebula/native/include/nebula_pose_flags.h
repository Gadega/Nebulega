#ifndef NEBULA_POSE_FLAGS_H
#define NEBULA_POSE_FLAGS_H
/* Match jointCount/32+1 words, including the trailing zero word. Accumulate in
   registers: avoid a load-hit-store dependency on the same word per joint. */
static inline void nebula_pack_pose_flags(const u8 *source,u32 count,u32 *out) {
    u32 at=0;
    while(count>=32) {
        u32 word=0;
        if(source)for(u32 bit=0;bit<32;bit++)word|=static_cast<u32>(source[bit]!=0)<<bit;
        out[at++]=word;if(source)source+=32;count-=32;
    }
    u32 word=0;
    if(source)for(u32 bit=0;bit<count;bit++)word|=static_cast<u32>(source[bit]!=0)<<bit;
    out[at]=word;
}
#endif
