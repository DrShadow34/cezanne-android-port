/*
 * RNNoise 0.2's NEON and plain C vector code (vec_neon.h, vec.h) include
 * Opus' os_support.h, which its release does not carry (the x86 build never
 * reaches it). What they use of it:
 */
#ifndef OS_SUPPORT_H
#define OS_SUPPORT_H

#include <string.h>

#define OPUS_COPY(dst, src, n) (memcpy((dst), (src), (n) * sizeof(*(dst))))
#define OPUS_MOVE(dst, src, n) (memmove((dst), (src), (n) * sizeof(*(dst))))
#define OPUS_CLEAR(dst, n) (memset((dst), 0, (n) * sizeof(*(dst))))

#endif
