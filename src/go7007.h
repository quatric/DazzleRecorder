/*
 * go7007 - transport for the WIS GO7007SB hardware encoder behind an EZ-USB bridge
 * (silver Dazzle DVC170, USB 2304:021e). The protocol follows the Linux go7007 driver
 * (drivers/media/usb/go7007/go7007-usb.c, EZ-USB boards without the EZ-USB I2C adapter).
 *
 * Checked on hardware: open, boot, the I2C bus and the SAA7115 at 0x21. Written from the Linux
 * driver but not yet run on a real device: the decoder setup, the encoder start (firmware built
 * by go7007_fw.c) and the MJPEG stream parser. See docs/GO7007.md.
 */
#ifndef GO7007_H
#define GO7007_H

#include <stddef.h>
#include <stdint.h>

typedef struct go7007 go7007_t;

/* Open and claim the first DVC170 (vid/pid of 0 = built-in). */
int go7007_open(go7007_t **out, uint16_t vid, uint16_t pid);
void go7007_close(go7007_t *g);

/* Reset the encoder and download the boot image (go7007fw.bin from the Windows driver,
 * "WISGO7007FW" header included). Returns 0 once the encoder answers 0x5a5a. */
int go7007_boot(go7007_t *g, const uint8_t *image, size_t len);

/* A raw vendor control request on endpoint 0, for diagnostics (returns the byte count or a libusb error). */
int go7007_vendor(go7007_t *g, int req, int value, int index, void *buf, int len, int in);

/* One 4-byte interrupt from endpoint 0x84 (value is the event code, data its argument). */
int go7007_read_interrupt(go7007_t *g, int *value, int *data, unsigned timeout_ms);

/* GO7007 registers over the HPI interrupt channel. */
int go7007_write_addr(go7007_t *g, uint16_t addr, uint16_t val);
int go7007_read_addr(go7007_t *g, uint16_t addr, uint16_t *val);

/* One register of an I2C device on the encoder's own bus (7-bit address). Reading an
 * absent device fails with a timeout instead of hanging. */
int go7007_i2c_read(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t *val);
int go7007_i2c_write(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t val);

/* Video (endpoint 0x86) and audio (0x88) bulk data; returns a libusb error or 0. */
/* the libusb context and device handle, for the diag's raw throughput experiments (both void *) */
void go7007_usb(go7007_t *g, void **ctx, void **handle);
int go7007_read_video(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms);
int go7007_read_audio(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms);
/* Do not poll the audio endpoint with timeouts: on this device every expired bulk read stalls the whole interface for
 * ~2 s (video fell to 8 KB/s). go7007_audio_run keeps 8 transfers queued on 0x88 that never time out and hands the data
 * to fn from this thread, until *quit is set. Blocks; returns 0 or a libusb error. */
typedef void (*go7007_audio_fn)(const uint8_t *buf, size_t len, void *ctx);
int go7007_audio_run(go7007_t *g, volatile int *quit, go7007_audio_fn fn, void *ctx);

/* Program the decoder at 7-bit I2C 0x21 for composite input: an SAA7115 (NTSC, 720x480, 48 kHz audio clock),
 * or the ADV7180 that some DVC170s carry instead (detected by its chip ID). */
int go7007_init_decoder(go7007_t *g);

/* Composite (0) or S-Video (1) input, picture controls (0 brightness, 1 contrast, 2 hue, 3 saturation; 0-255,
 * 128 = default) and the decoder's status byte 0x1f. */
int go7007_set_input(go7007_t *g, int svideo);
int go7007_set_input_mode(go7007_t *g, int mode); /* SAA7115 register 0x02 mode 0-9, for diagnostics */
int go7007_set_picture(go7007_t *g, int which, int v);
/* status: bit 0 = locked to a signal, bit 5 = 60 Hz (either decoder) */
int go7007_decoder_status(go7007_t *g, uint8_t *status);
/* 1 when go7007_init_decoder found an ADV7180 at 0x21 instead of an SAA7115 */
int go7007_decoder_is_adv7180(go7007_t *g);

/* Build the 720x480 NTSC MJPEG encode firmware from the template (go7007tv.bin from linux-firmware)
 * and send it. The encoder then streams on endpoint 0x86 until go7007_boot() resets it. */
/* override the audio configuration of the encode firmware built by go7007_start (rate 0 clears it), for the diag */
void go7007_fw_set_audio(unsigned int flags, int rate, int bclk_div, int main_div);
int go7007_start(go7007_t *g, const uint8_t *tmpl, size_t tmpl_len);

/* Feed bytes read from endpoint 0x86; fn gets each complete JPEG frame. */
typedef void (*go7007_frame_fn)(void *ctx, const uint8_t *jpeg, size_t len);
void go7007_feed(go7007_t *g, const uint8_t *buf, size_t len, go7007_frame_fn fn, void *ctx);

#endif
