#include "dvc170.h"

#include <string.h>

#if DVC170_SUPPORTED

#include "go7007.h"
#include "go7007_blobs.h"
#include "mjpeg.h"

#include <libusb.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define FRAME_W 720
#define FRAME_H 480
#define NUM_PICTURES 4

struct dvc170 {
    go7007_t *g;
    pthread_mutex_t lock; /* the control calls (I2C over the interrupt channel) come from the GUI thread */
    int fresh;            /* just booted: the encoder is idle */
    int svideo;
    int pic[NUM_PICTURES];
    int decoder_ready;
    /* video */
    pthread_t vthread;
    int vstarted;
    volatile int vquit;
    dvc100_frame_cb frame_cb;
    void *frame_user;
    mjpeg_t *mj;
    uint8_t *frame;
    uint64_t seq;
    unsigned long bad_frames;
    /* audio */
    pthread_t athread;
    int astarted;
    volatile int aquit;
    dvc100_audio_cb audio_cb;
    void *audio_user;
};

int dvc170_open(dvc170_t **out)
{
    dvc170_t *d = calloc(1, sizeof *d);
    if (!d)
        return DVC100_ERR_NO_MEMORY;
    int r = go7007_open(&d->g, 0, 0);
    if (r) {
        free(d);
        return r == LIBUSB_ERROR_NO_DEVICE ? DVC100_ERR_NO_DEVICE : r;
    }
    pthread_mutex_init(&d->lock, NULL);
    for (int i = 0; i < NUM_PICTURES; i++)
        d->pic[i] = -1;
    *out = d;
    return 0;
}

void dvc170_close(dvc170_t *d)
{
    if (!d)
        return;
    dvc170_audio_stop(d);
    dvc170_stop(d);
    go7007_close(d->g);
    pthread_mutex_destroy(&d->lock);
    mjpeg_free(d->mj);
    free(d->frame);
    free(d);
}

static void apply_picture(dvc170_t *d)
{
    for (int i = 0; i < NUM_PICTURES; i++)
        if (d->pic[i] >= 0)
            go7007_set_picture(d->g, i, d->pic[i]);
}

/* boot (unless the encoder is already idle after a boot), then the decoder, input and picture controls */
static int prepare(dvc170_t *d)
{
    int r;
    if (!d->fresh) {
        if ((r = go7007_boot(d->g, go7007_boot_image, go7007_boot_image_len)))
            return r;
        d->fresh = 1;
    }
    if ((r = go7007_init_decoder(d->g)))
        return r;
    go7007_set_input(d->g, d->svideo);
    apply_picture(d);
    d->decoder_ready = 1;
    return 0;
}

int dvc170_init(dvc170_t *d, dvc100_input_t input)
{
    d->svideo = input == DVC100_INPUT_SVIDEO;
    pthread_mutex_lock(&d->lock);
    int r = prepare(d);
    pthread_mutex_unlock(&d->lock);
    return r;
}

void dvc170_info(dvc170_t *d, dvc100_info_t *info)
{
    uint8_t s = 0, ver = 0;
    memset(info, 0, sizeof *info);
    pthread_mutex_lock(&d->lock);
    if (d->decoder_ready) {
        go7007_decoder_status(d->g, &s);
        go7007_i2c_read(d->g, 0x21, 0x00, &ver);
    }
    pthread_mutex_unlock(&d->lock);
    info->decoder_addr = 0x42;
    info->decoder_ver = ver;
    /* reported in the SAA7113 layout the apps read: bit 0 locked, bit 5 60 Hz */
    info->decoder_status = (uint8_t)((s & 0x40 ? 0 : 1) | (s & 0x20));
}

int dvc170_set_input(dvc170_t *d, dvc100_input_t input)
{
    d->svideo = input == DVC100_INPUT_SVIDEO;
    if (!d->decoder_ready)
        return 0;
    pthread_mutex_lock(&d->lock);
    int r = go7007_set_input(d->g, d->svideo);
    pthread_mutex_unlock(&d->lock);
    return r;
}

int dvc170_set_picture(dvc170_t *d, int which, int v)
{
    if (which < 0 || which >= NUM_PICTURES)
        return 0;
    d->pic[which] = v;
    if (!d->decoder_ready)
        return 0;
    pthread_mutex_lock(&d->lock);
    int r = go7007_set_picture(d->g, which, v);
    pthread_mutex_unlock(&d->lock);
    return r;
}

/* ---- video ---- */

static void on_jpeg(void *ctx, const uint8_t *jpeg, size_t len)
{
    dvc170_t *d = ctx;
    int w = 0, h = 0;
    const uint8_t *yuyv;
    if (mjpeg_decode_yuyv(d->mj, jpeg, len, &w, &h, &yuyv)) {
        d->bad_frames++;
        return;
    }
    const uint8_t *src = yuyv;
    if (w != FRAME_W || h != FRAME_H) { /* anything else is put on a black 720x480 canvas */
        int sw = (w + 1) & ~1;
        for (size_t i = 0; i < (size_t)FRAME_W * FRAME_H; i++)
            memcpy(d->frame + i * 2, "\x10\x80", 2);
        for (int y = 0; y < h && y < FRAME_H; y++)
            memcpy(d->frame + (size_t)y * FRAME_W * 2, yuyv + (size_t)y * sw * 2,
                   (size_t)(w < FRAME_W ? w : FRAME_W) * 2);
        src = d->frame;
    } else {
        memcpy(d->frame, yuyv, (size_t)FRAME_W * FRAME_H * 2);
        src = d->frame;
    }
    dvc100_frame_t f = {.data = src, .width = FRAME_W, .height = FRAME_H, .sequence = d->seq++, .top_field_first = 0};
    d->frame_cb(&f, d->frame_user);
}

static void *video_thread(void *arg)
{
    dvc170_t *d = arg;
    enum { BUF = 65536 };
    uint8_t *buf = malloc(BUF);
    if (!buf)
        return NULL;
    while (!d->vquit) {
        int got = 0;
        int r = go7007_read_video(d->g, buf, BUF, &got, 200);
        if (got > 0)
            go7007_feed(d->g, buf, (size_t)got, on_jpeg, d);
        else if (r && r != LIBUSB_ERROR_TIMEOUT)
            break; /* unplugged or the pipe stalled */
    }
    free(buf);
    return NULL;
}

int dvc170_start(dvc170_t *d, dvc100_frame_cb cb, void *user)
{
    int r;
    if (d->vstarted)
        return 0;
    if (!d->mj && !(d->mj = mjpeg_new()))
        return DVC100_ERR_NO_MEMORY;
    if (!d->frame && !(d->frame = malloc((size_t)FRAME_W * FRAME_H * 2)))
        return DVC100_ERR_NO_MEMORY;
    d->frame_cb = cb;
    d->frame_user = user;
    d->seq = 0;
    pthread_mutex_lock(&d->lock);
    r = d->fresh && d->decoder_ready ? 0 : prepare(d);
    if (!r)
        r = go7007_start(d->g, go7007_encode_template, go7007_encode_template_len);
    d->fresh = 0; /* the encoder runs until the next boot, even if the start failed half way */
    pthread_mutex_unlock(&d->lock);
    if (r)
        return r;
    d->vquit = 0;
    if (pthread_create(&d->vthread, NULL, video_thread, d))
        return DVC100_ERR_NO_MEMORY;
    d->vstarted = 1;
    return 0;
}

void dvc170_stop(dvc170_t *d)
{
    if (d->vstarted) {
        d->vquit = 1;
        pthread_join(d->vthread, NULL);
        d->vstarted = 0;
    }
    if (!d->fresh && d->g) {
        /* booting again is the only way to stop the encoder; the decoder keeps its setup */
        pthread_mutex_lock(&d->lock);
        if (go7007_boot(d->g, go7007_boot_image, go7007_boot_image_len) == 0)
            d->fresh = 1;
        pthread_mutex_unlock(&d->lock);
    }
}

/* ---- audio: 16-bit stereo PCM on endpoint 0x88 (48 kHz, set by the board description) ---- */

static void *audio_thread(void *arg)
{
    dvc170_t *d = arg;
    enum { BUF = 8192 };
    uint8_t *buf = malloc(BUF);
    int16_t *s = malloc(BUF);
    int swap = getenv("DVC170_AUDIO_SWAP") != NULL;
    if (!buf || !s) {
        free(buf);
        free(s);
        return NULL;
    }
    while (!d->aquit) {
        int got = 0;
        int r = go7007_read_audio(d->g, buf, BUF, &got, 100);
        if (got >= 4) {
            got &= ~3;
            for (int i = 0; i < got / 2; i++) {
                uint8_t lo = buf[2 * i], hi = buf[2 * i + 1];
                s[i] = (int16_t)(swap ? (lo << 8 | hi) : (hi << 8 | lo)); /* little-endian unless swapped */
            }
            d->audio_cb(s, got / 4, d->audio_user);
        } else if (r && r != LIBUSB_ERROR_TIMEOUT) {
            break;
        }
    }
    free(buf);
    free(s);
    return NULL;
}

int dvc170_audio_start(dvc170_t *d, dvc100_audio_cb cb, void *user, int *rate)
{
    if (d->astarted)
        return 0;
    d->audio_cb = cb;
    d->audio_user = user;
    d->aquit = 0;
    if (pthread_create(&d->athread, NULL, audio_thread, d))
        return DVC100_ERR_NO_MEMORY;
    d->astarted = 1;
    if (rate)
        *rate = 48000;
    return 0;
}

void dvc170_audio_stop(dvc170_t *d)
{
    if (!d->astarted)
        return;
    d->aquit = 1;
    pthread_join(d->athread, NULL);
    d->astarted = 0;
}

#else /* DVC170_SUPPORTED */

int dvc170_open(dvc170_t **out) { (void)out; return DVC100_ERR_NO_DEVICE; }
void dvc170_close(dvc170_t *d) { (void)d; }
int dvc170_init(dvc170_t *d, dvc100_input_t i) { (void)d; (void)i; return DVC100_ERR_NO_DEVICE; }
void dvc170_info(dvc170_t *d, dvc100_info_t *info) { (void)d; memset(info, 0, sizeof *info); }
int dvc170_set_input(dvc170_t *d, dvc100_input_t i) { (void)d; (void)i; return 0; }
int dvc170_set_picture(dvc170_t *d, int w, int v) { (void)d; (void)w; (void)v; return 0; }
int dvc170_start(dvc170_t *d, dvc100_frame_cb cb, void *u) { (void)d; (void)cb; (void)u; return DVC100_ERR_NO_DEVICE; }
void dvc170_stop(dvc170_t *d) { (void)d; }
int dvc170_audio_start(dvc170_t *d, dvc100_audio_cb cb, void *u, int *r) { (void)d; (void)cb; (void)u; (void)r; return DVC100_ERR_NO_DEVICE; }
void dvc170_audio_stop(dvc170_t *d) { (void)d; }

#endif
