#include "go7007.h"

#include <libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EP_FW_OUT   0x02
#define EP_INTR_IN  0x84
#define EP_VIDEO_IN 0x86
#define EP_AUDIO_IN 0x88

/* EZ-USB side: HPI status/parameter registers and the vendor requests that reach them */
#define HPI_STATUS_ADDR 0xFFF4
#define INT_PARAM_ADDR  0xFFF6
#define INT_INDEX_ADDR  0xFFF8
#define HPI_BUSY        0x0010

/* GO7007 I2C master registers */
#define I2C_STATUS 0x1402
#define I2C_CTRL   0x1406
#define I2C_DEVUP  0x1407
#define I2C_LO     0x1408
#define I2C_DATA   0x1409
#define I2C_STATE_MASK 0x0007
#define I2C_READ_READY 0x0008

#define CTRL_TIMEOUT_MS 500

struct go7007 {
    libusb_context *ctx;
    libusb_device_handle *h;
};

static void msleep(int ms) { usleep((useconds_t)ms * 1000); }

static int vendor(go7007_t *g, int req, int value, int index, void *buf, int len, int in)
{
    return libusb_control_transfer(g->h, in ? 0xc0 : 0x40, (uint8_t)req, (uint16_t)value, (uint16_t)index, buf,
                                   (uint16_t)len, CTRL_TIMEOUT_MS);
}

/* Write an interrupt: "addr" selects the command, "data" is its argument (go7007_write_interrupt). */
static int write_interrupt(go7007_t *g, int addr, int data)
{
    uint8_t b[2];
    int r, i;
    for (i = 0; i < 100; i++) {
        if ((r = vendor(g, 0x14, 0, HPI_STATUS_ADDR, b, 2, 1)) < 0)
            return r;
        if (!((b[0] | b[1] << 8) & HPI_BUSY))
            break;
        msleep(10);
    }
    if (i == 100)
        return LIBUSB_ERROR_TIMEOUT; /* device is hung: only a replug helps */
    if ((r = vendor(g, 0x12, data, INT_PARAM_ADDR, NULL, 0, 0)) < 0)
        return r;
    return vendor(g, 0x12, addr, INT_INDEX_ADDR, NULL, 0, 0) < 0 ? LIBUSB_ERROR_IO : 0;
}

/* Interrupts arrive as 4 bytes on the bulk endpoint 4: data, then value (bit 0 is a toggle). */
static int read_interrupt(go7007_t *g, int *value, int *data, unsigned timeout_ms)
{
    uint8_t b[4];
    int n = 0, r = libusb_bulk_transfer(g->h, EP_INTR_IN, b, 4, &n, timeout_ms);
    if (r < 0)
        return r;
    if (n != 4)
        return LIBUSB_ERROR_IO;
    *data = b[0] | b[1] << 8;
    *value = (b[2] | b[3] << 8) & 0xfffe;
    return 0;
}

int go7007_write_addr(go7007_t *g, uint16_t addr, uint16_t val) { return write_interrupt(g, addr | 0x8000, val); }

int go7007_read_addr(go7007_t *g, uint16_t addr, uint16_t *val)
{
    int r, v, d;
    if ((r = write_interrupt(g, 0x0010, addr)) < 0)
        return r;
    for (int i = 0; i < 100; i++) { /* other interrupts may be queued ahead of the answer (0xa000) */
        if ((r = read_interrupt(g, &v, &d, 300)) < 0)
            return r;
        if (v == 0xa000) {
            *val = (uint16_t)d;
            return 0;
        }
    }
    return LIBUSB_ERROR_TIMEOUT;
}

int go7007_boot(go7007_t *g, const uint8_t *image, size_t len)
{
    int r, v, d, n = 0;
    if (len < 16 || memcmp(image, "WISGO7007FW", 11))
        return LIBUSB_ERROR_INVALID_PARAM;
    /* interface reset (go7007_usb_interface_reset): reset, flush the EZ-USB buffers, reset again */
    if ((r = write_interrupt(g, 1, 1)) < 0)
        return r;
    msleep(100);
    if (vendor(g, 0x10, 0, 0, NULL, 0, 0) < 0 || vendor(g, 0x10, 0, 0, NULL, 0, 0) < 0)
        return LIBUSB_ERROR_IO;
    if ((r = write_interrupt(g, 1, 1)) < 0)
        return r;
    msleep(100);
    if ((r = read_interrupt(g, &v, &d, 5000)) < 0)
        return r;
    if (v != 0x55aa)
        return LIBUSB_ERROR_IO;
    /* the 16-byte header is not sent */
    if ((r = libusb_bulk_transfer(g->h, EP_FW_OUT, (uint8_t *)image + 16, (int)(len - 16), &n, 2000)) < 0)
        return r;
    if ((r = read_interrupt(g, &v, &d, 5000)) < 0)
        return r;
    return v == 0x5a5a ? 0 : LIBUSB_ERROR_IO;
}

/* Wait until (status & mask) == want, at most ~200 ms. */
static int i2c_wait(go7007_t *g, uint16_t mask, uint16_t want)
{
    uint16_t st;
    for (int i = 0; i < 10; i++) {
        int r = go7007_read_addr(g, I2C_STATUS, &st);
        if (r < 0)
            return r;
        if ((st & mask) == want)
            return 0;
        msleep(20);
    }
    return LIBUSB_ERROR_TIMEOUT;
}

int go7007_i2c_read(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t *val)
{
    uint16_t d;
    int r;
    if ((r = i2c_wait(g, I2C_STATE_MASK, 0)))
        return r;
    go7007_write_addr(g, I2C_CTRL, 0);
    go7007_write_addr(g, I2C_LO, reg);
    go7007_read_addr(g, I2C_DATA, &d); /* clears the read-ready flag */
    go7007_write_addr(g, I2C_DEVUP, (uint16_t)(addr << 9) | 0x0100);
    if ((r = i2c_wait(g, I2C_READ_READY, I2C_READ_READY)))
        return r;
    if ((r = go7007_read_addr(g, I2C_DATA, &d)))
        return r;
    *val = (uint8_t)d;
    return 0;
}

int go7007_i2c_write(go7007_t *g, uint8_t addr, uint8_t reg, uint8_t val)
{
    int r;
    if ((r = i2c_wait(g, I2C_STATE_MASK, 0)))
        return r;
    go7007_write_addr(g, I2C_CTRL, 0);
    go7007_write_addr(g, I2C_LO, reg);
    go7007_write_addr(g, I2C_DATA, val);
    return go7007_write_addr(g, I2C_DEVUP, (uint16_t)(addr << 9));
}

int go7007_read_video(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms)
{
    *got = 0;
    return libusb_bulk_transfer(g->h, EP_VIDEO_IN, buf, len, got, timeout_ms);
}

int go7007_read_audio(go7007_t *g, uint8_t *buf, int len, int *got, unsigned timeout_ms)
{
    *got = 0;
    return libusb_bulk_transfer(g->h, EP_AUDIO_IN, buf, len, got, timeout_ms);
}

int go7007_open(go7007_t **out, uint16_t vid, uint16_t pid)
{
    go7007_t *g = calloc(1, sizeof *g);
    int r;
    if (!g)
        return LIBUSB_ERROR_NO_MEM;
    if ((r = libusb_init(&g->ctx)) < 0) {
        free(g);
        return r;
    }
    g->h = libusb_open_device_with_vid_pid(g->ctx, vid ? vid : 0x2304, pid ? pid : 0x021e);
    if (!g->h) {
        r = LIBUSB_ERROR_NO_DEVICE;
    } else if ((r = libusb_claim_interface(g->h, 0)) < 0) {
        libusb_close(g->h);
    }
    if (r < 0) {
        libusb_exit(g->ctx);
        free(g);
        return r;
    }
    *out = g;
    return 0;
}

void go7007_close(go7007_t *g)
{
    if (!g)
        return;
    libusb_release_interface(g->h, 0);
    libusb_close(g->h);
    libusb_exit(g->ctx);
    free(g);
}
