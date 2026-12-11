#include "s3_audio.h"
#include "s3_log.h"

#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct S3AudioReader {
    AVFormatContext *fmt;
    AVCodecContext *dec;
    struct SwrContext *swr;
    AVAudioFifo *fifo;
    AVFrame *frame;
    AVPacket *pkt;
    int stream_idx;
    bool eof;
    float gain_linear;
    int64_t trim_start_us;
} S3AudioReader;

struct S3AudioPipeline {
    S3AudioConfig cfg;
    S3AudioReader src;
    S3AudioReader bg;
    bool has_src;
    bool has_bg;
    bool bg_loop;

    AVFormatContext *out_fmt;
    AVStream *out_stream;
    AVCodecContext *enc;
    AVFrame *enc_frame;
    AVPacket *enc_pkt;

    int target_sample_rate;
    int64_t next_pts_samples;
    int64_t max_duration_us;
};

static float db_to_linear(float db) {
    return powf(10.0f, db / 20.0f);
}

enum AVCodecID s3_audio_pick_codec_for_export(S3ExportCodec video_codec, const char *output_path) {
    switch (video_codec) {
    case S3_CODEC_PNG_SEQ:
    case S3_CODEC_EXR_SEQ:
    case S3_CODEC_WEBP_ANIM:
    case S3_CODEC_GIF:
        return AV_CODEC_ID_NONE;
    case S3_CODEC_PRORES_4444:
    case S3_CODEC_PRORES_422_HQ:
        return AV_CODEC_ID_PCM_S24LE;
    case S3_CODEC_VP9_ALPHA:
        return AV_CODEC_ID_OPUS;
    case S3_CODEC_FFV1_ALPHA:
        return AV_CODEC_ID_FLAC;
    default:
        if (output_path) {
            const char *ext = strrchr(output_path, '.');
            if (ext && _stricmp(ext, ".webm") == 0) return AV_CODEC_ID_OPUS;
        }
        return AV_CODEC_ID_AAC;
    }
}

static bool open_audio_reader(const char *path, int target_sr, enum AVSampleFormat target_fmt,
                              float gain_db, int64_t seek_us, S3AudioReader *r) {
    memset(r, 0, sizeof(*r));
    r->stream_idx = -1;
    r->gain_linear = db_to_linear(gain_db);
    r->trim_start_us = seek_us;
    if (!path || !path[0]) return false;

    if (avformat_open_input(&r->fmt, path, NULL, NULL) < 0) return false;
    if (avformat_find_stream_info(r->fmt, NULL) < 0) {
        avformat_close_input(&r->fmt);
        return false;
    }
    const AVCodec *codec = NULL;
    r->stream_idx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (r->stream_idx < 0 || !codec) {
        avformat_close_input(&r->fmt);
        return false;
    }

    r->dec = avcodec_alloc_context3(codec);
    if (!r->dec || avcodec_parameters_to_context(r->dec, r->fmt->streams[r->stream_idx]->codecpar) < 0 ||
        avcodec_open2(r->dec, codec, NULL) < 0) {
        avcodec_free_context(&r->dec);
        avformat_close_input(&r->fmt);
        return false;
    }

    AVChannelLayout out_layout;
    av_channel_layout_default(&out_layout, 2);
    AVChannelLayout in_layout;
    if (r->dec->ch_layout.nb_channels > 0) {
        av_channel_layout_copy(&in_layout, &r->dec->ch_layout);
    } else {
        av_channel_layout_default(&in_layout, 2);
    }

    if (swr_alloc_set_opts2(&r->swr,
                            &out_layout, target_fmt, target_sr,
                            &in_layout, r->dec->sample_fmt, r->dec->sample_rate,
                            0, NULL) < 0 || swr_init(r->swr) < 0) {
        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);
        swr_free(&r->swr);
        avcodec_free_context(&r->dec);
        avformat_close_input(&r->fmt);
        return false;
    }
    av_channel_layout_uninit(&in_layout);
    av_channel_layout_uninit(&out_layout);

    r->fifo = av_audio_fifo_alloc(target_fmt, 2, target_sr);
    r->frame = av_frame_alloc();
    r->pkt = av_packet_alloc();
    if (!r->fifo || !r->frame || !r->pkt) return false;

    if (seek_us > 0) {
        av_seek_frame(r->fmt, -1, seek_us, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(r->dec);
    }
    return true;
}

static void close_audio_reader(S3AudioReader *r) {
    if (!r) return;
    av_packet_free(&r->pkt);
    av_frame_free(&r->frame);
    if (r->fifo) av_audio_fifo_free(r->fifo);
    swr_free(&r->swr);
    avcodec_free_context(&r->dec);
    if (r->fmt) avformat_close_input(&r->fmt);
    memset(r, 0, sizeof(*r));
}

static void reader_fill_fifo(S3AudioReader *r, int min_samples, bool loop_on_eof) {
    if (!r->fmt || !r->dec) return;
    while (av_audio_fifo_size(r->fifo) < min_samples && !r->eof) {
        int rd = av_read_frame(r->fmt, r->pkt);
        if (rd >= 0) {
            if (r->pkt->stream_index != r->stream_idx) {
                av_packet_unref(r->pkt);
                continue;
            }
            avcodec_send_packet(r->dec, r->pkt);
            av_packet_unref(r->pkt);
        } else {
            if (loop_on_eof) {
                av_seek_frame(r->fmt, r->stream_idx, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(r->dec);
                continue;
            }
            avcodec_send_packet(r->dec, NULL);
            r->eof = true;
        }

        while (avcodec_receive_frame(r->dec, r->frame) >= 0) {
            int max_out = swr_get_out_samples(r->swr, r->frame->nb_samples);
            uint8_t *tmp_planes[8] = { NULL };
            if (max_out > 0 && av_samples_alloc(tmp_planes, NULL, 2, max_out, AV_SAMPLE_FMT_FLTP, 0) >= 0) {
                int converted = swr_convert(r->swr, tmp_planes, max_out,
                                            (const uint8_t *const *)r->frame->data, r->frame->nb_samples);
                if (converted > 0) {
                    av_audio_fifo_write(r->fifo, (void **)tmp_planes, converted);
                }
                av_freep(&tmp_planes[0]);
            }
            av_frame_unref(r->frame);
        }
    }
}

S3Result s3_audio_pipeline_open(const char *src_path,
                                const char *bg_media_path,
                                const S3AudioConfig *cfg,
                                enum AVCodecID target_codec_id,
                                int64_t trim_start_us,
                                int64_t trim_end_us,
                                AVFormatContext *out_fmt,
                                S3AudioPipeline **out_pipe) {
    if (!cfg || !out_fmt || !out_pipe) return S3_ERR_INVALID_ARG;
    *out_pipe = NULL;

    S3AudioPipeline *p = (S3AudioPipeline *)calloc(1, sizeof(S3AudioPipeline));
    if (!p) return S3_ERR_NOMEM;
    p->cfg = *cfg;
    p->out_fmt = out_fmt;
    p->max_duration_us = (trim_end_us > trim_start_us) ? (trim_end_us - trim_start_us) : -1;
    p->bg_loop = true;

    if (cfg->mode == S3_AUDIO_MUTE || target_codec_id == AV_CODEC_ID_NONE) {
        *out_pipe = p;
        return S3_OK;
    }

    p->target_sample_rate = (target_codec_id == AV_CODEC_ID_OPUS) ? 48000 : 48000;
    bool want_src = (cfg->mode == S3_AUDIO_KEEP_SOURCE || cfg->mode == S3_AUDIO_MIX_BOTH);
    bool want_bg = (cfg->mode == S3_AUDIO_USE_BG || cfg->mode == S3_AUDIO_MIX_BOTH);

    if (want_src) {
        p->has_src = open_audio_reader(src_path, p->target_sample_rate, AV_SAMPLE_FMT_FLTP,
                                       cfg->source_gain_db, trim_start_us, &p->src);
    }
    if (want_bg && bg_media_path && bg_media_path[0]) {
        p->has_bg = open_audio_reader(bg_media_path, p->target_sample_rate, AV_SAMPLE_FMT_FLTP,
                                      cfg->bg_gain_db, 0, &p->bg);
    }

    if (!p->has_src && !p->has_bg) {
        *out_pipe = p;
        return S3_OK;
    }

    const AVCodec *enc_codec = NULL;
    if (target_codec_id == AV_CODEC_ID_OPUS) {
        enc_codec = avcodec_find_encoder_by_name("libopus");
    }
    if (!enc_codec) {
        enc_codec = avcodec_find_encoder(target_codec_id);
    }
    if (!enc_codec) {
        /* Fallback to AAC if OPUS/FLAC missing */
        enc_codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    }
    if (!enc_codec) {
        s3_audio_pipeline_close(p);
        return S3_ERR_FFMPEG;
    }

    p->out_stream = avformat_new_stream(out_fmt, NULL);
    p->enc = avcodec_alloc_context3(enc_codec);
    if (!p->out_stream || !p->enc) {
        s3_audio_pipeline_close(p);
        return S3_ERR_NOMEM;
    }

    p->enc->sample_rate = p->target_sample_rate;
    av_channel_layout_default(&p->enc->ch_layout, 2);
    p->enc->bit_rate = (enc_codec->id == AV_CODEC_ID_PCM_S24LE) ? 0 : 192000;
    p->enc->time_base = (AVRational){ 1, p->target_sample_rate };
    p->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;

    /* Pick encoder-supported sample format */
    const enum AVSampleFormat *fmts = NULL;
    if (avcodec_get_supported_config(p->enc, enc_codec, AV_CODEC_CONFIG_SAMPLE_FORMAT,
                                     0, (const void **)&fmts, NULL) >= 0 && fmts) {
        p->enc->sample_fmt = fmts[0];
        for (int i = 0; fmts[i] != AV_SAMPLE_FMT_NONE; ++i) {
            if (fmts[i] == AV_SAMPLE_FMT_FLTP) {
                p->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
                break;
            }
        }
    }
    if (out_fmt->oformat->flags & AVFMT_GLOBALHEADER) {
        p->enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }

    if (avcodec_open2(p->enc, enc_codec, NULL) < 0) {
        s3_audio_pipeline_close(p);
        return S3_ERR_FFMPEG;
    }
    avcodec_parameters_from_context(p->out_stream->codecpar, p->enc);
    p->out_stream->time_base = p->enc->time_base;

    p->enc_frame = av_frame_alloc();
    p->enc_pkt = av_packet_alloc();
    if (!p->enc_frame || !p->enc_pkt) {
        s3_audio_pipeline_close(p);
        return S3_ERR_NOMEM;
    }

    p->enc_frame->nb_samples = p->enc->frame_size > 0 ? p->enc->frame_size : 1024;
    p->enc_frame->format = p->enc->sample_fmt;
    av_channel_layout_copy(&p->enc_frame->ch_layout, &p->enc->ch_layout);
    p->enc_frame->sample_rate = p->enc->sample_rate;
    if (av_frame_get_buffer(p->enc_frame, 0) < 0) {
        s3_audio_pipeline_close(p);
        return S3_ERR_NOMEM;
    }

    *out_pipe = p;
    return S3_OK;
}

static void mix_and_pack_frame(S3AudioPipeline *p, int nb_samples,
                               const float *s0, const float *s1,
                               const float *b0, const float *b1) {
    av_frame_make_writable(p->enc_frame);
    p->enc_frame->nb_samples = nb_samples;
    p->enc_frame->pts = p->next_pts_samples;
    p->next_pts_samples += nb_samples;

    if (p->enc->sample_fmt == AV_SAMPLE_FMT_FLTP) {
        float *o0 = (float *)p->enc_frame->data[0];
        float *o1 = (float *)p->enc_frame->data[1];
        for (int i = 0; i < nb_samples; ++i) {
            float l = (s0 ? s0[i] * p->src.gain_linear : 0.0f) +
                      (b0 ? b0[i] * p->bg.gain_linear : 0.0f);
            float r = (s1 ? s1[i] * p->src.gain_linear : 0.0f) +
                      (b1 ? b1[i] * p->bg.gain_linear : 0.0f);
            if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
            if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
            o0[i] = l;
            o1[i] = r;
        }
    } else if (p->enc->sample_fmt == AV_SAMPLE_FMT_S16) {
        int16_t *o = (int16_t *)p->enc_frame->data[0];
        for (int i = 0; i < nb_samples; ++i) {
            float l = (s0 ? s0[i] * p->src.gain_linear : 0.0f) +
                      (b0 ? b0[i] * p->bg.gain_linear : 0.0f);
            float r = (s1 ? s1[i] * p->src.gain_linear : 0.0f) +
                      (b1 ? b1[i] * p->bg.gain_linear : 0.0f);
            if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
            if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
            o[i * 2 + 0] = (int16_t)(l * 32767.0f);
            o[i * 2 + 1] = (int16_t)(r * 32767.0f);
        }
    } else if (p->enc->sample_fmt == AV_SAMPLE_FMT_S32) {
        int32_t *o = (int32_t *)p->enc_frame->data[0];
        for (int i = 0; i < nb_samples; ++i) {
            float l = (s0 ? s0[i] * p->src.gain_linear : 0.0f) +
                      (b0 ? b0[i] * p->bg.gain_linear : 0.0f);
            float r = (s1 ? s1[i] * p->src.gain_linear : 0.0f) +
                      (b1 ? b1[i] * p->bg.gain_linear : 0.0f);
            if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
            if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
            o[i * 2 + 0] = (int32_t)(l * 2147483647.0);
            o[i * 2 + 1] = (int32_t)(r * 2147483647.0);
        }
    }
}

static S3Result drain_audio_encoder(S3AudioPipeline *p) {
    while (true) {
        int r = avcodec_receive_packet(p->enc, p->enc_pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
        if (r < 0) return S3_ERR_FFMPEG;
        av_packet_rescale_ts(p->enc_pkt, p->enc->time_base, p->out_stream->time_base);
        p->enc_pkt->stream_index = p->out_stream->index;
        int wr = av_interleaved_write_frame(p->out_fmt, p->enc_pkt);
        av_packet_unref(p->enc_pkt);
        if (wr < 0) return S3_ERR_FFMPEG;
    }
    return S3_OK;
}

S3Result s3_audio_pipeline_pump(S3AudioPipeline *p, int64_t up_to_pts_us, bool flush) {
    if (!p || !p->enc) return S3_OK;
    int frame_sz = p->enc->frame_size > 0 ? p->enc->frame_size : 1024;
    int64_t target_samples = av_rescale(up_to_pts_us, p->target_sample_rate, 1000000);
    if (p->max_duration_us > 0) {
        int64_t cap = av_rescale(p->max_duration_us, p->target_sample_rate, 1000000);
        if (target_samples > cap) target_samples = cap;
    }

    float *sb0 = (float *)calloc((size_t)frame_sz, sizeof(float));
    float *sb1 = (float *)calloc((size_t)frame_sz, sizeof(float));
    float *bb0 = (float *)calloc((size_t)frame_sz, sizeof(float));
    float *bb1 = (float *)calloc((size_t)frame_sz, sizeof(float));
    if (!sb0 || !sb1 || !bb0 || !bb1) {
        free(sb0); free(sb1); free(bb0); free(bb1);
        return S3_ERR_NOMEM;
    }

    while (p->next_pts_samples < target_samples || flush) {
        if (p->has_src) reader_fill_fifo(&p->src, frame_sz, false);
        if (p->has_bg) reader_fill_fifo(&p->bg, frame_sz, p->bg_loop);

        int avail_src = p->has_src ? av_audio_fifo_size(p->src.fifo) : 0;
        int avail_bg = p->has_bg ? av_audio_fifo_size(p->bg.fifo) : 0;
        int avail = avail_src > avail_bg ? avail_src : avail_bg;

        if (avail == 0) break;
        int take = avail < frame_sz ? avail : frame_sz;
        if (!flush && take < frame_sz) break;
        if (p->max_duration_us > 0) {
            int64_t cap = av_rescale(p->max_duration_us, p->target_sample_rate, 1000000);
            if (p->next_pts_samples >= cap) break;
        }

        memset(sb0, 0, (size_t)take * sizeof(float));
        memset(sb1, 0, (size_t)take * sizeof(float));
        memset(bb0, 0, (size_t)take * sizeof(float));
        memset(bb1, 0, (size_t)take * sizeof(float));

        if (p->has_src && avail_src > 0) {
            void *ptrs[2] = { sb0, sb1 };
            int n = avail_src < take ? avail_src : take;
            av_audio_fifo_read(p->src.fifo, ptrs, n);
        }
        if (p->has_bg && avail_bg > 0) {
            void *ptrs[2] = { bb0, bb1 };
            int n = avail_bg < take ? avail_bg : take;
            av_audio_fifo_read(p->bg.fifo, ptrs, n);
        }

        mix_and_pack_frame(p, take,
                           p->has_src ? sb0 : NULL, p->has_src ? sb1 : NULL,
                           p->has_bg ? bb0 : NULL, p->has_bg ? bb1 : NULL);
        if (avcodec_send_frame(p->enc, p->enc_frame) >= 0) {
            S3Result dr = drain_audio_encoder(p);
            if (dr != S3_OK) {
                free(sb0); free(sb1); free(bb0); free(bb1);
                return dr;
            }
        }
        if (flush && take < frame_sz) break;
    }

    free(sb0); free(sb1); free(bb0); free(bb1);

    if (flush) {
        avcodec_send_frame(p->enc, NULL);
        return drain_audio_encoder(p);
    }
    return S3_OK;
}

void s3_audio_pipeline_close(S3AudioPipeline *p) {
    if (!p) return;
    close_audio_reader(&p->src);
    close_audio_reader(&p->bg);
    av_packet_free(&p->enc_pkt);
    av_frame_free(&p->enc_frame);
    avcodec_free_context(&p->enc);
    free(p);
}
