/*
 * dvc170 - the silver Dazzle DVC170 (WIS GO7007SB) behind the dvc100 API.
 *
 * dvc100_open() falls back to it when no em28xx box is found. The encoder boots from firmware compiled in
 * (go7007_blobs.h), the SAA7115 decoder is set up for NTSC, and the MJPEG stream (720x480) is decoded to
 * YUYV for the same frame callback the other boxes use. NTSC only for now.
 */
#ifndef DVC170_H
#define DVC170_H

#include "dvc100.h"

#if defined(LEGACY_MAC) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define DVC170_SUPPORTED 0 /* the firmware assembler is little-endian only */
#else
#define DVC170_SUPPORTED 1
#endif

typedef struct dvc170 dvc170_t;

/* DVC100_ERR_NO_DEVICE when there is none, otherwise a libusb error */
int dvc170_open(dvc170_t **out);
void dvc170_close(dvc170_t *d);
/* Boots the encoder and programs the decoder */
int dvc170_init(dvc170_t *d, dvc100_input_t input);
void dvc170_info(dvc170_t *d, dvc100_info_t *info);
int dvc170_set_input(dvc170_t *d, dvc100_input_t input);
/* which as in go7007_set_picture */
int dvc170_set_picture(dvc170_t *d, int which, int v);
int dvc170_start(dvc170_t *d, dvc100_frame_cb cb, void *user);
void dvc170_stop(dvc170_t *d);
int dvc170_audio_start(dvc170_t *d, dvc100_audio_cb cb, void *user, int *rate);
void dvc170_audio_stop(dvc170_t *d);

#endif
