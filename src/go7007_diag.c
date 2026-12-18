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
#include <sys/time.h>
#include <unistd.h>
#endif

static FILE *rep;

static long now_ms(void)
{
#ifdef _WIN32
    return (long)GetTickCount();
#else
    struct timeval t; /* not clock_gettime: macOS before 10.12 lacks it */
    gettimeofday(&t, NULL);
    return (long)(t.tv_sec * 1000L + t.tv_usec / 1000L);
#endif
}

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
    if (!strcmp(res, "FAIL")) nfail++;
}

/* the decoding half of the app path: every JPEG the stream parser delivers goes through the real decoder */
static struct {
    mjpeg_t *mj;
    unsigned frames, ok, bad;
    int w, h;
    unsigned meany;
    int saved;
    size_t minlen, maxlen;
    long t0;
} fs;

static void on_frame(void *ctx, const uint8_t *jpeg, size_t len)
{
    (void)ctx;
    fs.frames++;
    if (fs.frames <= 40) say("  frame %u: %zu bytes, +%ld ms\n", fs.frames, len, now_ms() - fs.t0);
    if (!fs.minlen || len < fs.minlen) fs.minlen = len;
    if (len > fs.maxlen) fs.maxlen = len;
    /* the encoder's first frame is a startup glitch (ghost image, dark bands), so keep the third, or the last if fewer
     * arrive */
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
        if (libusb_get_device_descriptor(list[i], &dd) < 0 || dd.idVendor != 0x2304) continue; /* 2304 = Pinnacle */
        say("  Pinnacle device %04x:%04x  bus %d addr %d  speed %d  bcdUSB %x  bcdDevice %x\n", dd.idVendor,
            dd.idProduct, libusb_get_bus_number(list[i]), libusb_get_device_address(list[i]),
            libusb_get_device_speed(list[i]), dd.bcdUSB, dd.bcdDevice);
        if (dd.idProduct == 0x021e || dd.idProduct == 0x021d || dd.idProduct == 0x021b)
            found++;
        else
            other++;
        struct libusb_config_descriptor *cd;
        if (libusb_get_active_config_descriptor(list[i], &cd) < 0) continue;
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
        result("usb enumeration", "FAIL",
               "no Pinnacle device. Cable, port, a USB hub, or the driver of another OS claims it");
    return found;
}

static const char *describe(int r)
{
    switch (r) {
    case LIBUSB_ERROR_ACCESS:
        return "permission denied (Linux: udev rule or run as root; Windows: install the WinUSB/libusbK driver with Zadig)";
    case LIBUSB_ERROR_BUSY:
        return "another driver or program owns the device";
    case LIBUSB_ERROR_NO_DEVICE:
        return "device not found or it vanished (hung: replug)";
    case LIBUSB_ERROR_TIMEOUT:
        return "timed out (device hung: replug)";
    case LIBUSB_ERROR_NOT_SUPPORTED:
        return "operation not supported (wrong driver bound)";
    default:
        return "";
    }
}

#ifndef _WIN32
/* a stalled USB transfer must not leave a half-written report: say where it stopped and exit */
static void on_alarm(int sig)
{
    static const char m[] =
        "\n[HANG] no progress for 90 s (USB stall or the device stopped answering). Unplug and replug it.\n";
    (void)sig;
    if (write(1, m, sizeof m - 1) < 0) {
    }
    if (rep && write(fileno(rep), m, sizeof m - 1) < 0) {
    }
    _exit(3);
}
#endif

/* ---- picture probes (DIAG_PICTURE=1): with the encoder streaming, change ADV7180 registers one variant at a time, let
 * the picture settle, and measure the decoded frames: colour present (Cb/Cr away from 128), grain (spatial =
 * pixel-to-pixel luma change, temporal = frame-to-frame change, meaningful only with a still scene) and the JPEG's own
 * structure. Each variant's last frame is saved as go7007-pic-NN.jpg. A blue free-run screen tells whether the encoder
 * + JPEG path keeps colour at all, independent of the camera. */
static struct {
    mjpeg_t *mj;
    unsigned seen, settle, want, used, bad;
    double sy, scb, scr, sdev, ssp, stm;
    unsigned ntm;
    uint8_t *prev, *last;
    size_t prevsz, lastlen, lastcap, sumlen;
    int w, h;
    long t_first, t_last;
    double cbseq[64],
        cb0; /* mean Cb of each measured frame; stop_mode 1: stop when Cb moves >10 from cb0, 2: when back within 4 */
    int stop_mode;
} pc;

static void on_pic(void *ctx, const uint8_t *jpeg, size_t len)
{
    (void)ctx;
    if (++pc.seen <= pc.settle || pc.used >= pc.want) return;
    int w, h;
    const uint8_t *yuyv;
    if (mjpeg_decode_yuyv(pc.mj, jpeg, len, &w, &h, &yuyv)) {
        pc.bad++;
        return;
    }
    const int w2 = (w + 1) & ~1;
    const size_t npix = (size_t)w * (size_t)h;
    if (npix > pc.prevsz) {
        free(pc.prev);
        pc.prev = calloc(npix, 1);
        pc.prevsz = pc.prev ? npix : 0;
        if (!pc.prev) return;
    }
    const int havep = pc.w == w && pc.h == h && pc.used > 0;
    double y = 0, cb = 0, cr = 0, dev = 0, sp = 0, tm = 0;
    for (int j = 0; j < h; j++) {
        const uint8_t *row = yuyv + (size_t)j * w2 * 2;
        uint8_t *pr = pc.prev + (size_t)j * w;
        for (int i = 0; i < w; i++) {
            const int Y = row[i * 2], u = row[(i & ~1) * 2 + 1], v = row[(i & ~1) * 2 + 3];
            y += Y;
            cb += u;
            cr += v;
            dev += (u > 128 ? u - 128 : 128 - u) + (v > 128 ? v - 128 : 128 - v);
            if (i + 1 < w) {
                const int d = Y - row[(i + 1) * 2];
                sp += d < 0 ? -d : d;
            }
            if (havep) {
                const int d = Y - pr[i];
                tm += d < 0 ? -d : d;
            }
            pr[i] = (uint8_t)Y;
        }
    }
    pc.w = w;
    pc.h = h;
    {
        const double cbm = cb / (double)npix, dd = cbm > pc.cb0 ? cbm - pc.cb0 : pc.cb0 - cbm;
        if (pc.used < 64) pc.cbseq[pc.used] = cbm;
        if ((pc.stop_mode == 1 && dd > 10) || (pc.stop_mode == 2 && dd < 4)) pc.want = pc.used + 1;
    }
    pc.sy += y / (double)npix;
    pc.scb += cb / (double)npix;
    pc.scr += cr / (double)npix;
    pc.sdev += dev / (double)npix;
    pc.ssp += sp / (double)npix;
    if (havep) {
        pc.stm += tm / (double)npix;
        pc.ntm++;
    }
    if (len > pc.lastcap) {
        free(pc.last);
        pc.last = malloc(len);
        pc.lastcap = pc.last ? len : 0;
    }
    if (pc.last) {
        memcpy(pc.last, jpeg, len);
        pc.lastlen = len;
    }
    pc.t_last = now_ms();
    if (!pc.used) pc.t_first = pc.t_last;
    pc.sumlen += len;
    pc.used++;
}

/* what the JPEG header says: size, components and sampling, the first luma quantiser values */
static void jpeg_facts(const uint8_t *p, size_t n)
{
    say("  JPEG header:");
    size_t i = 2;
    int ndqt = 0;
    while (i + 4 <= n && p[i] == 0xff) {
        const int m = p[i + 1];
        const size_t L = ((size_t)p[i + 2] << 8) | p[i + 3];
        if (m == 0xda) break;
        if (m == 0xdb && i + 4 + 65 <= n) {
            ndqt++;
            say(" DQT%d[zigzag 0..7]=", p[i + 4] & 15);
            for (int k = 0; k < 8; k++)
                say("%s%d", k ? "," : "", p[i + 5 + k]);
        } else if ((m == 0xc0 || m == 0xc1) && i + 10 <= n) {
            const int nc = p[i + 9];
            say(" SOF%d %dx%d, %d component(s):", m & 15, (p[i + 7] << 8) | p[i + 8], (p[i + 5] << 8) | p[i + 6], nc);
            for (int c = 0; c < nc && i + 10 + (size_t)c * 3 + 3 <= n; c++)
                say(" id%d %dx%d/q%d", p[i + 10 + c * 3], p[i + 11 + c * 3] >> 4, p[i + 11 + c * 3] & 15,
                    p[i + 12 + c * 3]);
        }
        i += 2 + L;
    }
    say(" (%d DQT)\n", ndqt);
}

static int apply_spec(go7007_t *g, const char *e)
{
    while (e && *e) {
        unsigned reg, val;
        int n = 0;
        uint8_t cur = 0;
        if (sscanf(e, "%x=%x%n", &reg, &val, &n) == 2) {
            go7007_i2c_write(g, 0x21, (uint8_t)reg, (uint8_t)val);
        } else if (sscanf(e, "%x.hi=%x%n", &reg, &val, &n) ==
                   2) { /* replace the high nibble only (video standard select in 0x00) */
            go7007_i2c_read(g, 0x21, (uint8_t)reg, &cur);
            go7007_i2c_write(g, 0x21, (uint8_t)reg, (uint8_t)((cur & 15) | (val << 4)));
        } else {
            return -1;
        }
        e += n;
        while (*e == ',' || *e == ' ')
            e++;
    }
    return 0;
}

static void dump_adv(go7007_t *g, const char *label)
{
    say("  ADV7180 register map %s (ee = no answer):\n", label);
    for (int base = 0; base < 256; base += 16) {
        say("    %02x:", base);
        for (int k = 0; k < 16; k++) {
            uint8_t v;
            say(" %02x", go7007_i2c_read(g, 0x21, (uint8_t)(base + k), &v) ? 0xee : v);
        }
        say("\n");
    }
}

/* read the streams until `want` frames after `settle` ones were measured, or 25 s pass (this board has delivered about
 * 1 frame a second) */
static void pic_run(go7007_t *g, unsigned settle, unsigned want, int maxs)
{
    static uint8_t buf[16384];
#ifndef _WIN32
    alarm(90); /* the watchdog counts from the last progress, and every read here is progress */
#endif
    memset(&pc.seen, 0, sizeof pc.seen);
    pc.settle = settle;
    pc.want = want;
    pc.used = pc.bad = pc.ntm = 0;
    pc.sy = pc.scb = pc.scr = pc.sdev = pc.ssp = pc.stm = 0;
    pc.sumlen = pc.lastlen = 0;
    pc.w = pc.h = 0;
    for (time_t end = time(NULL) + maxs; time(NULL) < end && pc.used < pc.want;) {
        int got = 0;
#ifndef _WIN32
        alarm(90);
#endif
        go7007_read_video(g, buf, sizeof buf, &got, 500);
        if (got > 0) go7007_feed(g, buf, (size_t)got, on_pic, NULL);
    }
}

static void picture_probes(go7007_t *g)
{
    static const struct {
        const char *name, *regs;
    } fixed[] = {
        {"baseline (the apps' setup)", ""},
        {"NTSC-M forced (0x00 hi=5)", "00.hi=5"},
        {"NTSC-J forced (0x00 hi=4)", "00.hi=4"},
        {"autodetect PAL-BG/NTSC-J/SECAM (0x00 hi=0)", "00.hi=0"},
        {"saturation max (e3=ff e4=ff)", "e3=ff,e4=ff"},
        {"contrast high (08=c0)", "08=c0"},
        {"BT.656-3 timing (04=45)", "04=45"},
        {"04=45 and e6=04 (ghost image test)", "04=45,e6=04"},
        {"free-run blue screen, input ignored (0c=37)", "0c=37"},
        {"free-run, other default colour (0c=37 0d=3c)", "0c=37,0d=3c"},
    };
    static const uint8_t keyregs[] = {0x00, 0x04, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0xe3, 0xe4, 0xe6};
    uint8_t base[sizeof keyregs];
    for (size_t k = 0; k < sizeof keyregs; k++)
        base[k] = 0xee, go7007_i2c_read(g, 0x21, keyregs[k], &base[k]);
    say("\n== 7b. picture probes (DIAG_PICTURE is set) ==\n");
    say("Keep the camera still and in view of a colourful scene. Each variant: write registers, skip 3 frames, measure 5 (the encoder may deliver only ~1 frame/s).\n");
    say("Cb/Cr 128 = no colour. 'chroma' = mean distance of Cb and Cr from 128 (colour camera 3-15, grey picture < 1).\n");
    say("grain: 'sp' = pixel-to-pixel luma change, 't' = frame-to-frame luma change (still scene: all of it is noise).\n");
    pc.mj = mjpeg_new();
    const int quick =
        getenv("DIAG_PICTURE_QUICK") != NULL; /* baseline only, no register dumps (used by the bitrate runs) */
    unsigned settle = 3;
    if (!quick) {
        dump_adv(g, "at the start of the probes");
        /* how many frames the picture lags a register write: force the free-run colour screen and count frames until Cb
         * moves */
        pic_run(g, 2, 2, 25);
        pc.cb0 = pc.used ? (pc.cbseq[0] + pc.cbseq[pc.used > 1 ? 1 : 0]) / 2 : 128;
        say("  latency test: mean Cb of the camera picture %.1f; now forcing the free-run screen (0c=37)\n", pc.cb0);
        go7007_i2c_write(g, 0x21, 0x0c, 0x37);
        pc.stop_mode = 1;
        pic_run(g, 0, 60, 60);
        pc.stop_mode = 0;
        unsigned lat = pc.used;
        say("  mean Cb per frame after the write:");
        for (unsigned k = 0; k < pc.used && k < 64; k++)
            say(" %.0f", pc.cbseq[k]);
        const double lastcb = pc.used ? pc.cbseq[pc.used - 1] : pc.cb0,
                     moved = lastcb > pc.cb0 ? lastcb - pc.cb0 : pc.cb0 - lastcb;
        if (moved > 10) {
            say("\n  the picture changed on frame %u (%.1f s at the measured rate): that is the lag between a register write and the picture\n",
                lat, pc.used > 1 && pc.t_last > pc.t_first ? (pc.t_last - pc.t_first) / 1000.0 : 0.0);
            settle = lat < 12 ? lat + 1 : 12;
        } else {
            say("\n  NO CHANGE in %u frames: the free-run screen never reached the encoder (the encoder may not be taking the decoder's live pixels)\n",
                lat);
            settle = 8;
        }
        go7007_i2c_write(g, 0x21, 0x0c, base[5]);
        pc.stop_mode = 2; /* drain: read until the camera picture is back so the first variant is not stale */
        pic_run(g, 0, 60, 60);
        pc.stop_mode = 0;
        say("  settle for the variants: %u frames\n", settle);
    }
    const char *custom =
        getenv("DIAG_PICTURE_ADV"); /* "04=45;0c=37,0d=1c": more variants without a rebuild, ';' separates them */
    char cbuf[512];
    snprintf(cbuf, sizeof cbuf, "%s", custom ? custom : "");
    const char *cvar[16];
    int ncv = 0;
    for (char *s = cbuf; *s && ncv < 16;) {
        cvar[ncv++] = s;
        while (*s && *s != ';')
            s++;
        if (*s) *s++ = 0;
    }
    const int nfixed = (int)(sizeof fixed / sizeof fixed[0]);
    int shown_hdr = 0;
    for (int v = 0; v < (quick ? 1 : nfixed + ncv); v++) {
        char name[96];
        const char *regs;
        if (v < nfixed) {
            snprintf(name, sizeof name, "%s", fixed[v].name);
            regs = fixed[v].regs;
        } else {
            snprintf(name, sizeof name, "custom: %s", cvar[v - nfixed]);
            regs = cvar[v - nfixed];
        }
#ifndef _WIN32
        alarm(90);
#endif
        for (size_t k = 0; k < sizeof keyregs; k++)
            if (base[k] != 0xee) go7007_i2c_write(g, 0x21, keyregs[k], base[k]);
        if (apply_spec(g, regs)) {
            say("  %-46s bad register list \"%s\" (use 04=45,0c.hi=3 style)\n", name, regs);
            continue;
        }
        nanosleep(&(struct timespec){0, 300 * 1000 * 1000}, NULL);
        pic_run(g, settle, quick ? 6 : 5, 25);
        uint8_t s10 = 0xee, s12 = 0xee, s13 = 0xee;
        go7007_i2c_read(g, 0x21, 0x10, &s10);
        go7007_i2c_read(g, 0x21, 0x12, &s12);
        go7007_i2c_read(g, 0x21, 0x13, &s13);
        if (!pc.used) {
            say("  %-46s st %02x/%02x/%02x: NO FRAMES in 25 s (%u seen, %u undecodable)\n", name, s10, s12, s13,
                pc.seen, pc.bad);
            continue;
        }
        const double n = pc.used;
        char fn[40];
        snprintf(fn, sizeof fn, "go7007-pic-%02d.jpg", v);
        FILE *f = fopen(fn, "wb");
        if (f && pc.last) {
            fwrite(pc.last, 1, pc.lastlen, f);
        }
        if (f) fclose(f);
        say("  %-46s st %02x/%02x/%02x Y %3.0f Cb %5.1f Cr %5.1f chroma %5.2f | grain sp %5.2f t %5.2f | %zu B/frame %.2f fps -> %s\n",
            name, s10, s12, s13, pc.sy / n, pc.scb / n, pc.scr / n, pc.sdev / n, pc.ssp / n,
            pc.ntm ? pc.stm / pc.ntm : -1.0, (size_t)(pc.sumlen / pc.used),
            pc.used > 1 && pc.t_last > pc.t_first ? (pc.used - 1) * 1000.0 / (double)(pc.t_last - pc.t_first) : 0.0,
            fn);
        if (!shown_hdr && pc.last) {
            jpeg_facts(pc.last, pc.lastlen);
            shown_hdr = 1;
        }
    }
    for (size_t k = 0; k < sizeof keyregs; k++)
        if (base[k] != 0xee) go7007_i2c_write(g, 0x21, keyregs[k], base[k]);
    if (!quick) dump_adv(g, "after the probes (registers restored)");
    say("st = ADV7180 status 0x10/0x12/0x13. Send go7007-pic-*.jpg and the report.\n");
    mjpeg_free(pc.mj);
    pc.mj = NULL;
    free(pc.prev);
    free(pc.last);
    pc.prev = pc.last = NULL;
    pc.prevsz = pc.lastcap = 0;
}


/* ---- throughput probes (DIAG_THROUGHPUT=1): the encoder has been delivering only 8-10 KB/s whatever the bitrate, and
 * the picture lags a register write by ~35 frames, so the host's read path is suspected. With the encoder streaming,
 * measure bytes/s of the video endpoint with synchronous reads of different sizes, then with Linux-style queues of
 * outstanding asynchronous transfers (8 x 16 KB on 0x86), then also draining the interrupt endpoint 0x84 and the audio
 * endpoint 0x88. */
struct atx {
    unsigned long bytes, done, errs;
    int active, stop, kind; /* 0 video, 1 audio, 2 interrupt */
    unsigned nev;
    char ev[12][24];
    unsigned long asamp;
    double asum;
    int apeak, a16n;
    uint8_t a16[16];
};

static void LIBUSB_CALL on_atx(struct libusb_transfer *t)
{
    struct atx *a = t->user_data;
    if (t->status == LIBUSB_TRANSFER_COMPLETED || t->status == LIBUSB_TRANSFER_TIMED_OUT) {
        a->bytes += (unsigned long)t->actual_length;
        a->done++;
        if (a->kind == 1) {
            for (int i = 0; i + 1 < t->actual_length; i += 2) {
                const int v = (int16_t)(t->buffer[i] | t->buffer[i + 1] << 8), av = v < 0 ? -v : v;
                a->asum += av;
                a->asamp++;
                if (av > a->apeak) a->apeak = av;
            }
            for (int i = 0; i < t->actual_length && a->a16n < 16; i++)
                a->a16[a->a16n++] = t->buffer[i];
        }
        if (a->kind == 2 && t->actual_length >= 4 && a->nev < 12)
            snprintf(a->ev[a->nev++], sizeof a->ev[0], "%02x%02x,%02x%02x", t->buffer[1], t->buffer[0], t->buffer[3],
                     t->buffer[2]);
        if (!a->stop && libusb_submit_transfer(t) == 0) return;
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
        a->errs++;
    }
    a->active--;
}

static void sync_probe(go7007_t *g, int size, int secs, int with_audio)
{
    static uint8_t buf[262144], abuf[4096];
    unsigned long bytes = 0, reads = 0;
    long t0 = now_ms(), longest = 0;
    while (now_ms() - t0 < secs * 1000L) {
#ifndef _WIN32
        alarm(90);
#endif
        int got = 0, ag = 0;
        if (with_audio) go7007_read_audio(g, abuf, sizeof abuf, &ag, 50);
        long r0 = now_ms();
        go7007_read_video(g, buf, size, &got, 1000);
        long dt = now_ms() - r0;
        if (dt > longest) longest = dt;
        bytes += (unsigned long)got;
        reads++;
    }
    long el = now_ms() - t0;
    say("  sync reads of %6d B%s: %8lu bytes in %lu reads over %ld ms = %6.1f KB/s (longest read %ld ms)\n", size,
        with_audio ? " + audio poll" : "              ", bytes, reads, el, (double)bytes / 1.024 / (double)el, longest);
}

/* The input the scan found the picture on (-1: the apps' composite). go7007_init_decoder always selects the composite
 * input, so every re-initialisation in the later stages must select this one again, or the stages run on an input with
 * no picture. */
static int diag_input = -1;
static int diag_init_decoder(go7007_t *g)
{
    int r = go7007_init_decoder(g);
    if (!r && diag_input >= 0) r = go7007_set_input_mode(g, diag_input);
    return r;
}

static unsigned long ap_abytes; /* audio bytes seen by the last async_probe */
static int ap_apeak;            /* and their peak amplitude */
static int audio_seen;          /* any non-zero audio sample during the audio probes */

static void async_probe(go7007_t *g, int nvid, int size, int with_intr, int with_audio, int secs)
{
    void *vctx, *vh;
    go7007_usb(g, &vctx, &vh);
    struct libusb_transfer *tx[32];
    struct atx st[3];
    int n = 0;
    memset(st, 0, sizeof st);
    st[0].kind = 0;
    st[1].kind = 1;
    st[2].kind = 2;
    for (int k = 0; k < nvid + (with_intr ? 1 : 0) + (with_audio ? 8 : 0) && n < 32; k++) {
        const int kind = k < nvid ? 0 : k == nvid && with_intr ? 2 : 1;
        const int len = kind == 0 ? size : kind == 1 ? 4096 : 16;
        struct libusb_transfer *t = libusb_alloc_transfer(0);
        uint8_t *b = malloc((size_t)len);
        if (!t || !b) break;
        if (kind == 2)
            libusb_fill_interrupt_transfer(t, vh, 0x84, b, len, on_atx, &st[2], 0);
        else
            libusb_fill_bulk_transfer(t, vh, kind == 0 ? 0x86 : 0x88, b, len, on_atx, &st[kind], 0);
        t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        if (libusb_submit_transfer(t)) {
            libusb_free_transfer(t);
            continue;
        }
        st[kind].active++;
        tx[n++] = t;
    }
    long t0 = now_ms();
    while (now_ms() - t0 < secs * 1000L) {
        struct timeval tv = {0, 100000};
#ifndef _WIN32
        alarm(90);
#endif
        libusb_handle_events_timeout(vctx, &tv);
    }
    long el = now_ms() - t0;
    for (int k = 0; k < 3; k++)
        st[k].stop = 1;
    for (int k = 0; k < n; k++)
        libusb_cancel_transfer(tx[k]);
    for (long w = now_ms(); (st[0].active || st[1].active || st[2].active) && now_ms() - w < 4000;) {
        struct timeval tv = {0, 100000};
#ifndef _WIN32
        alarm(90);
#endif
        libusb_handle_events_timeout(vctx, &tv);
    }
    say("  async: %d x %5d B video%s%s: video %8lu bytes in %lu transfers over %ld ms = %6.1f KB/s", nvid, size,
        with_intr ? " + interrupt ep" : "", with_audio ? " + 8 audio" : "", st[0].bytes, st[0].done, el,
        (double)st[0].bytes / 1.024 / (double)el);
    ap_abytes = st[1].bytes;
    ap_apeak = st[1].apeak;
    if (with_audio) {
        say(", audio %lu bytes", st[1].bytes);
        if (st[1].bytes) {
            say(" (peak %d, mean |x| %.1f, first bytes", st[1].apeak,
                st[1].asamp ? st[1].asum / (double)st[1].asamp : 0.0);
            for (int k = 0; k < st[1].a16n; k++)
                say(" %02x", st[1].a16[k]);
            say(")");
        }
    }
    if (with_intr) {
        say(", %lu interrupt events:", st[2].done);
        for (unsigned k = 0; k < st[2].nev; k++)
            say(" (%s)", st[2].ev[k]);
    }
    if (st[0].errs || st[1].errs || st[2].errs) say(" [errors %lu/%lu/%lu]", st[0].errs, st[1].errs, st[2].errs);
    say("\n");
    if (st[0].active || st[1].active || st[2].active)
        say("  (%d transfers did not cancel in time)\n", st[0].active + st[1].active + st[2].active);
}

static void throughput_probes(go7007_t *g)
{
    say("\n== 7c. throughput probes (DIAG_THROUGHPUT is set), 6 s each, encoder streaming ==\n");
    say("The stream test above got about 8-10 KB/s. A working path should reach hundreds of KB/s.\n");
    sync_probe(g, 512, 6, 0);
    sync_probe(g, 16384, 6, 0);
    sync_probe(g, 16384, 6, 1);
    sync_probe(g, 262144, 6, 0);
    async_probe(g, 8, 16384, 0, 0, 6);
    async_probe(g, 8, 16384, 1, 1, 6);
    async_probe(g, 4, 65536, 1, 1, 6);
    say("end of throughput probes\n");
}


/* ---- S-Video probes (DIAG_SVIDEO=1): plug an S-Video source into the S-Video jack. Scan every ADV7180 input, count
 * lock readings, and grab a picture from each input that locks, to measure its colour and sharpness. */
static void svideo_probes(go7007_t *g)
{
    say("\n== 7d. S-Video probes (DIAG_SVIDEO is set) ==\n");
    say("A source must be plugged into the S-Video jack. Inputs 0-5 are composite AIN1-6, 6-8 are the three Y/C pairs.\n");
    pc.mj = mjpeg_new();
    int found = 0;
    for (int mode = 0; mode < 9; mode++) {
        if (mode == 4) continue; /* the composite jack, already known */
        go7007_set_input_mode(g, mode);
        nanosleep(&(struct timespec){1, 200 * 1000 * 1000}, NULL);
        int locks = 0;
        uint8_t s10 = 0xee, s13 = 0xee;
        for (int k = 0; k < 10; k++) {
#ifndef _WIN32
            alarm(90);
#endif
            nanosleep(&(struct timespec){0, 100 * 1000 * 1000}, NULL);
            go7007_i2c_read(g, 0x21, 0x10, &s10);
            go7007_i2c_read(g, 0x21, 0x13, &s13);
            locks += s10 & 1;
        }
        say("  input %d (%s%d): %d/10 lock readings, status 0x10=%02x 0x13=%02x", mode,
            mode < 6 ? "composite AIN" : "Y/C pair ", mode < 6 ? mode + 1 : mode - 5, locks, s10, s13);
        if (locks < 5) {
            say("\n");
            continue;
        }
        found++;
        pic_run(g, 50, 4, 30);
        if (!pc.used) {
            say(": locked but NO FRAMES\n");
            continue;
        }
        char fn[40];
        snprintf(fn, sizeof fn, "go7007-svid-%d.jpg", mode);
        FILE *f = fopen(fn, "wb");
        if (f && pc.last) fwrite(pc.last, 1, pc.lastlen, f);
        if (f) fclose(f);
        const double n = pc.used;
        say(": LOCK. Y %3.0f Cb %5.1f Cr %5.1f chroma %5.2f grain sp %5.2f t %5.2f -> %s\n", pc.sy / n, pc.scb / n,
            pc.scr / n, pc.sdev / n, pc.ssp / n, pc.ntm ? pc.stm / pc.ntm : -1.0, fn);
    }
    go7007_set_input_mode(g, 4);
    say("%s\n",
        found ? "locked inputs are listed above (the pictures are go7007-svid-N.jpg)"
              : "no input other than the composite one locked: no source on the S-Video jack, or a different standard");
    mjpeg_free(pc.mj);
    pc.mj = NULL;
}

/* ---- audio probes (DIAG_AUDIO=1): the audio endpoint 0x88 has never delivered a byte. The ADV7180 has no audio
 * output, so the clock and data lines of the audio chip are a mystery. Sweep the encoder's I2S setup (mode, master or
 * slave, clock dividers; the encode firmware is rebuilt and restarted for each), then pull the EZ-USB port pins 0-4 low
 * one at a time (one may enable or select the audio chip), each time looking for any bytes on 0x88. Play sound into the
 * DVC170's audio jacks first. */
static void note_audio(void)
{
    if (ap_apeak) {
        audio_seen = 1;
        say("      <-- NON-ZERO AUDIO, peak %d\n", ap_apeak);
    }
}

static int restart_encoder(go7007_t *g, const uint8_t *boot, size_t bl, const uint8_t *tmpl, size_t tl)
{
    int r = 0;
    for (int attempt = 1; attempt <= 3; attempt++) {
#ifndef _WIN32
        alarm(90);
#endif
        const char *step = "boot";
        r = go7007_boot(g, boot, bl);
        if (!r) {
            step = "decoder setup";
            r = diag_init_decoder(g);
        }
        if (!r) {
            step = "encoder start";
            r = go7007_start(g, tmpl, tl);
        }
        if (!r) return 0;
        say("(restart attempt %d: %s failed: %s) ", attempt, step, libusb_strerror(r));
        nanosleep(&(struct timespec){0, 700 * 1000 * 1000}, NULL);
    }
    return r;
}

static void audio_probes(go7007_t *g, const uint8_t *boot, size_t bl, const uint8_t *tmpl, size_t tl)
{
    static const struct {
        const char *name;
        unsigned flags;
        int bclk, main;
    } cfg[] = {
        {"I2S mode 1, slave (as built)", 0x101, 8, 2},
        {"I2S mode 1, master", 0x10101, 8, 2},
        {"I2S mode 0, slave", 0x100, 8, 2},
        {"I2S mode 0, master", 0x10100, 8, 2},
        {"I2S mode 2, slave", 0x102, 8, 2},
        {"I2S mode 2, master", 0x10102, 8, 2},
        {"I2S mode 3, slave", 0x103, 8, 2},
        {"I2S mode 3, master", 0x10103, 8, 2},
        {"mode 1, master, OKI", 0x30101, 8, 2},
        {"mode 1, slave, OKI", 0x20101, 8, 2},
        {"mode 1, master, bclk 4 main 1", 0x10101, 4, 1},
        {"mode 1, master, bclk 8 main 1", 0x10101, 8, 1},
        {"mode 1, master, bclk 8 main 4", 0x10101, 8, 4},
        {"mode 1, master, bclk 16 main 4", 0x10101, 16, 4},
    };
    const int quick = getenv("DIAG_AUDIO_QUICK") != NULL; /* only the GPIO tests */
    say("\n== 7e. audio probes (DIAG_AUDIO is set) ==\n");
    say("Play sound into the DVC170's audio jacks. Each configuration: boot, rebuild and start the encoder, read 0x88 for 4 s.\n");
    int best = -1, fails = 0;
    for (int k = 0; k < (quick ? 0 : (int)(sizeof cfg / sizeof *cfg)); k++) {
#ifndef _WIN32
        alarm(90);
#endif
        go7007_fw_set_audio(cfg[k].flags, 48000, cfg[k].bclk, cfg[k].main);
        int r = restart_encoder(g, boot, bl, tmpl, tl);
        say("  [%2d] %-34s flags %05x: ", k, cfg[k].name, cfg[k].flags);
        if (r) {
            say("restart failed: %s\n", libusb_strerror(r));
            if (++fails >= 2) {
                say("  two restarts failed in a row, stopping the sweep (replug the device)\n");
                break;
            }
            continue;
        }
        fails = 0;
        async_probe(g, 8, 16384, 1, 1, 4);
        note_audio();
        if (ap_abytes && best < 0) best = k;
    }
    say("%s\n", best >= 0 ? "AUDIO DATA arrived with at least one configuration, see the lines above"
                          : "no configuration produced audio bytes");
    /* EZ-USB port pins: pins 5 and 6 are the decoder's I2C isolation and reset, so only 0-4 */
    if (!quick) {
        const int k = best >= 0 ? best : 1;
        go7007_fw_set_audio(cfg[k].flags, 48000, cfg[k].bclk, cfg[k].main);
        if (!restart_encoder(g, boot, bl, tmpl, tl)) {
            say("  EZ-USB port pins, encoder in '%s':\n", cfg[k].name);
            for (int pin = 0; pin < 5; pin++) {
                go7007_vendor(g, 0x40, 0x7f00 | (0x7f & ~(1 << pin)), 0, NULL, 0, 0);
                say("  pin %d low: ", pin);
                async_probe(g, 8, 16384, 1, 1, 3);
                note_audio();
                go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
            }
            go7007_vendor(g, 0x40, 0x7f00, 0, NULL, 0, 0);
            say("  pins 0-4 and 7 all low (5, 6 high): ");
            go7007_vendor(g, 0x40, 0x7f60, 0, NULL, 0, 0);
            async_probe(g, 8, 16384, 1, 1, 3);
            note_audio();
            go7007_vendor(g, 0x40, 0x7f7f, 0, NULL, 0, 0);
        }
    }
    /* the encoder's own GPIO pins (direction 0x3c82, data 0x3c80): one may mute or enable the audio chip. Full-rate
     * master clocks. */
    {
        go7007_fw_set_audio(0x10101, 48000, 4, 1);
        int rr = restart_encoder(g, boot, bl, tmpl, tl);
        if (rr) say("  GPIO tests skipped: the encoder would not restart (%s)\n", libusb_strerror(rr));
        if (!rr) {
            uint16_t dir0 = 0, dat0 = 0;
            go7007_read_addr(g, 0x3c82, &dir0);
            go7007_read_addr(g, 0x3c80, &dat0);
            say("  GO7007 GPIO pins (master, bclk 4 main 1): direction 0x3c82=%04x, data 0x3c80=%04x\n", dir0, dat0);
            /* the direction register reads 0 after boot, which in the Linux driver's use means all outputs, driven by
             * the data register (00ff: pins 0-7 high). The sweep below that sets direction bits may have made pins
             * inputs rather than driving them, so first drive pins with the direction left alone: pins 0-7 low one at a
             * time, pins 8-15 high. */
            say("  GPIO data only, direction left at %04x:\n", dir0);
            for (int pin = 0; pin < 16; pin++) {
#ifndef _WIN32
                alarm(90);
#endif
                const uint16_t v = (uint16_t)(pin < 8 ? dat0 & ~(1u << pin) : dat0 | (1u << pin));
                go7007_write_addr(g, 0x3c80, v);
                say("  GPIO data %04x: ", v);
                async_probe(g, 8, 16384, 1, 1, 3);
                note_audio();
            }
            static const uint16_t all[] = {0x0000, 0xffff, 0x00f0, 0x000f};
            for (size_t k = 0; k < sizeof all / sizeof *all; k++) {
                go7007_write_addr(g, 0x3c80, all[k]);
                say("  GPIO data %04x: ", all[k]);
                async_probe(g, 8, 16384, 1, 1, 3);
                note_audio();
            }
            go7007_write_addr(g, 0x3c80, dat0);
            say("  GPIO direction bits set one at a time (the earlier sweep):\n");
            for (int pin = 0; pin < 8; pin++) {
                for (int val = 0; val < 2; val++) {
#ifndef _WIN32
                    alarm(90);
#endif
                    go7007_write_addr(g, 0x3c82, (uint16_t)(dir0 | 1u << pin));
                    go7007_write_addr(g, 0x3c80, (uint16_t)((dat0 & ~(1u << pin)) | ((unsigned)val << pin)));
                    say("  GPIO pin %d = %d: ", pin, val);
                    async_probe(g, 8, 16384, 1, 1, 3);
                    note_audio();
                }
                go7007_write_addr(g, 0x3c80, dat0);
                go7007_write_addr(g, 0x3c82, dir0);
            }
            diag_init_decoder(g);
        }
    }
    say("%s\n", audio_seen ? "NON-ZERO AUDIO was seen: see the marked lines"
                           : "every audio sample in every test was exactly zero");
    go7007_fw_set_audio(0, 0, 0, 0);
    say("end of audio probes\n");
}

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
        if (f) fclose(f);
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
    if (!stage_usb()) goto summary;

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
        if (go7007_read_addr(g, (uint16_t)(0x3c80 + k), &gp[k])) gpok = 0;
    say("gpio 0x3c80=%04x 0x3c81=%04x 0x3c82=%04x   (a working DVC170 gave 00ff 003f 0000)\n", gp[0], gp[1], gp[2]);
    int ndev = 0, have21 = 0;
    for (int a = 0x08; a < 0x78; a++) {
        uint8_t v;
        if (go7007_i2c_read(g, (uint8_t)a, 0x00, &v) || v == 0xff) continue;
        ndev++;
        if (a == 0x21) have21 = 1;
        say("i2c 0x%02x answers; regs 0x00-0x1f:", a);
        for (int reg = 0; reg < 0x20; reg++)
            say(" %02x", go7007_i2c_read(g, (uint8_t)a, (uint8_t)reg, &v) ? 0xee : v);
        say("\n");
    }
    say("expected: one device at 0x21, the decoder; 00 c8 04 0c 45 00 02 7f 80 80 ... are ADV7180 reset values\n");
    if (!gpok)
        result("encoder registers", "FAIL", "HPI register reads fail");
    else if (!have21 && ndev)
        result("i2c scan", "FAIL",
               "devices answer, but not the SAA7115 at 0x21: this unit has a different decoder, send the report");
    else if (!have21)
        result("i2c scan", "FAIL", "nothing answers on the I2C bus (a different board revision?)");
    else
        result("i2c scan", "PASS", "");

    say("== 5. decoder setup ==\n");
    int dec_ok = 0;
    if (!have21) {
        result("decoder setup", "SKIP", "no decoder at 0x21");
    } else if ((r = diag_init_decoder(g))) {
        result("decoder setup", "FAIL", libusb_strerror(r));
    } else {
        /* the same registers go7007_init_decoder writes last: they must read back what was written */
        static const struct chk_t {
            uint8_t reg, want;
        } saa[] = {{0x85, 0x20}, {0x87, 0x01}, {0xcc, 0xd0}, {0xcd, 0x02}, {0xce, 0xf8}, {0, 0}},
          adv[] = {{0x00, 0x34}, {0x04, 0xc5}, {0xe6, 0x4f}, {0, 0}};
        const int is_adv = go7007_decoder_is_adv7180(g);
        say("decoder chip: %s\n", is_adv ? "ADV7180 (Analog Devices)" : "SAA7115 (Philips)");
        const struct chk_t *chk = is_adv ? adv : saa;
        int bad = 0;
        for (size_t i = 0; chk[i].want; i++) {
            uint8_t v = 0xee;
            go7007_i2c_read(g, 0x21, chk[i].reg, &v);
            say("  reg 0x%02x = %02x (wrote %02x)%s\n", chk[i].reg, v, chk[i].want,
                v == chk[i].want ? "" : "  MISMATCH");
            bad += v != chk[i].want;
        }
        dec_ok = !bad;
        result("decoder setup", bad ? "FAIL" : "PASS", bad ? "registers do not hold what was written" : "");
    }

    say("== 6. video signal ==\n");
    if (have21) {
        const int is_adv = go7007_decoder_is_adv7180(g);
        static const struct {
            int lo, hi;
        } rng[] = {{0x00, 0x1f}, {0x80, 0x8f}, {0x00, 0x1f}, {0xe0, 0xef}};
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
            static const char *std[] = {"NTSC-M/J", "NTSC-4.43",         "PAL-M",    "PAL-60", "PAL-B/G/H/I/D",
                                        "SECAM",    "PAL-Combination N", "SECAM-525"};
            uint8_t s10 = 0;
            go7007_i2c_read(g, 0x21, 0x10, &s10);
            say("ADV7180 status 0x10=%02x: in lock %s, colour locked %s, standard %s\n", s10, s10 & 1 ? "yes" : "no",
                s10 & 4 ? "yes" : "no", std[(s10 >> 4) & 7]);
        }
        say("lock: %s, standard: %s\n", st & 1 ? "yes" : "NO", st & 0x20 ? "60 Hz" : "50 Hz");
        if (!(st & 1))
            result(
                "video signal", "FAIL",
                "decoder does not lock: nothing on the composite input, wrong input, or no sync. The encoder test below still runs");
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
        say("mode: lock (input names for the %s)\n",
            is_adv ? "ADV7180: composite AIN1-6, S-Video AIN1/2, 3/4, 5/6" : "SAA7115");
        int best = -1, bestc = -1; /* first input that locks, and first that locks with colour (ADV7180 status bit 2) */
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
                say("  %d (%s%d): raw %02x %s%s\n", mode, mode < 6 ? "composite AIN" : "S-Video pair ",
                    mode < 6 ? mode + 1 : mode - 5, raw, live ? "lock" : "none", live ? "   <- picture" : "");
            else
                say("  %d (%s%d): raw %02x %s%s\n", mode, mode < 6 ? "composite AI1" : "S-Video pair ",
                    mode < 6 ? mode + 1 : mode - 5, raw, live ? "lock" : "none", live ? "   <- picture" : "");
            if (live && best < 0) best = mode;
            if (live && is_adv && (raw & 4) && bestc < 0) bestc = mode;
        }
        if (is_adv && bestc >= 0 && bestc != best) {
            say("input %d locks first but without colour (luma only: another source is on the S-Video jack?); streaming from input %d, which has colour\n",
                best, bestc);
            best = bestc;
        }
        go7007_set_input(g, 0); /* the apps' composite input */
        if (best >= 0 && best != (go7007_decoder_is_adv7180(g) ? 4 : 0)) {
            go7007_set_input_mode(
                g, best); /* stream from where the picture is, also after every later re-initialisation */
            diag_input = best;
        }
        if (best >= 0)
            result("input scan", "PASS",
                   best == (go7007_decoder_is_adv7180(g) ? 4 : 0)
                       ? "the picture is on the apps' composite input"
                       : "a picture is on another input than the apps' composite one: tell me which");
        else
            result("input scan", "FAIL",
                   "no input mode shows a picture: no source connected, a dead jack, or the signal is not NTSC/PAL");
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
                say("  pin %d = %d: pins read %04x, status %02x %02x, regs 0x85=%02x 0x87=%02x%s%s\n", pin, val, back,
                    a, b, r85, r87, changed ? "   <- status changed" : "",
                    r85 != 0x20 || r87 != 0x01 ? "   <- decoder registers changed (reset?)" : "");
            }
            go7007_write_addr(g, 0x3c80, dat0);
            go7007_write_addr(g, 0x3c82, dir0);
        }
        diag_init_decoder(g); /* in case a pin reset it */
        result("gpio probe", woke ? "PASS" : "FAIL",
               woke ? "a pin changed the decoder status: tell me which" : "no pin changed the decoder status");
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
            say("  write 0x40 value %04x: result %d, read back %d bytes %02x %02x %02x, status %02x %02x, reg 0x85=%02x%s\n",
                vals[k], w, rn, rb[0], rb[1], rb[2], a, b, r85, a || b ? "   <- status changed" : "");
        }
        result("ez-usb gpio probe",
               n < 0  ? "SKIP"
               : woke ? "PASS"
                      : "FAIL",
               n < 0  ? "the bridge does not know request 0x41"
               : woke ? "a setting changed the decoder status: tell me which"
                      : "no setting changed the decoder status");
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
            diag_init_decoder(g);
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
            say("  pin %d low: reg 0x85 before %02x, while low %s%02x, after release %s%02x, status %02x %02x%s\n", pin,
                before, lr ? "(read failed) " : "", low, ar ? "(read failed) " : "", after, st1, st2,
                reset ? "   <- decoder was reset" : "");
            if (reset && cand < 0) cand = pin;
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
            static const struct {
                int lo, hi;
            } dr[] = {{0x00, 0x1f}, {0x40, 0x4f}, {0x80, 0x8f}};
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
            diag_init_decoder(g);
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
            snprintf(msg, sizeof msg,
                     live ? "the decoder status is alive after a reset: the reset line is pin %d"
                          : "pin %d resets the decoder, but the status stays 00",
                     cand);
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
        diag_init_decoder(g);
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
            if (go7007_i2c_read(g, 0x21, 0x00, &ver[i])) ver[i] = 0xee;
            int c = ver[i] & 0x0f;
            name[i] = (char)(c < 10 ? '0' + c : 'a' + c - 10);
        }
        name[16] = 0;
        say("raw:");
        for (int i = 0; i < 16; i++)
            say(" %02x", ver[i]);
        say("\nname: %s\n", name);
        diag_init_decoder(g); /* reg 0 is the ADV7180's input control: undo the writes above */
        const char *chip = !memcmp(name, "0123456789abcdef", 16)   ? "ADV7180 (reg 0 is a plain register)"
                           : !memcmp(name + 1, "f7115", 5)         ? "SAA7115"
                           : !memcmp(name + 1, "f7114", 5)         ? "SAA7114"
                           : !memcmp(name + 1, "f7113", 5)         ? "SAA7113"
                           : !memcmp(name, "0000", 4)              ? "GM7113C (SAA7113 clone)"
                           : !memcmp(name, "1111111111111111", 16) ? "CJC7113 (SAA7113 clone)"
                                                                   : "unknown";
        say("chip: %s\n", chip);
        int known = strstr(chip, "7115") || strstr(chip, "7114") || strstr(chip, "ADV7180");
        result("decoder chip id", known ? "PASS" : "FAIL",
               known ? "a chip the setup knows" : "unknown decoder: the setup may be for the wrong chip");
    }

    if (have21 && getenv("DIAG_SAA7113")) {
        /* Linux gm7113c_init (composite AI11), then the 7113 output setup: the encoder stream below runs with it */
        say("== 6h. SAA7113/GM7113C setup (DIAG_SAA7113 is set) ==\n");
        static const uint8_t t[] = {0x01, 0x08, 0x02, 0xc0, 0x03, 0x33, 0x04, 0x00, 0x05, 0x00, 0x06, 0xe9,
                                    0x07, 0x0d, 0x08, 0x98, 0x09, 0x01, 0x0a, 0x80, 0x0b, 0x47, 0x0c, 0x40,
                                    0x0d, 0x00, 0x0e, 0x01, 0x0f, 0x2a, 0x10, 0x00, 0x11, 0x0c, 0x12, 0x01,
                                    0x13, 0x00, 0x14, 0x00, 0x15, 0x00, 0x16, 0x00, 0x17, 0x00};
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

    if (getenv("DIAG_I2CMAP")) {
        /* Read-only: for every 7-bit address do the controller's read cycle (as go7007_i2c_read does, register 0) and
         * record the data AND the controller's status register 0x1402 afterwards. Write-only chips (most audio codecs)
         * read 0xff, but an address that acknowledges may leave a different status than an empty one. Nothing is
         * written to any device. */
        say("== 6i. I2C acknowledge map (DIAG_I2CMAP is set) ==\n");
        static uint16_t stat[128], stat2[128];
        static uint8_t data[128];
        static int ok[128];
        for (int addr = 0x03; addr < 0x78; addr++) {
#ifndef _WIN32
            alarm(90);
#endif
            uint16_t st = 0, d = 0;
            int w = 0;
            for (; w < 10; w++) {
                if (go7007_read_addr(g, 0x1402, &st) || !(st & 7)) break;
                nanosleep(&(struct timespec){0, 20 * 1000 * 1000}, NULL);
            }
            go7007_write_addr(g, 0x1406, 0);
            go7007_write_addr(g, 0x1408, 0);
            go7007_read_addr(g, 0x1409, &d);
            go7007_write_addr(g, 0x1407, (uint16_t)((addr << 9) | 0x0100));
            int ready = 0;
            for (w = 0; w < 10; w++) {
                nanosleep(&(struct timespec){0, 5 * 1000 * 1000}, NULL);
                if (go7007_read_addr(g, 0x1402, &st)) break;
                if (st & 8) {
                    ready = 1;
                    break;
                }
            }
            go7007_read_addr(g, 0x1409, &d);
            go7007_read_addr(g, 0x1402, &stat2[addr]);
            stat[addr] = st;
            data[addr] = (uint8_t)d;
            ok[addr] = ready;
        }
        /* the most common (status, data) pair is "nothing there" */
        int bestn = 0;
        uint16_t modal = 0, modal2 = 0;
        for (int a1 = 0x03; a1 < 0x78; a1++) {
            int n = 0;
            for (int a2 = 0x03; a2 < 0x78; a2++)
                n += stat[a2] == stat[a1] && stat2[a2] == stat2[a1];
            if (n > bestn) bestn = n, modal = stat[a1], modal2 = stat2[a1];
        }
        say("typical empty address: status while reading %04x, after %04x, data ff (%d of %d addresses look like that)\n",
            modal, modal2, bestn, 0x78 - 0x03);
        int odd = 0;
        for (int addr = 0x03; addr < 0x78; addr++) {
            if (stat[addr] != modal || stat2[addr] != modal2 || data[addr] != 0xff || !ok[addr]) {
                say("  0x%02x: data %02x, status %04x then %04x%s%s\n", addr, data[addr], stat[addr], stat2[addr],
                    ok[addr] ? "" : " (never ready)",
                    addr == 0x21 ? "   <- the ADV7180" : "   <- DIFFERENT from an empty address");
                odd++;
            }
        }
        say("%d address(es) differ from the empty pattern\n", odd);
        result("i2c ack map", "PASS", "see section 6i");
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
                if (go7007_read_interrupt(g, &iv, &id, k ? 300 : 800)) break;
                say(" (%04x,%04x)", iv, id);
            }
            say("\n");
            fs.mj = mjpeg_new();
            FILE *dump = fopen("go7007-stream.bin", "wb");
            size_t dumped = 0;
            static uint8_t buf[16384], first[256];
            size_t nfirst = 0;
            unsigned long raw = 0, reads = 0, timeouts = 0;
            time_t end = time(NULL) + secs;
            fs.t0 = now_ms();
            int lastr = 0;
            while (time(NULL) < end) {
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
            say("video endpoint 0x86: %lu bytes in %lu reads (%lu timeouts); audio endpoint 0x88 not polled (a timed-out poll stalls the video)\n",
                raw, reads, timeouts);
            if (nfirst) {
                say("first %zu video bytes (a JPEG frame starts ff d8):\n", nfirst);
                hexdump(first, nfirst);
            }
            if (dump) fclose(dump);
            say("stream parser: %u frames (%zu-%zu bytes), decoder: %u ok, %u failed", fs.frames, fs.minlen, fs.maxlen,
                fs.ok, fs.bad);
            if (fs.ok) say(", picture %dx%d, mean luma %u (16 = black, 235 = white)", fs.w, fs.h, fs.meany);
            say("\nfiles written for the report: go7007-stream.bin (raw video endpoint, up to 4 MB), go7007-frame.jpg\n");
            mjpeg_free(fs.mj);
            if (raw && getenv("DIAG_THROUGHPUT")) {
                throughput_probes(g);
                result("throughput probes", "PASS", "see section 7c");
            }
            if (raw && fs.ok && have21 && getenv("DIAG_SVIDEO") && go7007_decoder_is_adv7180(g)) {
                svideo_probes(g);
                result("s-video probes", "PASS", "see section 7d");
            }
            if (raw && fs.ok && have21 && getenv("DIAG_PICTURE")) {
                if (go7007_decoder_is_adv7180(g)) {
                    picture_probes(g);
                    result("picture probes", "PASS", "see section 7b");
                } else {
                    result("picture probes", "SKIP",
                           "the probes write ADV7180 registers; this unit has another decoder");
                }
            }
            if (raw && getenv("DIAG_AUDIO")) {
                audio_probes(g, boot, bl, tmpl, tl);
                result("audio probes", "PASS", "see section 7e");
            }
            if (!raw)
                result(
                    "video stream", "FAIL",
                    "the encoder started but sent no data on endpoint 0x86 (it normally waits for a video signal: check the input scan above)");
            else if (!fs.frames)
                result("video stream", "FAIL",
                       "data arrives, but the parser found no JPEG frame: send go7007-stream.bin");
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
    say("\n%s\n",
        nfail
            ? "Some stages failed. Unplug the device, wait 5 seconds, plug it in, and send the report file, go7007-stream.bin and go7007-frame.jpg if they exist (and tell which\n"
              "operating system and which USB port or hub this was)."
            : "All stages passed.");
    if (rep) fclose(rep);
    return nfail ? 1 : 0;
}
