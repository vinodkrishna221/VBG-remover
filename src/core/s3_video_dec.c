#include "s3_video_dec.h"
#include "s3_log.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct S3FrameCacheNode {
    int64_t frame_idx;
    uint8_t *rgba;
    struct S3FrameCacheNode *prev;
    struct S3FrameCacheNode *next;
} S3FrameCacheNode;

typedef struct S3PtsMapEntry {
    int64_t stream_pts;
    int64_t frame_idx;
} S3PtsMapEntry;

struct S3VideoDecoder {
    S3VideoInfo info;
    AVFormatContext *fmt_ctx;
    AVCodecContext *codec_ctx;
    AVBufferRef *hw_device_ctx;
    enum AVPixelFormat hw_pix_fmt;
    struct SwsContext *sws_ctx;
    enum AVPixelFormat sws_src_fmt;
    int32_t sws_src_w;
    int32_t sws_src_h;
    int video_stream_idx;

    AVFrame *dec_frame;
    AVFrame *sw_frame;
    AVPacket *pkt;

    S3FrameEntry *entries;
    S3PtsMapEntry *pts_map;
    int64_t entry_count;
    int64_t entry_cap;
    int64_t current_pos; /* last decoded frame_idx, -1 if unpositioned */
    uint8_t *rot_scratch;

    /* 512 MB LRU frame cache */
    S3FrameCacheNode *lru_head;
    S3FrameCacheNode *lru_tail;
    size_t lru_bytes;
    size_t lru_budget;
    size_t rgba_frame_bytes;
    S3Mutex lock;
};

static int cmp_pts_map(const void *a, const void *b) {
    const S3PtsMapEntry *pa = (const S3PtsMapEntry *)a;
    const S3PtsMapEntry *pb = (const S3PtsMapEntry *)b;
    if (pa->stream_pts < pb->stream_pts) return -1;
    if (pa->stream_pts > pb->stream_pts) return 1;
    return 0;
}

static int cmp_frame_pts(const void *a, const void *b) {
    const S3FrameEntry *fa = (const S3FrameEntry *)a;
    const S3FrameEntry *fb = (const S3FrameEntry *)b;
    if (fa->pts_us < fb->pts_us) return -1;
    if (fa->pts_us > fb->pts_us) return 1;
    return 0;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t va = *(const int64_t *)a;
    int64_t vb = *(const int64_t *)b;
    return (va > vb) - (va < vb);
}

static enum AVPixelFormat get_hw_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts) {
    const S3VideoDecoder *dec = (const S3VideoDecoder *)ctx->opaque;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == dec->hw_pix_fmt) return *p;
    }
    return pix_fmts[0];
}

static int32_t normalize_rotation(double deg) {
    int r = (int)llround(-deg); /* av_display_rotation_get is counterclockwise */
    r = ((r % 360) + 360) % 360;
    if (r >= 45 && r < 135) return 90;
    if (r >= 135 && r < 225) return 180;
    if (r >= 225 && r < 315) return 270;
    return 0;
}

static void rotate_rgba_inplace_copy(const uint8_t *src, int32_t sw, int32_t sh,
                                     int32_t rot_deg, uint8_t *dst) {
    if (rot_deg == 0) {
        memcpy(dst, src, (size_t)sw * (size_t)sh * 4u);
        return;
    }
    const uint32_t *s32 = (const uint32_t *)src;
    uint32_t *d32 = (uint32_t *)dst;
    if (rot_deg == 90) {
        for (int32_t y = 0; y < sh; ++y) {
            for (int32_t x = 0; x < sw; ++x) {
                d32[x * sh + (sh - 1 - y)] = s32[y * sw + x];
            }
        }
    } else if (rot_deg == 180) {
        for (int32_t y = 0; y < sh; ++y) {
            for (int32_t x = 0; x < sw; ++x) {
                d32[(sh - 1 - y) * sw + (sw - 1 - x)] = s32[y * sw + x];
            }
        }
    } else if (rot_deg == 270) {
        for (int32_t y = 0; y < sh; ++y) {
            for (int32_t x = 0; x < sw; ++x) {
                d32[(sw - 1 - x) * sh + y] = s32[y * sw + x];
            }
        }
    }
}

static void lru_detach(S3VideoDecoder *dec, S3FrameCacheNode *n) {
    if (n->prev) n->prev->next = n->next;
    else dec->lru_head = n->next;
    if (n->next) n->next->prev = n->prev;
    else dec->lru_tail = n->prev;
    n->prev = NULL;
    n->next = NULL;
}

static void lru_push_front(S3VideoDecoder *dec, S3FrameCacheNode *n) {
    n->prev = NULL;
    n->next = dec->lru_head;
    if (dec->lru_head) dec->lru_head->prev = n;
    dec->lru_head = n;
    if (!dec->lru_tail) dec->lru_tail = n;
}

static S3FrameCacheNode *lru_find(S3VideoDecoder *dec, int64_t frame_idx) {
    for (S3FrameCacheNode *n = dec->lru_head; n; n = n->next) {
        if (n->frame_idx == frame_idx) return n;
    }
    return NULL;
}

static void lru_put(S3VideoDecoder *dec, int64_t frame_idx, const uint8_t *rgba) {
    S3FrameCacheNode *hit = lru_find(dec, frame_idx);
    if (hit) {
        memcpy(hit->rgba, rgba, dec->rgba_frame_bytes);
        lru_detach(dec, hit);
        lru_push_front(dec, hit);
        return;
    }
    while (dec->lru_bytes + dec->rgba_frame_bytes > dec->lru_budget && dec->lru_tail) {
        S3FrameCacheNode *v = dec->lru_tail;
        lru_detach(dec, v);
        dec->lru_bytes -= dec->rgba_frame_bytes;
        free(v->rgba);
        free(v);
    }
    S3FrameCacheNode *n = (S3FrameCacheNode *)calloc(1, sizeof(S3FrameCacheNode));
    if (!n) return;
    n->rgba = (uint8_t *)malloc(dec->rgba_frame_bytes);
    if (!n->rgba) {
        free(n);
        return;
    }
    n->frame_idx = frame_idx;
    memcpy(n->rgba, rgba, dec->rgba_frame_bytes);
    lru_push_front(dec, n);
    dec->lru_bytes += dec->rgba_frame_bytes;
}

static S3Result build_frame_index(S3VideoDecoder *dec) {
    AVStream *st = dec->fmt_ctx->streams[dec->video_stream_idx];
    AVPacket *pkt = av_packet_alloc();
    if (!pkt) return S3_ERR_NOMEM;

    int64_t start_pts_us = 0;
    bool have_start = false;
    int64_t fallback_pts_us = 0;
    AVRational avg_fr = av_guess_frame_rate(dec->fmt_ctx, st, NULL);
    int64_t default_step_us = (avg_fr.num > 0 && avg_fr.den > 0)
        ? av_rescale_q(1, av_inv_q(avg_fr), (AVRational){ 1, 1000000 })
        : 33333;

    while (av_read_frame(dec->fmt_ctx, pkt) >= 0) {
        if (pkt->stream_index == dec->video_stream_idx) {
            if (dec->entry_count >= dec->entry_cap) {
                int64_t ncap = dec->entry_cap ? dec->entry_cap * 2 : 1024;
                S3FrameEntry *arr = (S3FrameEntry *)realloc(
                    dec->entries, (size_t)ncap * sizeof(S3FrameEntry));
                if (!arr) {
                    av_packet_unref(pkt);
                    av_packet_free(&pkt);
                    return S3_ERR_NOMEM;
                }
                dec->entries = arr;
                dec->entry_cap = ncap;
            }
            int64_t raw_pts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
            int64_t pts_us = (raw_pts != AV_NOPTS_VALUE)
                ? av_rescale_q(raw_pts, st->time_base, (AVRational){ 1, 1000000 })
                : fallback_pts_us;
            int64_t dts_us = (pkt->dts != AV_NOPTS_VALUE)
                ? av_rescale_q(pkt->dts, st->time_base, (AVRational){ 1, 1000000 })
                : pts_us;
            int64_t dur_us = (pkt->duration > 0)
                ? av_rescale_q(pkt->duration, st->time_base, (AVRational){ 1, 1000000 })
                : default_step_us;

            if (!have_start && raw_pts != AV_NOPTS_VALUE) {
                start_pts_us = pts_us;
                have_start = true;
            }
            fallback_pts_us = pts_us + dur_us;

            S3FrameEntry *e = &dec->entries[dec->entry_count++];
            e->pts_us = pts_us;
            e->dts_us = dts_us;
            e->duration_us = dur_us;
            e->stream_pts = raw_pts;
            e->is_keyframe = (pkt->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);

    if (dec->entry_count == 0) return S3_ERR_FFMPEG;

    qsort(dec->entries, (size_t)dec->entry_count, sizeof(S3FrameEntry), cmp_frame_pts);

    /* Normalize PTS relative to frame 0 */
    int64_t base_pts = dec->entries[0].pts_us;
    for (int64_t i = 0; i < dec->entry_count; ++i) {
        dec->entries[i].pts_us -= base_pts;
    }
    (void)start_pts_us;

    /* Detect VFR and compute median FPS */
    if (dec->entry_count >= 2) {
        int64_t *deltas = (int64_t *)malloc((size_t)(dec->entry_count - 1) * sizeof(int64_t));
        if (deltas) {
            int64_t dc = 0;
            for (int64_t i = 1; i < dec->entry_count; ++i) {
                int64_t d = dec->entries[i].pts_us - dec->entries[i - 1].pts_us;
                if (d > 0) deltas[dc++] = d;
            }
            if (dc > 0) {
                qsort(deltas, (size_t)dc, sizeof(int64_t), cmp_i64);
                int64_t med = deltas[dc / 2];
                int64_t min_d = deltas[0];
                int64_t max_d = deltas[dc - 1];
                if (med > 0 && ((double)(max_d - min_d) / (double)med) > 0.025) {
                    dec->info.is_vfr = true;
                }
                if (avg_fr.num > 0 && avg_fr.den > 0) {
                    dec->info.fps_num = avg_fr.num;
                    dec->info.fps_den = avg_fr.den;
                } else if (med > 0) {
                    dec->info.fps_num = 1000000;
                    dec->info.fps_den = (int32_t)med;
                }
            }
            free(deltas);
        }
    }
    if (dec->info.fps_num <= 0 || dec->info.fps_den <= 0) {
        dec->info.fps_num = avg_fr.num > 0 ? avg_fr.num : 30;
        dec->info.fps_den = avg_fr.den > 0 ? avg_fr.den : 1;
    }

    dec->info.frame_count = dec->entry_count;
    int64_t last_dur = dec->entries[dec->entry_count - 1].duration_us;
    dec->info.duration_us = dec->entries[dec->entry_count - 1].pts_us + (last_dur > 0 ? last_dur : default_step_us);

    /* Build O(log N) lookup table for stream_pts -> frame_idx */
    dec->pts_map = (S3PtsMapEntry *)malloc((size_t)dec->entry_count * sizeof(S3PtsMapEntry));
    if (dec->pts_map) {
        for (int64_t i = 0; i < dec->entry_count; ++i) {
            dec->pts_map[i].stream_pts = dec->entries[i].stream_pts;
            dec->pts_map[i].frame_idx = i;
        }
        qsort(dec->pts_map, (size_t)dec->entry_count, sizeof(S3PtsMapEntry), cmp_pts_map);
    }

    /* Rewind back to start of stream */
    avformat_seek_file(dec->fmt_ctx, dec->video_stream_idx, INT64_MIN, 0, INT64_MAX, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(dec->codec_ctx);
    dec->current_pos = -1;
    return S3_OK;
}

static S3Result convert_avframe_to_rgba(S3VideoDecoder *dec, AVFrame *src_frame, uint8_t *out_rgba) {
    AVFrame *cpu_frame = src_frame;
    if (src_frame->format == dec->hw_pix_fmt && dec->hw_device_ctx) {
        av_frame_unref(dec->sw_frame);
        if (av_hwframe_transfer_data(dec->sw_frame, src_frame, 0) < 0) {
            return S3_ERR_FFMPEG;
        }
        cpu_frame = dec->sw_frame;
    }

    enum AVPixelFormat fmt = (enum AVPixelFormat)cpu_frame->format;
    int32_t raw_w = cpu_frame->width;
    int32_t raw_h = cpu_frame->height;
    if (raw_w <= 0 || raw_h <= 0) return S3_ERR_FFMPEG;

    if (!dec->sws_ctx || dec->sws_src_fmt != fmt || dec->sws_src_w != raw_w || dec->sws_src_h != raw_h) {
        sws_freeContext(dec->sws_ctx);
        dec->sws_ctx = sws_getContext(
            raw_w, raw_h, fmt,
            raw_w, raw_h, AV_PIX_FMT_RGBA,
            SWS_BILINEAR | SWS_ACCURATE_RND, NULL, NULL, NULL);
        if (!dec->sws_ctx) return S3_ERR_FFMPEG;
        dec->sws_src_fmt = fmt;
        dec->sws_src_w = raw_w;
        dec->sws_src_h = raw_h;
    }

    if (dec->info.rotation_deg == 0) {
        uint8_t *dst_planes[4] = { out_rgba, NULL, NULL, NULL };
        int dst_stride[4] = { raw_w * 4, 0, 0, 0 };
        sws_scale(dec->sws_ctx,
                  (const uint8_t *const *)cpu_frame->data, cpu_frame->linesize,
                  0, raw_h, dst_planes, dst_stride);
    } else {
        if (!dec->rot_scratch) {
            dec->rot_scratch = (uint8_t *)malloc((size_t)raw_w * (size_t)raw_h * 4u);
            if (!dec->rot_scratch) return S3_ERR_NOMEM;
        }
        uint8_t *dst_planes[4] = { dec->rot_scratch, NULL, NULL, NULL };
        int dst_stride[4] = { raw_w * 4, 0, 0, 0 };
        sws_scale(dec->sws_ctx,
                  (const uint8_t *const *)cpu_frame->data, cpu_frame->linesize,
                  0, raw_h, dst_planes, dst_stride);
        rotate_rgba_inplace_copy(dec->rot_scratch, raw_w, raw_h, dec->info.rotation_deg, out_rgba);
    }
    return S3_OK;
}

S3Result s3_video_dec_open(const char *utf8_path,
                           size_t max_lru_bytes,
                           bool enable_hwaccel,
                           S3VideoDecoder **out_dec) {
    if (!utf8_path || !utf8_path[0] || !out_dec) return S3_ERR_INVALID_ARG;
    *out_dec = NULL;

    S3VideoDecoder *dec = (S3VideoDecoder *)calloc(1, sizeof(S3VideoDecoder));
    if (!dec) return S3_ERR_NOMEM;
    s3_mutex_init(&dec->lock);
    dec->lru_budget = max_lru_bytes > 0 ? max_lru_bytes : (512u * 1024u * 1024u);
    dec->video_stream_idx = -1;
    dec->current_pos = -1;
    dec->hw_pix_fmt = AV_PIX_FMT_NONE;
    dec->sws_src_fmt = AV_PIX_FMT_NONE;
    snprintf(dec->info.path, sizeof(dec->info.path), "%s", utf8_path);

    if (avformat_open_input(&dec->fmt_ctx, utf8_path, NULL, NULL) < 0) {
        s3_video_dec_close(dec);
        return S3_ERR_IO;
    }
    if (avformat_find_stream_info(dec->fmt_ctx, NULL) < 0) {
        s3_video_dec_close(dec);
        return S3_ERR_FFMPEG;
    }

    const AVCodec *codec = NULL;
    dec->video_stream_idx = av_find_best_stream(dec->fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (dec->video_stream_idx < 0 || !codec) {
        s3_video_dec_close(dec);
        return S3_ERR_UNSUPPORTED;
    }
    if (av_find_best_stream(dec->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0) >= 0) {
        dec->info.has_audio = true;
    }

    AVStream *st = dec->fmt_ctx->streams[dec->video_stream_idx];
    dec->codec_ctx = avcodec_alloc_context3(codec);
    if (!dec->codec_ctx) {
        s3_video_dec_close(dec);
        return S3_ERR_NOMEM;
    }
    if (avcodec_parameters_to_context(dec->codec_ctx, st->codecpar) < 0) {
        s3_video_dec_close(dec);
        return S3_ERR_FFMPEG;
    }
    dec->codec_ctx->thread_count = 0;

    if (enable_hwaccel) {
        for (int i = 0;; ++i) {
            const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
            if (!cfg) break;
            if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA) {
                if (av_hwdevice_ctx_create(&dec->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) >= 0) {
                    dec->hw_pix_fmt = cfg->pix_fmt;
                    dec->codec_ctx->hw_device_ctx = av_buffer_ref(dec->hw_device_ctx);
                    dec->codec_ctx->opaque = dec;
                    dec->codec_ctx->get_format = get_hw_format;
                }
                break;
            }
        }
    }

    if (avcodec_open2(dec->codec_ctx, codec, NULL) < 0) {
        /* Retry CPU-only if hwaccel failed */
        av_buffer_unref(&dec->hw_device_ctx);
        av_buffer_unref(&dec->codec_ctx->hw_device_ctx);
        dec->codec_ctx->get_format = NULL;
        dec->hw_pix_fmt = AV_PIX_FMT_NONE;
        if (avcodec_open2(dec->codec_ctx, codec, NULL) < 0) {
            s3_video_dec_close(dec);
            return S3_ERR_FFMPEG;
        }
    }

    const AVPacketSideData *sd = av_packet_side_data_get(
        st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (sd && sd->size >= 9 * (int)sizeof(int32_t)) {
        double rot = av_display_rotation_get((const int32_t *)sd->data);
        dec->info.rotation_deg = normalize_rotation(rot);
    }

    if (dec->info.rotation_deg == 90 || dec->info.rotation_deg == 270) {
        dec->info.width = dec->codec_ctx->height;
        dec->info.height = dec->codec_ctx->width;
    } else {
        dec->info.width = dec->codec_ctx->width;
        dec->info.height = dec->codec_ctx->height;
    }

    if (dec->codec_ctx->color_trc == AVCOL_TRC_SMPTE2084 ||
        dec->codec_ctx->color_trc == AVCOL_TRC_ARIB_STD_B67) {
        dec->info.is_hdr = true;
    }
    snprintf(dec->info.codec_name, sizeof(dec->info.codec_name), "%s", codec->name ? codec->name : "unknown");
    const char *pfn = av_get_pix_fmt_name(dec->codec_ctx->pix_fmt);
    snprintf(dec->info.pix_fmt_name, sizeof(dec->info.pix_fmt_name), "%s", pfn ? pfn : "unknown");

    dec->dec_frame = av_frame_alloc();
    dec->sw_frame = av_frame_alloc();
    dec->pkt = av_packet_alloc();
    if (!dec->dec_frame || !dec->sw_frame || !dec->pkt) {
        s3_video_dec_close(dec);
        return S3_ERR_NOMEM;
    }

    dec->rgba_frame_bytes = (size_t)dec->info.width * (size_t)dec->info.height * 4u;
    S3Result ir = build_frame_index(dec);
    if (ir != S3_OK) {
        s3_video_dec_close(dec);
        return ir;
    }

    S3_LOGI("video_dec", "Opened '%s' (%dx%d, %lld frames, %d/%d fps, vfr=%d, codec=%s, rot=%d)",
            utf8_path, dec->info.width, dec->info.height,
            (long long)dec->info.frame_count, dec->info.fps_num, dec->info.fps_den,
            dec->info.is_vfr ? 1 : 0, dec->info.codec_name, dec->info.rotation_deg);

    *out_dec = dec;
    return S3_OK;
}

void s3_video_dec_close(S3VideoDecoder *dec) {
    if (!dec) return;
    s3_mutex_lock(&dec->lock);
    S3FrameCacheNode *cur = dec->lru_head;
    while (cur) {
        S3FrameCacheNode *nxt = cur->next;
        free(cur->rgba);
        free(cur);
        cur = nxt;
    }
    free(dec->rot_scratch);
    free(dec->pts_map);
    free(dec->entries);
    sws_freeContext(dec->sws_ctx);
    av_packet_free(&dec->pkt);
    av_frame_free(&dec->sw_frame);
    av_frame_free(&dec->dec_frame);
    avcodec_free_context(&dec->codec_ctx);
    av_buffer_unref(&dec->hw_device_ctx);
    if (dec->fmt_ctx) avformat_close_input(&dec->fmt_ctx);
    s3_mutex_unlock(&dec->lock);
    s3_mutex_destroy(&dec->lock);
    free(dec);
}

const S3VideoInfo *s3_video_dec_info(const S3VideoDecoder *dec) {
    return dec ? &dec->info : NULL;
}

int64_t s3_video_dec_frame_count(const S3VideoDecoder *dec) {
    return dec ? dec->entry_count : 0;
}

const S3FrameEntry *s3_video_dec_frame_entry(const S3VideoDecoder *dec, int64_t frame_idx) {
    if (!dec || frame_idx < 0 || frame_idx >= dec->entry_count) return NULL;
    return &dec->entries[frame_idx];
}

static int64_t find_index_by_stream_pts(const S3VideoDecoder *dec, int64_t stream_pts) {
    if (stream_pts == AV_NOPTS_VALUE || dec->entry_count <= 0) return -1;
    /* Fast O(1) prediction for sequential decoding */
    int64_t next = dec->current_pos + 1;
    if (next >= 0 && next < dec->entry_count && dec->entries[next].stream_pts == stream_pts) {
        return next;
    }
    if (dec->pts_map) {
        int64_t lo = 0, hi = dec->entry_count - 1;
        while (lo <= hi) {
            int64_t mid = lo + (hi - lo) / 2;
            int64_t mp = dec->pts_map[mid].stream_pts;
            if (mp == stream_pts) return dec->pts_map[mid].frame_idx;
            if (mp < stream_pts) lo = mid + 1;
            else hi = mid - 1;
        }
        return -1;
    }
    for (int64_t i = 0; i < dec->entry_count; ++i) {
        if (dec->entries[i].stream_pts == stream_pts) return i;
    }
    return -1;
}

S3Result s3_video_dec_get_frame(S3VideoDecoder *dec,
                                int64_t frame_idx,
                                uint8_t *out_rgba) {
    if (!dec || !out_rgba || frame_idx < 0 || frame_idx >= dec->entry_count) {
        return S3_ERR_INVALID_ARG;
    }

    s3_mutex_lock(&dec->lock);
    S3FrameCacheNode *hit = lru_find(dec, frame_idx);
    if (hit) {
        memcpy(out_rgba, hit->rgba, dec->rgba_frame_bytes);
        lru_detach(dec, hit);
        lru_push_front(dec, hit);
        s3_mutex_unlock(&dec->lock);
        return S3_OK;
    }

    /* Decide whether to seek or decode forward */
    bool backward_step = (dec->current_pos >= 0 && frame_idx < dec->current_pos);
    bool need_seek = (dec->current_pos < 0 || frame_idx <= dec->current_pos ||
                      (frame_idx - dec->current_pos) > 16);
    if (need_seek) {
        int64_t seek_pts = dec->entries[frame_idx].stream_pts;
        if (seek_pts == AV_NOPTS_VALUE) seek_pts = 0;
        av_seek_frame(dec->fmt_ctx, dec->video_stream_idx, seek_pts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(dec->codec_ctx);
        dec->current_pos = -1;
    }

    int64_t lru_cap_frames = dec->rgba_frame_bytes > 0
        ? (int64_t)(dec->lru_budget / dec->rgba_frame_bytes) : 0;
    int64_t cache_window_start = (backward_step && lru_cap_frames > 1)
        ? (frame_idx - (lru_cap_frames - 1)) : frame_idx;

    int64_t target_stream_pts = dec->entries[frame_idx].stream_pts;
    bool found = false;
    bool eof_flushed = false;

    while (!found) {
        int rd = av_read_frame(dec->fmt_ctx, dec->pkt);
        if (rd >= 0) {
            if (dec->pkt->stream_index != dec->video_stream_idx) {
                av_packet_unref(dec->pkt);
                continue;
            }
            int sret = avcodec_send_packet(dec->codec_ctx, dec->pkt);
            av_packet_unref(dec->pkt);
            if (sret < 0 && sret != AVERROR(EAGAIN)) break;
        } else if (!eof_flushed) {
            avcodec_send_packet(dec->codec_ctx, NULL);
            eof_flushed = true;
        } else {
            break;
        }

        while (true) {
            int rret = avcodec_receive_frame(dec->codec_ctx, dec->dec_frame);
            if (rret == AVERROR(EAGAIN) || rret == AVERROR_EOF) break;
            if (rret < 0) {
                s3_mutex_unlock(&dec->lock);
                return S3_ERR_FFMPEG;
            }

            int64_t fpts = (dec->dec_frame->pts != AV_NOPTS_VALUE)
                ? dec->dec_frame->pts : dec->dec_frame->best_effort_timestamp;
            int64_t matched = find_index_by_stream_pts(dec, fpts);
            if (matched < 0) {
                matched = (dec->current_pos >= 0) ? (dec->current_pos + 1) : 0;
            }
            dec->current_pos = matched;

            if (matched == frame_idx || (target_stream_pts != AV_NOPTS_VALUE && fpts == target_stream_pts)) {
                S3Result cr = convert_avframe_to_rgba(dec, dec->dec_frame, out_rgba);
                av_frame_unref(dec->dec_frame);
                if (cr == S3_OK) {
                    lru_put(dec, frame_idx, out_rgba);
                    found = true;
                } else {
                    s3_mutex_unlock(&dec->lock);
                    return cr;
                }
                break;
            } else if (backward_step && matched >= cache_window_start && matched < frame_idx) {
                /* Populate LRU across the backward GOP window so subsequent backward steps hit RAM */
                if (!lru_find(dec, matched) && convert_avframe_to_rgba(dec, dec->dec_frame, out_rgba) == S3_OK) {
                    lru_put(dec, matched, out_rgba);
                }
            } else if (matched > frame_idx && (frame_idx - matched) <= 0) {
                /* Safety: if stream PTS skipped ahead, cache and return closest */
                S3Result cr = convert_avframe_to_rgba(dec, dec->dec_frame, out_rgba);
                av_frame_unref(dec->dec_frame);
                if (cr == S3_OK) {
                    lru_put(dec, frame_idx, out_rgba);
                    found = true;
                }
                break;
            }
            av_frame_unref(dec->dec_frame);
        }
    }

    s3_mutex_unlock(&dec->lock);
    return found ? S3_OK : S3_ERR_FFMPEG;
}

int64_t s3_video_dec_frame_for_pts(const S3VideoDecoder *dec,
                                   int64_t target_pts_us,
                                   bool loop) {
    if (!dec || dec->entry_count <= 0) return 0;
    if (dec->info.duration_us > 0) {
        if (loop) {
            target_pts_us %= dec->info.duration_us;
            if (target_pts_us < 0) target_pts_us += dec->info.duration_us;
        } else if (target_pts_us >= dec->info.duration_us) {
            return dec->entry_count - 1;
        }
    }
    if (target_pts_us <= 0) return 0;

    int64_t lo = 0, hi = dec->entry_count - 1, best = 0;
    while (lo <= hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (dec->entries[mid].pts_us <= target_pts_us) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

S3Result s3_image_load_rgba(const char *utf8_path,
                            int32_t *out_w,
                            int32_t *out_h,
                            uint8_t **out_rgba) {
    if (!utf8_path || !out_w || !out_h || !out_rgba) return S3_ERR_INVALID_ARG;
    *out_w = 0; *out_h = 0; *out_rgba = NULL;
    S3VideoDecoder *dec = NULL;
    S3Result r = s3_video_dec_open(utf8_path, 16u * 1024u * 1024u, false, &dec);
    if (r != S3_OK) return r;
    const S3VideoInfo *inf = s3_video_dec_info(dec);
    uint8_t *buf = (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height * 4u);
    if (!buf) {
        s3_video_dec_close(dec);
        return S3_ERR_NOMEM;
    }
    r = s3_video_dec_get_frame(dec, 0, buf);
    if (r == S3_OK) {
        *out_w = inf->width;
        *out_h = inf->height;
        *out_rgba = buf;
    } else {
        free(buf);
    }
    s3_video_dec_close(dec);
    return r;
}
