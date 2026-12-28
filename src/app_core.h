/*
 * DazzleRecorder engine shared by the Windows and Linux GUIs (the macOS app
 * does the same in Cocoa): device, preview frames, audio monitoring and
 * meters, MPEG-2 or H.264 recording, snapshots and settings. Everything here is
 * thread safe; the GUI polls it from a timer.
 */
#ifndef DAZZLE_APP_CORE_H
#define DAZZLE_APP_CORE_H

#include "dvc100.h"

#include <stdint.h>

#define APP_NAME "DazzleRecorder"

typedef struct app app_t;

/* Opens and starts the first capture box. On failure returns NULL and puts
 * a sentence for the user in err. */
app_t *app_open(dvc100_input_t input, dvc100_norm_t norm, char *err, int errlen);
void app_close(app_t *a);

/* the dvc100 error code of the last app_open() (DVC100_ERR_NO_DRIVER: install the driver) */
int app_last_error(void);
int app_width(app_t *a);
int app_height(app_t *a);
int app_is_pal(app_t *a);
void app_set_input(app_t *a, dvc100_input_t input);
/* Picture controls, i: 0 brightness, 1 contrast, 2 hue, 3 saturation, 4 sharpness; v 0-255, -1 = default
 * (128, sharpness 0). Applied to the hardware at once, so recordings carry them too. */
void app_set_picture(app_t *a, int i, int v);
int app_get_picture(app_t *a, int i);
void app_set_deinterlace(app_t *a, int on); /* preview line blend; recording uses yadif */
/* Preview off skips converting frames for display: less CPU, recording unaffected. app_get_frame then
 * returns nothing new. Snapshots need it on. Default on. */
void app_set_preview(app_t *a, int on);
int app_preview(app_t *a);
/* Line 21 in the picture (the picture then sits a few lines lower), and closed caption / XDS decoding into a
 * log you poll: app_caption_read returns the next line after *cursor (start it at 0), 1 if there was one.
 * Decoding needs line 21, so it turns it on while it runs. */
void app_set_show_line21(app_t *a, int on);
void app_set_captions(app_t *a, int on);
int app_captions(app_t *a);
int app_caption_read(app_t *a, uint64_t *cursor, char *line, int len);
/* Picture position (picshift.h): a PICSHIFT_* direction moves it one step or centres it; recordings, preview and
 * snapshots follow at once, and it is remembered. */
void app_move_picture(app_t *a, int dir);
void app_set_widescreen(app_t *a, int on);        /* 16:9 instead of 4:3 for recordings and snapshots */
void app_set_monitor(app_t *a, int on);           /* play the input through the speakers */
void app_set_audio_source(app_t *a, int line_in); /* 0 = the capture box, 1 = the computer's Line In */
const char *app_audio_problem(app_t *a);          /* NULL when audio works */

/* Copies the latest preview frame as 32-bit pixels 0x00RRGGBB (BGRX bytes on
 * little-endian, which is both a Windows DIB and CAIRO_FORMAT_RGB24) into
 * buf (width*height*4) if it is newer than *seq. Returns 1 if copied. */
int app_get_frame(app_t *a, uint32_t *buf, uint64_t *seq);
/* The preview as YUYV (2 bytes a pixel, as the box sends it) instead of RGB, for a GUI that converts on
 * the graphics card (the PowerPC Mac build). app_get_frame still works, converting on the way out. */
void app_set_preview_yuyv(app_t *a, int on);
int app_get_frame_yuyv(app_t *a, uint8_t *buf, uint64_t *seq); /* buf: width*height*2 */
/* Peak levels since the last call, in dBFS (-60..0). */
void app_peaks(app_t *a, double db[2]);

/* quality: 0 = 6, 1 = 8, 2 = 9.5 Mbit/s MPEG-2 (.mpg, the default); 3, 4, 5 = H.264 (x264, .mp4) at
 * CRF 23, 20, 17; 6..13 = H.264 at 2, 4, 6, 8, 10, 15, 20, 30 Mbit/s; 14 = lossless FFV1 (.mkv).
 * path receives the file name. */
#define APP_QUALITIES                                                                                                  \
    17 /* 16 = lossless Ut Video (.mkv), 15 = H.264 at the setting "custom_kbps" (kbit/s average, default 5000) */
extern const char *const app_quality_names[APP_QUALITIES];
int app_record_start(app_t *a, const char *folder, int quality, int deinterlace, char *path, int pathlen, char *err,
                     int errlen);
/* codec: a rec_codec_t (recorder.h); level is 0..2 (Standard/High/Maximum) for MPEG-2 and 0..REC_H264_LEVELS-1
 * (rec_h264_levels) for H.264; lossless has one. */
int app_record_start_codec(app_t *a, const char *folder, int codec, int level, int deinterlace, char *path, int pathlen,
                           char *err, int errlen);
/* Stops in the background; done(user, ok, path) runs on a worker thread. */
typedef void (*app_done_cb)(void *user, int ok, const char *path);
void app_record_stop(app_t *a, app_done_cb done, void *user);
int app_is_recording(app_t *a);
double app_record_seconds(app_t *a);
/* "Stop after": the choices (minutes; 0 = no limit) and their names, shared by every GUI. The GUI polls
 * app_stop_after_due() and stops the recording itself when it returns 1. */
#define APP_STOP_AFTERS 14
extern const int app_stop_after_minutes[APP_STOP_AFTERS];
extern const char *const app_stop_after_names[APP_STOP_AFTERS];
void app_set_stop_after(app_t *a, int index);
int app_stop_after_due(app_t *a);
/* A custom time: any number of minutes (0 = no limit), up to APP_STOP_AFTER_MAX. */
#define APP_STOP_AFTER_MAX 5999
void app_set_stop_after_minutes(app_t *a, int minutes);
/* Reads what a person typed: "45", "45 min", "90m", "2h", "1.5 hours", "1:30" or "no limit". Returns the
 * minutes (0 = no limit) or -1 if the text is not a time. */
int app_parse_stop_after(const char *text);
/* "No limit", "5 min", "1 hour", "2 h 15 min"... for any number of minutes. */
void app_stop_after_label(int minutes, char *buf, int buflen);
/* The saved choice: the minutes (0 = no limit). `old_index` is what older versions stored (a preset's
 * position), or -1. */
int app_stop_after_from_index(int index);

/* Saves the current picture as a square-pixel PNG (640x480 or 768x576). */
int app_snapshot(app_t *a, const char *folder, char *path, int pathlen, char *err, int errlen);

/* "DazzleRecorder 2026-10-30 at 21.05.33.ext" in folder. */
void app_timestamped_path(const char *folder, const char *ext, char *out, int len);

/* Settings: key=value lines in the user's config folder. */
int app_setting_int(const char *key, int def);
void app_setting_str(const char *key, char *out, int len, const char *def);
void app_set_setting_int(const char *key, int v);
void app_set_setting_str(const char *key, const char *v);

/* Default recordings folder: Videos (Windows), XDG videos dir or ~/Videos. */
void app_default_folder(char *out, int len);

/* fopen with a UTF-8 path on every platform. */
#include <stdio.h>
FILE *app_fopen(const char *path, const char *mode);

#endif
