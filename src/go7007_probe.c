/* go7007-probe: boot a DVC170 and read the video decoder's registers. Run it once per plug-in:
 * an interrupted run can leave the device hung until it is replugged. */
#include "go7007.h"

#include <libusb.h>
#include <stdio.h>
#include <stdlib.h>

static int load(const char *path, uint8_t **buf, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    *buf = malloc(1 << 17);
    *len = *buf ? fread(*buf, 1, 1 << 17, f) : 0;
    fclose(f);
    return *len ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: go7007-probe go7007fw.bin\n");
        return 2;
    }
    uint8_t *fw;
    size_t fwlen;
    if (load(argv[1], &fw, &fwlen)) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    go7007_t *g;
    int r = go7007_open(&g, 0, 0);
    if (r) {
        fprintf(stderr, "open: %s\n", libusb_strerror(r));
        return 1;
    }
    if ((r = go7007_boot(g, fw, fwlen))) {
        fprintf(stderr, "boot: %s (unplug and replug the device before trying again)\n", libusb_strerror(r));
        go7007_close(g);
        return 1;
    }
    puts("booted");
    /* 7-bit addresses of SAA7113 (0x25, 0x24), SAA7115 (0x25, 0x24, 0x20 on the Matrix II) and TW9903/5 (0x44, 0x45) */
    static const uint8_t cand[] = {0x20, 0x21, 0x24, 0x25, 0x44, 0x45};
    for (size_t i = 0; i < sizeof cand; i++) {
        uint8_t v;
        if (go7007_i2c_read(g, cand[i], 0x00, &v) == 0)
            printf("i2c 0x%02x responds, reg 0x00 = 0x%02x\n", cand[i], v);
        else
            printf("i2c 0x%02x: no answer\n", cand[i]);
    }
    go7007_close(g);
    return 0;
}
