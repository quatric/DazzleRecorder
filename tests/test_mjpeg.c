/* Checks the MJPEG decoder against what Pillow decodes the same files to (tools/gen_mjpeg_testdata.py).
 * Usage: test_mjpeg tests/data */
#include "../src/mjpeg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n);
    if (b && fread(b, 1, *n, f) != *n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    return b;
}

static int check(const char *dir, const char *name, int w, int h, int gray)
{
    char p[512];
    size_t jl, rl;
    snprintf(p, sizeof p, "%s/%s.jpg", dir, name);
    uint8_t *jpg = slurp(p, &jl);
    snprintf(p, sizeof p, "%s/%s.ref", dir, name);
    uint8_t *ref = slurp(p, &rl);
    if (!jpg || !ref) {
        printf("%s: missing test data\n", name);
        return 1;
    }
    mjpeg_t *m = mjpeg_new();
    int gw = 0, gh = 0;
    const uint8_t *yuyv;
    int r = mjpeg_decode_yuyv(m, jpg, jl, &gw, &gh, &yuyv);
    if (r || gw != w || gh != h) {
        printf("%s: decode returned %d, size %dx%d (want %dx%d)\n", name, r, gw, gh, w, h);
        return 1;
    }
    int ow = (w + 1) & ~1, ymax = 0;
    double csum = 0;
    long cn = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *o = yuyv + ((size_t)y * ow + (size_t)x) * 2;
            int Y = o[0], dy;
            const uint8_t *rp = ref + ((size_t)y * w + x) * (gray ? 1 : 3);
            dy = abs(Y - rp[0]);
            if (dy > ymax)
                ymax = dy;
            if (!gray && !(x & 1)) {
                const uint8_t *pair = yuyv + ((size_t)y * ow + (size_t)x) * 2;
                csum += abs(pair[1] - rp[1]) + abs(pair[3] - rp[2]);
                cn += 2;
            }
        }
    double cmean = cn ? csum / (double)cn : 0;
    int bad = ymax > 3 || cmean > 4.0;
    printf("%-8s %dx%d  luma max error %d, chroma mean error %.2f  %s\n", name, w, h, ymax, cmean, bad ? "FAIL" : "ok");
    mjpeg_free(m);
    free(jpg);
    free(ref);
    return bad;
}

int main(int argc, char **argv)
{
    const char *d = argc > 1 ? argv[1] : "tests/data";
    int bad = 0;
    bad += check(d, "c420", 64, 48, 0);
    bad += check(d, "c422", 64, 48, 0);
    bad += check(d, "c444", 64, 48, 0);
    bad += check(d, "odd420", 50, 34, 0);
    bad += check(d, "gray", 40, 24, 1);
    bad += check(d, "rst422", 64, 48, 0);
    /* damaged input must be refused, not crash */
    mjpeg_t *m = mjpeg_new();
    uint8_t junk[64] = {0xff, 0xd8, 0xff, 0xdb, 0x00, 0x05, 0, 1, 2, 0xff, 0xd9};
    int w, h;
    const uint8_t *o;
    if (mjpeg_decode_yuyv(m, junk, sizeof junk, &w, &h, &o) == 0) {
        puts("junk accepted: FAIL");
        bad++;
    }
    mjpeg_free(m);
    puts(bad ? "mjpeg: FAILED" : "mjpeg: all tests passed");
    return bad != 0;
}
