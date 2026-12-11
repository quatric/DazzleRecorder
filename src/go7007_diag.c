/* go7007-diag: staged self-test for a silver Dazzle DVC170 (WIS GO7007SB). Every stage prints PASS / FAIL /
 * SKIP, and the whole run is also written to a report file that can be sent back for analysis.
 *
 *   go7007-diag [seconds [report.txt]]
 *
 * It uses the firmware built into the apps. Run it ONCE per plug-in: after any run (even a failed
 * one) unplug the device, wait a few seconds and plug it in again. Plug a video source into the composite
 * input first (colour bars, a camera, a VCR with a tape playing) so that the signal stage means something. */
#include "go7007.h"
#include "go7007_blobs.h"
#include "mjpeg.h"

#include <libusb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

static FILE *rep;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
    if (rep) {
        va_start(ap, fmt);
        vfprintf(rep, fmt, ap);
        va_end(ap);
        fflush(rep);
    }
}

#define MAXSTAGE 16
static const char *stage_name[MAXSTAGE], *stage_res[MAXSTAGE];
static int nstage, nfail;

static void result(const char *name, const char *res, const char *why)
{
    say("[%s] %s%s%s\n\n", res, name, why && *why ? ": " : "", why ? why : "");
    if (nstage < MAXSTAGE) {
        stage_name[nstage] = name;
        stage_res[nstage++] = res;
    }
    if (!strcmp(res, "FAIL"))
        nfail++;
}

/* the decoding half of the app path: every JPEG the stream parser delivers goes through the real decoder */
static struct {
    mjpeg_t *mj;
    unsigned frames, ok, bad;
    int w, h;
    unsigned meany;
    int saved;
    size_t minlen, maxlen;
} fs;

static void on_frame(void *ctx, const uint8_t *jpeg, size_t len)
{
    (void)ctx;
    fs.frames++;
    if (!fs.minlen || len < fs.minlen)
        fs.minlen = len;
    if (len > fs.maxlen)
        fs.maxlen = len;
    /* the encoder's first frame is a startup glitch (ghost image, dark bands), so keep the third, or the last if fewer arrive */
    if (fs.frames <= 3) {
        fs.saved = 1;
        FILE *f = fopen("go7007-frame.jpg", "wb");
        if (f) {
            fwrite(jpeg, 1, len, f);
            fclose(f);
        }
    }
    int w, h;
    const uint8_t *yuyv;
    if (mjpeg_decode_yuyv(fs.mj, jpeg, len, &w, &h, &yuyv)) {
        fs.bad++;
        return;
    }
    if (!fs.ok) {
        unsigned long sum = 0;
        for (long i = 0; i < (long)((w + 1) & ~1) * h; i++)
            sum += yuyv[i * 2];
        fs.meany = (unsigned)(sum / ((unsigned long)((w + 1) & ~1) * h));
    }
    fs.ok++;
    fs.w = w;
    fs.h = h;
}

static void hexdump(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i += 16) {
        say("    %04zx ", i);
        for (size_t j = i; j < i + 16 && j < n; j++)
            say(" %02x", b[j]);
        say("\n");
    }
}

/* Stage 1: what the operating system shows us, without opening anything */
static int stage_usb(void)
{
    libusb_context *ctx;
    libusb_device **list;
    int found = 0, other = 0;
    if (libusb_init(&ctx) < 0) {
        result("usb enumeration", "FAIL", "libusb_init failed");
        return 0;
    }
    ssize_t n = libusb_get_device_list(ctx, &list);
    say("libusb %d.%d.%d, %zd USB devices visible\n", libusb_get_version()->major, libusb_get_version()->minor,
        libusb_get_version()->micro, n);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) < 0 || dd.idVendor != 0x2304)
            continue; /* 2304 = Pinnacle */
        say("  Pinnacle device %04x:%04x  bus %d addr %d  speed %d  bcdUSB %x  bcdDevice %x\n", dd.idVendor, dd.idProduct,
            libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]), libusb_get_device_speed(list[i]),
            dd.bcdUSB, dd.bcdDevice);
        if (dd.idProduct == 0x021e || dd.idProduct == 0x021d || dd.idProduct == 0x021b)
            found++;
        else
            other++;
        struct libusb_config_descriptor *cd;
        if (libusb_get_active_config_descriptor(list[i], &cd) < 0)
            continue;
        for (int k = 0; k < cd->bNumInterfaces; k++)
            for (int a = 0; a < cd->interface[k].num_altsetting; a++) {
                const struct libusb_interface_descriptor *id = &cd->interface[k].altsetting[a];
                say("    interface %d alt %d class %02x, endpoints:", id->bInterfaceNumber, id->bAlternateSetting,
                    id->bInterfaceClass);
                for (int e = 0; e < id->bNumEndpoints; e++)
                    say(" %02x(%s,%d)", id->endpoint[e].bEndpointAddress,
                        (id->endpoint[e].bmAttributes & 3) == 2 ? "bulk" : "other", id->endpoint[e].wMaxPacketSize);
                say("\n");
            }
        libusb_free_config_descriptor(cd);
    }
    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    say("expected for a DVC170: 2304:021e, endpoints 02 84 86 88, all bulk 512 bytes at high speed (speed 3)\n");
    if (found)
        result("usb enumeration", "PASS", "");
    else if (other)
        result("usb enumeration", "FAIL", "a Pinnacle device is present but not 021e/021d/021b: send these lines");
    else
        result("usb enumeration", "FAIL", "no Pinnacle device. Cable, port, a USB hub, or the driver of another OS claims it");
    return found;
}

static const char *describe(int r)
{
    switch (r) {
    case LIBUSB_ERROR_ACCESS: return "permission denied (Linux: udev rule or run as root; Windows: install the WinUSB/libusbK driver with Zadig)";
    case LIBUSB_ERROR_BUSY: return "another driver or program owns the device";
    case LIBUSB_ERROR_NO_DEVICE: return "device not found or it vanished (hung: replug)";
    case LIBUSB_ERROR_TIMEOUT: return "timed out (device hung: replug)";
    case LIBUSB_ERROR_NOT_SUPPORTED: return "operation not supported (wrong driver bound)";
    default: return "";
    }
}

#ifndef _WIN32
/* a stalled USB transfer must not leave a half-written report: say where it stopped and exit */
static void on_alarm(int sig)
{
    static const char m[] = "\n[HANG] no progress for 90 s (USB stall or the device stopped answering). Unplug and replug it.\n";
    (void)sig;
    if (write(1, m, sizeof m - 1) < 0) {}
    if (rep && write(fileno(rep), m, sizeof m - 1) < 0) {}
    _exit(3);
}
#endif

int main(int argc, char **argv)
{
    if (argc > 5 || (argc > 1 && atoi(argv[1]) < 1)) {
        fprintf(stderr, "usage: go7007-diag [seconds [report.txt [go7007fw.bin [go7007tv.bin]]]]\n");
        return 2;
    }
    int secs = argc > 1 ? atoi(argv[1]) : 5;
    const char *repname = argc > 2 ? argv[2] : "go7007-diag-report.txt";
    rep = fopen(repname, "w");
#ifndef _WIN32
    signal(SIGALRM, on_alarm);
    alarm(90);
#endif
#ifdef _WIN32
    _putenv("GO7007_DEBUG=1");
#else
    setenv("GO7007_DEBUG", "1", 1);
#endif
    say("go7007-diag (DVC170 staged self-test, DazzleRecorder %s)\n", APP_VERSION);
    say("report file: %s\n\n", rep ? repname : "(cannot write)");

    /* the same firmware the apps use */
    const uint8_t *boot = go7007_boot_image, *tmpl = go7007_encode_template;
    size_t bl = go7007_boot_image_len, tl = go7007_encode_template_len;
    /* optional files replace the built-in ones, e.g. the boot image of the Windows driver */
    for (int k = 3; k < argc && k < 5; k++) {
        FILE *f = fopen(argv[k], "rb");
        uint8_t *b = malloc(1 << 20);
        size_t n = f && b ? fread(b, 1, 1 << 20, f) : 0;
        if (f)
            fclose(f);
        if (!n) {
            say("cannot read %s\n", argv[k]);
            return 2;
        }
        if (k == 3)
            boot = b, bl = n;
        else
            tmpl = b, tl = n;
        say("using %s instead of the built-in %s\n", argv[k], k == 3 ? "boot image" : "encode template");
    }
    say("boot image: %zu bytes, encode template: %zu bytes\n\n", bl, tl);

    say("== 1. USB enumeration ==\n");
    if (!stage_usb())
        goto summary;

    say("== 2. open and claim interface 0 ==\n");
    go7007_t *g = NULL;
    int r = go7007_open(&g, 0, 0);
    if (r) {
        say("open returned %d (%s) %s\n", r, libusb_strerror(r), describe(r));
        result("open", "FAIL", libusb_strerror(r));
        goto summary;
    }
    result("open", "PASS", "");

    say("== 3. boot (HPI reset, wait 0x55aa, upload image, wait 0x5a5a) ==\n");
    if ((r = go7007_boot(g, boot, bl))) {
        say("boot returned %d (%s) %s\n", r, libusb_strerror(r), describe(r));
        say("the last 'go7007 boot:' line above is the step that failed. Expected values: 55aa then 5a5a\n");
        result("boot", "FAIL", libusb_strerror(r));
        go7007_close(g);
        goto summary;
    }
    result("boot", "PASS", "");

    say("== 4. encoder registers and I2C bus scan ==\n");
    uint16_t gp[3] = {0xffff, 0xffff, 0xffff};
    int gpok = 1;
    for (int k = 0; k < 3; k++)
        if (go7007_read_addr(g, (uint16_t)(0x3c80 + k), &gp[k]))
            gpok = 0;
    say("gpio 0x3c80=%04x 0x3c81=%04x 0x3c82=%04x   (a working DVC170 gave 00ff 003f 0000)\n", gp[0], gp[1], gp[2]);
    int ndev = 0, have21 = 0;
    for (int a = 0x08; a < 0x78; a++) {
        uint8_t v;
        if (go7007_i2c_read(g, (uint8_t)a, 0x00, &v) || v == 0xff)
            continue;
        ndev++;
        if (a == 0x21)
            have21 = 1;
        say("i2c 0x%02x answers; regs 0x00-0x1f:", a);
        for (int reg = 0; reg < 0x20; reg++)
            say(" %02x", go7007_i2c_read(g, (uint8_t)a, (uint8_t)reg, &v) ? 0xee : v);
        say("\n");
    }
    say("expected: one device at 0x21, the decoder; 00 c8 04 0c 45 00 02 7f 80 80 ... are ADV7180 reset values\n");
    if (!gpok)
        result("encoder registers", "FAIL", "HPI register reads fail");
    else if (!have21 && ndev)
        result("i2c scan", "FAIL", "devices answer, but not the SAA7115 at 0x21: this unit has a different decoder, send the report");
    else if (!have21)
        result("i2c scan", "FAIL", "nothing answers on the I2C bus (a different board revision?)");
    else
        result("i2c scan", "PASS", "");

    say("== 5. decoder setup ==\n");
    int dec_ok = 0;
    if (!have21) {
        result("decoder setup", "SKIP", "no decoder at 0x21");
    } else if ((r = go7007_init_decoder(g))) {
        result("decoder setup", "FAIL", libusb_strerror(r));
    } else {
        /* the same registers go7007_init_decoder writes last: they must read back what was written */
        static const struct chk_t { uint8_t reg, want; } saa[] = {{0x85, 0x20}, {0x87, 0x01}, {0xcc, 0xd0}, {0xcd, 0x02}, {0xce, 0xf8}, {0, 0}},
                                                   adv[] = {{0x00, 0x34}, {0x04, 0xc5}, {0xe6, 0x4f}, {0, 0}};
        const int is_adv = go7007_decoder_is_adv7180(g);
        say("decoder chip: %s\n", is_adv ? "ADV7180 (Analog Devices)" : "SAA7115 (Philips)");
        const struct chk_t *chk = is_adv ? adv : saa;
        int bad = 0;
        for (size_t i = 0; chk[i].want; i++) {
            uint8_t v = 0xee;
            go7007_i2c_read(g, 0x21, chk[i].reg, &v);
            say("  reg 0x%02x = %02x (wrote %02x)%s\n", chk[i].reg, v, chk[i].want, v == chk[i].want ? "" : "  MISMATCH");
            bad += v != chk[i].want;
        }
        dec_ok = !bad;
        result("decoder setup", bad ? "FAIL" : "PASS", bad ? "registers do not hold what was written" : "");
    }

    say("== 6. video signal ==\n");
    if (have21) {
        const int is_adv = go7007_decoder_is_adv7180(g);
        static const struct { int lo, hi; } rng[] = {{0x00, 0x1f}, {0x80, 0x8f}, {0x00, 0x1f}, {0xe0, 0xef}};
        for (size_t k = is_adv ? 2 : 0; k < (is_adv ? 4u : 2u); k++) {
            say("decoder regs 0x%02x-0x%02x after setup:", rng[k].lo, rng[k].hi);
            for (int reg = rng[k].lo; reg <= rng[k].hi; reg++) {
                uint8_t v;
                say(" %02x", go7007_i2c_read(g, 0x21, (uint8_t)reg, &v) ? 0xee : v);
            }
            say("\n");
        }
        /* raw status: SAA7115 0x1e/0x1f; ADV7180 0x10 (bit 0 in lock, bit 2 colour locked, bits 6-4 standard) / 0x13 */
        const uint8_t ra = is_adv ? 0x10 : 0x1e, rb = is_adv ? 0x13 : 0x1f;
        say("raw status 0x%02x/0x%02x and lock, ten readings 100 ms apart:", ra, rb);
        uint8_t st = 0;
        for (int k = 0; k < 10; k++) {
            uint8_t a = 0xee, b = 0xee;
            struct timespec ts = {0, 100 * 1000 * 1000};
            nanosleep(&ts, NULL);
            go7007_i2c_read(g, 0x21, ra, &a);
            go7007_i2c_read(g, 0x21, rb, &b);
            go7007_decoder_status(g, &st);
            say(" %02x/%02x=%s", a, b, st & 1 ? "lock" : "none");
        }
        say("\n");
        if (is_adv) {
            static const char *std[] = {"NTSC-M/J", "NTSC-4.43", "PAL-M", "PAL-60", "PAL-B/G/H/I/D", "SECAM", "PAL-Combination N", "SECAM-525"};
            uint8_t s10 = 0;
            go7007_i2c_read(g, 0x21, 0x10, &s10);
            say("ADV7180 status 0x10=%02x: in lock %s, colour locked %s, standard %s\n", s10, s10 & 1 ? "yes" : "no",
                s10 & 4 ? "yes" : "no", std[(s10 >> 4) & 7]);
        }
        say("lock: %s, standard: %s\n", st & 1 ? "yes" : "NO", st & 0x20 ? "60 Hz" : "50 Hz");
        if (!(st & 1))
            result("video signal", "FAIL", "decoder does not lock: nothing on the composite input, wrong input, or no sync. The encoder test below still runs");
        else if (!(st & 0x20))
            result("video signal", "FAIL", "PAL (50 Hz) source: the encoder here is NTSC only");
        else
            result("video signal", "PASS", "");
    } else {
        result("video signal", "SKIP", "no decoder");
    }

    say("== 6b. input scan (which decoder input sees a picture) ==\n");
    if (have21) {
        const int is_adv = go7007_decoder_is_adv7180(g);
        say("mode: lock (input names for the %s)\n", is_adv ? "ADV7180: composite AIN1-6, S-Video AIN1/2, 3/4, 5/6" : "SAA7115");
        int best = -1;
        for (int mode = 0; mode < (is_adv ? 9 : 10); mode++) {
            uint8_t st = 0, raw = 0xee;
            go7007_set_input_mode(g, mode);
            for (int k = 0; k < 8; k++) { /* give the decoder time to lock, keep the last reading */
                struct timespec ts = {0, 100 * 1000 * 1000};
                nanosleep(&ts, NULL);
                go7007_decoder_status(g, &st);
            }
            go7007_i2c_read(g, 0x21, is_adv ? 0x10 : 0x1f, &raw);
            int live = st & 1;
            if (is_adv)
                say("  %d (%s%d): raw %02x %s%s\n", mode, mode < 6 ? "composite AIN" : "S-Video pair ", mode < 6 ? mode + 1 : mode - 5, raw,
                    live ? "lock" : "none", live ? "   <- picture" : "");
            else
                say("  %d (%s%d): raw %02x %s%s\n", mode, mode < 6 ? "composite AI1" : "S-Video pair ", mode < 6 ? mode + 1 : mode - 5, raw,
                    live ? "lock" : "none", live ? "   <- picture" : "");
            if (live && best < 0)
                best = mode;
        }
        go7007_set_input(g, 0); /* the apps' composite input */
        if (best >= 0 && best != (go7007_decoder_is_adv7180(g) ? 4 : 0))
            go7007_set_input_mode(g, best); /* stream from where the picture is */
        if (best >= 0)
            result("input scan", "PASS", best == (go7007_decoder_is_adv7180(g) ? 4 : 0) ? "the picture is on the apps' composite input" : "a picture is on another input than the apps' composite one: tell me which");
        else
            result("input scan", "FAIL", "no input mode shows a picture: no source connected, a dead jack, or the signal is not NTSC/PAL");
    } else {
        result("input scan", "SKIP", "no decoder");
    }

    if (have21 && getenv("DIAG_GPIO")) {
        /* opt-in: drive each GPIO pin low and high in turn and see whether the decoder wakes up (a pin may enable its
         * clock or analog supply) or resets (its registers revert). Pins are released again afterwards. */
        say("== 6c. GPIO pin probe (DIAG_GPIO is set) ==\n");
        uint16_t dir0 = 0, dat0 = 0;
        go7007_read_addr(g, 0x3c82, &dir0);
        go7007_read_addr(g, 0x3c80, &dat0);
        say("start: direction 0x3c82=%04x, data 0x3c80=%04x\n", dir0, dat0);
        int woke = 0;
        for (int pin = 0; pin < 8; pin++) {
            for (int val = 0; val < 2; val++) {
                uint16_t dat = (uint16_t)((dat0 & ~(1u << pin)) | ((unsigned)val << pin)), back = 0;
                go7007_write_addr(g, 0x3c82, (uint16_t)(dir0 | 1u << pin));
                go7007_write_addr(g, 0x3c80, dat);
                struct timespec ts = {0, 400 * 1000 * 1000};
                nanosleep(&ts, NULL);
                uint8_t a = 0xee, b = 0xee, r85 = 0xee, r87 = 0xee;
                go7007_read_addr(g, 0x3c80, &back);
                go7007_i2c_read(g, 0x21, 0x1e, &a);
                go7007_i2c_read(g, 0x21, 0x1f, &b);
                go7007_i2c_read(g, 0x21, 0x85, &r85);
                go7007_i2c_read(g, 0x21, 0x87, &r87);
                int changed = a || b;
                woke |= changed;
                say("  pin %d = %d: pins read %04x, status %02x %02x, regs 0x85=%02x 0x87=%02x%s%s\n", pin, val, back, a, b, r85, r87,
                    changed ? "   <- status changed" : "", r85 != 0x20 || r87 != 0x01 ? "   <- decoder registers changed (reset?)" : "");
            }
            go7007_write_addr(g, 0x3c80, dat0);
            go7007_write_addr(g, 0x3c82, dir0);
        }
        go7007_init_decoder(g); /* in case a pin reset it */
        result("gpio probe", woke ? "PASS" : "FAIL", woke ? "a pin changed the decoder status: tell me which" : "no pin changed the decoder status");
    }

    if (have21 && getenv("DIAG_EZGPIO")) {
        /* opt-in: the EZ-USB bridge has its own GPIO pins (Linux go7007-usb.c reads them with vendor request 0x41 and
         * sets them with 0x40, value 0x7f02, on the PX-TV402U). One of them may power the decoder here. A request the
         * firmware does not know can hang the device until it is replugged. */
        say("== 6d. EZ-USB GPIO probe (DIAG_EZGPIO is set) ==\n");
        uint8_t rb[3] = {0xee, 0xee, 0xee};
        int n = go7007_vendor(g, 0x41, 0, 0, rb, 3, 1);
        say("vendor 0x41 read: %d bytes: %02x %02x %02x\n", n, rb[0], rb[1], rb[2]);
        static const int vals[] = {0x7f00, 0x7f01, 0x7f02, 0x7f04, 0x7f08, 0x7f10, 0x7f20, 0x7f40, 0x7f7f, 0x7f00};
        int woke = 0;
        for (size_t k = 0; n >= 0 && k < sizeof vals / sizeof *vals; k++) {
            int w = go7007_vendor(g, 0x40, vals[k], 0, NULL, 0, 0);
            struct timespec ts = {0, 400 * 1000 * 1000};
            nanosleep(&ts, NULL);
            uint8_t a = 0xee, b = 0xee, r85 = 0xee;
            rb[0] = rb[1] = rb[2] = 0xee;
            int rn = go7007_vendor(g, 0x41, 0, 0, rb, 3, 1);
            go7007_i2c_read(g, 0x21, 0x1e, &a);
            go7007_i2c_read(g, 0x21, 0x1f, &b);
            go7007_i2c_read(g, 0x21, 0x85, &r85);
            woke |= a || b;
            say("  write 0x40 value %04x: result %d, read back %d bytes %02x %02x %02x, status %02x %02x, reg 0x85=%02x%s\n", vals[k], w, rn,
                rb[0], rb[1], rb[2], a, b, r85, a || b ? "   <- status changed" : "");
        }
        result("ez-usb gpio probe", n < 0 ? "SKIP" : woke ? "PASS" : "FAIL",
               n < 0 ? "the bridge does not know request 0x41" : woke ? "a setting changed the decoder status: tell me which" : "no setting changed the decoder status");
    }

    if (have21 && getenv("DIAG_EZRESET")) {
        /* The EZ-USB port read by request 0x41 reads 7f after boot and takes any value written with 0x40 value 0x7fXX.
         * Pulling some of its pins low killed the decoder's I2C and reverted its registers (a reset or power line).
         * Pull each pin low on its own, release it, and see which one resets the decoder; then use it on the
         * decoder properly: reset pulse, set up again, look at the status. */
        say("== 6e. EZ-USB reset-line search (DIAG_EZRESET is set) ==\n");
        int cand = -1;
        for (int pin = 0; pin < 7; pin++) {
            uint8_t before = 0xee, low = 0xee, after = 0xee, st1 = 0xee, st2 = 0xee;
            go7007_init_decoder(g);
            go7007_i2c_read(g, 0x21, 0x85, &before);
            go7007_vendor(g, 0x40, 0x7f00 | (0x7f & ~(1 << pin)), 0, NULL, 0, 0);
            struct timespec ts = {0, 150 * 1000 * 1000};
            nanosleep(&ts, NULL);
            int lr = go7007_i2c_read(g, 0x21, 0x85, &low);
            go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
            nanosleep(&ts, NULL);
            int ar = go7007_i2c_read(g, 0x21, 0x85, &after);
            go7007_i2c_read(g, 0x21, 0x1e, &st1);
            go7007_i2c_read(g, 0x21, 0x1f, &st2);
            int reset = !ar && after != before;
            say("  pin %d low: reg 0x85 before %02x, while low %s%02x, after release %s%02x, status %02x %02x%s\n", pin, before,
                lr ? "(read failed) " : "", low, ar ? "(read failed) " : "", after, st1, st2, reset ? "   <- decoder was reset" : "");
            if (reset && cand < 0)
                cand = pin;
        }
        go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
        if (cand >= 0) {
            say("pulsing pin %d, then setting the decoder up again\n", cand);
            struct timespec ts = {0, 300 * 1000 * 1000};
            go7007_vendor(g, 0x40, 0x7f00 | (0x7f & ~(1 << cand)), 0, NULL, 0, 0);
            nanosleep(&ts, NULL);
            go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
            nanosleep(&ts, NULL);
            /* the decoder as the reset left it, before any setup of ours */
            static const struct { int lo, hi; } dr[] = {{0x00, 0x1f}, {0x40, 0x4f}, {0x80, 0x8f}};
            for (size_t k = 0; k < sizeof dr / sizeof *dr; k++) {
                say("regs 0x%02x-0x%02x straight after the reset:", dr[k].lo, dr[k].hi);
                for (int reg = dr[k].lo; reg <= dr[k].hi; reg++) {
                    uint8_t v;
                    say(" %02x", go7007_i2c_read(g, 0x21, (uint8_t)reg, &v) ? 0xee : v);
                }
                say("\n");
            }
            say("status 0x1e/0x1f with the default setup, five readings:");
            for (int k = 0; k < 5; k++) {
                uint8_t a = 0xee, b = 0xee;
                nanosleep(&(struct timespec){0, 200 * 1000 * 1000}, NULL);
                go7007_i2c_read(g, 0x21, 0x1e, &a);
                go7007_i2c_read(g, 0x21, 0x1f, &b);
                say(" %02x/%02x", a, b);
            }
            say("\n");
            go7007_init_decoder(g);
            nanosleep(&ts, NULL);
            say("status 0x1e/0x1f after the reset and our setup, ten readings:");
            int live = 0;
            for (int k = 0; k < 10; k++) {
                uint8_t a = 0xee, b = 0xee;
                nanosleep(&(struct timespec){0, 100 * 1000 * 1000}, NULL);
                go7007_i2c_read(g, 0x21, 0x1e, &a);
                go7007_i2c_read(g, 0x21, 0x1f, &b);
                live |= a || b;
                say(" %02x/%02x", a, b);
            }
            say("\n");
            char msg[96];
            snprintf(msg, sizeof msg, live ? "the decoder status is alive after a reset: the reset line is pin %d" : "pin %d resets the decoder, but the status stays 00", cand);
            result("reset-line search", live ? "PASS" : "FAIL", msg);
        } else {
            result("reset-line search", "FAIL", "no single pin reset the decoder");
        }
    }

    if (getenv("DIAG_EZSCAN")) {
        /* opt-in: with the EZ-USB port in different states, scan the whole I2C bus. A pin may switch which devices
         * are visible (a second bus, the real decoder behind a switch). Patterns are the port value written. */
#ifndef _WIN32
        alarm(280);
#endif
        say("== 6f. I2C scan under each EZ-USB port state (DIAG_EZSCAN is set) ==\n");
        static const int pat[] = {0x7f, 0x7e, 0x7d, 0x7b, 0x77, 0x6f, 0x5f, 0x3f, 0x40, 0x20, 0x00};
        for (size_t k = 0; k < sizeof pat / sizeof *pat; k++) {
            go7007_vendor(g, 0x40, 0x7f00 | pat[k], 0, NULL, 0, 0);
            struct timespec ts = {0, 300 * 1000 * 1000};
            nanosleep(&ts, NULL);
            say("  port %02x:", pat[k]);
            int errs = 0, found = 0;
            for (int a = 0x08; a < 0x78 && errs < 3; a++) {
                uint8_t v = 0xee;
                int r = go7007_i2c_read(g, (uint8_t)a, 0x00, &v);
                if (r) {
                    errs++;
                    continue;
                }
                errs = 0;
                if (v != 0xff) {
                    say(" 0x%02x=%02x", a, v);
                    found++;
                }
            }
            say("%s%s\n", errs >= 3 ? "  (bus not answering, stopped)" : "", !found && errs < 3 ? "  (nothing)" : "");
        }
        go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
        go7007_init_decoder(g);
        result("i2c scan per port state", "PASS", "see the lines above: any address that is not 0x21 is new");
    }

    if (have21) {
        /* Linux saa7115.c identifies the chip by writing 0..15 to reg 0 and reading it back: the low nibbles spell
         * "1f7115..." on a real SAA7115, "1f7113..." on an SAA7113, all zeros on the GM7113C clone. */
        say("== 6g. decoder chip ID (as Linux saa7115.c reads it) ==\n");
        char name[17];
        uint8_t ver[16];
        for (int i = 0; i < 16; i++) {
            go7007_i2c_write(g, 0x21, 0x00, (uint8_t)i);
            if (go7007_i2c_read(g, 0x21, 0x00, &ver[i]))
                ver[i] = 0xee;
            int c = ver[i] & 0x0f;
            name[i] = (char)(c < 10 ? '0' + c : 'a' + c - 10);
        }
        name[16] = 0;
        say("raw:");
        for (int i = 0; i < 16; i++)
            say(" %02x", ver[i]);
        say("\nname: %s\n", name);
        go7007_init_decoder(g); /* reg 0 is the ADV7180's input control: undo the writes above */
        const char *chip = !memcmp(name, "0123456789abcdef", 16) ? "ADV7180 (reg 0 is a plain register)"
                         : !memcmp(name + 1, "f7115", 5) ? "SAA7115" : !memcmp(name + 1, "f7114", 5) ? "SAA7114"
                         : !memcmp(name + 1, "f7113", 5) ? "SAA7113" : !memcmp(name, "0000", 4) ? "GM7113C (SAA7113 clone)"
                         : !memcmp(name, "1111111111111111", 16) ? "CJC7113 (SAA7113 clone)" : "unknown";
        say("chip: %s\n", chip);
        int known = strstr(chip, "7115") || strstr(chip, "7114") || strstr(chip, "ADV7180");
        result("decoder chip id", known ? "PASS" : "FAIL", known ? "a chip the setup knows" : "unknown decoder: the setup may be for the wrong chip");
    }

    if (have21 && getenv("DIAG_SAA7113")) {
        /* Linux gm7113c_init (composite AI11), then the 7113 output setup: the encoder stream below runs with it */
        say("== 6h. SAA7113/GM7113C setup (DIAG_SAA7113 is set) ==\n");
        static const uint8_t t[] = {0x01, 0x08, 0x02, 0xc0, 0x03, 0x33, 0x04, 0x00, 0x05, 0x00, 0x06, 0xe9, 0x07, 0x0d,
                                    0x08, 0x98, 0x09, 0x01, 0x0a, 0x80, 0x0b, 0x47, 0x0c, 0x40, 0x0d, 0x00, 0x0e, 0x01,
                                    0x0f, 0x2a, 0x10, 0x00, 0x11, 0x0c, 0x12, 0x01, 0x13, 0x00, 0x14, 0x00, 0x15, 0x00,
                                    0x16, 0x00, 0x17, 0x00};
        static const uint8_t modes[] = {0xc0, 0xc1, 0xc2, 0xc3, 0xc6, 0xc7, 0xc8, 0xc9};
        for (size_t m = 0; m < sizeof modes; m++) {
            for (size_t k = 0; k < sizeof t; k += 2)
                go7007_i2c_write(g, 0x21, t[k], k == 2 ? modes[m] : t[k + 1]);
            nanosleep(&(struct timespec){0, 400 * 1000 * 1000}, NULL);
            uint8_t st = 0xee;
            go7007_i2c_read(g, 0x21, 0x1f, &st);
            say("  reg 0x02=%02x: status 0x1f=%02x  (bit 6 set = no lock, bit 0 = ready)\n", modes[m], st);
        }
        for (size_t k = 0; k < sizeof t; k += 2)
            go7007_i2c_write(g, 0x21, t[k], t[k + 1]);
        say("left in mode 0x02=c0 (composite AI11) for the stream test\n");
        result("saa7113 setup", "PASS", "see the status lines above; the stream test below uses this setup");
    }

    say("== 7. encoder start and stream (%d s) ==\n", secs);
    if (!tmpl) {
        result("encoder", "SKIP", "no go7007tv.bin given");
    } else {
        if ((r = go7007_start(g, tmpl, tl))) {
            say("start returned %d (%s) %s\n", r, libusb_strerror(r), describe(r));
            result("encoder start", "FAIL", libusb_strerror(r));
        } else {
            result("encoder start", "PASS", "");
            say("interrupts from the encoder after start (event, data):");
            for (int k = 0; k < 16; k++) {
                int iv, id;
                if (go7007_read_interrupt(g, &iv, &id, k ? 300 : 800))
                    break;
                say(" (%04x,%04x)", iv, id);
            }
            say("\n");
            fs.mj = mjpeg_new();
            FILE *dump = fopen("go7007-stream.bin", "wb");
            size_t dumped = 0;
            static uint8_t buf[16384], abuf[4096], first[256];
            size_t nfirst = 0;
            unsigned long raw = 0, audio = 0, reads = 0, timeouts = 0;
            time_t end = time(NULL) + secs;
            int lastr = 0;
            while (time(NULL) < end) {
                int ag = 0;
                go7007_read_audio(g, abuf, sizeof abuf, &ag, 50);
                audio += (unsigned long)ag;
                int got = 0;
                lastr = go7007_read_video(g, buf, sizeof buf, &got, 1000);
                reads++;
                if (got > 0) {
                    if (nfirst < sizeof first) {
                        size_t c = (size_t)got < sizeof first - nfirst ? (size_t)got : sizeof first - nfirst;
                        memcpy(first + nfirst, buf, c);
                        nfirst += c;
                    }
                    raw += (unsigned long)got;
                    if (dump && dumped < (4u << 20)) {
                        fwrite(buf, 1, (size_t)got, dump);
                        dumped += (size_t)got;
                    }
                    go7007_feed(g, buf, (size_t)got, on_frame, NULL);
                } else if (lastr == LIBUSB_ERROR_TIMEOUT) {
                    timeouts++;
                } else if (lastr) {
                    say("video read error: %s\n", libusb_strerror(lastr));
                    break;
                }
            }
            say("video endpoint 0x86: %lu bytes in %lu reads (%lu timeouts); audio endpoint 0x88: %lu bytes\n", raw, reads,
                timeouts, audio);
            if (nfirst) {
                say("first %zu video bytes (a JPEG frame starts ff d8):\n", nfirst);
                hexdump(first, nfirst);
            }
            if (dump)
                fclose(dump);
            say("stream parser: %u frames (%zu-%zu bytes), decoder: %u ok, %u failed", fs.frames, fs.minlen, fs.maxlen,
                fs.ok, fs.bad);
            if (fs.ok)
                say(", picture %dx%d, mean luma %u (16 = black, 235 = white)", fs.w, fs.h, fs.meany);
            say("\nfiles written for the report: go7007-stream.bin (raw video endpoint, up to 4 MB), go7007-frame.jpg\n");
            mjpeg_free(fs.mj);
            if (!raw)
                result("video stream", "FAIL", "the encoder started but sent no data on endpoint 0x86 (it normally waits for a video signal: check the input scan above)");
            else if (!fs.frames)
                result("video stream", "FAIL", "data arrives, but the parser found no JPEG frame: send go7007-stream.bin");
            else if (!fs.ok)
                result("video stream", "FAIL", "frames found, but the decoder rejects them: send go7007-frame.jpg");
            else
                result("video stream", "PASS", "");
        }
    }
    (void)dec_ok;
    say("resetting the encoder (boot again) so it stops streaming\n");
    go7007_boot(g, boot, bl);
    go7007_close(g);

summary:
    say("== summary ==\n");
    for (int i = 0; i < nstage; i++)
        say("  %-4s %s\n", stage_res[i], stage_name[i]);
    say("\n%s\n", nfail ? "Some stages failed. Unplug the device, wait 5 seconds, plug it in, and send the report file, go7007-stream.bin and go7007-frame.jpg if they exist (and tell which\n"
                         "operating system and which USB port or hub this was)."
                       : "All stages passed.");
    if (rep)
        fclose(rep);
    return nfail ? 1 : 0;
}
