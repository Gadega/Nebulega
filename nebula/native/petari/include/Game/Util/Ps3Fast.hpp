#pragma once

// Loops rewritten for the PS3's PPU, with the results of the loops they stand in for. The PPU has no way to move a value
// between an integer register and a float register except through memory, and a load that meets a store still on its
// way stalls for dozens of cycles: a cast from float to int, an int made a float, or bits read as a float, once per
// element, cost more than everything else in such a loop. These do the conversion for many elements at once.
#if defined(NEBULA_PS3)

namespace MR {
    u32* ps3RandomSeed();
}

namespace Ps3Fast {
    // pImage[i] = clamp(s32(pDepth[i]), 0, 255): the cast and both bounds in the vector unit (vctsxs truncates toward zero as
    // the cast does; the two packs saturate to 0-255).
    inline void depthToBytes(const f32* pDepth, u8* pImage, u32 count) {
        typedef float V4f __attribute__((vector_size(16)));
        typedef short V8s __attribute__((vector_size(16)));
        typedef unsigned char V16u __attribute__((vector_size(16)));
        u32 i = 0;
        for (; i + 16 <= count; i += 16) {
            V4f a, b, c, d;
            __builtin_memcpy(&a, pDepth + i, 16);
            __builtin_memcpy(&b, pDepth + i + 4, 16);
            __builtin_memcpy(&c, pDepth + i + 8, 16);
            __builtin_memcpy(&d, pDepth + i + 12, 16);
            const V8s low = __builtin_altivec_vpkswss(__builtin_altivec_vctsxs(a, 0), __builtin_altivec_vctsxs(b, 0));
            const V8s high = __builtin_altivec_vpkswss(__builtin_altivec_vctsxs(c, 0), __builtin_altivec_vctsxs(d, 0));
            const V16u bytes = __builtin_altivec_vpkshus(low, high);
            __builtin_memcpy(pImage + i, &bytes, 16);
        }
        for (; i < count; i++) {
            const s32 v = static_cast< s32 >(pDepth[i]);
            pImage[i] = v < 0 ? 0 : v > 255 ? 255 : v;
        }
    }

    // The next `count` (at most 128) numbers of MR::getRandom(), made without taking them: pOut[k] is what the k-th call would
    // return, pSeeds[k] the generator's seed after it. The caller sets *MR::ps3RandomSeed() to pSeeds[n - 1] once it knows it
    // used n of them. (Bits to floats through an array, read long after it was written.)
    inline void randomAhead(f32* pOut, u32* pSeeds, u32 count) {
        u32 bits[128];
        u32 seed = *MR::ps3RandomSeed();
        for (u32 k = 0; k < count; k++) {
            seed = 0x19660d * seed + 0x3c6ef35f;
            pSeeds[k] = seed;
            bits[k] = (seed >> 9) | 0x3F800000;
        }
        const f32* pFloats = reinterpret_cast< const f32* >(bits);
        for (u32 k = 0; k < count; k++) {
            pOut[k] = pFloats[k] - 1.0f;
        }
    }
}  // namespace Ps3Fast
#endif
