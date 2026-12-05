/* Offline checks for the GO7007 pieces that need no device. Usage: test_go7007 [go7007tv.bin]
 * (the firmware-assembly check runs only when the linux-firmware template is given). */
#include "../src/go7007.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int go7007_build_mjpeg_ntsc(const uint8_t *tmpl, size_t tmpl_len, uint8_t **fw, int *fwlen);

static int nframes;
static size_t lens[8];
static uint8_t frames[8][64];
static void on_frame(void *ctx, const uint8_t *j, size_t n)
{
    (void)ctx;
    if (nframes < 8 && n <= 64) {
        memcpy(frames[nframes], j, n);
        lens[nframes] = n;
    }
    nframes++;
}

int main(int argc, char **argv)
{
    /* parser: bytes before the first FF D8 are dropped, a 00 00 01 F5 chunk (12 bytes) is cut out, every other
     * byte passes through unchanged, and a frame is delivered when the next FF D8 starts */
    extern struct go7007 *go7007_test_new(void);
    go7007_t *g = go7007_test_new();
    uint8_t in[] = {0x11, 0x22,
                    0xff, 0xd8, 0xaa, 0xff, 0x00, 0xbb, 0x00, 0xff, 0xcc, /* frame 1 body with FF 00 and 00 FF */
                    0x00, 0x00, 0x01, 0xf5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, /* timestamp chunk */
                    0xdd,
                    0xff, 0xd8, 0xee}; /* second frame starts: frame 1 is complete */
    go7007_feed(g, in, sizeof in, on_frame, NULL);
    const uint8_t want[] = {0xff, 0xd8, 0xaa, 0xff, 0x00, 0xbb, 0x00, 0xff, 0xcc, 0xdd};
    assert(nframes == 1);
    assert(lens[0] == sizeof want && !memcmp(frames[0], want, sizeof want));
    puts("parser ok");

    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        assert(f);
        static uint8_t tmpl[1 << 20];
        size_t tl = fread(tmpl, 1, sizeof tmpl, f);
        fclose(f);
        uint8_t *fw;
        int fl;
        assert(go7007_build_mjpeg_ntsc(tmpl, tl, &fw, &fl) == 0);
        printf("encode firmware: %d bytes\n", fl);
        assert(fl > 4096 && fl < 128 * 1024 && fl % 2 == 0);
        free(fw);
        puts("firmware assembly ok");
    }
    return 0;
}
