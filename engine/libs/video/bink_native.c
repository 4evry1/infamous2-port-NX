#include "bink_native.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>

enum { MAX_DIMENSION = 4096, MAX_AUDIO_TRACKS = 256, MAX_INSTANCES = 16 };

/* The minimal libavcodec build (--disable-pthreads) has no thread-safe global initialization: the Bink decoder builds
 * its static tables on the first avcodec_open2. Opens (and closes) are therefore serialized; after that each instance
 * is independent, so several movies can play at once (a title's TV feeds and UI clips overlap). The caller still
 * must not use one instance from two threads at a time. More than MAX_INSTANCES movies at once are declined. */
static pthread_mutex_t open_lock = PTHREAD_MUTEX_INITIALIZER;
static int instances_open;

struct BinkNative {
    AVCodecContext *decoder;
    AVFrame *frame;
    AVPacket *packet;
    int width, height;
    bool failed, counted;
};

static void release_locked(BinkNative *movie)
{
    av_packet_free(&movie->packet);
    av_frame_free(&movie->frame);
    avcodec_free_context(&movie->decoder);
    if (movie->counted)
        instances_open--;
    free(movie);
}

void bink_native_close(BinkNative *movie)
{
    if (!movie)
        return;
    pthread_mutex_lock(&open_lock);
    release_locked(movie);
    pthread_mutex_unlock(&open_lock);
}

BinkNative *bink_native_open(uint32_t codec_tag, uint32_t width,
                             uint32_t height, uint32_t video_flags)
{
    if (codec_tag != MKTAG('B', 'I', 'K', 'i') || video_flags ||
        !width || !height || ((width | height) & 1) ||
        width > MAX_DIMENSION || height > MAX_DIMENSION)
        return NULL;

    BinkNative *movie = calloc(1, sizeof(*movie));
    if (!movie)
        return NULL;
    pthread_mutex_lock(&open_lock);
    if (instances_open >= MAX_INSTANCES) {
        pthread_mutex_unlock(&open_lock);
        free(movie);
        return NULL;
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_BINKVIDEO);
    if (!codec)
        goto fail;
    movie->width = (int)width;
    movie->height = (int)height;
    movie->decoder = avcodec_alloc_context3(codec);
    movie->frame = av_frame_alloc();
    movie->packet = av_packet_alloc();
    if (!movie->decoder || !movie->frame || !movie->packet)
        goto fail;
    movie->decoder->codec_tag = codec_tag;
    movie->decoder->width = movie->width;
    movie->decoder->height = movie->height;
    movie->decoder->thread_count = 1;
    movie->decoder->extradata_size = sizeof(video_flags);
    movie->decoder->extradata = av_mallocz(sizeof(video_flags) + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!movie->decoder->extradata)
        goto fail;
    AV_WL32(movie->decoder->extradata, video_flags);
    if (avcodec_open2(movie->decoder, codec, NULL) < 0)
        goto fail;
    movie->counted = true;
    instances_open++;
    pthread_mutex_unlock(&open_lock);
    return movie;

fail:
    release_locked(movie);
    pthread_mutex_unlock(&open_lock);
    return NULL;
}

static int coded_percent(const AVFrame *frame)
{
    const AVDictionaryEntry *entry = av_dict_get(frame->metadata, "bink.coded_percent", NULL, 0);
    if (!entry || !entry->value || !*entry->value)
        return -1;
    int percent = 0;
    for (const char *p = entry->value; *p; ++p) {
        if (*p < '0' || *p > '9')
            return -1;
        percent = percent * 10 + (*p - '0');
        if (percent > 100)
            return -1;
    }
    return percent;
}

/* libavutil's av_get_random_seed (random_seed.o) reads the AArch64 PMU cycle counter (pmccntr_el0), which Horizon does not let
 * a program read. Nothing in the Bink decoder asks for a seed: the only callers are av_parse_color("random"/"bikeshed")
 * and av_aes_ctr_set_random_iv, but libavutil's option parser (opt.o -> parseutils.o) pulls the member into every link.
 * Defining the symbol here keeps the archive member (and its mrs) out of the NRO. Never called by the decoder. */
uint32_t av_get_random_seed(void)
{
    return 0x9E3779B9u;
}

int bink_native_decode(BinkNative *movie, const uint8_t *packet,
                       size_t packet_size, unsigned audio_tracks,
                       uint8_t *yvu, size_t yvu_capacity)
{
    if (!movie || movie->failed)
        return -1;
    movie->failed = true;
    const size_t surface_size = (size_t)movie->width * movie->height * 3 / 2;
    if (!packet || !yvu || yvu_capacity < surface_size || audio_tracks > MAX_AUDIO_TRACKS)
        return -1;
    for (unsigned i = 0; i < audio_tracks; ++i) {
        if (packet_size < 4)
            return -1;
        size_t audio_size = AV_RL32(packet);
        if (audio_size > packet_size - 4)
            return -1;
        packet += 4 + audio_size;
        packet_size -= 4 + audio_size;
    }
    /* av_new_packet supplies the zero padding required by FFmpeg's bit reader;
     * a guest allocation can end exactly at the last video byte. */
    if (!packet_size || packet_size > INT_MAX / 8 - AV_INPUT_BUFFER_PADDING_SIZE ||
        av_new_packet(movie->packet, (int)packet_size) < 0)
        return -1;
    memcpy(movie->packet->data, packet, packet_size);
    int sent = avcodec_send_packet(movie->decoder, movie->packet);
    av_packet_unref(movie->packet);
    if (sent < 0 || avcodec_receive_frame(movie->decoder, movie->frame) < 0)
        return -1;
    const AVFrame *frame = movie->frame;
    int percent = coded_percent(frame);
    if (percent < 0 || frame->width != movie->width || frame->height != movie->height ||
        frame->format != AV_PIX_FMT_YUV420P || frame->decode_error_flags ||
        (frame->flags & AV_FRAME_FLAG_CORRUPT))
        return -1;
    for (int plane = 0; plane < 3; ++plane) {
        int width = plane ? movie->width / 2 : movie->width;
        if (!frame->data[plane] || frame->linesize[plane] < width)
            return -1;
    }
    const int yvu_planes[] = {0, 2, 1};
    for (int i = 0; i < 3; ++i) {
        int plane = yvu_planes[i];
        int width = plane ? movie->width / 2 : movie->width;
        int height = plane ? movie->height / 2 : movie->height;
        for (int row = 0; row < height; ++row) {
            memcpy(yvu, frame->data[plane] + (size_t)row * frame->linesize[plane], width);
            yvu += width;
        }
    }
    av_frame_unref(movie->frame);
    movie->failed = false;
    return percent;
}
