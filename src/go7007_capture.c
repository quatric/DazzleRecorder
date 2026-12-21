/* go7007-capture: record MJPEG from a DVC170 (NTSC composite) into a file of concatenated JPEGs.
 * usage: go7007-capture go7007fw.bin go7007tv.bin seconds out.mjpeg
 * Run it once per plug-in. It resets the encoder when it finishes. */
#include "go7007.h"

#include <libusb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static volatile sig_atomic_t stop;
static void on_sig(int s)
{
    (void)s;
    stop = 1;
}

static uint8_t *load(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *b = malloc(1 << 20);
    *len = b ? fread(b, 1, 1 << 20, f) : 0;
    fclose(f);
    if (!*len) {
        free(b);
        return NULL;
    }
    return b;
}

struct sink {
    FILE *f;
    unsigned frames;
    size_t bytes;
};
static void on_frame(void *ctx, const uint8_t *jpeg, size_t len)
{
    struct sink *s = ctx;
    fwrite(jpeg, 1, len, s->f);
    s->frames++;
    s->bytes += len;
}

#define STEP(call, what)                                                                                               \
    do {                                                                                                               \
        int r_ = (call);                                                                                               \
        if (r_) {                                                                                                      \
            fprintf(stderr, "%s: %s\n", what, libusb_strerror(r_));                                                    \
            goto fail;                                                                                                 \
        }                                                                                                              \
    } while (0)

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: go7007-capture go7007fw.bin go7007tv.bin seconds out.mjpeg\n");
        return 2;
    }
    size_t bl, tl;
    uint8_t *boot = load(argv[1], &bl), *tmpl = load(argv[2], &tl);
    int secs = atoi(argv[3]);
    struct sink sink = {fopen(argv[4], "wb"), 0, 0};
    if (!boot || !tmpl || !sink.f || secs < 1) {
        fprintf(stderr, "cannot read inputs or open the output\n");
        return 2;
    }
    signal(SIGINT, on_sig);
    go7007_t *g = NULL;
    STEP(go7007_open(&g, 0, 0), "open");
    STEP(go7007_boot(g, boot, bl), "boot (replug the device and try again)");
    puts("booted");
    STEP(go7007_init_decoder(g), "decoder setup");
    uint8_t s1f = 0;
    go7007_decoder_status(g, &s1f);
    printf("decoder %s: %s, %s\n", go7007_decoder_is_adv7180(g) ? "ADV7180" : "SAA7115",
           s1f & 1 ? "locked" : "no signal", s1f & 0x20 ? "60 Hz" : "50 Hz");
    { /* read back what the decoder setup should have written: 02=00 09=53 80=20 83=01 85=20 87=01 */
        static const uint8_t regs[] = {0x02, 0x09, 0x80, 0x83, 0x85, 0x87, 0x88, 0xcc, 0xcd, 0xce, 0xcf};
        printf("decoder readback:");
        for (size_t i = 0; i < sizeof regs; i++) {
            uint8_t v = 0xee;
            go7007_i2c_read(g, 0x21, regs[i], &v);
            printf(" %02x=%02x", regs[i], v);
        }
        putchar('\n');
    }
    STEP(go7007_start(g, tmpl, tl), "start encoder");
    puts("encoding");
    static uint8_t buf[16384];
    time_t end = time(NULL) + secs;
    unsigned long raw = 0, audio = 0;
    static uint8_t abuf[4096];
    while (!stop && time(NULL) < end) {
        int ag = 0;
        go7007_read_audio(g, abuf, sizeof abuf, &ag, 50); /* is anything flowing on the audio endpoint? */
        audio += (unsigned long)ag;
        int got = 0, r = go7007_read_video(g, buf, sizeof buf, &got, 1000);
        if (got > 0) {
            raw += (unsigned long)got;
            go7007_feed(g, buf, (size_t)got, on_frame, &sink);
        } else if (r && r != LIBUSB_ERROR_TIMEOUT) {
            fprintf(stderr, "video read: %s\n", libusb_strerror(r));
            break;
        }
    }
    printf("audio endpoint: %lu bytes\n", audio);
    printf("%lu bytes read, %u frames, %zu JPEG bytes written\n", raw, sink.frames, sink.bytes);
    go7007_boot(g, boot, bl); /* resets the encoder, the only way to stop it */
    go7007_close(g);
    fclose(sink.f);
    return sink.frames ? 0 : 1;
fail:
    go7007_close(g);
    fclose(sink.f);
    return 1;
}
