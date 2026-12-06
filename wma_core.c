/* Audivra audio helper (WMA, APE, WavPack, Musepack, TTA, TAK, DSD, AIFF).
 * Uses FFmpeg (LGPL 2.1+) libraries built with ONLY the readers and decoders listed in ffmpeg_flags.sh.
 * See README.md for the license notice and build recipe. */
#include "wma_core.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

/* Reading straight from the file the app already opened (a "file descriptor").
 * Opening "/proc/self/fd/N" again would ask Android for permission a second time, and Android
 * refuses that for files it doesn't count as music (.ape, .wv, .tta ...) picked in a folder. */
typedef struct {
    int fd;
    AVIOContext *pb;
} FdInput;

static int fd_read(void *opaque, uint8_t *buf, int size) {
    FdInput *in = opaque;
    ssize_t n = read(in->fd, buf, (size_t)size);
    if (n == 0) return AVERROR_EOF;
    if (n < 0) return AVERROR(errno);
    return (int)n;
}

static int64_t fd_seek(void *opaque, int64_t offset, int whence) {
    FdInput *in = opaque;
    if (whence & AVSEEK_SIZE) {
        struct stat st;
        return fstat(in->fd, &st) == 0 ? (int64_t)st.st_size : AVERROR(errno);
    }
    whence &= ~AVSEEK_FORCE;
    off_t r = lseek(in->fd, (off_t)offset, whence);
    return r < 0 ? AVERROR(errno) : (int64_t)r;
}

/* Opens the input from a path (fd < 0) or from an open file descriptor. */
static int open_input(AVFormatContext **fmt, const char *path, int fd, FdInput *in) {
    in->fd = -1;
    in->pb = NULL;
    if (fd < 0) return avformat_open_input(fmt, path, NULL, NULL);
    in->fd = fd;
    if (lseek(fd, 0, SEEK_SET) < 0) return AVERROR(errno);
    unsigned char *buf = av_malloc(65536);
    if (!buf) return AVERROR(ENOMEM);
    in->pb = avio_alloc_context(buf, 65536, 0, in, fd_read, NULL, fd_seek);
    if (!in->pb) { av_free(buf); return AVERROR(ENOMEM); }
    *fmt = avformat_alloc_context();
    if (!*fmt) return AVERROR(ENOMEM);
    (*fmt)->pb = in->pb;
    (*fmt)->flags |= AVFMT_FLAG_CUSTOM_IO;
    return avformat_open_input(fmt, NULL, NULL, NULL); /* frees *fmt on failure */
}

static void close_input(AVFormatContext **fmt, FdInput *in) {
    avformat_close_input(fmt);
    if (in->pb) {
        av_freep(&in->pb->buffer);
        avio_context_free(&in->pb);
    }
}

static void put16(uint8_t *p, uint16_t v) { p[0] = v & 255; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) {
    p[0] = v & 255; p[1] = (v >> 8) & 255; p[2] = (v >> 16) & 255; p[3] = v >> 24;
}

/* bits is 16 or 24. */
static void make_header(uint8_t h[44], int channels, int rate, int bits, uint32_t data_bytes) {
    int bytes = bits / 8;
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1); /* PCM */
    put16(h + 22, (uint16_t)channels);
    put32(h + 24, (uint32_t)rate);
    put32(h + 28, (uint32_t)(rate * channels * bytes));
    put16(h + 32, (uint16_t)(channels * bytes));
    put16(h + 34, (uint16_t)bits);
    memcpy(h + 36, "data", 4);
    put32(h + 40, data_bytes);
}

/* Converts one decoded frame (or NULL to flush) and appends it to the file.
 * For 24-bit output the resampler makes 32-bit samples and the top 3 bytes are kept. */
static int write_converted(SwrContext *swr, const AVFrame *frame, int out_channels, int bits,
                           uint8_t **buf, int *buf_samples, FILE *out, uint64_t *total) {
    int in_samples = frame ? frame->nb_samples : 0;
    int max_out = swr_get_out_samples(swr, in_samples);
    if (max_out < 0) return max_out;
    int work = bits == 24 ? 4 : 2;
    if (max_out > *buf_samples) {
        av_freep(buf);
        *buf = av_malloc((size_t)max_out * out_channels * work);
        if (!*buf) return AVERROR(ENOMEM);
        *buf_samples = max_out;
    }
    int got = swr_convert(swr, buf, max_out,
                          frame ? (const uint8_t **)frame->extended_data : NULL, in_samples);
    if (got < 0) return got;
    size_t n = (size_t)got * out_channels;
    size_t bytes;
    if (bits == 24) {
        uint8_t *p = *buf;
        for (size_t i = 0; i < n; i++) { /* little endian: drop the lowest byte, in place */
            p[i * 3] = p[i * 4 + 1];
            p[i * 3 + 1] = p[i * 4 + 2];
            p[i * 3 + 2] = p[i * 4 + 3];
        }
        bytes = n * 3;
    } else {
        bytes = n * 2;
    }
    if (bytes && fwrite(*buf, 1, bytes, out) != bytes) return -1;
    *total += bytes;
    return 0;
}

static int is_dsd(enum AVCodecID id) {
    return id == AV_CODEC_ID_DSD_LSBF || id == AV_CODEC_ID_DSD_MSBF ||
           id == AV_CODEC_ID_DSD_LSBF_PLANAR || id == AV_CODEC_ID_DSD_MSBF_PLANAR ||
           id == AV_CODEC_ID_DST;
}

static int is_wma(enum AVCodecID id) {
    return id == AV_CODEC_ID_WMAV1 || id == AV_CODEC_ID_WMAV2 || id == AV_CODEC_ID_WMAPRO ||
           id == AV_CODEC_ID_WMAVOICE;
}

/* 2 = this library knows the extra formats (APE, WavPack, DSD...) and writes 24-bit files. */
int wma_abilities(void) { return 2; }

static int decode_to_wav(const char *in_path, int in_fd, const char *out_path) {
    int ret = -1;
    AVFormatContext *fmt = NULL;
    AVCodecContext *ctx = NULL;
    SwrContext *swr = NULL;
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    FILE *out = NULL;
    uint8_t *buf = NULL;
    int buf_samples = 0;
    uint64_t total = 0;

    av_log_set_level(AV_LOG_QUIET);

    FdInput input;
    if (open_input(&fmt, in_path, in_fd, &input) < 0) { ret = -2; goto done; }
    if (avformat_find_stream_info(fmt, NULL) < 0) { ret = -3; goto done; }
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (si < 0) { ret = -4; goto done; }
    AVStream *st = fmt->streams[si];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) { ret = -5; goto done; }
    ctx = avcodec_alloc_context3(dec);
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0) { ret = -6; goto done; }
    if (avcodec_open2(ctx, dec, NULL) < 0) { ret = -7; goto done; }

    int in_channels = ctx->ch_layout.nb_channels;
    if (in_channels <= 0) { ret = -8; goto done; }
    AVChannelLayout in_layout = { 0 }; /* must start empty: copy() frees what was there */
    if (ctx->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&in_layout, in_channels);
    } else {
        av_channel_layout_copy(&in_layout, &ctx->ch_layout);
    }
    int out_channels = in_channels >= 2 ? 2 : 1;
    AVChannelLayout out_layout = { 0 };
    av_channel_layout_default(&out_layout, out_channels);
    int rate = ctx->sample_rate;
    if (rate <= 0) { ret = -8; goto done; }
    enum AVCodecID cid = st->codecpar->codec_id;
    int dsd = is_dsd(cid);
    /* DSD arrives here at 1/8 of its bit rate (352.8 kHz for DSD64): bring it to 88.2 kHz. */
    int out_rate = rate;
    if (dsd) while (out_rate > 96000) out_rate /= 2;
    /* Hi-res sources keep 24 bits (lossy WMA stays 16-bit). */
    int src_bits = ctx->bits_per_raw_sample > 0 ? ctx->bits_per_raw_sample : st->codecpar->bits_per_raw_sample;
    int wide_fmt = ctx->sample_fmt == AV_SAMPLE_FMT_S32 || ctx->sample_fmt == AV_SAMPLE_FMT_S32P ||
                   ctx->sample_fmt == AV_SAMPLE_FMT_FLT || ctx->sample_fmt == AV_SAMPLE_FMT_FLTP ||
                   ctx->sample_fmt == AV_SAMPLE_FMT_DBL || ctx->sample_fmt == AV_SAMPLE_FMT_DBLP;
    int bits = (dsd || src_bits > 16 || (wide_fmt && !is_wma(cid) && cid != AV_CODEC_ID_MUSEPACK7 &&
                cid != AV_CODEC_ID_MUSEPACK8)) ? 24 : 16;

    if (swr_alloc_set_opts2(&swr, &out_layout, bits == 24 ? AV_SAMPLE_FMT_S32 : AV_SAMPLE_FMT_S16, out_rate,
                            &in_layout, ctx->sample_fmt, rate, 0, NULL) < 0 || swr_init(swr) < 0) {
        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);
        ret = -9;
        goto done;
    }
    av_channel_layout_uninit(&in_layout);
    av_channel_layout_uninit(&out_layout);

    out = fopen(out_path, "wb");
    if (!out) { ret = -10; goto done; }
    uint8_t header[44];
    make_header(header, out_channels, out_rate, bits, 0);
    if (fwrite(header, 1, 44, out) != 44) { ret = -11; goto done; }

    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!pkt || !frame) { ret = -12; goto done; }

    int draining = 0;
    for (;;) {
        if (!draining) {
            int r = av_read_frame(fmt, pkt);
            if (r < 0) {
                avcodec_send_packet(ctx, NULL);
                draining = 1;
            } else {
                if (pkt->stream_index == si) avcodec_send_packet(ctx, pkt);
                av_packet_unref(pkt);
            }
        }
        for (;;) {
            int r = avcodec_receive_frame(ctx, frame);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) break; /* a damaged frame: skip it and keep going */
            int w = write_converted(swr, frame, out_channels, bits, &buf, &buf_samples, out, &total);
            av_frame_unref(frame);
            if (w < 0) { ret = -13; goto done; }
        }
        if (draining) break;
    }
    /* flush whatever the resampler still holds */
    if (write_converted(swr, NULL, out_channels, bits, &buf, &buf_samples, out, &total) < 0) {
        ret = -14;
        goto done;
    }
    if (total == 0) { ret = -15; goto done; } /* nothing decoded (protected or unsupported file) */

    make_header(header, out_channels, out_rate, bits, (uint32_t)(total > 0xFFFFFFDBu ? 0xFFFFFFDBu : total) /* 36 + size must still fit in 32 bits */);
    fflush(out);
    if (fseek(out, 0, SEEK_SET) != 0 || fwrite(header, 1, 44, out) != 44) { ret = -16; goto done; }
    ret = 0;

done:
    if (out) fclose(out);
    if (ret != 0 && out_path) remove(out_path);
    av_freep(&buf);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&ctx);
    close_input(&fmt, &input);
    return ret;
}

int wma_decode_to_wav(const char *in_path, const char *out_path) { return decode_to_wav(in_path, -1, out_path); }
int wma_decode_fd_to_wav(int fd, const char *out_path) { return decode_to_wav(NULL, fd, out_path); }

static const char *tag(AVFormatContext *fmt, const char *key) {
    const AVDictionaryEntry *e = av_dict_get(fmt->metadata, key, NULL, 0);
    return e && e->value ? e->value : "";
}

static int probe(const char *in_path, int in_fd, char *out, int out_size) {
    AVFormatContext *fmt = NULL;
    av_log_set_level(AV_LOG_QUIET);
    FdInput input;
    if (open_input(&fmt, in_path, in_fd, &input) < 0) { close_input(&fmt, &input); return -2; }
    if (avformat_find_stream_info(fmt, NULL) < 0) { close_input(&fmt, &input); return -3; }
    long long ms = 0;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) ms = fmt->duration / 1000;
    const char *year = tag(fmt, "date");
    const char *track = tag(fmt, "track");
    int n = snprintf(out, (size_t)out_size, "%lld\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s",
                     ms, tag(fmt, "title"), tag(fmt, "artist"), tag(fmt, "album"), track, year,
                     tag(fmt, "genre"), tag(fmt, "album_artist"));
    close_input(&fmt, &input);
    if (n < 0 || n >= out_size) return -4;
    return n;
}

int wma_probe(const char *in_path, char *out, int out_size) { return probe(in_path, -1, out, out_size); }
int wma_probe_fd(int fd, char *out, int out_size) { return probe(NULL, fd, out, out_size); }
