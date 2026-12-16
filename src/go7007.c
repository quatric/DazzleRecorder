#include "go7007.h"
#include <pthread.h>
#include "go7007_saa7115.h"

#include <libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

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

#define SAA7115_ADDR 0x21

/* video stream parser states (go7007_parse_video_stream) */
enum { ST_DATA, ST_00, ST_00_00, ST_00_00_01, ST_FF, ST_VBI_LEN_A, ST_VBI_LEN_B, ST_UNPARSED };

struct go7007 {
    libusb_context *ctx;
    libusb_device_handle *h;
    int state, skip;
    uint8_t *frame;
    size_t flen, fcap;
    int started; /* a JPEG start marker has been seen */
    int adv;     /* the decoder at 0x21 is an ADV7180, not an SAA7115 (set by go7007_init_decoder) */
};

int go7007_build_mjpeg_ntsc(const uint8_t *tmpl, size_t tmpl_len, uint8_t **fw, int *fwlen); /* go7007_fw.c */

static void msleep(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

static int vendor(go7007_t *g, int req, int value, int index, void *buf, int len, int in)
{
    return libusb_control_transfer(g->h, in ? 0xc0 : 0x40, (uint8_t)req, (uint16_t)value, (uint16_t)index, buf,
                                   (uint16_t)len, CTRL_TIMEOUT_MS);
}

int go7007_vendor(go7007_t *g, int req, int value, int index, void *buf, int len, int in)
{
    return vendor(g, req, value, index, buf, len, in);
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

int go7007_read_interrupt(go7007_t *g, int *value, int *data, unsigned timeout_ms) { return read_interrupt(g, value, data, timeout_ms); }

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

static void trace(const char *what, int r, int v, int d)
{
    if (getenv("GO7007_DEBUG"))
        fprintf(stderr, "go7007 boot: %-22s %s value %04x data %04x\n", what, r < 0 ? libusb_strerror(r) : "ok", v, d);
}

int go7007_boot(go7007_t *g, const uint8_t *image, size_t len)
{
    int r, v = 0, d = 0, n = 0;
    if (len < 16 || memcmp(image, "WISGO7007FW", 11))
        return LIBUSB_ERROR_INVALID_PARAM;
    /* interface reset (go7007_usb_interface_reset): reset, flush the EZ-USB buffers, reset again */
    r = write_interrupt(g, 1, 1);
    trace("reset interrupt #1", r, 0, 0);
    if (r < 0)
        return r;
    msleep(100);
    if (vendor(g, 0x10, 0, 0, NULL, 0, 0) < 0 || vendor(g, 0x10, 0, 0, NULL, 0, 0) < 0) {
        trace("flush (request 0x10)", LIBUSB_ERROR_IO, 0, 0);
        return LIBUSB_ERROR_IO;
    }
    r = write_interrupt(g, 1, 1);
    trace("reset interrupt #2", r, 0, 0);
    if (r < 0)
        return r;
    msleep(100);
    r = read_interrupt(g, &v, &d, 5000);
    trace("wait for 0x55aa", r, v, d);
    if (r < 0)
        return r;
    if (v != 0x55aa)
        return LIBUSB_ERROR_IO;
    /* the 16-byte header is not sent */
    r = libusb_bulk_transfer(g->h, EP_FW_OUT, (uint8_t *)image + 16, (int)(len - 16), &n, 2000);
    trace("send boot image", r, n, 0);
    if (r < 0)
        return r;
    r = read_interrupt(g, &v, &d, 5000);
    trace("wait for 0x5a5a", r, v, d);
    if (r < 0)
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

struct aq {
    pthread_mutex_t m;
    uint8_t buf[65536];
    size_t len;
    int stop, active;
};

static void LIBUSB_CALL audio_done(struct libusb_transfer *t)
{
    struct aq *q = t->user_data;
    pthread_mutex_lock(&q->m);
    if ((t->status == LIBUSB_TRANSFER_COMPLETED || t->status == LIBUSB_TRANSFER_TIMED_OUT) && !q->stop) {
        if (t->actual_length > 0 && q->len + (size_t)t->actual_length <= sizeof q->buf) {
            memcpy(q->buf + q->len, t->buffer, (size_t)t->actual_length);
            q->len += (size_t)t->actual_length;
        }
        if (libusb_submit_transfer(t) == 0) {
            pthread_mutex_unlock(&q->m);
            return;
        }
    }
    q->active--;
    pthread_mutex_unlock(&q->m);
}

int go7007_audio_run(go7007_t *g, volatile int *quit, go7007_audio_fn fn, void *ctx)
{
    enum { NT = 8, TLEN = 4096 };
    struct aq *q = calloc(1, sizeof *q);
    uint8_t *out = malloc(sizeof q->buf);
    struct libusb_transfer *t[NT] = {0};
    int r = 0;
    if (!q || !out) {
        free(q);
        free(out);
        return LIBUSB_ERROR_NO_MEM;
    }
    pthread_mutex_init(&q->m, NULL);
    for (int i = 0; i < NT; i++) {
        t[i] = libusb_alloc_transfer(0);
        uint8_t *b = malloc(TLEN);
        if (!t[i] || !b) {
            free(b);
            r = LIBUSB_ERROR_NO_MEM;
            break;
        }
        libusb_fill_bulk_transfer(t[i], g->h, EP_AUDIO_IN, b, TLEN, audio_done, q, 0); /* timeout 0: never expires */
        t[i]->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        pthread_mutex_lock(&q->m);
        q->active++;
        pthread_mutex_unlock(&q->m);
        if ((r = libusb_submit_transfer(t[i])) < 0) {
            pthread_mutex_lock(&q->m);
            q->active--;
            pthread_mutex_unlock(&q->m);
            break;
        }
    }
    while (!r && !*quit) {
        struct timeval tv = {0, 50000};
        libusb_handle_events_timeout(g->ctx, &tv);
        pthread_mutex_lock(&q->m);
        size_t n = q->len;
        memcpy(out, q->buf, n);
        q->len = 0;
        int act = q->active;
        pthread_mutex_unlock(&q->m);
        if (n)
            fn(out, n, ctx);
        if (!act)
            break; /* every transfer failed (unplugged) */
    }
    pthread_mutex_lock(&q->m);
    q->stop = 1;
    pthread_mutex_unlock(&q->m);
    for (int i = 0; i < NT; i++)
        if (t[i])
            libusb_cancel_transfer(t[i]); /* an already finished one just returns an error */
    for (int w = 0; w < 40; w++) {
        pthread_mutex_lock(&q->m);
        int act = q->active;
        pthread_mutex_unlock(&q->m);
        if (!act)
            break;
        struct timeval tv = {0, 50000};
        libusb_handle_events_timeout(g->ctx, &tv);
    }
    pthread_mutex_lock(&q->m);
    int left = q->active;
    pthread_mutex_unlock(&q->m);
    if (!left) { /* only free what has certainly completed */
        for (int i = 0; i < NT; i++)
            if (t[i])
                libusb_free_transfer(t[i]);
        pthread_mutex_destroy(&q->m);
        free(q);
    }
    free(out);
    return r < 0 ? r : 0;
}

void go7007_usb(go7007_t *g, void **ctx, void **handle)
{
    *ctx = g->ctx;
    *handle = g->h;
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

static int dw(go7007_t *g, uint8_t reg, uint8_t val) { return go7007_i2c_write(g, SAA7115_ADDR, reg, val); }

static int dr(go7007_t *g, uint8_t reg, uint8_t *val) { return go7007_i2c_read(g, SAA7115_ADDR, reg, val); }

/* The SAA7115 has no registers at 0x20-0x2f, 0x65 and 0xfc-0xfe: tables skip them, as Linux does. */
static int writeregs(go7007_t *g, const uint8_t *t)
{
    for (; t[0]; t += 2) {
        int reg = t[0];
        if (!((reg < 0x20 || reg > 0x2f) && reg != 0x65 && (reg < 0xfc || reg > 0xfe)))
            continue;
        int r = dw(g, (uint8_t)reg, t[1]);
        if (r)
            return r;
    }
    return 0;
}

static int rmw(go7007_t *g, uint8_t reg, uint8_t mask, uint8_t set)
{
    uint8_t v;
    int r = dr(g, reg, &v);
    return r ? r : dw(g, reg, (uint8_t)((v & mask) | set));
}

/* Linux saa7115.c chip ID: write 0 and 1 to reg 0, the low nibbles read back '1' 'f' on any SAA711x. The ADV7180
 * that some DVC170s carry instead (its reset values 01=c8 03=0c 04=45 07=7f, ident 0x11=1b) reads back what was
 * written, as reg 0 is its input control. */
static int is_saa711x(go7007_t *g)
{
    uint8_t a = 0, b = 0;
    if (dw(g, 0, 0) || dr(g, 0, &a) || dw(g, 0, 1) || dr(g, 0, &b))
        return 1;
    return (a & 15) == 1 && (b & 15) == 15;
}

/* ADV7180 (Linux adv7180.c): soft reset, composite AIN5 (INSEL 4, where the DVC170's jack locked) with NTSC-M/PAL-N/SECAM autodetect, BT.656-4 output
 * (output control 0x03 keeps its 8-bit BT.656 default) */
static int init_adv7180(go7007_t *g)
{
    int r;
    if ((r = dw(g, 0x0f, 0x80)))
        return r;
    msleep(10);
    if ((r = dw(g, 0x00, 0x34)) || (r = dw(g, 0x04, 0xc5)) || (r = dw(g, 0xe6, 0x4f)))
        return r;
    /* GO7007_ADV="04=45,e6=04": extra register writes after the setup, for trying timings from the diag */
    for (const char *e = getenv("GO7007_ADV"); e && *e;) {
        unsigned reg, val;
        int n = 0;
        if (sscanf(e, "%x=%x%n", &reg, &val, &n) != 2)
            break;
        if ((r = dw(g, (uint8_t)reg, (uint8_t)val)))
            return r;
        e += n;
        e += *e == ',';
    }
    return 0;
}

int go7007_decoder_is_adv7180(go7007_t *g) { return g->adv; }

int go7007_init_decoder(go7007_t *g)
{
    int r;
    /* only a positive ADV7180 ID (reg 0x11 = 0x1b) selects it: an SAA7113/GM7113C also fails the SAA7115 chip-ID
     * probe (its reg 0 is read-only), and the ADV7180 setup then fails or leaves no picture */
    uint8_t id = 0;
    if ((g->adv = !is_saa711x(g) && !dr(g, 0x11, &id) && id == 0x1b))
        return init_adv7180(g);
    if ((r = writeregs(g, saa7115_init_auto_input)) || (r = writeregs(g, saa7115_init_misc)) ||
        (r = writeregs(g, saa7115_cfg_60hz_video)))
        return r;
    /* saa711x_set_size(720, 480) on the 60 Hz standard: no scaling, output window 720 x (240 + 8) */
    static const uint8_t size720x480[] = {
        0xcc, 0xd0, 0xcd, 0x02, 0xce, 0xf8, 0xcf, 0x00, /* output window */
        0xd0, 0x01, 0xd8, 0x00, 0xd9, 0x04, 0xdc, 0x00, 0xdd, 0x02, /* horizontal scaling 1:1 */
        0xd5, 0x40, 0xd6, 0x40, 0xe0, 0x00, 0xe1, 0x04, 0xe2, 0x00, 0xe3, 0x04, /* vertical 1:1 */
        0, 0};
    if ((r = writeregs(g, size720x480)) || (r = writeregs(g, saa7115_cfg_reset_scaler)) || (r = rmw(g, 0x80, 0xff, 0x20)))
        return r;
    /* audio clock for 48 kHz at 59.94 Hz with a 32.11 MHz crystal (saa711x_s_clock_freq) */
    uint32_t acpf = (25600u * 48000u) / 5994u, acni = (uint32_t)(((uint64_t)48000 << 31) / 32110000u);
    uint8_t aud[] = {0x38, 0x03, 0x39, 0x10, 0x3a, 0x00, 0x30, acpf & 0xff, 0x31, (acpf >> 8) & 0xff,
                     0x32, (acpf >> 16) & 3, 0x34, acni & 0xff, 0x35, (acni >> 8) & 0xff, 0x36, (acni >> 16) & 0x3f,
                     0, 0};
    if ((r = writeregs(g, aud)))
        return r;
    /* composite input 0, I-port on, IDQ default polarity (saa711x_s_routing), then enable output */
    if ((r = rmw(g, 0x02, 0xf0, 0)) || (r = rmw(g, 0x09, 0x7f, 0)) || (r = rmw(g, 0x83, 0xfe, 1)) || (r = dw(g, 0x85, 0x20)))
        return r;
    return dw(g, 0x87, 0x01);
}

int go7007_set_input(go7007_t *g, int svideo)
{
    if (g->adv) /* composite jack = INSEL 4 (AIN5), S-Video jack = INSEL 6 (Y/C pair 1): both confirmed on a real DVC170 with a VCR */
        return rmw(g, 0x00, 0xf0, svideo ? 6 : 4);
    /* saa711x_s_routing: analog mode 0 = composite on AI11, 6 = S-Video; the chroma trap is bypassed for S-Video */
    int r = rmw(g, 0x02, 0xf0, svideo ? 6 : 0);
    return r ? r : rmw(g, 0x09, 0x7f, svideo ? 0x80 : 0);
}

/* SAA7115 analog input mode 0-9 (register 0x02): 0-5 composite on AI11-AI14.., 6-9 S-Video pairs */
int go7007_set_input_mode(go7007_t *g, int mode)
{
    if (g->adv) /* ADV7180 INSEL: 0-5 composite AIN1-6, 6-8 S-Video AIN1/2, 3/4, 5/6 */
        return rmw(g, 0x00, 0xf0, (uint8_t)(mode & 15));
    int r = rmw(g, 0x02, 0xf0, (uint8_t)(mode & 15));
    return r ? r : rmw(g, 0x09, 0x7f, mode >= 6 ? 0x80 : 0);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* which: 0 brightness, 1 contrast, 2 hue, 3 saturation (0-255, 128 = default), as dvc100 */
int go7007_set_picture(go7007_t *g, int which, int v)
{
    if (g->adv) {
        switch (which) {
        case 0: return dw(g, 0x0a, (uint8_t)(int8_t)clampi(v - 128, -128, 127)); /* signed, 0 = default */
        case 1: return dw(g, 0x08, (uint8_t)clampi(v, 0, 255));
        case 2: return dw(g, 0x0b, (uint8_t)(int8_t)clampi(128 - v, -128, 127)); /* signed, inverted */
        case 3: {
            int r = dw(g, 0xe3, (uint8_t)clampi(v, 0, 255));
            return r ? r : dw(g, 0xe4, (uint8_t)clampi(v, 0, 255));
        }
        }
        return 0;
    }
    switch (which) {
    case 0: return dw(g, 0x0a, (uint8_t)clampi(v, 0, 255));
    case 1: return dw(g, 0x0b, (uint8_t)clampi(v * 0x40 / 128, 0, 127));
    case 2: return dw(g, 0x0d, (uint8_t)(int8_t)clampi(v - 128, -128, 127));
    case 3: return dw(g, 0x0c, (uint8_t)clampi(v * 0x40 / 128, 0, 127));
    }
    return 0;
}

int go7007_decoder_status(go7007_t *g, uint8_t *status)
{
    uint8_t s = 0;
    int r = dr(g, g->adv ? 0x10 : 0x1f, &s);
    if (g->adv) /* STATUS1: bit 0 in lock, bits 6-4 detected standard: 0 NTSC, 1 NTSC-4.43, 2 PAL-M, 3 PAL-60, 7 SECAM-525 */
        *status = (uint8_t)((s & 1) | ((((s >> 4) & 7) <= 3 || ((s >> 4) & 7) == 7) ? 0x20 : 0));
    else /* SAA7115 0x1f: bit 6 (HLCK) clear = horizontal lock, bit 5 set = 60 Hz */
        *status = (uint8_t)((s & 0x40 ? 0 : 1) | (s & 0x20));
    return r;
}

int go7007_start(go7007_t *g, const uint8_t *tmpl, size_t tmpl_len)
{
    uint8_t *fw;
    int fl, n = 0, v, d, r;
    if (go7007_build_mjpeg_ntsc(tmpl, tmpl_len, &fw, &fl) < 0)
        return LIBUSB_ERROR_INVALID_PARAM;
    r = libusb_bulk_transfer(g->h, EP_FW_OUT, fw, fl, &n, 2000);
    free(fw);
    if (r < 0)
        return r;
    g->state = ST_DATA;
    g->flen = 0;
    g->started = 0;
    r = read_interrupt(g, &v, &d, 5000);
    if (getenv("GO7007_DEBUG"))
        fprintf(stderr, "go7007: interrupt after encode firmware: %s value %04x data %04x\n", r ? libusb_strerror(r) : "ok", v, d);
    return r;
}

static void put(go7007_t *g, uint8_t b)
{
    if (!g->started)
        return;
    if (g->flen == g->fcap) {
        size_t nc = g->fcap ? g->fcap * 2 : 1 << 16;
        uint8_t *nf = realloc(g->frame, nc);
        if (!nf)
            return;
        g->frame = nf;
        g->fcap = nc;
    }
    g->frame[g->flen++] = b;
}

/* Same state machine as go7007_parse_video_stream for MJPEG: the encoder escapes 00 and FF runs and
 * adds its own 00 00 01 xx chunks (timestamp F5, VBI F6), and a frame ends where the next FF D8 starts. */
void go7007_feed(go7007_t *g, const uint8_t *buf, size_t len, go7007_frame_fn fn, void *ctx)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t c = buf[i];
        switch (g->state) {
        case ST_DATA:
            if (c == 0x00)
                g->state = ST_00;
            else if (c == 0xff)
                g->state = ST_FF;
            else
                put(g, c);
            break;
        case ST_00:
            if (c == 0x00) {
                g->state = ST_00_00;
            } else if (c == 0xff) {
                put(g, 0);
                g->state = ST_FF;
            } else {
                put(g, 0);
                put(g, c);
                g->state = ST_DATA;
            }
            break;
        case ST_00_00:
            if (c == 0x00) {
                put(g, 0);
            } else if (c == 0x01) {
                g->state = ST_00_00_01;
            } else if (c == 0xff) {
                put(g, 0);
                put(g, 0);
                g->state = ST_FF;
            } else {
                put(g, 0);
                put(g, 0);
                put(g, c);
                g->state = ST_DATA;
            }
            break;
        case ST_00_00_01:
            if (c == 0xf5) { /* timestamp: 12 bytes to skip */
                g->skip = 12;
                g->state = ST_UNPARSED;
            } else if (c == 0xf6) { /* VBI: 2-byte length, then that many bytes */
                g->state = ST_VBI_LEN_A;
            } else if (c == 0xff) {
                put(g, 0), put(g, 0), put(g, 1);
                g->state = ST_FF;
            } else { /* includes F8 (motion map), which is never enabled here */
                put(g, 0), put(g, 0), put(g, 1), put(g, c);
                g->state = ST_DATA;
            }
            break;
        case ST_FF:
            if (c == 0x00) {
                put(g, 0xff);
                g->state = ST_00;
            } else if (c == 0xff) {
                put(g, 0xff);
            } else {
                if (c == 0xd8) { /* start of a new JPEG: the previous frame is complete */
                    if (g->started && g->flen && fn)
                        fn(ctx, g->frame, g->flen);
                    g->flen = 0;
                    g->started = 1;
                }
                put(g, 0xff);
                put(g, c);
                g->state = ST_DATA;
            }
            break;
        case ST_VBI_LEN_A:
            g->skip = c << 8;
            g->state = ST_VBI_LEN_B;
            break;
        case ST_VBI_LEN_B:
            g->skip |= c;
            g->state = g->skip > 0 ? ST_UNPARSED : ST_DATA;
            break;
        case ST_UNPARSED:
            if (--g->skip == 0)
                g->state = ST_DATA;
            break;
        }
    }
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
    free(g->frame);
    free(g);
}

/* for tests/test_go7007.c: a parser without a device */
go7007_t *go7007_test_new(void) { return calloc(1, sizeof(struct go7007)); }
