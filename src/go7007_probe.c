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
    uint16_t gp[3] = {0xffff, 0xffff, 0xffff};
    for (int k = 0; k < 3; k++)
        go7007_read_addr(g, (uint16_t)(0x3c80 + k), &gp[k]);
    printf("gpio 0x3c80 = %04x, 0x3c81 = %04x, 0x3c82 = %04x\n", gp[0], gp[1], gp[2]);
    /* The bus read has no NACK flag: an empty address reads 0xff, so only other values mean a device. */
    for (int a = 0x08; a < 0x78; a++) {
        uint8_t v;
        if (go7007_i2c_read(g, (uint8_t)a, 0x00, &v) || v == 0xff)
            continue;
        printf("i2c 0x%02x: reg 0x00 = 0x%02x; regs 0x00-0x1f:", a, v);
        for (int reg = 0; reg < 0x20; reg++)
            printf(" %02x", go7007_i2c_read(g, (uint8_t)a, (uint8_t)reg, &v) ? 0xee : v);
        putchar('\n');
    }
    puts("scan done");
    go7007_close(g);
    return 0;
}
