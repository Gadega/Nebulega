/* Game-thread-only temporal key lookup. Cache positions, never values: pointer
 * reuse or an edited key stream cannot return stale animation samples. */
#ifndef NEBULA_CLIP_SPAN_H
#define NEBULA_CLIP_SPAN_H
static inline u32 nebula_clip_span(const f32 *keys,u32 count,u32 stride,f32 frame) {
    struct Span {const f32 *keys;u32 count,stride,index;};
    static Span cache[4096];
    uintptr_t tag=reinterpret_cast<uintptr_t>(keys);
    Span &c=cache[((tag>>4)^(tag>>16))&4095];
    if(c.keys==keys && c.count==count && c.stride==stride && c.index+1<count) {
        u32 i=c.index;
        if(frame>=keys[i*stride] && frame<keys[(i+1)*stride])return i;
        if(i+2<count && frame>=keys[(i+1)*stride] && frame<keys[(i+2)*stride])return ++c.index;
        if(i && frame>=keys[(i-1)*stride] && frame<keys[i*stride])return --c.index;
    }
    u32 span=count,index=0;
    while(span>1) {
        u32 half=span>>1;
        if(frame>=keys[(index+half)*stride]){index+=half;span-=half;}
        else span=half;
    }
    c={keys,count,stride,index};return index;
}
#endif
