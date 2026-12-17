/*
 * Userspace stand-ins for the kernel names used by go7007_fw.c, which is
 * drivers/media/usb/go7007/go7007-fw.c from Linux (GPL-2.0-only, Micronas USA Inc.)
 * with request_firmware replaced by a template buffer.
 */
#ifndef GO7007_PRIV_H
#define GO7007_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef uint16_t __le16; /* little-endian hosts only: x86 and arm64 */

#define __le16_to_cpu(x) (x)
#define __cpu_to_le16(x) (x)
#define cpu_to_le16(x)   (x)
#define le16_to_cpu(x)   (x)
#define kcalloc(n, s, f) calloc(n, s)
#define kzalloc(n, f)    calloc(1, n)
#define kfree(p)         free(p)
#define cpu_to_le16p(p)  (*(p))
#ifndef ENOMEM
#include <errno.h>
#endif
#define GFP_KERNEL 0
#define noinline_for_stack
#define dev_err(dev, ...) fprintf(stderr, __VA_ARGS__)
#define GENMASK(h, l)     (((~0u) << (l)) & (~0u >> (31 - (h))))
/* fls(): position of the highest set bit, 1-based, 0 for 0 (libc has it on macOS only) */
#define fls               go7007_fls
static inline int go7007_fls(unsigned x)
{
    int n = 0;
    while (x) {
        n++;
        x >>= 1;
    }
    return n;
}
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif

#define V4L2_PIX_FMT_MJPEG         1
#define V4L2_PIX_FMT_MPEG1         2
#define V4L2_PIX_FMT_MPEG2         3
#define V4L2_PIX_FMT_MPEG4         4
#define V4L2_PIX_FMT_H263          5

#define GO7007_BOARD_HAS_AUDIO     (1 << 0)
#define GO7007_SENSOR_VALID_ENABLE (1 << 5)
#define GO7007_SENSOR_656          (1 << 6)
#define GO7007_SENSOR_CONFIG_MASK  0x7f
#define GO7007_SENSOR_TV           (1 << 7)
#define GO7007_SENSOR_VBI          (1 << 8)
#define GO7007_AUDIO_I2S_MODE_1    (1)
#define GO7007_AUDIO_WORD_16       (16 << 4)
#define GO7007_AUDIO_ONE_CHANNEL   (1 << 11)
#define GO7007_AUDIO_I2S_MASTER    (1 << 16)
#define GO7007_AUDIO_OKI_MODE      (1 << 17)
#define GO7007_RATIO_1_1           0
#define GO7007_RATIO_4_3           1
#define GO7007_RATIO_16_9          2

struct go7007_board_info {
    unsigned int flags, sensor_flags, audio_flags;
    int audio_rate, audio_bclk_div, audio_main_div, hpi_buffer_cap;
};

struct go7007 {
    const struct go7007_board_info *board_info;
    void *dev;
    enum { GO7007_STD_NTSC, GO7007_STD_PAL, GO7007_STD_OTHER } standard;
    int format, width, height, sensor_framerate, fps_scale;
    int encoder_h_halve, encoder_v_halve, encoder_subsample, encoder_h_offset, encoder_v_offset;
    int interlace_coding, ipb, bitrate, gop_size, aspect_ratio, pali;
    unsigned int closed_gop : 1, repeat_seqhead : 1, gop_header_enable : 1, dvd_mode : 1, modet_enable : 1;
    struct {
        unsigned int enable : 1;
        int pixel_threshold, motion_threshold, mb_threshold;
    } modet[4];
    unsigned char modet_map[1624];
};

int go7007_build_mjpeg_ntsc(const u8 *tmpl, size_t tmpl_len, u8 **fw, int *fwlen);
int go7007_construct_fw_image(struct go7007 *go, const u8 *tmpl, size_t tmpl_len, u8 **fw, int *fwlen);

#endif
