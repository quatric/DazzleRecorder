/* DazzleRecorder engine for the Windows and Linux GUIs; see app_core.h. */
#include "app_core.h"
#include "cc608.h"
#include "recorder.h"
#include "sysaudio.h"
#include "monitor_ring.h"
#include "picshift.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#define DIR_SEP '\\'
#else
#include <sys/stat.h>
#include <unistd.h>
#define DIR_SEP '/'
#endif

/* Monotonic clock. clock_gettime() only exists from macOS 10.12, so macOS
   uses mach_absolute_time(), which is there on every version. */
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
static void mono_ts(struct timespec *ts)
{
#ifdef __APPLE__
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    uint64_t ns = t / tb.denom * tb.numer + t % tb.denom * tb.numer / tb.denom;
    ts->tv_sec = (time_t)(ns / 1000000000u);
    ts->tv_nsec = (long)(ns % 1000000000u);
#else
    clock_gettime(CLOCK_MONOTONIC, ts);
#endif
}

#define CC_LOG_LINES 256
#define CC_LINE_LEN  256
#define RING_FRAMES  32768 /* power of two, ~680 ms at 48 kHz */

struct app {
    dvc100_t *dev;
    int pic[5]; /* picture controls as last set */
    int w, h, pal;
    volatile int deinterlace;
    volatile int widescreen;
    volatile int shift_x, shift_y;
    volatile int soft_y; /* the part of shift_y the capture window could not do */
    uint8_t *shifted;
    volatile int stop_after; /* minutes, 0 = no limit */
    volatile int preview;    /* 0: frames are not converted for display (recording is unaffected) */
    int yuyv;                /* the preview keeps YUYV frames instead of RGB (app_set_preview_yuyv) */

    pthread_mutex_t frame_lock;
    uint32_t *rgb, *spare; /* latest preview frame and the one being converted */
    uint8_t *blend;        /* one deinterlaced YUYV line */
    uint64_t seq;

    int16_t ring_frames[RING_FRAMES * 2];
    monitor_ring_t ring;
    volatile int peak[2];
    int audio_rate, audio_ok;
    char audio_problem[260];
    sa_output_t *out;
    volatile int monitor;

    pthread_mutex_t rec_lock;
    recorder_t *rec;
    struct timespec rec_t0;
    uint64_t silence_frames, silence_fed; /* video frames and samples of silence while there is no audio */
    char rec_path[1024];

    /* closed captions: the decoder, and its log as a ring of lines to poll */
    pthread_mutex_t cc_lock, cc_log_lock; /* decoder; log ring (taken from inside the decoder) */
    cc608_t *cc;
    volatile int line21;
    char cc_log[CC_LOG_LINES][CC_LINE_LEN];
    uint64_t cc_count; /* lines logged since the start */
};

/* ---- video ---- */

static inline uint32_t yuv_rgb(int y, int u, int v)
{
    int c = 298 * (y - 16), d = u - 128, e = v - 128;
    int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static void frame_cb(const dvc100_frame_t *f, void *user)
{
    app_t *a = user;
    pthread_mutex_lock(&a->cc_lock);
    if (a->cc) cc608_frame(a->cc, f->data, f->width, f->height, f->top_field_first);
    pthread_mutex_unlock(&a->cc_lock);
    /* after the captions, which need line 21 where the source put it */
    const uint8_t *pic =
        picshift_yuyv_copy(&a->shifted, f->data, f->width, f->height, __atomic_load_n(&a->shift_x, __ATOMIC_RELAXED),
                           __atomic_load_n(&a->soft_y, __ATOMIC_RELAXED));
    pthread_mutex_lock(&a->rec_lock);
    if (a->rec) {
        rec_video(a->rec, pic); /* full interlaced frame; ffmpeg deinterlaces properly */
        if (!a->audio_ok) {
            /* no audio input: feed 48 kHz silence so the recording still has its audio clock
             * (1920 samples per PAL frame, 1601.6 per NTSC frame) */
            static const int16_t zeros[2 * 1922] = {0};
            uint64_t due = ++a->silence_frames * (a->pal ? 1920 : 8008) / (a->pal ? 1 : 5);
            int n = (int)(due - a->silence_fed);
            rec_audio(a->rec, zeros, n);
            a->silence_fed = due;
        }
    }
    pthread_mutex_unlock(&a->rec_lock);

    if (!__atomic_load_n(&a->preview, __ATOMIC_RELAXED)) return;
    const size_t stride = (size_t)f->width * 2;
    const int deint = __atomic_load_n(&a->deinterlace, __ATOMIC_RELAXED);
    if (__atomic_load_n(&a->yuyv, __ATOMIC_ACQUIRE)) {
        uint8_t *d = (uint8_t *)a->spare;
        for (int y = 0; y < f->height; y++, d += stride) {
            const uint8_t *s = pic + (size_t)y * stride;
            if (deint && y + 1 < f->height) {
                for (size_t i = 0; i < stride; i++)
                    d[i] = (uint8_t)((s[i] + s[i + stride] + 1) >> 1);
            } else {
                memcpy(d, s, stride);
            }
        }
    } else
        for (int y = 0; y < f->height; y++) {
            const uint8_t *s = pic + (size_t)y * stride;
            if (deint && y + 1 < f->height) {
                /* preview only: line blend, cheap and removes combing on motion */
                const uint8_t *n = s + stride;
                for (size_t i = 0; i < stride; i++)
                    a->blend[i] = (uint8_t)((s[i] + n[i] + 1) >> 1);
                s = a->blend;
            }
            uint32_t *d = a->spare + (size_t)y * f->width;
            for (int x = 0; x < f->width; x += 2, s += 4) {
                d[x] = yuv_rgb(s[0], s[1], s[3]);
                d[x + 1] = yuv_rgb(s[2], s[1], s[3]);
            }
        }
    pthread_mutex_lock(&a->frame_lock);
    uint32_t *t = a->rgb;
    a->rgb = a->spare;
    a->spare = t;
    a->seq++;
    pthread_mutex_unlock(&a->frame_lock);
}

int app_get_frame(app_t *a, uint32_t *buf, uint64_t *seq)
{
    int copied = 0;
    pthread_mutex_lock(&a->frame_lock);
    if (a->seq != *seq) {
        if (a->yuyv) {
            const uint8_t *s = (const uint8_t *)a->rgb;
            for (size_t i = 0, n = (size_t)a->w * a->h; i < n; i += 2, s += 4) {
                buf[i] = yuv_rgb(s[0], s[1], s[3]);
                buf[i + 1] = yuv_rgb(s[2], s[1], s[3]);
            }
        } else {
            memcpy(buf, a->rgb, (size_t)a->w * a->h * 4);
        }
        *seq = a->seq;
        copied = 1;
    }
    pthread_mutex_unlock(&a->frame_lock);
    return copied;
}

void app_set_preview_yuyv(app_t *a, int on)
{
    pthread_mutex_lock(&a->frame_lock);
    __atomic_store_n(&a->yuyv, on, __ATOMIC_RELEASE);
    memset(a->rgb, on ? 0x80 : 0, (size_t)a->w * a->h * 4); /* grey in YUYV, black in RGB */
    a->seq++;
    pthread_mutex_unlock(&a->frame_lock);
}

int app_get_frame_yuyv(app_t *a, uint8_t *buf, uint64_t *seq)
{
    int copied = 0;
    pthread_mutex_lock(&a->frame_lock);
    if (a->yuyv && a->seq != *seq) {
        memcpy(buf, a->rgb, (size_t)a->w * a->h * 2);
        *seq = a->seq;
        copied = 1;
    }
    pthread_mutex_unlock(&a->frame_lock);
    return copied;
}

/* ---- audio ---- */

static void audio_cb(const int16_t *s, int frames, void *user)
{
    app_t *a = user;
    monitor_ring_write(&a->ring, s, frames, a->peak);

    pthread_mutex_lock(&a->rec_lock);
    if (a->rec) rec_audio(a->rec, s, frames);
    pthread_mutex_unlock(&a->rec_lock);
}

/* monitor playback: about 100 ms behind the input (see monitor_ring.h) */
static void output_cb(int16_t *out, int frames, void *user)
{
    app_t *a = user;
    int mon = __atomic_load_n(&a->monitor, __ATOMIC_RELAXED);
    monitor_ring_read(&a->ring, (uint32_t)a->audio_rate * 100 / 1000, out, NULL, NULL, frames, mon ? 1.0f : 0.0f);
}

void app_peaks(app_t *a, double db[2])
{
    for (int c = 0; c < 2; c++) {
        int p = __atomic_exchange_n(&a->peak[c], 0, __ATOMIC_RELAXED);
        db[c] = p > 0 ? 20 * log10(p / 32768.0) : -60;
        if (db[c] < -60) db[c] = -60;
    }
}

void app_move_picture(app_t *a, int dir)
{
    int x = a->shift_x, y = a->shift_y;
    picshift_nudge(dir, &x, &y);
    __atomic_store_n(&a->shift_x, x, __ATOMIC_RELAXED);
    __atomic_store_n(&a->shift_y, y, __ATOMIC_RELAXED);
    __atomic_store_n(&a->soft_y, dvc100_set_position(a->dev, y), __ATOMIC_RELAXED);
    app_set_setting_int("shift_x", x);
    app_set_setting_int("shift_y", y);
}

void app_set_monitor(app_t *a, int on)
{
    __atomic_store_n(&a->monitor, on, __ATOMIC_RELAXED);
}
const char *app_audio_problem(app_t *a)
{
    return a->audio_problem[0] ? a->audio_problem : NULL;
}

/* (Re)starts the audio input from the box or, if selected, the computer's Line In. */
static void start_audio(app_t *a)
{
    int r;
    a->audio_problem[0] = 0;
    if ((r = dvc100_audio_start(a->dev, audio_cb, a, &a->audio_rate)) == 0) {
        pthread_mutex_lock(&a->rec_lock);
        a->audio_ok = 1;
        pthread_mutex_unlock(&a->rec_lock);
        monitor_ring_restart(&a->ring);
        if (!a->out) {
            a->out = sa_output_start(a->audio_rate, output_cb, a);
            if (!a->out) snprintf(a->audio_problem, sizeof(a->audio_problem), "No audio output device for monitoring");
        }
    } else {
        const char *why = sa_last_error();
        snprintf(a->audio_problem, sizeof(a->audio_problem), "Audio unavailable: %s", why ? why : dvc100_strerror(r));
    }
}

void app_set_audio_source(app_t *a, int line_in)
{
    pthread_mutex_lock(&a->rec_lock);
    a->audio_ok = 0; /* recordings get silence while the input is switched */
    pthread_mutex_unlock(&a->rec_lock);
    dvc100_audio_stop(a->dev);
    sa_set_line_in(line_in);
    app_set_setting_int("line_in", line_in ? 1 : 0);
    start_audio(a);
}

/* ---- device ---- */

static int g_last_error;
int app_last_error(void)
{
    return g_last_error;
}

static const int pic_default[5] = {128, 128, 128, 128, 0};

app_t *app_open(dvc100_input_t input, dvc100_norm_t norm, char *err, int errlen)
{
    dvc100_t *dev = NULL;
    int r = dvc100_open(&dev, 0, 0);
    if (!r) r = dvc100_init(dev, input, norm);
    g_last_error = r;
    if (r) {
#ifdef _WIN32
        const char *hint = "program, and that the Dazzle driver is installed (run dazzle-driver.exe, see README).";
#elif defined(__linux__)
        const char *hint = "program, and that you may access it (install the udev rule, see README).";
#else
        const char *hint = "app.";
#endif
#ifdef _WIN32
        if (r == DVC100_ERR_NO_DRIVER) {
            if (err && errlen > 0)
                snprintf(
                    err, (size_t)errlen,
                    "%s.\n\nThe Dazzle driver (WinUSB, or libusbK on Windows XP to 8.0) needs to be installed for it. "
                    "This takes a few seconds and needs administrator rights.",
                    dvc100_strerror(r));
        } else
#endif
            if (err && errlen > 0)
            snprintf(err, (size_t)errlen, "%s.\n\nCheck that the device is plugged in and not in use by another %s",
                     dvc100_strerror(r), hint);
        dvc100_close(dev);
        return NULL;
    }
    app_t *a = calloc(1, sizeof(*a));
    if (!a) {
        if (err && errlen > 0) snprintf(err, (size_t)errlen, "out of memory");
        dvc100_close(dev);
        return NULL;
    }
    a->dev = dev;
    for (int i = 0; i < 5; i++)
        a->pic[i] = pic_default[i];
    a->ring.frames = a->ring_frames;
    a->ring.size = RING_FRAMES;
    a->pal = dvc100_current_norm(dev) == DVC100_NORM_PAL;
    a->w = 720;
    a->h = a->pal ? 576 : 480;
    a->preview = 1;
    a->rgb = calloc((size_t)a->w * a->h, 4);
    a->spare = calloc((size_t)a->w * a->h, 4);
    a->blend = malloc((size_t)a->w * 2);
    a->audio_rate = 48000;
    pthread_mutex_init(&a->frame_lock, NULL);
    pthread_mutex_init(&a->rec_lock, NULL);
    pthread_mutex_init(&a->cc_lock, NULL);
    pthread_mutex_init(&a->cc_log_lock, NULL);

    if (!a->rgb || !a->spare || !a->blend) {
        if (err && errlen > 0) snprintf(err, (size_t)errlen, "out of memory");
        app_close(a);
        return NULL;
    }
    if ((r = dvc100_start(dev, frame_cb, a))) {
        if (err && errlen > 0) snprintf(err, (size_t)errlen, "Video streaming failed: %s", dvc100_strerror(r));
        app_close(a);
        return NULL;
    }
    a->shift_x = picshift_clamp(app_setting_int("shift_x", 0));
    a->shift_y = picshift_clamp(app_setting_int("shift_y", 0));
    a->soft_y = dvc100_set_position(a->dev, a->shift_y);
    sa_set_line_in(app_setting_int("line_in", 0));
    start_audio(a);
    return a;
}

void app_close(app_t *a)
{
    if (!a) return;
    pthread_mutex_lock(&a->rec_lock);
    recorder_t *rec = a->rec;
    a->rec = NULL;
    pthread_mutex_unlock(&a->rec_lock);
    if (rec) rec_close(rec);
    sa_output_stop(a->out);
    dvc100_close(a->dev); /* stops video and audio */
    pthread_mutex_destroy(&a->frame_lock);
    pthread_mutex_destroy(&a->rec_lock);
    cc608_free(a->cc);
    pthread_mutex_destroy(&a->cc_lock);
    pthread_mutex_destroy(&a->cc_log_lock);
    free(a->rgb);
    free(a->spare);
    free(a->blend);
    free(a->shifted);
    free(a);
}

int app_width(app_t *a)
{
    return a->w;
}
int app_height(app_t *a)
{
    return a->h;
}
int app_is_pal(app_t *a)
{
    return a->pal;
}
void app_set_input(app_t *a, dvc100_input_t input)
{
    dvc100_set_input(a->dev, input);
}
void app_set_picture(app_t *a, int i, int v)
{
    if (i < 0 || i > 4) return;
    a->pic[i] = v < 0 ? pic_default[i] : v > 255 ? 255 : v;
    switch (i) {
    case 0:
        dvc100_set_brightness(a->dev, a->pic[i]);
        break;
    case 1:
        dvc100_set_contrast(a->dev, a->pic[i]);
        break;
    case 2:
        dvc100_set_hue(a->dev, a->pic[i]);
        break;
    case 3:
        dvc100_set_saturation(a->dev, a->pic[i]);
        break;
    case 4:
        dvc100_set_sharpness(a->dev, a->pic[i]);
        break;
    }
}
int app_get_picture(app_t *a, int i)
{
    return i < 0 || i > 4 ? 0 : a->pic[i];
}
void app_set_deinterlace(app_t *a, int on)
{
    __atomic_store_n(&a->deinterlace, on, __ATOMIC_RELAXED);
}

/* ---- line 21 and closed captions ---- */

static void cc_log_line(const char *line, void *user)
{
    app_t *a = user;
    pthread_mutex_lock(&a->cc_log_lock);
    snprintf(a->cc_log[a->cc_count % CC_LOG_LINES], CC_LINE_LEN, "%s", line);
    a->cc_count++;
    pthread_mutex_unlock(&a->cc_log_lock);
}

static void apply_line21(app_t *a)
{
    dvc100_set_show_line21(a->dev, a->line21 || a->cc != NULL);
    /* line 21 moves where the window starts, so how far it can go changes with it */
    __atomic_store_n(&a->soft_y, dvc100_set_position(a->dev, a->shift_y), __ATOMIC_RELAXED);
}

void app_set_show_line21(app_t *a, int on)
{
    a->line21 = on != 0;
    apply_line21(a);
}

void app_set_captions(app_t *a, int on)
{
    pthread_mutex_lock(&a->cc_lock);
    if (on && !a->cc)
        a->cc = cc608_new(cc_log_line, a);
    else if (!on && a->cc) {
        cc608_free(a->cc);
        a->cc = NULL;
    }
    pthread_mutex_unlock(&a->cc_lock);
    apply_line21(a);
}

int app_captions(app_t *a)
{
    pthread_mutex_lock(&a->cc_lock);
    int on = a->cc != NULL;
    pthread_mutex_unlock(&a->cc_lock);
    return on;
}

int app_caption_read(app_t *a, uint64_t *cursor, char *line, int len)
{
    int got = 0;
    pthread_mutex_lock(&a->cc_log_lock);
    if (*cursor + CC_LOG_LINES < a->cc_count) /* fell behind: skip what was overwritten */
        *cursor = a->cc_count - CC_LOG_LINES;
    if (*cursor < a->cc_count) {
        snprintf(line, (size_t)len, "%s", a->cc_log[*cursor % CC_LOG_LINES]);
        (*cursor)++;
        got = 1;
    }
    pthread_mutex_unlock(&a->cc_log_lock);
    return got;
}
void app_set_preview(app_t *a, int on)
{
    __atomic_store_n(&a->preview, on != 0, __ATOMIC_RELAXED);
}
int app_preview(app_t *a)
{
    return __atomic_load_n(&a->preview, __ATOMIC_RELAXED);
}
void app_set_widescreen(app_t *a, int on)
{
    a->widescreen = on;
}

/* ---- files ---- */

FILE *app_fopen(const char *path, const char *mode)
{
#ifdef _WIN32
    wchar_t wp[1024], wm[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 1024) || !MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8))
        return NULL;
    return _wfopen(wp, wm);
#else
    return fopen(path, mode);
#endif
}

static int make_dir(const char *path)
{
#ifdef _WIN32
    wchar_t wp[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 1024)) return -1;
    return CreateDirectoryW(wp, NULL) || GetLastError() == ERROR_ALREADY_EXISTS ? 0 : -1;
#else
    return mkdir(path, 0755) == 0 || access(path, F_OK) == 0 ? 0 : -1;
#endif
}

void app_timestamped_path(const char *folder, const char *ext, char *out, int len)
{
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[64];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d at %H.%M.%S", &tm);
    size_t fl = strlen(folder);
    int sep = fl && folder[fl - 1] != '/' && folder[fl - 1] != '\\';
    snprintf(out, (size_t)len, "%s%s" APP_NAME " %s.%s", folder, sep ? (DIR_SEP == '/' ? "/" : "\\") : "", stamp, ext);
    /* a second file in the same second (two snapshots, or a quick stop and start) must not overwrite the first */
    for (int n = 2; n < 1000; n++) {
        FILE *f = app_fopen(out, "rb");
        if (!f) break;
        fclose(f);
        snprintf(out, (size_t)len, "%s%s" APP_NAME " %s (%d).%s", folder, sep ? (DIR_SEP == '/' ? "/" : "\\") : "",
                 stamp, n, ext);
    }
}

void app_default_folder(char *out, int len)
{
#ifdef _WIN32
    static const GUID videos = {0x18989b1d, 0x99b5, 0x455b, {0x84, 0x1c, 0xab, 0x7c, 0x74, 0xe4, 0xdd, 0xfc}};
    PWSTR w = NULL;
    out[0] = 0;
    /* SHGetKnownFolderPath is Vista and later; Windows XP has SHGetFolderPath */
    typedef HRESULT(WINAPI * known_t)(const GUID *, DWORD, HANDLE, PWSTR *);
    HMODULE sh = LoadLibraryW(L"shell32.dll");
    known_t known = sh ? (known_t)(void *)GetProcAddress(sh, "SHGetKnownFolderPath") : NULL;
    if (known) {
        if (SUCCEEDED(known(&videos, 0, NULL, &w))) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, len, NULL, NULL);
        CoTaskMemFree(w);
    } else {
        wchar_t xp[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_MYVIDEO, NULL, 0, xp)))
            WideCharToMultiByte(CP_UTF8, 0, xp, -1, out, len, NULL, NULL);
    }
    if (sh) FreeLibrary(sh);
    if (!out[0]) {
        const char *p = getenv("USERPROFILE");
        snprintf(out, (size_t)len, "%s", p ? p : ".");
    }
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    snprintf(out, (size_t)len, "%s/Movies", home ? home : ".");
    if (access(out, F_OK) != 0) snprintf(out, (size_t)len, "%s", home ? home : ".");
#else
    const char *home = getenv("HOME");
    char cfg[1024], line[1024];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    snprintf(cfg, sizeof(cfg), "%s/user-dirs.dirs", xdg && *xdg ? xdg : "");
    if (!(xdg && *xdg)) snprintf(cfg, sizeof(cfg), "%s/.config/user-dirs.dirs", home ? home : "");
    snprintf(out, (size_t)len, "%s/Videos", home ? home : ".");
    FILE *f = fopen(cfg, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char *v = strstr(line, "XDG_VIDEOS_DIR=\"");
            if (v != line) continue;
            v += 16;
            char *end = strchr(v, '"');
            if (end) *end = 0;
            if (!strncmp(v, "$HOME", 5))
                snprintf(out, (size_t)len, "%s%s", home ? home : "", v + 5);
            else
                snprintf(out, (size_t)len, "%s", v);
        }
        fclose(f);
    }
    if (access(out, F_OK) != 0) snprintf(out, (size_t)len, "%s", home ? home : ".");
#endif
}

/* ---- settings ---- */

static void settings_path(char *out, size_t len)
{
#ifdef _WIN32
    const char *base = getenv("APPDATA");
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s\\" APP_NAME, base ? base : ".");
    make_dir(dir);
    snprintf(out, len, "%s\\settings.ini", dir);
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s/Library/Application Support/" APP_NAME, home ? home : ".");
    make_dir(dir);
    snprintf(out, len, "%s/settings.ini", dir);
#else
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char base[1024], dir[1100];
    if (xdg && *xdg)
        snprintf(base, sizeof(base), "%s", xdg);
    else
        snprintf(base, sizeof(base), "%s/.config", home ? home : ".");
    make_dir(base);
    snprintf(dir, sizeof(dir), "%s/dazzle-capture", base);
    make_dir(dir);
    snprintf(out, len, "%s/settings.ini", dir);
#endif
}

void app_setting_str(const char *key, char *out, int len, const char *def)
{
    char path[1200], line[1200];
    size_t kl = strlen(key);
    snprintf(out, (size_t)len, "%s", def ? def : "");
    settings_path(path, sizeof(path));
    FILE *f = app_fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, kl) || line[kl] != '=') continue;
        line[strcspn(line, "\r\n")] = 0;
        snprintf(out, (size_t)len, "%s", line + kl + 1);
    }
    fclose(f);
}

int app_setting_int(const char *key, int def)
{
    char v[32];
    app_setting_str(key, v, sizeof(v), "");
    return v[0] ? atoi(v) : def;
}

void app_set_setting_str(const char *key, const char *v)
{
    char path[1200], line[1200];
    size_t kl = strlen(key), used = 0, cap = 4096;
    char *all = malloc(cap);
    if (!all) return;
    all[0] = 0;
    settings_path(path, sizeof(path));
    FILE *f = app_fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, key, kl) && line[kl] == '=') continue;
            size_t n = strlen(line);
            if (used + n + 2 > cap) {
                char *b = realloc(all, cap *= 2);
                if (!b) break;
                all = b;
            }
            memcpy(all + used, line, n + 1);
            used += n;
            if (n && line[n - 1] != '\n') /* a last line without a newline would swallow the new key */
                all[used++] = '\n', all[used] = 0;
        }
        fclose(f);
    }
    if ((f = app_fopen(path, "w"))) {
        fputs(all, f);
        fprintf(f, "%s=%s\n", key, v);
        fclose(f);
    }
    free(all);
}

void app_set_setting_int(const char *key, int v)
{
    char s[32];
    snprintf(s, sizeof(s), "%d", v);
    app_set_setting_str(key, s);
}

/* ---- recording ---- */

const char *const app_quality_names[APP_QUALITIES] = {
    "MPEG-2 Standard (6 Mbit/s)",
    "MPEG-2 High (8 Mbit/s)",
    "MPEG-2 Maximum (9.5 Mbit/s)",
    "H.264 Standard (CRF 23)",
    "H.264 High (CRF 20)",
    "H.264 Maximum (CRF 17)",
    "H.264 2 Mbit/s",
    "H.264 4 Mbit/s",
    "H.264 6 Mbit/s",
    "H.264 8 Mbit/s",
    "H.264 10 Mbit/s",
    "H.264 15 Mbit/s",
    "H.264 20 Mbit/s",
    "H.264 30 Mbit/s",
    "Lossless (FFV1, about 90 Mbit/s)",
    "H.264 custom bitrate",
    "Lossless (Ut Video, about 90 Mbit/s)",
};

int app_record_start(app_t *a, const char *folder, int quality, int deinterlace, char *path, int pathlen, char *err,
                     int errlen)
{
    quality = quality < 0 ? 0 : quality >= APP_QUALITIES ? APP_QUALITIES - 1 : quality;
    int codec = quality == 16 ? REC_UTVIDEO : quality == 14 ? REC_LOSSLESS : quality >= 3 ? REC_H264 : REC_MPEG2;
    return app_record_start_codec(a, folder, codec,
                                  quality == 15                  ? REC_H264_LEVELS
                                  : quality == 16                ? 0
                                  : quality >= 3 && quality < 14 ? quality - 3
                                                                 : quality % 3,
                                  deinterlace, path, pathlen, err, errlen);
}

int app_record_start_codec(app_t *a, const char *folder, int codec, int level, int deinterlace, char *path, int pathlen,
                           char *err, int errlen)
{
    pthread_mutex_lock(&a->rec_lock);
    int busy = a->rec != NULL;
    pthread_mutex_unlock(&a->rec_lock);
    if (busy) {
        if (err && errlen > 0) snprintf(err, (size_t)errlen, "A recording is already in progress");
        return -1;
    }
    static const int kbps[] = {6000, 8000, 9500};
    int quality = level < 0 ? 0 : level > 2 ? 2 : level;
    int h = level < 0 ? 0 : level >= REC_H264_LEVELS ? REC_H264_LEVELS - 1 : level;
    int custom = codec == REC_H264 && level >= REC_H264_LEVELS, ck = app_setting_int("custom_kbps", 5000);
    ck = ck < 100 ? 100 : ck > 100000 ? 100000 : ck;
    if (app_is_recording(a)) { /* a second recorder would replace the first, which would then never be closed */
        snprintf(err, (size_t)errlen, "Already recording");
        return -1;
    }
    make_dir(folder);
    app_timestamped_path(folder, rec_extension(codec), path, pathlen);
    recorder_opts_t o = {
        .codec = (rec_codec_t)codec,
        .crf = custom ? 0 : rec_h264_levels[h].crf,
        .h264_kbps = custom ? ck : rec_h264_levels[h].kbps,
        .width = a->w,
        .height = a->h,
        .pal = a->pal,
        .deinterlace = deinterlace,
        .widescreen = a->widescreen,
        .video_kbps = kbps[quality],
        .audio_kbps = 224,
        .audio_rate = a->audio_rate,
    };
    recorder_t *rec = rec_open(path, &o, err, errlen);
    if (!rec) return -1;
    pthread_mutex_lock(&a->rec_lock);
    a->rec = rec;
    a->silence_frames = a->silence_fed = 0;
    mono_ts(&a->rec_t0);
    snprintf(a->rec_path, sizeof(a->rec_path), "%s", path);
    pthread_mutex_unlock(&a->rec_lock);
    return 0;
}

typedef struct {
    recorder_t *rec;
    app_done_cb done;
    void *user;
    char path[1024];
} stop_job_t;

static void *stop_thread(void *arg)
{
    stop_job_t *j = arg;
    int ok = rec_close(j->rec) == 0;
    if (j->done) j->done(j->user, ok, j->path);
    free(j);
    return NULL;
}

void app_record_stop(app_t *a, app_done_cb done, void *user)
{
    stop_job_t *j = calloc(1, sizeof(*j));
    pthread_mutex_lock(&a->rec_lock);
    recorder_t *rec = a->rec;
    a->rec = NULL;
    if (j) snprintf(j->path, sizeof(j->path), "%s", a->rec_path);
    pthread_mutex_unlock(&a->rec_lock);
    if (!rec) {
        free(j);
        return;
    }
    if (!j) { /* out of memory: still close the file */
        int ok = rec_close(rec) == 0;
        if (done) done(user, ok, "");
        return;
    }
    j->rec = rec;
    j->done = done;
    j->user = user;
    pthread_t t;
    if (pthread_create(&t, NULL, stop_thread, j) == 0)
        pthread_detach(t);
    else
        stop_thread(j);
}

int app_is_recording(app_t *a)
{
    pthread_mutex_lock(&a->rec_lock);
    int r = a->rec != NULL;
    pthread_mutex_unlock(&a->rec_lock);
    return r;
}

const int app_stop_after_minutes[APP_STOP_AFTERS] = {0, 5, 10, 15, 30, 60, 90, 120, 180, 240, 360, 480, 600, 720};
const char *const app_stop_after_names[APP_STOP_AFTERS] = {"No limit", "5 min",     "10 min",   "15 min",  "30 min",
                                                           "1 hour",   "1.5 hours", "2 hours",  "3 hours", "4 hours",
                                                           "6 hours",  "8 hours",   "10 hours", "12 hours"};

void app_set_stop_after(app_t *a, int index)
{
    a->stop_after = index >= 0 && index < APP_STOP_AFTERS ? app_stop_after_minutes[index] : 0;
}

void app_set_stop_after_minutes(app_t *a, int minutes)
{
    a->stop_after = minutes < 0 ? 0 : minutes > APP_STOP_AFTER_MAX ? APP_STOP_AFTER_MAX : minutes;
}

int app_stop_after_from_index(int index)
{
    return index >= 0 && index < APP_STOP_AFTERS ? app_stop_after_minutes[index] : 0;
}

int app_parse_stop_after(const char *text)
{
    char buf[64];
    size_t n = 0;
    for (; text && *text && n < sizeof(buf) - 1; text++)
        if (*text != ' ' && *text != '\t') buf[n++] = (char)(*text >= 'A' && *text <= 'Z' ? *text + 32 : *text);
    buf[n] = 0;
    if (!n) return -1;
    if (!strcmp(buf, "nolimit") || !strcmp(buf, "none") || !strcmp(buf, "off")) return 0;
    char *end;
    double v = strtod(buf, &end);
    if (end == buf || !(v >= 0 && v < 1e9)) /* also rejects nan, and keeps the casts below in range */
        return -1;
    double minutes;
    if (*end == ':') { /* h:mm */
        char *end2;
        long m = strtol(end + 1, &end2, 10);
        if (end2 == end + 1 || m < 0 || m > 59 || *end2) return -1;
        minutes = (long)v * 60.0 + (double)m;
    } else {
        const char *rest = end;
        while (*rest >= 'a' && *rest <= 'z')
            rest++;
        size_t ul = (size_t)(rest - end);
        char unit[16];
        if (ul >= sizeof(unit)) return -1;
        memcpy(unit, end, ul);
        unit[ul] = 0;
        if (!*unit || !strcmp(unit, "m") || !strcmp(unit, "min") || !strcmp(unit, "mins") || !strcmp(unit, "minute") ||
            !strcmp(unit, "minutes")) {
            minutes = v;
            if (*rest) return -1;
        } else if (!strcmp(unit, "h") || !strcmp(unit, "hr") || !strcmp(unit, "hrs") || !strcmp(unit, "hour") ||
                   !strcmp(unit, "hours")) {
            minutes = v * 60.0;
            if (*rest) { /* "2h15", "2h15min" */
                char *end2;
                long m = strtol(rest, &end2, 10);
                if (end2 == rest || m < 0 || m > 59) return -1;
                if (strcmp(end2, "") && strcmp(end2, "m") && strcmp(end2, "min") && strcmp(end2, "mins")) return -1;
                minutes += (double)m;
            }
        } else {
            return -1;
        }
    }
    minutes += 0.5;
    if (minutes > APP_STOP_AFTER_MAX) return APP_STOP_AFTER_MAX;
    return (int)minutes;
}

void app_stop_after_label(int minutes, char *buf, int buflen)
{
    int i;
    for (i = 0; i < APP_STOP_AFTERS; i++)
        if (app_stop_after_minutes[i] == minutes) {
            snprintf(buf, (size_t)buflen, "%s", app_stop_after_names[i]);
            return;
        }
    if (minutes < 60)
        snprintf(buf, (size_t)buflen, "%d min", minutes);
    else if (minutes % 60 == 0)
        snprintf(buf, (size_t)buflen, "%d h", minutes / 60);
    else
        snprintf(buf, (size_t)buflen, "%d h %d min", minutes / 60, minutes % 60);
}

int app_stop_after_due(app_t *a)
{
    return a->stop_after > 0 && app_is_recording(a) && app_record_seconds(a) >= a->stop_after * 60.0;
}

double app_record_seconds(app_t *a)
{
    struct timespec now;
    mono_ts(&now);
    pthread_mutex_lock(&a->rec_lock);
    double s = a->rec ? (now.tv_sec - a->rec_t0.tv_sec) + (now.tv_nsec - a->rec_t0.tv_nsec) / 1e9 : 0;
    pthread_mutex_unlock(&a->rec_lock);
    return s;
}

/* ---- snapshot: minimal PNG writer (stored deflate blocks) ---- */

static uint32_t crc_table[256];

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++)
                v = v & 1 ? 0xedb88320u ^ (v >> 1) : v >> 1;
            crc_table[i] = v;
        }
    c = ~c;
    while (n--)
        c = crc_table[(c ^ *p++) & 0xff] ^ (c >> 8);
    return ~c;
}

static void be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t h[8];
    be32(h, len);
    memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (data && len) fwrite(data, 1, len, f);
    uint32_t c = crc32_update(0, (const uint8_t *)type, 4);
    if (data && len) c = crc32_update(c, data, len);
    be32(h, c);
    fwrite(h, 1, 4, f);
}

static int write_png(const char *path, const uint8_t *rgb, int w, int h)
{
    FILE *f = app_fopen(path, "wb");
    if (!f) return -1;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8, ihdr[9] = 2, ihdr[10] = ihdr[11] = ihdr[12] = 0; /* 8-bit RGB */
    png_chunk(f, "IHDR", ihdr, 13);

    size_t raw_len = (size_t)h * (1 + (size_t)w * 3), blocks = (raw_len + 65534) / 65535;
    size_t zlen = 2 + raw_len + blocks * 5 + 4;
    uint8_t *z = malloc(zlen), *raw = malloc(raw_len);
    if (!z || !raw) {
        free(z), free(raw), fclose(f);
        return -1;
    }
    for (int y = 0; y < h; y++) {
        raw[(size_t)y * (1 + (size_t)w * 3)] = 0; /* filter: none */
        memcpy(raw + (size_t)y * (1 + (size_t)w * 3) + 1, rgb + (size_t)y * w * 3, (size_t)w * 3);
    }
    uint8_t *p = z;
    *p++ = 0x78, *p++ = 0x01;
    uint32_t s1 = 1, s2 = 0;
    for (size_t off = 0; off < raw_len;) {
        uint32_t n = (uint32_t)(raw_len - off > 65535 ? 65535 : raw_len - off);
        *p++ = off + n == raw_len;
        *p++ = (uint8_t)n, *p++ = (uint8_t)(n >> 8), *p++ = (uint8_t)~n, *p++ = (uint8_t)(~n >> 8);
        memcpy(p, raw + off, n);
        for (uint32_t i = 0; i < n; i++) {
            s1 = (s1 + raw[off + i]) % 65521;
            s2 = (s2 + s1) % 65521;
        }
        p += n;
        off += n;
    }
    be32(p, s2 << 16 | s1);
    p += 4;
    png_chunk(f, "IDAT", z, (uint32_t)(p - z));
    png_chunk(f, "IEND", NULL, 0);
    free(z);
    free(raw);
    int bad = ferror(f);
    return (fclose(f) || bad) ? -1 : 0;
}

int app_snapshot(app_t *a, const char *folder, char *path, int pathlen, char *err, int errlen)
{
    /* 720 BT.601 samples span a 4:3 picture: resample to square pixels (or stretch to 16:9) */
    if (!a->preview) {
        snprintf(err, (size_t)errlen, "Turn the preview on to save a snapshot.");
        return -1;
    }
    const int oh = a->h, ow = a->widescreen ? oh * 16 / 9 / 2 * 2 : a->pal ? 768 : 640;
    uint32_t *src = malloc((size_t)a->w * a->h * 4);
    uint8_t *dst = malloc((size_t)ow * oh * 3);
    uint64_t seq = (uint64_t)-1;
    if (!src || !dst) {
        free(src), free(dst);
        snprintf(err, (size_t)errlen, "out of memory");
        return -1;
    }
    app_get_frame(a, src, &seq);
    for (int y = 0; y < oh; y++) {
        const uint32_t *row = src + (size_t)y * a->w;
        for (int x = 0; x < ow; x++) {
            double fx = (x + 0.5) * a->w / ow - 0.5;
            int x0 = fx < 0 ? 0 : (int)fx, x1 = x0 + 1 < a->w ? x0 + 1 : x0;
            double t = fx - x0;
            if (t < 0) t = 0;
            for (int c = 0; c < 3; c++) {
                int sh = 16 - 8 * c;
                double v = ((row[x0] >> sh) & 0xff) * (1 - t) + ((row[x1] >> sh) & 0xff) * t;
                dst[((size_t)y * ow + x) * 3 + c] = (uint8_t)(v + 0.5);
            }
        }
    }
    make_dir(folder);
    app_timestamped_path(folder, "png", path, pathlen);
    int r = write_png(path, dst, ow, oh);
    if (r) snprintf(err, (size_t)errlen, "Cannot write %s", path);
    free(src);
    free(dst);
    return r;
}
