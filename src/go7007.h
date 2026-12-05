/*
 * go7007 - transport for the WIS GO7007SB hardware encoder behind an EZ-USB bridge
 * (silver Dazzle DVC170, USB 2304:021e). The protocol follows the Linux go7007 driver
 * (drivers/media/usb/go7007/go7007-usb.c, EZ-USB boards without the EZ-USB I2C adapter).
 *
 * Done and checked on hardware: open, boot, HPI register access.
 * Not done yet: the encoder firmware image (go7007_construct_fw_image in Linux), the video
 * decoder setup, and turning the bulk stream into frames. See docs/GO7007.md.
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

/* GO7007 registers over the HPI interrupt channel. */
int go7007_write_addr(go7007_t *g, uint16_t addr, uint16_t val);
int go7007_read_addr(go7007_t *g, uint16_t addr, uint16_t *val);

/* One register of an I2C device on the encoder's own bus (7-bit address). Reading an
 * absent device fails with a timeout instead of hanging. */
int go7007_i2c_read(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t *val);
int go7007_i2c_write(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t val);

/* Video (endpoint 0x86) and audio (0x88) bulk data; returns a libusb error or 0. */
int go7007_read_video(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms);
int go7007_read_audio(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms);

#endif
