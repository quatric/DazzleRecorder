/*
 * Preview deinterlacer for one woven YUYV frame, top field first.
 *
 * The top field (even lines) is kept. A line of the bottom field is kept too where
 * it agrees with its neighbours (still picture, full detail), and is interpolated
 * from the top field where it sticks out from both of them (combing: the picture
 * moved between the fields). Blending the two fields instead shows moving things
 * twice, which looks as if nothing was deinterlaced.
 */
#ifndef DEINT_H
#define DEINT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* (above - x) * (below - x) above this is combing: x differs from both by about 10 levels */
#define DEINT_COMB 100

/* Writes line y (bytes long) of the deinterlaced frame to out. */
static inline void deint_line(uint8_t *out, const uint8_t *frame, size_t bytes, int y, int height)
{
    const uint8_t *cur = frame + (size_t)y * bytes;
    if (!(y & 1) || height < 2) {
        memcpy(out, cur, bytes);
        return;
    }
    const uint8_t *above = cur - bytes, *below = y + 1 < height ? cur + bytes : above;
    for (size_t i = 0; i < bytes; i++) {
        int a = above[i], b = below[i], x = cur[i];
        out[i] = (uint8_t)((a - x) * (b - x) > DEINT_COMB ? (a + b + 1) >> 1 : x);
    }
}

#endif
