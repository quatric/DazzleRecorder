/*
 * Recorder for dvc100 streams: DVD-compatible MPEG-2 (.mpg) by default, or
 * H.264 (.mp4) or DV. Video and audio are piped to an ffmpeg child process.
 */
#ifndef DVC100_RECORDER_H
#define DVC100_RECORDER_H

#include <stdint.h>

typedef struct recorder recorder_t;

/* What the recording is encoded as. MPEG-2 is the default everywhere. */
typedef enum {
    REC_MPEG2 = 0, /* DVD-compatible MPEG-2 + MP2 program stream (.mpg) */
    REC_H264,      /* x264 H.264 + AAC in MP4 (.mp4); needs an ffmpeg with libx264 */
    REC_DV,        /* DV (25 Mbit/s, intra-frame, cheap to encode) + PCM in QuickTime (.mov), for PowerPC Macs */
    REC_LOSSLESS,  /* FFV1 + PCM in Matroska (.mkv): every pixel of the 4:2:2 capture kept exactly, about 80-100 Mbit/s
                    */
    REC_UTVIDEO,   /* Ut Video + PCM in Matroska (.mkv): lossless like FFV1, for editors that read Ut Video */
} rec_codec_t;

/* The H.264 quality steps the GUIs list: x264 constant quality (crf), or an average bitrate when crf is 0. */
#define REC_H264_LEVELS 11
typedef struct {
    const char *name;
    int crf, kbps;
} rec_h264_level_t;
extern const rec_h264_level_t rec_h264_levels[REC_H264_LEVELS];

/* "mpg", "mp4", "mov" or "mkv" */
const char *rec_extension(rec_codec_t codec);

typedef struct {
    rec_codec_t codec;
    int width, height;   /* 720x480 or 720x576 */
    int pal;             /* 25 fps instead of 29.97 */
    int deinterlace;     /* 1 = yadif, encode progressive; 0 = keep interlaced */
    int widescreen;      /* 1 = flag the picture as 16:9 instead of 4:3 */
    int video_kbps;      /* MPEG-2: 0 = 8000 */
    int crf;             /* H.264: x264 constant quality, 0 = 20 (ignored when h264_kbps is set) */
    int h264_kbps;       /* H.264: average video bitrate in kbit/s instead of constant quality, 0 = use crf */
    int audio_kbps;      /* 0 = 224 */
    int audio_rate;      /* 0 = 48000 */
    const char *upscale; /* H.264: size of the file, see upscale.h; NULL or "" = capture size */
} recorder_opts_t;

/* Returns NULL and fills err (if given) on failure. */
recorder_t *rec_open(const char *path, const recorder_opts_t *opts, char *err, int errlen);
/* Thread safe, non-blocking: called from the dvc100 frame/audio callbacks. */
void rec_video(recorder_t *r, const uint8_t *yuyv);
void rec_audio(recorder_t *r, const int16_t *samples, int frames);
/* Flushes, waits for ffmpeg; returns 0 on success. */
int rec_close(recorder_t *r);
double rec_seconds(recorder_t *r);
/* Path of the ffmpeg executable used, or NULL if none was found. */
const char *rec_find_ffmpeg(void);

#endif
