/* A file's four magic bytes as the u32 a native read of them gives: the cook writes magics as bytes (b"NMDL"), and the
   game reads the word in its own byte order, little-endian on the PC, big-endian on the PS3. */
#ifndef NEBULA_FOURCC_H
#define NEBULA_FOURCC_H

#include <stdint.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define NEBULA_FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))
#else
#define NEBULA_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#endif

#endif
