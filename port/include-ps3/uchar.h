/* C11 <uchar.h>, missing from PSL1GHT's newlib: the game module only needs the character types. */
#ifndef SMG_PS3_UCHAR_H
#define SMG_PS3_UCHAR_H
#include <stdint.h>
#ifndef __cplusplus
typedef uint_least16_t char16_t;
typedef uint_least32_t char32_t;
#endif
#endif
