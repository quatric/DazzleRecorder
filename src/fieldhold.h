/*
 * A repeated interlaced frame must not play its two fields again: after field 2,
 * field 1 is a step back in time (the picture jumps backwards once deinterlaced,
 * or on a TV). A repeat instead holds the later field: with top field first, the
 * odd lines, copied over the even ones.
 */
#ifndef FIELDHOLD_H
#define FIELDHOLD_H

#include <stdint.h>
#include <string.h>

/* one w x h plane */
static inline void field_hold_plane(uint8_t *plane, int w, int h)
{
    int y;
    for (y = 0; y + 1 < h; y += 2)
        memcpy(plane + (size_t)y * w, plane + (size_t)(y + 1) * w, (size_t)w);
}

/* a planar 4:2:2 frame */
static inline void field_hold_422(uint8_t *frame, int w, int h)
{
    field_hold_plane(frame, w, h);
    field_hold_plane(frame + (size_t)w * h, w / 2, h);
    field_hold_plane(frame + (size_t)w * h + (size_t)(w / 2) * h, w / 2, h);
}

#endif
