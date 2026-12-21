/* The player's HD video through FFmpeg (movie_hd.h), where the Windows side uses Media Foundation
 * (movie_hd_win.c): a thread of its own, each stream read ahead at its own pace (the picture as NV12,
 * the sound as floats into its SDL stream); the clock is the sound played so far, else the monotonic
 * counter less the pauses; each refresh takes the newest picture due. Apart from it, a voice: files'
 * sound alone over the game, on a thread and a stream of their own. */
#include "movie_hd.h"

#include "theater_music.h"

#include <SDL3/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PICTURES_AHEAD 0.15       /* seconds of pictures decoded ahead of the clock */
#define SOUND_AHEAD    0.30       /* seconds of sound queued ahead of the device */
#define COUNTER_FREQ   1000000000LL /* the counter's ticks a second (nanoseconds) */

typedef struct Picture {
    double time; /* its presentation time in the file, in seconds */
    long number; /* counted from 0, in decoding order */
    int width, height;
    uint8_t *data;
    size_t size;
} Picture;

/* A signal set once and kept until destroyed (the Windows side's manual-reset event). */
typedef struct OneShot {
    pthread_mutex_t m;
    pthread_cond_t c;
    int set;
} OneShot;

/* A pulse the next wait consumes, with a timeout to fall back on (the auto-reset event the thread
 * waits on for two milliseconds at a time). */
typedef struct Pulse {
    pthread_mutex_t m;
    pthread_cond_t c;
    int signalled;
} Pulse;

/* Packets read ahead of the stream that needs them now: while one decoder is behind, the file's other
 * stream's packets wait here (each side reads at its own pace, as the two Source Readers do). */
typedef struct Stash {
    AVPacket **items;
    int count, capacity;
} Stash;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; /* guards the pictures, the status and the clock's bases */
static float gain = 1.0f;                                /* the sound's volume (khdays_hd_set_gain) */

static struct {
    int thread_started;
    pthread_t thread;
    OneShot opened; /* set once the thread has opened the file, or failed to */
    Pulse wake;     /* wakes the thread early (room ahead, a pause, the start) */
    atomic_int stop, started, paused;
    int open_ok;
    int status; /* what khdays_hd_status says (movie_hd.h): 0 playing, 1 ended, -1 failed, 2 none */
    char why[256];
    char *path; /* the file's full path */
    KhdaysHdInfo info;
    /* the picture */
    AVFormatContext *fmt;
    int video_stream, audio_stream; /* their indexes in fmt (-1: none) */
    AVCodecContext *vdec;
    AVFrame *vframe;
    struct SwsContext *sws;        /* to NV12 when the decoder gives another format */
    int sws_w, sws_h, sws_fmt;     /* what hd.sws was made for (0: none) */
    double last_picture;           /* the newest picture's time, for frames with no time of their own */
    int video_eos;
    Picture *pictures; /* decoded, oldest first */
    int count, capacity;
    Picture *spare; /* picture buffers kept to be used again */
    int spare_count, spare_capacity;
    long decoded, taken;      /* pictures decoded; the number of the last one taken (-1: none) */
    double first_time;        /* the first picture's time */
    double duration;          /* how long the file says it lasts, or 0 when it does not say */
    double from, end;         /* the part played (khdays_hd_open_part): its start, its end (0 the file's) */
    double fade_in, fade_out; /* its fades (khdays_hd_fades), in seconds; 0 none */
    /* the sound */
    AVCodecContext *adec;
    SwrContext *aswr;          /* to packed floats for the stream */
    int aswr_fmt, aswr_rate;   /* what hd.aswr was made for (0: none) */
    uint8_t *conv;             /* a frame's converted samples, kept to be used again */
    size_t conv_size;
    AVFrame *aframe;
    SDL_AudioStream *sound;
    int sound_eos;
    long long put_frames; /* sound frames put into the stream so far */
    double sound_start;   /* the first sound sample's time */
    int last_queued;      /* after the sound's end: what was still queued, and since when */
    long long still_since;
    Stash video_stash, audio_stash;
    AVPacket *read_pkt; /* the packet being read now */
    /* the counter's clock: used without sound, or once the sound has all played */
    int counter_clock;
    double counter_base;              /* the video time it starts from */
    long long counter_start;          /* the counter's value at that time */
    long long paused_at, paused_ticks; /* when the pause began; the counter ticks spent paused */
    /* what happened, for the report when it closes */
    long shown, late;
    double worst_offset;
} hd = {.status = 2, .taken = -1};
static double next_fade_in, next_fade_out; /* khdays_hd_fades: the next opening's */

/* The counter now, in its ticks (nanoseconds). */
static long long counter(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * COUNTER_FREQ + now.tv_nsec;
}

/* Milliseconds since boot, monotonic: the console's once-a-second trace and the voice's quiet count
 * (SDL 3.4 has no tick counter of its own). */
static Uint64 now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (Uint64)t.tv_sec * 1000u + (Uint64)(t.tv_nsec / 1000000L);
}

/* Sleeps `ms` milliseconds. */
static void nap_ms(int ms)
{
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&t, NULL);
}

static void one_init(OneShot *s)
{
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->set = 0;
}

static void one_set(OneShot *s)
{
    pthread_mutex_lock(&s->m);
    s->set = 1; /* setting it again is harmless */
    pthread_cond_broadcast(&s->c);
    pthread_mutex_unlock(&s->m);
}

static void one_wait(OneShot *s)
{
    pthread_mutex_lock(&s->m);
    while (!s->set) {
        pthread_cond_wait(&s->c, &s->m);
    }
    pthread_mutex_unlock(&s->m);
}

static void one_destroy(OneShot *s)
{
    pthread_mutex_destroy(&s->m);
    pthread_cond_destroy(&s->c);
}

static void pulse_init(Pulse *p)
{
    pthread_mutex_init(&p->m, NULL);
    pthread_cond_init(&p->c, NULL);
    p->signalled = 0;
}

static void pulse_set(Pulse *p)
{
    pthread_mutex_lock(&p->m);
    p->signalled = 1;
    pthread_cond_broadcast(&p->c);
    pthread_mutex_unlock(&p->m);
}

/* Waits for a pulse, up to `ms` milliseconds; one is consumed either way. */
static void pulse_wait(Pulse *p, int ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += ms / 1000;
    deadline.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&p->m);
    while (!p->signalled) {
        if (pthread_cond_timedwait(&p->c, &p->m, &deadline) != 0) {
            break; /* the time is up */
        }
    }
    p->signalled = 0;
    pthread_mutex_unlock(&p->m);
}

static void pulse_destroy(Pulse *p)
{
    pthread_mutex_destroy(&p->m);
    pthread_cond_destroy(&p->c);
}

/* How much of the video shows and sounds at `t` seconds of the file through its fades: 0 to 1. */
static float fade_level(double t)
{
    const double end = hd.end > 0.0 ? hd.end : hd.duration;
    double level = 1.0;
    if (hd.fade_in > 0.0) {
        level = SDL_min(level, (t - hd.from) / hd.fade_in);
    }
    if (hd.fade_out > 0.0 && end > 0.0) {
        level = SDL_min(level, (end - t) / hd.fade_out);
    }
    return (float)SDL_clamp(level, 0.0, 1.0);
}

/* Keeps the reason it failed, with libav's own error after it when there is one. */
static void say(const char *what, int err)
{
    if (err != 0) {
        snprintf(hd.why, sizeof(hd.why), "%s (%s)", what, av_err2str(err));
    } else {
        snprintf(hd.why, sizeof(hd.why), "%s", what);
    }
}

/* The video's clock, in seconds of the file's time (see the top of this file). */
static double clock_now(void)
{
    if (!atomic_load(&hd.started)) {
        return hd.first_time;
    }
    if (!hd.counter_clock && hd.sound != NULL) {
        int queued = SDL_GetAudioStreamQueued(hd.sound);
        const int frame_bytes = hd.info.channels * (int)sizeof(float);
        if (queued < 0) {
            queued = 0;
        }
        return hd.sound_start + (double)(hd.put_frames - queued / frame_bytes) / hd.info.rate;
    }
    {
        const long long now = atomic_load(&hd.paused) ? hd.paused_at : counter();
        return hd.counter_base + (double)(now - hd.counter_start - hd.paused_ticks) / (double)COUNTER_FREQ;
    }
}

/* The seconds of sound queued in the stream, not yet played. */
static double sound_queued(void)
{
    const int queued = SDL_GetAudioStreamQueued(hd.sound);
    return queued > 0 ? (double)queued / (double)(hd.info.channels * (int)sizeof(float)) / hd.info.rate : 0.0;
}

/* A frame's presentation time in seconds of the file (-1 when it has none). */
static double packet_seconds(const AVFrame *frame, int stream_index)
{
    const AVStream *stream = hd.fmt->streams[stream_index];
    long long ts = frame->pts != AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
    if (ts == AV_NOPTS_VALUE) {
        return -1.0;
    }
    return (double)av_rescale_q(ts, stream->time_base, (AVRational){1, AV_TIME_BASE}) / 1e6;
}

/* The file's frame rate as it says it: num/den, or 0 when it does not say. */
static double stream_fps(const AVStream *stream)
{
    AVRational rate = stream->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) {
        rate = stream->r_frame_rate;
    }
    return rate.num > 0 && rate.den > 0 ? (double)rate.num / (double)rate.den : 0.0;
}

static void seek_to_part(void);

/* Opens the file, finds its picture and sound streams and opens the picture's decoder, then reads what
 * the video is: its size and frame rate, and the file's length. Returns 0 (with hd.why) if it cannot be
 * played at all; whatever was made is freed when the thread ends either way. */
static int open_video(void)
{
    const AVCodec *codec;
    int i, ret;
    ret = avformat_open_input(&hd.fmt, hd.path, NULL, NULL);
    if (ret < 0) {
        say("the file cannot be opened", ret);
        return 0;
    }
    if ((ret = avformat_find_stream_info(hd.fmt, NULL)) < 0) {
        say("its streams cannot be read", ret);
        return 0;
    }
    hd.video_stream = hd.audio_stream = -1;
    for (i = 0; i < (int)hd.fmt->nb_streams; ++i) {
        const AVCodecParameters *par = hd.fmt->streams[i]->codecpar;
        if (hd.video_stream < 0 && par->codec_type == AVMEDIA_TYPE_VIDEO) {
            hd.video_stream = i;
        } else if (hd.audio_stream < 0 && par->codec_type == AVMEDIA_TYPE_AUDIO) {
            hd.audio_stream = i;
        }
    }
    if (hd.video_stream < 0) {
        snprintf(hd.why, sizeof(hd.why), "the file has no picture");
        return 0;
    }
    codec = avcodec_find_decoder(hd.fmt->streams[hd.video_stream]->codecpar->codec_id);
    if (codec == NULL) {
        snprintf(hd.why, sizeof(hd.why), "the picture cannot be decoded");
        return 0;
    }
    hd.vdec = avcodec_alloc_context3(NULL);
    hd.vframe = av_frame_alloc();
    hd.read_pkt = av_packet_alloc();
    if (hd.vdec == NULL || hd.vframe == NULL || hd.read_pkt == NULL) {
        say("out of memory for the picture's decoder", 0);
        return 0;
    }
    ret = avcodec_parameters_to_context(hd.vdec, hd.fmt->streams[hd.video_stream]->codecpar);
    if (ret >= 0) {
        ret = avcodec_open2(hd.vdec, codec, NULL);
    }
    if (ret < 0) {
        say("the picture cannot be decoded", ret);
        return 0;
    }
    /* what is shown: the decoder's size (its own cropping already taken out of it) and frame rate */
    hd.info.width = hd.vdec->width & ~1; /* NV12's chroma has one sample per two columns and two rows */
    hd.info.height = hd.vdec->height & ~1;
    if (hd.info.width <= 0 || hd.info.height <= 0) {
        snprintf(hd.why, sizeof(hd.why), "the picture has no size");
        return 0;
    }
    hd.info.fps = stream_fps(hd.fmt->streams[hd.video_stream]);
    /* the length the file says it has: a file cut short ends sooner (see feed_video) */
    hd.duration = hd.fmt->duration != AV_NOPTS_VALUE ? (double)hd.fmt->duration / AV_TIME_BASE : 0.0;
    seek_to_part();
    return 1;
}

/* Moves the file to the part's start (hd.from), as far back as it can: both decoders are flushed, and
 * what comes before `from` is left out as it is decoded (feed_video, put_audio_frame). */
static void seek_to_part(void)
{
    if (hd.from <= 0.0 || hd.fmt == NULL) {
        return;
    }
    av_seek_frame(hd.fmt, -1, (long long)(hd.from * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
    if (hd.vdec != NULL) {
        avcodec_flush_buffers(hd.vdec);
    }
    if (hd.adec != NULL) {
        avcodec_flush_buffers(hd.adec);
    }
}

/* Opens the sound, if the file has one: its own decoder and audio stream (paused until the video
 * starts). Returns 0 if there is no sound to play; the video then plays silent. */
static int open_audio(void)
{
    const AVCodec *codec;
    const AVStream *stream;
    SDL_AudioSpec spec;
    int channels, rate;
    if (hd.audio_stream < 0) {
        return 0;
    }
    stream = hd.fmt->streams[hd.audio_stream];
    codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (codec == NULL) {
        return 0; /* no sound the system can decode */
    }
    hd.adec = avcodec_alloc_context3(NULL);
    hd.aframe = av_frame_alloc();
    if (hd.adec == NULL || hd.aframe == NULL) {
        return 0;
    }
    if (avcodec_parameters_to_context(hd.adec, stream->codecpar) < 0 || avcodec_open2(hd.adec, codec, NULL) < 0) {
        avcodec_free_context(&hd.adec);
        return 0;
    }
    channels = hd.adec->ch_layout.nb_channels > 0 ? hd.adec->ch_layout.nb_channels
                                                  : stream->codecpar->ch_layout.nb_channels;
    rate = hd.adec->sample_rate > 0 ? hd.adec->sample_rate : stream->codecpar->sample_rate;
    if (channels <= 0 || rate <= 0) {
        avcodec_free_context(&hd.adec);
        return 0;
    }
    spec.format = SDL_AUDIO_F32;
    spec.channels = channels;
    spec.freq = rate;
    hd.sound = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (hd.sound == NULL) {
        fprintf(stderr, "movies: no sound for the HD video: %s\n", SDL_GetError());
        avcodec_free_context(&hd.adec);
        return 0;
    }
    SDL_SetAudioStreamGain(hd.sound, gain); /* it stays paused until khdays_hd_start */
    hd.info.channels = channels;
    hd.info.rate = rate;
    return 1;
}

/* A buffer for a picture of `size` bytes: a spare one of that size, or a new one. The decoder's
 * thread asks while the presenter's gives spares back (khdays_hd_picture_begin, keep_spare): under
 * the lock, or the list is taken apart under both. */
static uint8_t *picture_buffer(size_t size)
{
    pthread_mutex_lock(&lock);
    while (hd.spare_count > 0) {
        Picture p = hd.spare[--hd.spare_count];
        if (p.size == size) {
            pthread_mutex_unlock(&lock);
            return p.data;
        }
        free(p.data); /* every item below the count was written before the count moved */
    }
    pthread_mutex_unlock(&lock);
    return (uint8_t *)malloc(size);
}

/* Keeps a picture's buffer to be used again (freed if there is no room). */
static void keep_spare(Picture p)
{
    if (hd.spare_count == hd.spare_capacity) {
        const int capacity = hd.spare_capacity ? hd.spare_capacity * 2 : 8;
        Picture *grown = (Picture *)realloc(hd.spare, (size_t)capacity * sizeof(Picture));
        if (grown == NULL) {
            free(p.data);
            return;
        }
        hd.spare = grown;
        hd.spare_capacity = capacity;
    }
    hd.spare[hd.spare_count++] = p;
}

/* Adds a decoded picture (`size` bytes at `data`) to the list. */
static int add_picture(uint8_t *data, size_t size, double time)
{
    pthread_mutex_lock(&lock);
    if (hd.count == hd.capacity) {
        const int capacity = hd.capacity ? hd.capacity * 2 : 16;
        Picture *grown = (Picture *)realloc(hd.pictures, (size_t)capacity * sizeof(Picture));
        if (grown == NULL) {
            pthread_mutex_unlock(&lock);
            free(data);
            snprintf(hd.why, sizeof(hd.why), "out of memory for the pictures");
            return 0;
        }
        hd.pictures = grown;
        hd.capacity = capacity;
    }
    hd.pictures[hd.count].time = time;
    hd.pictures[hd.count].number = hd.decoded++;
    hd.pictures[hd.count].width = hd.info.width;
    hd.pictures[hd.count].height = hd.info.height;
    hd.pictures[hd.count].data = data;
    hd.pictures[hd.count].size = size;
    hd.count++;
    pthread_mutex_unlock(&lock);
    return 1;
}

/* The NV12 the picture list holds: `w` x `h`, tightly packed, the luma then the interleaved chroma at
 * half height. From a frame that is already NV12 of those very rows it copies row by row (its lines may
 * be wider than its rows); from any other format it scales first. Returns 0 with hd.why on a failure
 * it cannot work around. */
static int nv12_of(AVFrame *frame, uint8_t **out)
{
    const int w = hd.info.width, h = hd.info.height;
    const size_t size = (size_t)w * (size_t)h * 3 / 2;
    uint8_t *data;
    if (frame->format == AV_PIX_FMT_NV12 && frame->width >= w && frame->height >= h && frame->linesize[0] >= w &&
        frame->linesize[1] >= w) {
        /* the luma plane has the shown rows; the chroma comes after them */
        data = picture_buffer(size);
        if (data == NULL) {
            snprintf(hd.why, sizeof(hd.why), "out of memory for a picture");
            return 0;
        }
        for (int y = 0; y < h; ++y) {
            memcpy(data + (size_t)y * w, frame->data[0] + (size_t)y * (size_t)frame->linesize[0], (size_t)w);
        }
        for (int y = 0; y < h / 2; ++y) {
            memcpy(data + (size_t)w * h + (size_t)y * w, frame->data[1] + (size_t)y * (size_t)frame->linesize[1],
                   (size_t)w);
        }
        *out = data;
        return 1;
    }
    if (frame->width <= 0 || frame->height <= 0) {
        snprintf(hd.why, sizeof(hd.why), "a picture is not laid out as NV12 of %dx%d", w, h);
        return 0;
    }
    if (hd.sws_w != frame->width || hd.sws_h != frame->height || hd.sws_fmt != frame->format) {
        sws_freeContext(hd.sws);
        hd.sws = sws_getContext(frame->width, frame->height, frame->format, w, h, AV_PIX_FMT_NV12, SWS_BILINEAR, NULL,
                                NULL, NULL);
        if (hd.sws == NULL) {
            snprintf(hd.why, sizeof(hd.why), "the picture cannot be scaled to NV12");
            return 0;
        }
        hd.sws_w = frame->width;
        hd.sws_h = frame->height;
        hd.sws_fmt = frame->format;
    }
    {
        uint8_t *scaled = (uint8_t *)malloc(size);
        uint8_t *dst[4] = {NULL, NULL, NULL, NULL};
        int dst_linesize[4] = {0, 0, 0, 0};
        if (scaled == NULL) {
            snprintf(hd.why, sizeof(hd.why), "out of memory for a picture");
            return 0;
        }
        dst[0] = scaled;
        dst[1] = scaled + (size_t)w * h;
        dst_linesize[0] = w; /* tightly packed NV12: the luma, then the chroma after it */
        dst_linesize[1] = w;
        if (sws_scale(hd.sws, (const uint8_t * const *)frame->data, frame->linesize, 0, frame->height, dst,
                      dst_linesize) < 0 ||
            dst[0] == NULL) {
            free(scaled);
            snprintf(hd.why, sizeof(hd.why), "the picture cannot be scaled to NV12");
            return 0;
        }
        data = picture_buffer(size);
        if (data != NULL) {
            memcpy(data, scaled, size); /* already tightly packed: one copy */
        }
        free(scaled);
        if (data == NULL) {
            snprintf(hd.why, sizeof(hd.why), "out of memory for a picture");
            return 0;
        }
        *out = data;
        return 1;
    }
}

/* Copies a decoded frame into a new picture of the shown size and adds it to the list. */
static int keep_picture(AVFrame *frame, double time)
{
    const int w = frame->width & ~1, h = frame->height & ~1;
    uint8_t *data;
    if ((w != hd.info.width || h != hd.info.height) && w > 0 && h > 0) {
        /* the stream's picture changed size on its own: what is shown follows it */
        hd.info.width = w;
        hd.info.height = h;
    }
    if (!nv12_of(frame, &data)) {
        return 0;
    }
    return add_picture(data, (size_t)hd.info.width * (size_t)hd.info.height * 3 / 2, time);
}

/* One decoded picture into the list, or nothing when it is outside the part played. Returns 1 when done
 * (kept, or skipped as before the part's start), 0 when the part's end is reached (hd.video_eos then
 * set), -1 on an error (hd.why says what). */
static int keep_within_part(AVFrame *frame)
{
    double at = packet_seconds(frame, hd.video_stream);
    if (at < 0.0) {
        /* no time of its own: the next one after the newest so far */
        at = hd.last_picture + (hd.info.fps > 0.0 ? 1.0 / hd.info.fps : 0.04);
    }
    if (hd.end > 0.0 && at >= hd.end) {
        /* the part's end: neither this picture nor those after it are shown */
        hd.video_eos = 1;
        return 0;
    }
    if (hd.from > 0.0 && at + (hd.info.fps > 0.0 ? 0.5 / hd.info.fps : 0.008) < hd.from) {
        /* before the part's start (the seek goes to the key picture before it): left out */
        return 1;
    }
    if (!keep_picture(frame, at)) {
        return -1;
    }
    hd.last_picture = at;
    return 1;
}

/* The newest decoded picture's time (very negative when there is none). */
static double newest_time(void)
{
    double t;
    pthread_mutex_lock(&lock);
    t = hd.count > 0 ? hd.pictures[hd.count - 1].time : -1.0e9;
    pthread_mutex_unlock(&lock);
    return t;
}

/* Switches to the counter's clock from now on, starting at `time`. */
static void use_counter_clock(double time)
{
    pthread_mutex_lock(&lock);
    hd.counter_base = time;
    hd.counter_start = counter();
    hd.paused_ticks = 0;
    if (atomic_load(&hd.paused)) {
        hd.paused_at = hd.counter_start;
    }
    hd.counter_clock = 1;
    pthread_mutex_unlock(&lock);
}

/* Puts one packet away for the stream that needs it later. */
static int stash_give(Stash *stash, AVPacket *packet)
{
    if (stash->count == stash->capacity) {
        const int capacity = stash->capacity ? stash->capacity * 2 : 16;
        AVPacket **grown = (AVPacket **)realloc(stash->items, (size_t)capacity * sizeof(*grown));
        if (grown == NULL) {
            return 0;
        }
        stash->items = grown;
        stash->capacity = capacity;
    }
    stash->items[stash->count++] = packet;
    return 1;
}

/* Takes the oldest packet put away for this stream (NULL when there is none). */
static AVPacket *stash_take(Stash *stash)
{
    AVPacket *packet;
    if (stash->count == 0) {
        return NULL;
    }
    packet = stash->items[0];
    memmove(stash->items, stash->items + 1, (size_t)(--stash->count) * sizeof(*stash->items));
    return packet;
}

/* Decodes one picture's worth of the file (or finds its end). Returns 0 on success -- hd.video_eos then
 * says whether it was the last -- or -1 on an error (hd.why says what). */
static int feed_video(void)
{
    int rc;
    for (;;) { /* what the decoder already holds */
        rc = avcodec_receive_frame(hd.vdec, hd.vframe);
        if (rc != 0) {
            break;
        }
        const int r = keep_within_part(hd.vframe);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            return 0; /* the part's end: neither this picture nor those after it */
        }
    }
    if (rc != AVERROR(EAGAIN)) {
        if (rc == AVERROR_EOF) {
            hd.video_eos = 1;
            goto cut_short;
        }
        say("the picture cannot be decoded", rc);
        return -1;
    }
    for (;;) { /* a packet of the picture's own */
        AVPacket *packet = stash_take(&hd.video_stash);
        if (packet == NULL) {
            rc = av_read_frame(hd.fmt, hd.read_pkt);
            if (rc == AVERROR_EOF) {
                avcodec_send_packet(hd.vdec, NULL); /* what the decoder holds after all */
                for (;;) {
                    const int more = avcodec_receive_frame(hd.vdec, hd.vframe);
                    if (more != 0) {
                        break;
                    }
                    const int r = keep_within_part(hd.vframe);
                    if (r < 0) {
                        return -1;
                    }
                    if (r == 0) {
                        break;
                    }
                }
                hd.video_eos = 1;
                goto cut_short;
            }
            if (rc < 0) {
                say("the picture cannot be decoded", rc);
                return -1;
            }
            if (hd.read_pkt->stream_index != hd.video_stream && hd.read_pkt->stream_index != hd.audio_stream) {
                av_packet_unref(hd.read_pkt); /* neither stream is played: nothing to keep of it */
                continue;
            }
            if (hd.read_pkt->stream_index != hd.video_stream) {
                AVPacket *kept = av_packet_alloc(); /* the sound's: kept for its own turn */
                if (kept == NULL || av_packet_ref(kept, hd.read_pkt) < 0 || !stash_give(&hd.audio_stash, kept)) {
                    av_packet_free(&kept);
                    say("out of memory for the pictures", 0);
                    return -1;
                }
                av_packet_unref(hd.read_pkt);
                continue; /* read on: the picture's packet is what this wants */
            }
            packet = hd.read_pkt;
        }
        rc = avcodec_send_packet(hd.vdec, packet);
        if (rc < 0 && rc != AVERROR(EAGAIN)) {
            say("the picture cannot be decoded", rc);
            if (packet == hd.read_pkt) {
                av_packet_unref(packet);
            } else {
                av_packet_free(&packet);
            }
            return -1;
        }
        if (packet == hd.read_pkt) {
            av_packet_unref(hd.read_pkt); /* the decoder holds its own reference */
        } else {
            av_packet_free(&packet);
        }
        break; /* one packet fed: the caller decides whether more is needed */
    }
    return 0;

cut_short:
    if (hd.end == 0.0 && hd.duration > 0.0) {
        const double last = newest_time();
        if (last + 0.5 < hd.duration) {
            /* its pictures end well before its length: a file cut short. It fails as a broken file does
             * (and the game's movie is shown) */
            snprintf(hd.why, sizeof(hd.why), "its pictures end at %.2f s of its %.2f s (the file cut short?)", last,
                     hd.duration);
            return -1;
        }
    }
    return 0;
}

/* The sound ends here: what is said on the console, as when a sample cannot be decoded. */
static void sound_failed(const char *what, int err)
{
    fprintf(stderr, "movies: %s (%s); it ends there\n", what, av_err2str(err));
    hd.sound_eos = 1;
    if (hd.sound != NULL) {
        SDL_FlushAudioStream(hd.sound); /* nothing more comes: what is queued plays out */
    }
}

/* The floats converter, made for the decoder's format now and remade when that changes. */
static int ensure_aswr(void)
{
    if (hd.aswr != NULL && hd.aswr_fmt == hd.adec->sample_fmt && hd.aswr_rate == hd.adec->sample_rate) {
        return 1;
    }
    swr_free(&hd.aswr);
    const AVChannelLayout *layout = &hd.adec->ch_layout;
    if (swr_alloc_set_opts2(&hd.aswr, layout, AV_SAMPLE_FMT_FLT, hd.adec->sample_rate, layout, hd.adec->sample_fmt,
                            hd.adec->sample_rate, 0, NULL) < 0 ||
        swr_init(hd.aswr) < 0) {
        sound_failed("the HD video's sound cannot be converted to floats", AVERROR_UNKNOWN);
        return 0;
    }
    hd.aswr_fmt = hd.adec->sample_fmt;
    hd.aswr_rate = hd.adec->sample_rate;
    return 1;
}

/* Puts one decoded frame's sound into the stream, trimmed and faded as the part says. Returns 0 when it
 * failed (the end then: hd.sound_eos is set and said). */
static int put_audio_frame(AVFrame *frame)
{
    const long long frame_bytes = hd.info.channels * (long long)sizeof(float);
    uint8_t *data;
    long long length, skipped;
    double at;
    int samples;
    if (!ensure_aswr()) {
        return 0;
    }
    {
        const size_t need = (size_t)(frame->nb_samples > 0 ? frame->nb_samples : 0) * hd.info.channels *
                            sizeof(float);
        if (need > hd.conv_size) {
            uint8_t *grown = (uint8_t *)realloc(hd.conv, need);
            if (grown == NULL) {
                sound_failed("the HD video's sound is out of memory", AVERROR(ENOMEM));
                return 0;
            }
            hd.conv = grown;
            hd.conv_size = need;
        }
    }
    samples = swr_convert(hd.aswr, &hd.conv, frame->nb_samples, (const uint8_t **)frame->extended_data,
                          frame->nb_samples);
    if (samples < 0) {
        sound_failed("the HD video's sound cannot be converted to floats", AVERROR_UNKNOWN);
        return 0;
    }
    at = packet_seconds(frame, hd.audio_stream);
    if (at < 0.0) {
        /* no time of its own: where the sound put so far says */
        at = hd.put_frames > 0 ? hd.sound_start + (double)hd.put_frames / hd.info.rate : hd.sound_start;
    }
    data = hd.conv;
    length = (long long)samples * frame_bytes;
    if (hd.from > 0.0 && at < hd.from) {
        /* before the part's start: left out */
        const long long early = (long long)((hd.from - at) * hd.info.rate) * frame_bytes;
        skipped = early < length ? early : length;
        data += skipped;
        length -= skipped;
        at += (double)(skipped / frame_bytes) / hd.info.rate;
    }
    if (hd.end > 0.0 && at + (double)(length / frame_bytes) / hd.info.rate > hd.end) {
        /* the part's end: the sound up to it */
        const double kept = hd.end > at ? (hd.end - at) * hd.info.rate : 0.0;
        length = (long long)kept * frame_bytes;
        hd.sound_eos = 1;
    }
    if ((hd.fade_in > 0.0 || hd.fade_out > 0.0) && length > 0) {
        float *const smp = (float *)data;
        const long long frames = length / frame_bytes;
        for (long long i = 0; i < frames; ++i) {
            const float level = fade_level(at + (double)i / hd.info.rate);
            for (int c = 0; c < hd.info.channels; ++c) {
                smp[i * hd.info.channels + c] *= level;
            }
        }
    }
    if (hd.put_frames == 0) {
        hd.sound_start = at;
    }
    SDL_PutAudioStreamData(hd.sound, data, (int)length);
    hd.put_frames += length / frame_bytes;
    return 1;
}

/* One packet of sound into the stream (or its end), a little ahead of the device. An error ends the
 * sound there, as on Windows. */
static void feed_audio(void)
{
    int rc;
    if (hd.sound_eos) {
        SDL_FlushAudioStream(hd.sound); /* what the stream holds back for its resampler plays too */
        return;
    }
    for (;;) { /* what the decoder already holds */
        while ((rc = avcodec_receive_frame(hd.adec, hd.aframe)) == 0) {
            if (!put_audio_frame(hd.aframe)) {
                return; /* it ends there */
            }
            if (hd.sound_eos || sound_queued() >= SOUND_AHEAD) {
                goto done; /* enough queued for now */
            }
        }
        if (rc == AVERROR_EOF) {
            hd.sound_eos = 1;
            goto done;
        }
        if (rc != AVERROR(EAGAIN)) {
            sound_failed("the HD video's sound cannot be decoded", rc);
            return;
        }
        for (;;) { /* a packet of the sound's own */
            AVPacket *packet = stash_take(&hd.audio_stash);
            if (packet == NULL) {
                rc = av_read_frame(hd.fmt, hd.read_pkt);
                if (rc == AVERROR_EOF) {
                    avcodec_send_packet(hd.adec, NULL); /* what the decoder holds after all */
                    while ((rc = avcodec_receive_frame(hd.adec, hd.aframe)) == 0) {
                        if (!put_audio_frame(hd.aframe)) {
                            return;
                        }
                    }
                    hd.sound_eos = 1;
                    goto done;
                }
                if (rc < 0) {
                    sound_failed("the HD video's sound cannot be decoded", rc);
                    return;
                }
                if (hd.read_pkt->stream_index != hd.video_stream && hd.read_pkt->stream_index != hd.audio_stream) {
                    av_packet_unref(hd.read_pkt); /* neither stream is played */
                    continue;
                }
                if (hd.read_pkt->stream_index != hd.audio_stream) {
                    AVPacket *kept = av_packet_alloc(); /* the picture's: kept for its own turn */
                    if (kept == NULL || av_packet_ref(kept, hd.read_pkt) < 0 || !stash_give(&hd.video_stash, kept)) {
                        av_packet_free(&kept);
                        sound_failed("the HD video's sound is out of memory", AVERROR(ENOMEM));
                        return;
                    }
                    av_packet_unref(hd.read_pkt);
                    continue; /* read on: the sound's packet is what this wants */
                }
                packet = hd.read_pkt;
            }
            rc = avcodec_send_packet(hd.adec, packet);
            if (rc < 0 && rc != AVERROR(EAGAIN)) {
                sound_failed("the HD video's sound cannot be decoded", rc);
                if (packet == hd.read_pkt) {
                    av_packet_unref(packet);
                } else {
                    av_packet_free(&packet);
                }
                return;
            }
            if (packet == hd.read_pkt) {
                av_packet_unref(hd.read_pkt); /* the decoder holds its own reference */
            } else {
                av_packet_free(&packet);
            }
            break; /* one packet fed: the caller decides whether more is needed */
        }
    }
done:
    if (hd.sound_eos) {
        SDL_FlushAudioStream(hd.sound); /* nothing more comes: what is queued plays out */
    }
}

/* Once the sound has all played -- or what is left of it has not moved for a quarter of a second --
 * the clock goes on from the sound's end on the counter. */
static void follow_sound_end(void)
{
    const int queued = SDL_GetAudioStreamQueued(hd.sound);
    if (queued != hd.last_queued || hd.still_since == 0) {
        hd.last_queued = queued;
        hd.still_since = counter();
    }
    if (queued <= 0 || counter() - hd.still_since > COUNTER_FREQ / 4) {
        use_counter_clock(clock_now());
    }
}

/* Opens the file and decodes its first picture and a little of its sound. Returns whether the video can
 * play (if not, hd.why says why). */
static int open_and_begin(void)
{
    if (!open_video()) {
        return 0;
    }
    while (hd.count == 0 && !hd.video_eos) { /* the first picture */
        if (feed_video() != 0) {
            break;
        }
    }
    if (hd.count == 0) {
        if (hd.why[0] == '\0') {
            snprintf(hd.why, sizeof(hd.why), "the file has no picture");
        }
        return 0;
    }
    hd.first_time = hd.pictures[0].time;
    hd.last_picture = hd.first_time;
    if (open_audio()) {
        while (!hd.sound_eos && sound_queued() < SOUND_AHEAD) {
            feed_audio();
        }
    } else {
        use_counter_clock(hd.first_time);
    }
    return 1;
}

/* One turn of the thread while the video plays: decodes pictures and sound to keep them a little ahead
 * of the clock. Returns 1 if it decoded something, 0 if nothing was needed, or -1 if a picture cannot be
 * decoded. */
static int decode_ahead(void)
{
    const double now = clock_now();
    int did = 0;
    if (!hd.video_eos && newest_time() < now + PICTURES_AHEAD) {
        if (feed_video() != 0) {
            return -1;
        }
        did = 1;
    }
    if (hd.sound != NULL && !hd.sound_eos && sound_queued() < SOUND_AHEAD) {
        feed_audio();
        did = 1;
    }
    if (atomic_load(&hd.started) && hd.sound != NULL && !hd.counter_clock && hd.sound_eos) {
        follow_sound_end();
    }
    return did;
}

/* Everything the thread made is freed here, opened or not. */
static void free_video_resources(void)
{
    int i;
    av_frame_free(&hd.vframe);
    av_frame_free(&hd.aframe);
    avcodec_free_context(&hd.vdec);
    avcodec_free_context(&hd.adec);
    sws_freeContext(hd.sws);
    hd.sws = NULL;
    hd.sws_w = hd.sws_h = hd.sws_fmt = 0;
    swr_free(&hd.aswr);
    hd.aswr_fmt = hd.aswr_rate = 0;
    free(hd.conv);
    hd.conv = NULL;
    hd.conv_size = 0;
    for (i = 0; i < hd.video_stash.count; ++i) {
        av_packet_free(&hd.video_stash.items[i]);
    }
    for (i = 0; i < hd.audio_stash.count; ++i) {
        av_packet_free(&hd.audio_stash.items[i]);
    }
    free(hd.video_stash.items);
    free(hd.audio_stash.items);
    memset(&hd.video_stash, 0, sizeof(hd.video_stash));
    memset(&hd.audio_stash, 0, sizeof(hd.audio_stash));
    av_packet_free(&hd.read_pkt);
    if (hd.fmt != NULL) {
        avformat_close_input(&hd.fmt);
    }
}

/* The video's thread: opens the file, then keeps decoding ahead until it is told to stop or a picture
 * fails. */
static void *run(void *unused)
{
    (void)unused;
    if (open_and_begin()) {
        hd.open_ok = 1;
        hd.status = 0;
    }
    one_set(&hd.opened);
    while (hd.open_ok && !atomic_load(&hd.stop)) {
        const int did = atomic_load(&hd.paused) ? 0 : decode_ahead();
        khdays_theater_music_tick(clock_now(), atomic_load(&hd.started), atomic_load(&hd.paused));
        if (did < 0) {
            pthread_mutex_lock(&lock);
            hd.status = -1;
            pthread_mutex_unlock(&lock);
            break;
        }
        if (did == 0) {
            pulse_wait(&hd.wake, 2); /* nothing to do: wait a little, or until woken */
        }
    }
    free_video_resources();
    return NULL;
}

/* The video closed; the theater's music with it, unless `next_follows` (another video opens at once)
 * and the music goes on into it. */
static void close_video(int next_follows)
{
    khdays_theater_music_close(next_follows);
    if (!hd.thread_started) {
        return;
    }
    atomic_store(&hd.stop, 1);
    pulse_set(&hd.wake);
    pthread_join(hd.thread, NULL);
    hd.thread_started = 0;
    one_destroy(&hd.opened);
    pulse_destroy(&hd.wake);
    if (hd.sound != NULL) {
        SDL_DestroyAudioStream(hd.sound); /* the sound stops at once */
    }
    if (hd.open_ok) {
        fprintf(stderr,
                "movies: the HD video showed %ld pictures, %ld late (passed over), its picture at most "
                "%.1f ms off its clock\n",
                hd.shown, hd.late, hd.worst_offset * 1000.0);
    }
    pthread_mutex_lock(&lock);
    for (int i = 0; i < hd.count; ++i) {
        free(hd.pictures[i].data); /* every item below the count was written before the count moved */
    }
    for (int i = 0; i < hd.spare_count; ++i) {
        free(hd.spare[i].data);
    }
    free(hd.pictures);
    free(hd.spare);
    free(hd.path);
    memset(&hd, 0, sizeof(hd));
    hd.status = 2;
    hd.taken = -1;
    pthread_mutex_unlock(&lock);
}

void khdays_hd_close(void)
{
    close_video(0);
}

void khdays_hd_close_scene_end(void)
{
    close_video(2);
}

/* `path` (UTF-8) as a full path, in a new string to free; NULL if it cannot be made one. */
static char *full_path(const char *path)
{
    char resolved[4096];
    if (realpath(path, resolved) != NULL) {
        return strdup(resolved);
    }
    return strdup(path); /* a path the process cannot resolve is still one to try */
}

int khdays_hd_open(const char *path, KhdaysHdInfo *info, char *why, size_t size)
{
    return khdays_hd_open_part(path, 0.0, 0.0, info, why, size);
}

int khdays_hd_open_part(const char *path, double from, double until, KhdaysHdInfo *info, char *why, size_t size)
{
    close_video(1);
    hd.from = from > 0.0 ? from : 0.0;
    hd.end = until > hd.from ? until : 0.0;
    hd.fade_in = next_fade_in;
    hd.fade_out = next_fade_out;
    next_fade_in = next_fade_out = 0.0;
    hd.path = full_path(path);
    if (hd.path == NULL) {
        snprintf(why, size, "the path cannot be read");
        return 0;
    }
    one_init(&hd.opened);
    pulse_init(&hd.wake);
    if (pthread_create(&hd.thread, NULL, run, NULL) != 0) {
        snprintf(why, size, "no thread for it");
        one_destroy(&hd.opened);
        pulse_destroy(&hd.wake);
        free(hd.path);
        hd.path = NULL;
        return 0;
    }
    hd.thread_started = 1;
    one_wait(&hd.opened); /* the thread always sets it, opened or not */
    if (!hd.open_ok) {
        snprintf(why, size, "%s", hd.why[0] ? hd.why : "it cannot be played");
        khdays_hd_close();
        return 0;
    }
    *info = hd.info;
    khdays_theater_music_open(path);
    return 1;
}

void khdays_hd_fades(double in, double out)
{
    next_fade_in = in > 0.0 ? in : 0.0;
    next_fade_out = out > 0.0 ? out : 0.0;
}

void khdays_hd_start(void)
{
    if (!hd.open_ok || atomic_load(&hd.started)) {
        return;
    }
    if (hd.counter_clock) {
        hd.counter_start = counter();
    }
    atomic_store(&hd.started, 1);
    if (hd.sound != NULL) {
        SDL_ResumeAudioStreamDevice(hd.sound);
    }
    pulse_set(&hd.wake);
}

void khdays_hd_pause(int pause)
{
    if (!hd.open_ok || (atomic_load(&hd.paused) != 0) == (pause != 0)) {
        return;
    }
    pthread_mutex_lock(&lock);
    if (pause) {
        hd.paused_at = counter();
    } else {
        hd.paused_ticks += counter() - hd.paused_at;
    }
    atomic_store(&hd.paused, pause != 0);
    pthread_mutex_unlock(&lock);
    if (hd.sound != NULL) {
        if (pause) {
            SDL_PauseAudioStreamDevice(hd.sound);
        } else if (atomic_load(&hd.started)) {
            SDL_ResumeAudioStreamDevice(hd.sound);
        }
    }
    pulse_set(&hd.wake);
}

int khdays_hd_status(char *why, size_t size)
{
    static int trace = -1;
    static Uint64 traced_at;
    const Uint64 now = now_ms();
    int status;
    if (trace < 0) {
        trace = getenv("KHDAYS_TRACE_MOVIE_HD") != NULL;
    }
    pthread_mutex_lock(&lock);
    if (trace && now - traced_at >= 1000) {
        /* with KHDAYS_TRACE_MOVIE_HD: once a second, where the video is */
        traced_at = now;
        fprintf(stderr,
                "movie hd: status %d, started %d, clock %.3f, pictures %d (newest %.3f), taken %ld, "
                "decoded %ld, video end %d, sound end %d, queued %d, counter clock %d\n",
                hd.status, atomic_load(&hd.started), clock_now(), hd.count,
                hd.count > 0 ? hd.pictures[hd.count - 1].time : -1.0, hd.taken, hd.decoded, hd.video_eos, hd.sound_eos,
                hd.sound != NULL ? SDL_GetAudioStreamQueued(hd.sound) : -1, hd.counter_clock);
    }
    status = hd.status;
    if (status == 0 && atomic_load(&hd.started) && hd.video_eos && (hd.sound == NULL || hd.counter_clock)) {
        /* every picture is decoded; it has ended once the last one was taken and its time has passed */
        const double last = hd.count > 0 ? hd.pictures[hd.count - 1].time : hd.first_time;
        const double frame = hd.info.fps > 0.0 ? 1.0 / hd.info.fps : 0.0;
        if ((hd.count == 0 || hd.pictures[hd.count - 1].number == hd.taken) && clock_now() >= last + frame) {
            status = 1;
        }
    }
    if (status == -1 && why != NULL && size > 0) {
        snprintf(why, size, "%s", hd.why);
    }
    pthread_mutex_unlock(&lock);
    return status;
}

void khdays_hd_set_gain(float g)
{
    gain = g;
    if (hd.sound != NULL) {
        SDL_SetAudioStreamGain(hd.sound, g);
    }
}

int khdays_hd_picture_begin(KhdaysHdPicture *picture)
{
    double now, half;
    int pick = -1;
    pthread_mutex_lock(&lock); /* the lock stays held until khdays_hd_picture_done */
    if (!hd.open_ok || hd.count == 0) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    now = clock_now();
    half = hd.info.fps > 0.0 ? 0.5 / hd.info.fps : 0.0;
    for (int i = 0; i < hd.count && hd.pictures[i].time <= now + half; ++i) {
        pick = i;
    }
    if (pick < 0 || hd.pictures[pick].number == hd.taken) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    for (int i = 0; i < pick; ++i) {
        if (hd.pictures[i].number != hd.taken) {
            ++hd.late; /* its time passed before a refresh took it: it was never shown */
        }
        keep_spare(hd.pictures[i]);
    }
    memmove(hd.pictures, hd.pictures + pick, (size_t)(hd.count - pick) * sizeof(Picture));
    hd.count -= pick;
    hd.taken = hd.pictures[0].number;
    ++hd.shown;
    if (atomic_load(&hd.started)) {
        const double off = now - hd.pictures[0].time;
        if ((off < 0 ? -off : off) > hd.worst_offset) {
            hd.worst_offset = off < 0 ? -off : off;
        }
    }
    picture->width = hd.pictures[0].width;
    picture->height = hd.pictures[0].height;
    picture->pitch = hd.pictures[0].width;
    picture->luma = hd.pictures[0].data;
    picture->chroma = hd.pictures[0].data + (size_t)hd.pictures[0].width * (size_t)hd.pictures[0].height;
    picture->time = hd.pictures[0].time;
    picture->fps = hd.info.fps;
    picture->level = fade_level(hd.pictures[0].time);
    pulse_set(&hd.wake); /* there is room ahead now: the thread decodes on */
    return 1;
}

void khdays_hd_picture_done(void)
{
    pthread_mutex_unlock(&lock);
}

static uint8_t clamp8(int v)
{
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

int khdays_hd_picture_rgba(uint8_t **rgba, size_t *capacity, int *w, int *h)
{
    int found = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < hd.count && !found; ++i) {
        const Picture *p = &hd.pictures[i];
        size_t need;
        if (p->number != hd.taken) {
            continue;
        }
        found = 1;
        need = (size_t)p->width * (size_t)p->height * 4u;
        if (*capacity < need) {
            uint8_t *grown = (uint8_t *)SDL_realloc(*rgba, need);
            if (grown == NULL) {
                found = 0;
                break;
            }
            *rgba = grown;
            *capacity = need;
        }
        *w = p->width;
        *h = p->height;
        /* NV12: the luma, then the chroma at half the rows, U and V interleaved; BT.709 limited range
         * in 16.16 fixed point (Y' = 1.164 (Y - 16), R += 1.793 V, G -= 0.213 U + 0.533 V, B += 2.112 U) */
        for (int y = 0; y < p->height; ++y) {
            const uint8_t *luma = p->data + (size_t)y * (size_t)p->width;
            const uint8_t *chroma = p->data + (size_t)p->width * (size_t)p->height + (size_t)(y / 2) * (size_t)p->width;
            uint8_t *out = *rgba + (size_t)y * (size_t)p->width * 4u;
            for (int x = 0; x < p->width; ++x) {
                const int yy = 76284 * (luma[x] - 16);
                const int u = chroma[(x & ~1)] - 128, v = chroma[(x & ~1) + 1] - 128;
                out[4 * x + 0] = clamp8((yy + 117504 * v + 32768) >> 16);
                out[4 * x + 1] = clamp8((yy - 13954 * u - 34903 * v + 32768) >> 16);
                out[4 * x + 2] = clamp8((yy + 138392 * u + 32768) >> 16);
                out[4 * x + 3] = 255;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return found;
}

/* --- A voice over the game (khdays_hd_voice_play) ---------------------------------------------- */

static pthread_mutex_t voice_lock = PTHREAD_MUTEX_INITIALIZER; /* guards the voice's stream against the pause and the volume */
static float voice_gain = 1.0f;                                /* khdays_hd_voice_set_gain */
static atomic_int voice_paused;                                 /* khdays_hd_voice_pause */

static struct {
    int thread_started;
    pthread_t thread;
    atomic_int stop, done;
    char **files; /* full paths */
    int count;
    SDL_AudioStream *sound; /* opened by the thread for the first file; destroyed once it has ended */
    /* The voice's clock, under voice_lock: the seconds of sound put into the stream, where each file
     * began among them, the files begun, their videos' names ("hd007b"), the format queued now, and
     * whether the thread has put all it will. */
    double put;
    double *began; /* as many as the files */
    int begun;
    char **names;
    int channels, rate;
    Uint64 quiet_since; /* when the last of it was heard (0: not yet) */
} voice;

/* The voice's stream, opened for `spec` the first time, else told the next file's format (what is
 * queued plays on in its own). NULL if the system gives no sound. */
static SDL_AudioStream *voice_stream(const SDL_AudioSpec *spec)
{
    SDL_AudioStream *stream;
    pthread_mutex_lock(&voice_lock);
    if (voice.sound == NULL) {
        voice.sound = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, spec, NULL, NULL);
        if (voice.sound == NULL) {
            fprintf(stderr, "movies: no sound for the voice: %s\n", SDL_GetError());
        } else {
            SDL_SetAudioStreamGain(voice.sound, voice_gain);
            if (!atomic_load(&voice_paused)) {
                SDL_ResumeAudioStreamDevice(voice.sound);
            }
        }
    } else {
        SDL_SetAudioStreamFormat(voice.sound, spec, NULL);
    }
    stream = voice.sound;
    pthread_mutex_unlock(&voice_lock);
    return stream;
}

/* One file's sound into the voice's stream, a little ahead of the device, to its end or a stop. */
static void voice_file(const char *file, int nth)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec = NULL;
    SwrContext *swr = NULL;
    int swr_fmt = 0;
    AVFrame *frame = NULL;
    AVPacket *pkt = NULL;
    uint8_t *conv = NULL;
    size_t conv_size = 0;
    SDL_AudioStream *stream = NULL;
    int channels = 0, rate = 0, ret;
    double put = 0.0; /* seconds of sound put into the stream */
    const AVStream *audio = NULL;
    const AVCodec *codec;
    ret = avformat_open_input(&fmt, file, NULL, NULL);
    if (ret >= 0) {
        ret = avformat_find_stream_info(fmt, NULL);
    }
    if (ret < 0) {
        fprintf(stderr, "movies: no voice in %s\n", file);
        goto done;
    }
    for (int i = 0; i < (int)fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio = fmt->streams[i];
            break;
        }
    }
    if (audio == NULL || (codec = avcodec_find_decoder(audio->codecpar->codec_id)) == NULL) {
        fprintf(stderr, "movies: no voice in %s\n", file);
        goto done;
    }
    dec = avcodec_alloc_context3(NULL);
    frame = av_frame_alloc();
    pkt = av_packet_alloc();
    if (dec == NULL || frame == NULL || pkt == NULL) {
        fprintf(stderr, "movies: no voice in %s\n", file);
        goto done;
    }
    ret = avcodec_parameters_to_context(dec, audio->codecpar);
    if (ret >= 0) {
        ret = avcodec_open2(dec, codec, NULL);
    }
    if (ret < 0) {
        fprintf(stderr, "movies: no voice in %s\n", file);
        goto done;
    }
    channels = dec->ch_layout.nb_channels > 0 ? dec->ch_layout.nb_channels : audio->codecpar->ch_layout.nb_channels;
    rate = dec->sample_rate > 0 ? dec->sample_rate : audio->codecpar->sample_rate;
    if (channels <= 0 || rate <= 0) {
        fprintf(stderr, "movies: no voice in %s\n", file);
        goto done;
    }
    {
        SDL_AudioSpec spec;
        spec.format = SDL_AUDIO_F32;
        spec.channels = channels;
        spec.freq = rate;
        stream = voice_stream(&spec);
    }
    if (stream != NULL) {
        pthread_mutex_lock(&voice_lock);
        if (nth < voice.count) {
            voice.began[nth] = voice.put;
            voice.begun = nth + 1;
        }
        voice.channels = channels;
        voice.rate = rate;
        pthread_mutex_unlock(&voice_lock);
    }
    while (stream != NULL && !atomic_load(&voice.stop)) {
        int rc;
        const double queued = (double)SDL_GetAudioStreamQueued(stream) / (double)(channels * sizeof(float)) / rate;
        if (atomic_load(&voice_paused) || queued >= SOUND_AHEAD) {
            nap_ms(10);
            continue;
        }
        rc = av_read_frame(fmt, pkt);
        if (rc == AVERROR_EOF) {
            break;
        }
        if (rc < 0) {
            fprintf(stderr, "movies: the voice in %s cannot be decoded (%s); it ends there\n", file, av_err2str(rc));
            break;
        }
        if (pkt->stream_index != audio->index) {
            av_packet_unref(pkt); /* its picture is never read */
            continue;
        }
        rc = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (rc < 0 && rc != AVERROR(EAGAIN)) {
            fprintf(stderr, "movies: the voice in %s cannot be decoded (%s); it ends there\n", file, av_err2str(rc));
            break;
        }
        while ((rc = avcodec_receive_frame(dec, frame)) == 0) {
            int samples;
            if (swr == NULL || swr_fmt != dec->sample_fmt) {
                const AVChannelLayout *layout = &dec->ch_layout;
                swr_free(&swr);
                swr_fmt = 0;
                if (swr_alloc_set_opts2(&swr, layout, AV_SAMPLE_FMT_FLT, rate, layout, dec->sample_fmt, rate, 0, NULL) < 0 ||
                    swr_init(swr) < 0) {
                    swr = NULL;
                    break; /* this file's sound cannot be converted: it ends here */
                }
                swr_fmt = dec->sample_fmt;
            }
            {
                const size_t need = (size_t)frame->nb_samples * channels * sizeof(float);
                if (need > conv_size) {
                    uint8_t *grown = (uint8_t *)realloc(conv, need);
                    if (grown == NULL) {
                        break; /* out of memory: it ends here */
                    }
                    conv = grown;
                    conv_size = need;
                }
            }
            samples = swr_convert(swr, &conv, frame->nb_samples, (const uint8_t **)frame->extended_data,
                                  frame->nb_samples);
            if (samples <= 0) {
                continue; /* nothing to put of this one */
            }
            {
                const double seconds = (double)samples / channels / rate;
                pthread_mutex_lock(&voice_lock);
                SDL_PutAudioStreamData(stream, conv, samples * channels * (int)sizeof(float));
                voice.put += seconds;
                pthread_mutex_unlock(&voice_lock);
                put += seconds;
            }
        }
        if (rc != AVERROR(EAGAIN) && rc != 0) {
            fprintf(stderr, "movies: the voice in %s cannot be decoded (%s); it ends there\n", file, av_err2str(rc));
            break;
        }
    }
    if (stream != NULL) {
        SDL_FlushAudioStream(stream); /* what the resampler holds back plays too */
        fprintf(stderr, "movies: the voice of %s: %.1f s of its sound %s\n", file, put,
                atomic_load(&voice.stop) ? "before it was stopped" : "to its end");
    }

done:
    swr_free(&swr);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    if (fmt != NULL) {
        avformat_close_input(&fmt);
    }
    free(conv);
}

/* The voice's thread: the files' sound one after another; the stream plays on what is queued. */
static void *voice_run(void *unused)
{
    int i;
    (void)unused;
    for (i = 0; i < voice.count && !atomic_load(&voice.stop); ++i) {
        voice_file(voice.files[i], i);
    }
    atomic_store(&voice.done, 1);
    return NULL;
}

void khdays_hd_voice_stop(void)
{
    if (!voice.thread_started) {
        return;
    }
    atomic_store(&voice.stop, 1);
    pthread_join(voice.thread, NULL);
    voice.thread_started = 0;
    pthread_mutex_lock(&voice_lock);
    if (voice.sound != NULL) {
        SDL_DestroyAudioStream(voice.sound); /* the voice stops at once */
    }
    for (int i = 0; i < voice.count; ++i) {
        free(voice.files[i]);
        free(voice.names[i]);
    }
    free(voice.files);
    free(voice.names);
    free(voice.began);
    memset(&voice, 0, sizeof(voice));
    pthread_mutex_unlock(&voice_lock);
}

void khdays_hd_voice_play(const char *const *paths, int count)
{
    char **files;
    char **names;
    double *began;
    int n = 0, i;
    khdays_hd_voice_stop();
    if (count <= 0) {
        return;
    }
    files = (char **)calloc((size_t)count, sizeof(*files));
    names = (char **)calloc((size_t)count, sizeof(*names));
    began = (double *)calloc((size_t)count, sizeof(*began));
    if (files == NULL || names == NULL || began == NULL) {
        free(files);
        free(names);
        free(began);
        return;
    }
    for (i = 0; i < count; ++i) {
        char *file = full_path(paths[i]);
        const char *base = paths[i];
        char *dot;
        if (file == NULL) {
            continue;
        }
        /* its video's name, for its subtitles: the path's file name without its extension */
        for (const char *p = paths[i]; *p; ++p) {
            if (*p == '/' || *p == '\\') {
                base = p + 1;
            }
        }
        names[n] = strdup(base);
        dot = names[n] != NULL ? strrchr(names[n], '.') : NULL;
        if (dot != NULL) {
            *dot = '\0';
        }
        files[n++] = file;
    }
    voice.files = files;
    voice.names = names;
    voice.began = began;
    voice.count = n;
    if (pthread_create(&voice.thread, NULL, voice_run, NULL) != 0) {
        for (i = 0; i < n; ++i) {
            free(files[i]);
            free(names[i]);
        }
        free(files);
        free(names);
        free(began);
        memset(&voice, 0, sizeof(voice));
        return;
    }
    voice.thread_started = 1;
}

/* The seconds of the stream's sound not heard yet. Under voice_lock. */
static double voice_unheard(void)
{
    if (voice.sound == NULL || voice.channels <= 0 || voice.rate <= 0) {
        return 0.0;
    }
    return (double)SDL_GetAudioStreamQueued(voice.sound) / (double)(voice.channels * (int)sizeof(float)) / voice.rate;
}

int khdays_hd_voice_clock(char *name, size_t size, double *seconds)
{
    int found = 0;
    pthread_mutex_lock(&voice_lock);
    if (voice.thread_started && voice.sound != NULL && voice.begun > 0) {
        const double heard = voice.put - voice_unheard();
        int file = 0;
        for (int i = 0; i < voice.begun; ++i) {
            if (voice.began[i] <= heard) {
                file = i;
            }
        }
        snprintf(name, size, "%s", voice.names[file] != NULL ? voice.names[file] : "");
        *seconds = heard - voice.began[file] > 0.0 ? heard - voice.began[file] : 0.0;
        found = 1;
    }
    pthread_mutex_unlock(&voice_lock);
    return found;
}

int khdays_hd_voice_speaking(void)
{
    int speaking = 0;
    pthread_mutex_lock(&voice_lock);
    if (voice.thread_started) {
        if (!atomic_load(&voice.done) || atomic_load(&voice_paused) || voice_unheard() > 0.0) {
            voice.quiet_since = 0;
            speaking = 1;
        } else {
            /* the last word heard: a moment's silence after it, as the theater leaves */
            const Uint64 now = now_ms();
            if (voice.quiet_since == 0) {
                voice.quiet_since = now;
            }
            speaking = now - voice.quiet_since < 700;
        }
    }
    pthread_mutex_unlock(&voice_lock);
    return speaking;
}

void khdays_hd_voice_pause(int pause)
{
    pthread_mutex_lock(&voice_lock);
    atomic_store(&voice_paused, pause != 0);
    if (voice.sound != NULL) {
        if (pause) {
            SDL_PauseAudioStreamDevice(voice.sound);
        } else {
            SDL_ResumeAudioStreamDevice(voice.sound);
        }
    }
    pthread_mutex_unlock(&voice_lock);
}

void khdays_hd_voice_set_gain(float g)
{
    pthread_mutex_lock(&voice_lock);
    voice_gain = g;
    if (voice.sound != NULL) {
        SDL_SetAudioStreamGain(voice.sound, g);
    }
    pthread_mutex_unlock(&voice_lock);
}
