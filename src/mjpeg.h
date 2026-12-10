/*
 * mjpeg - small baseline JPEG decoder that produces interleaved YUYV (Y0 Cb Y1 Cr), the layout the capture
 * pipeline uses. Built for the GO7007 MJPEG stream of the silver Dazzle DVC170; no libjpeg needed.
 *
 * Handles baseline / extended-sequential 8-bit Huffman JPEG, 1 or 3 components, any sampling factors up to
 * 4x4 (4:4:4, 4:2:2, 4:2:0, 4:1:1), one interleaved scan, restart intervals. Chroma is replicated, not
 * interpolated. Progressive and arithmetic-coded files are refused.
 */
#ifndef DVC100_MJPEG_H
#define DVC100_MJPEG_H

#include <stddef.h>
#include <stdint.h>

typedef struct mjpeg mjpeg_t;

mjpeg_t *mjpeg_new(void);
void mjpeg_free(mjpeg_t *m);

/* Decodes one JPEG. On success returns 0, sets *w and *h and *yuyv to w*h*2 bytes owned by the decoder (valid
 * until the next call). Odd widths are rounded up by one pixel in the buffer (the width reported is the real
 * one). Returns a negative value on a damaged or unsupported file (a scan that ends early is not
 * detected: the missing blocks come out grey). */
int mjpeg_decode_yuyv(mjpeg_t *m, const uint8_t *jpg, size_t len, int *w, int *h, const uint8_t **yuyv);

#endif
