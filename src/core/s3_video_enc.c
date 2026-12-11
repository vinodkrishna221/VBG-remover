#include "s3_video_enc.h"
#include "s3_audio.h"
#include "s3_gpu_comp.h"
#include "s3_log.h"
#include "s3_matting.h"

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *s3_export_codec_name(S3ExportCodec c) {
    switch (c) {
    case S3_CODEC_H264_NVENC:   return "MP4 H.264 (NVENC / x264)";
    case S3_CODEC_HEVC_NVENC:   return "MP4 HEVC / H.265 (NVENC / x265)";
    case S3_CODEC_AV1_NVENC:    return "MP4 AV1 (NVENC / SVT-AV1)";
    case S3_CODEC_PRORES_4444:  return "MOV Apple ProRes 4444 (Alpha)";
    case S3_CODEC_PRORES_422_HQ:return "MOV Apple ProRes 422 HQ";
    case S3_CODEC_VP9_ALPHA:    return "WebM VP9 (Alpha)";
    case S3_CODEC_FFV1_ALPHA:   return "MKV FFV1 Lossless (Alpha)";
    case S3_CODEC_PNG_SEQ:      return "PNG Image Sequence (RGBA)";
    case S3_CODEC_EXR_SEQ:      return "OpenEXR Sequence (RGBA)";
    case S3_CODEC_WEBP_ANIM:    return "Animated WebP (Alpha)";
    case S3_CODEC_GIF:          return "Animated GIF (Alpha)";
    case S3_CODEC_STACKED_MATTE:return "Stacked RGB + Luma Matte (MP4)";
    default:                    return "Unknown";
    }
}

bool s3_export_codec_supports_alpha(S3ExportCodec c) {
    return c == S3_CODEC_PRORES_4444 ||
           c == S3_CODEC_VP9_ALPHA ||
           c == S3_CODEC_FFV1_ALPHA ||
           c == S3_CODEC_PNG_SEQ ||
           c == S3_CODEC_EXR_SEQ ||
           c == S3_CODEC_WEBP_ANIM ||
           c == S3_CODEC_GIF ||
           c == S3_CODEC_STACKED_MATTE;
}

bool s3_export_codec_requires_even_dims(S3ExportCodec c) {
    return c == S3_CODEC_H264_NVENC ||
           c == S3_CODEC_HEVC_NVENC ||
           c == S3_CODEC_AV1_NVENC ||
           c == S3_CODEC_VP9_ALPHA ||
           c == S3_CODEC_PRORES_422_HQ ||
           c == S3_CODEC_STACKED_MATTE;
}

static uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

/* Fast O(N) separable box filter on float buffer */
static void box_filter_f32(const float *src, float *tmp, float *dst,
                           int32_t w, int32_t h, int32_t r) {
    if (r <= 0) {
        memcpy(dst, src, (size_t)w * (size_t)h * sizeof(float));
        return;
    }
    float inv = 1.0f / (float)(2 * r + 1);
    for (int32_t y = 0; y < h; ++y) {
        const float *row = src + (size_t)y * (size_t)w;
        float *trow = tmp + (size_t)y * (size_t)w;
        float sum = 0.0f;
        for (int32_t k = -r; k <= r; ++k) {
            int32_t cx = k < 0 ? 0 : (k >= w ? w - 1 : k);
            sum += row[cx];
        }
        for (int32_t x = 0; x < w; ++x) {
            trow[x] = sum * inv;
            int32_t sub_x = x - r;
            int32_t add_x = x + r + 1;
            if (sub_x < 0) sub_x = 0;
            if (add_x >= w) add_x = w - 1;
            sum += row[add_x] - row[sub_x];
        }
    }
    for (int32_t x = 0; x < w; ++x) {
        float sum = 0.0f;
        for (int32_t k = -r; k <= r; ++k) {
            int32_t cy = k < 0 ? 0 : (k >= h ? h - 1 : k);
            sum += tmp[(size_t)cy * (size_t)w + (size_t)x];
        }
        for (int32_t y = 0; y < h; ++y) {
            dst[(size_t)y * (size_t)w + (size_t)x] = sum * inv;
            int32_t sub_y = y - r;
            int32_t add_y = y + r + 1;
            if (sub_y < 0) sub_y = 0;
            if (add_y >= h) add_y = h - 1;
            sum += tmp[(size_t)add_y * (size_t)w + (size_t)x] -
                   tmp[(size_t)sub_y * (size_t)w + (size_t)x];
        }
    }
}

/* Fast O(N) grayscale-luma guided filter refining upscaled mask onto RGB edges (single slab alloc) */
static void apply_guided_filter(const uint8_t *rgb, float *alpha,
                                int32_t w, int32_t h, int32_t radius, float eps) {
    size_t n = (size_t)w * (size_t)h;
    float *slab = (float *)malloc(n * 12u * sizeof(float));
    if (!slab) return;
    float *I       = slab + n * 0u;
    float *II      = slab + n * 1u;
    float *IP      = slab + n * 2u;
    float *mean_I  = slab + n * 3u;
    float *mean_P  = slab + n * 4u;
    float *mean_II = slab + n * 5u;
    float *mean_IP = slab + n * 6u;
    float *tmp     = slab + n * 7u;
    float *a       = slab + n * 8u;
    float *b       = slab + n * 9u;
    float *mean_a  = slab + n * 10u;
    float *mean_b  = slab + n * 11u;

    for (size_t i = 0; i < n; ++i) {
        float r = rgb[i * 4 + 0] * (1.0f / 255.0f);
        float g = rgb[i * 4 + 1] * (1.0f / 255.0f);
        float bl = rgb[i * 4 + 2] * (1.0f / 255.0f);
        float luma = 0.2126f * r + 0.7152f * g + 0.0722f * bl;
        I[i] = luma;
        II[i] = luma * luma;
        IP[i] = luma * alpha[i];
    }

    box_filter_f32(I, tmp, mean_I, w, h, radius);
    box_filter_f32(alpha, tmp, mean_P, w, h, radius);
    box_filter_f32(II, tmp, mean_II, w, h, radius);
    box_filter_f32(IP, tmp, mean_IP, w, h, radius);

    for (size_t i = 0; i < n; ++i) {
        float var_I = mean_II[i] - mean_I[i] * mean_I[i];
        float cov_IP = mean_IP[i] - mean_I[i] * mean_P[i];
        a[i] = cov_IP / (var_I + eps);
        b[i] = mean_P[i] - a[i] * mean_I[i];
    }

    box_filter_f32(a, tmp, mean_a, w, h, radius);
    box_filter_f32(b, tmp, mean_b, w, h, radius);

    for (size_t i = 0; i < n; ++i) {
        alpha[i] = clamp01(mean_a[i] * I[i] + mean_b[i]);
    }

    free(slab);
}

static void box_blur_rgba(const uint8_t *src, uint8_t *dst, int32_t w, int32_t h, int32_t r) {
    size_t n = (size_t)w * (size_t)h;
    float *ch = (float *)malloc(n * sizeof(float));
    float *tmp = (float *)malloc(n * sizeof(float));
    float *out = (float *)malloc(n * sizeof(float));
    if (!ch || !tmp || !out) {
        memcpy(dst, src, n * 4u);
        free(ch); free(tmp); free(out);
        return;
    }
    for (int c = 0; c < 3; ++c) {
        for (size_t i = 0; i < n; ++i) ch[i] = (float)src[i * 4 + c];
        box_filter_f32(ch, tmp, out, w, h, r);
        for (size_t i = 0; i < n; ++i) dst[i * 4 + c] = clamp_u8(out[i]);
    }
    for (size_t i = 0; i < n; ++i) dst[i * 4 + 3] = 255;
    free(ch); free(tmp); free(out);
}

static void sample_bg_media(const uint8_t *bg_rgba, int32_t bw, int32_t bh,
                            int32_t sw, int32_t sh, S3MediaFitMode fit,
                            int32_t x, int32_t y, uint8_t out_px[4]) {
    float u = ((float)x + 0.5f) / (float)sw;
    float v = ((float)y + 0.5f) / (float)sh;
    if (fit != S3_FIT_STRETCH) {
        float src_ar = (float)sw / (float)sh;
        float bg_ar = (float)bw / (float)bh;
        if (fit == S3_FIT_COVER) {
            if (bg_ar > src_ar) {
                float scale = src_ar / bg_ar;
                u = (u - 0.5f) * scale + 0.5f;
            } else {
                float scale = bg_ar / src_ar;
                v = (v - 0.5f) * scale + 0.5f;
            }
        } else { /* CONTAIN */
            if (bg_ar > src_ar) {
                float scale = bg_ar / src_ar;
                v = (v - 0.5f) * scale + 0.5f;
            } else {
                float scale = src_ar / bg_ar;
                u = (u - 0.5f) * scale + 0.5f;
            }
            if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
                out_px[0] = 0; out_px[1] = 0; out_px[2] = 0; out_px[3] = 255;
                return;
            }
        }
    }
    int32_t bx = (int32_t)(clamp01(u) * (float)(bw - 1) + 0.5f);
    int32_t by = (int32_t)(clamp01(v) * (float)(bh - 1) + 0.5f);
    const uint8_t *p = bg_rgba + ((size_t)by * (size_t)bw + (size_t)bx) * 4u;
    out_px[0] = p[0]; out_px[1] = p[1]; out_px[2] = p[2]; out_px[3] = p[3];
}

S3Result s3_composite_frame_cpu(const uint8_t *src_rgba,
                                int32_t src_w,
                                int32_t src_h,
                                const uint8_t *mask_u8,
                                int32_t mask_w,
                                int32_t mask_h,
                                const uint8_t *prev_alpha_u8,
                                const S3BgConfig *bg,
                                const S3EdgeConfig *edge,
                                const uint8_t *bg_media_rgba,
                                int32_t bg_media_w,
                                int32_t bg_media_h,
                                S3MattingContext *opt_matting,
                                uint8_t *out_rgba,
                                uint8_t *out_refined_alpha_u8) {
    if (!src_rgba || !bg || !edge || !out_rgba || src_w <= 0 || src_h <= 0) {
        return S3_ERR_INVALID_ARG;
    }

    size_t n = (size_t)src_w * (size_t)src_h;
    float *alpha = (float *)malloc(n * sizeof(float));
    if (!alpha) return S3_ERR_NOMEM;

    /* 1. Bilinearly upscale canonical SAM 3 mask to src_w x src_h */
    if (!mask_u8 || mask_w <= 0 || mask_h <= 0) {
        for (size_t i = 0; i < n; ++i) alpha[i] = 1.0f;
    } else {
        for (int32_t y = 0; y < src_h; ++y) {
            float gy = ((float)y + 0.5f) * (float)mask_h / (float)src_h - 0.5f;
            int32_t y0 = (int32_t)floorf(gy);
            int32_t y1 = y0 + 1;
            float fy = gy - (float)y0;
            if (y0 < 0) { y0 = 0; fy = 0.0f; }
            if (y1 >= mask_h) y1 = mask_h - 1;
            if (y0 >= mask_h) y0 = mask_h - 1;

            for (int32_t x = 0; x < src_w; ++x) {
                float gx = ((float)x + 0.5f) * (float)mask_w / (float)src_w - 0.5f;
                int32_t x0 = (int32_t)floorf(gx);
                int32_t x1 = x0 + 1;
                float fx = gx - (float)x0;
                if (x0 < 0) { x0 = 0; fx = 0.0f; }
                if (x1 >= mask_w) x1 = mask_w - 1;
                if (x0 >= mask_w) x0 = mask_w - 1;

                float m00 = mask_u8[(size_t)y0 * (size_t)mask_w + (size_t)x0];
                float m10 = mask_u8[(size_t)y0 * (size_t)mask_w + (size_t)x1];
                float m01 = mask_u8[(size_t)y1 * (size_t)mask_w + (size_t)x0];
                float m11 = mask_u8[(size_t)y1 * (size_t)mask_w + (size_t)x1];
                float v0 = m00 + (m10 - m00) * fx;
                float v1 = m01 + (m11 - m01) * fx;
                alpha[(size_t)y * (size_t)src_w + (size_t)x] = (v0 + (v1 - v0) * fy) * (1.0f / 255.0f);
            }
        }
    }

    /* 2. Erode / Dilate bias + Guided filter + Feather */
    if (fabsf(edge->erode_dilate_px) > 0.01f) {
        float *tmp = (float *)malloc(n * sizeof(float));
        float *blur = (float *)malloc(n * sizeof(float));
        if (tmp && blur) {
            int32_t rad = (int32_t)ceilf(fabsf(edge->erode_dilate_px));
            box_filter_f32(alpha, tmp, blur, src_w, src_h, rad);
            float bias = edge->erode_dilate_px > 0.0f ? -0.35f : 0.35f;
            for (size_t i = 0; i < n; ++i) {
                alpha[i] = clamp01((blur[i] - (0.5f + bias)) * 2.0f + 0.5f);
            }
        }
        free(tmp); free(blur);
    }

    if (edge->guided_radius > 0) {
        apply_guided_filter(src_rgba, alpha, src_w, src_h, edge->guided_radius, edge->guided_eps);
    }

    if (edge->feather_px >= 0.5f) {
        float *tmp = (float *)malloc(n * sizeof(float));
        float *blur = (float *)malloc(n * sizeof(float));
        if (tmp && blur) {
            box_filter_f32(alpha, tmp, blur, src_w, src_h, (int32_t)(edge->feather_px + 0.5f));
            memcpy(alpha, blur, n * sizeof(float));
        }
        free(tmp); free(blur);
    }

    /* 3. Optional Tier-2 ONNX AI Hair Matting */
    if (edge->ai_hair_matting && opt_matting && mask_u8) {
        uint8_t *a_u8 = (uint8_t *)malloc(n);
        uint8_t *refined_u8 = (uint8_t *)malloc(n);
        if (a_u8 && refined_u8) {
            for (size_t i = 0; i < n; ++i) a_u8[i] = clamp_u8(alpha[i] * 255.0f);
            if (s3_matting_refine(opt_matting, src_rgba, src_w, src_h, a_u8,
                                  edge->trimap_band_px, refined_u8) == S3_OK) {
                for (size_t i = 0; i < n; ++i) alpha[i] = (float)refined_u8[i] * (1.0f / 255.0f);
            }
        }
        free(a_u8);
        free(refined_u8);
    }

    /* 4. Temporal EMA smooth */
    if (prev_alpha_u8 && edge->temporal_smooth > 0.01f) {
        float w_prev = clamp01(edge->temporal_smooth);
        float w_cur = 1.0f - w_prev;
        for (size_t i = 0; i < n; ++i) {
            float pa = (float)prev_alpha_u8[i] * (1.0f / 255.0f);
            if (fabsf(alpha[i] - pa) < 0.35f) {
                alpha[i] = alpha[i] * w_cur + pa * w_prev;
            }
        }
    }

    if (bg->invert_mask || bg->mode == S3_BG_INVERT_OBJECT) {
        for (size_t i = 0; i < n; ++i) alpha[i] = 1.0f - alpha[i];
    }

    if (out_refined_alpha_u8) {
        for (size_t i = 0; i < n; ++i) out_refined_alpha_u8[i] = clamp_u8(alpha[i] * 255.0f);
    }

    /* 5. Background composite */
    uint8_t *blurred_bg = NULL;
    if (bg->mode == S3_BG_BLUR_BOKEH) {
        blurred_bg = (uint8_t *)malloc(n * 4u);
        if (blurred_bg) {
            int32_t br = (int32_t)(bg->blur_radius * 0.5f + 0.5f);
            if (br > 0) box_blur_rgba(src_rgba, blurred_bg, src_w, src_h, br);
            else memcpy(blurred_bg, src_rgba, n * 4u);
        }
    }

    for (int32_t y = 0; y < src_h; ++y) {
        for (int32_t x = 0; x < src_w; ++x) {
            size_t i = (size_t)y * (size_t)src_w + (size_t)x;
            float a = alpha[i];
            float r = src_rgba[i * 4 + 0];
            float g = src_rgba[i * 4 + 1];
            float b = src_rgba[i * 4 + 2];

            /* Edge despill on semi-transparent fringe */
            if (edge->despill_strength > 0.01f && a > 0.02f && a < 0.98f) {
                float avg_rb = 0.5f * (r + b);
                if (g > avg_rb) {
                    g -= (g - avg_rb) * edge->despill_strength * (1.0f - a);
                }
            }

            if (bg->mode == S3_BG_TRANSPARENT) {
                out_rgba[i * 4 + 0] = clamp_u8(r);
                out_rgba[i * 4 + 1] = clamp_u8(g);
                out_rgba[i * 4 + 2] = clamp_u8(b);
                out_rgba[i * 4 + 3] = clamp_u8(a * 255.0f);
            } else {
                float br = 0.0f, bg_c = 0.0f, bb = 0.0f;
                if (bg->mode == S3_BG_SOLID_COLOR) {
                    br = bg->solid_rgba[0] * 255.0f;
                    bg_c = bg->solid_rgba[1] * 255.0f;
                    bb = bg->solid_rgba[2] * 255.0f;
                } else if (bg->mode == S3_BG_BLUR_BOKEH && blurred_bg) {
                    br = blurred_bg[i * 4 + 0];
                    bg_c = blurred_bg[i * 4 + 1];
                    bb = blurred_bg[i * 4 + 2];
                    if (bg->bg_desaturate > 0.01f) {
                        float luma = 0.2126f * br + 0.7152f * bg_c + 0.0722f * bb;
                        br += (luma - br) * bg->bg_desaturate;
                        bg_c += (luma - bg_c) * bg->bg_desaturate;
                        bb += (luma - bb) * bg->bg_desaturate;
                    }
                    if (bg->bg_dim > 0.01f) {
                        float k = 1.0f - bg->bg_dim;
                        br *= k; bg_c *= k; bb *= k;
                    }
                } else if (bg->mode == S3_BG_CUSTOM_MEDIA && bg_media_rgba && bg_media_w > 0 && bg_media_h > 0) {
                    uint8_t px[4];
                    sample_bg_media(bg_media_rgba, bg_media_w, bg_media_h, src_w, src_h,
                                    bg->media_fit, x, y, px);
                    br = px[0]; bg_c = px[1]; bb = px[2];
                } else {
                    /* S3_BG_INVERT_OBJECT keeps original scene where inverted alpha == 1 */
                    br = 0.0f; bg_c = 0.0f; bb = 0.0f;
                }

                out_rgba[i * 4 + 0] = clamp_u8(r * a + br * (1.0f - a));
                out_rgba[i * 4 + 1] = clamp_u8(g * a + bg_c * (1.0f - a));
                out_rgba[i * 4 + 2] = clamp_u8(b * a + bb * (1.0f - a));
                out_rgba[i * 4 + 3] = (bg->mode == S3_BG_INVERT_OBJECT) ? clamp_u8(a * 255.0f) : 255;
            }
        }
    }

    free(blurred_bg);
    free(alpha);
    return S3_OK;
}

static void scale_aspect_rgba(const uint8_t *src, int32_t sw, int32_t sh,
                              uint8_t *dst, int32_t dw, int32_t dh,
                              S3AspectMode mode, bool fill_transparent) {
    memset(dst, fill_transparent ? 0 : 0, (size_t)dw * (size_t)dh * 4u);
    if (!fill_transparent) {
        for (size_t i = 0; i < (size_t)dw * (size_t)dh; ++i) dst[i * 4 + 3] = 255;
    }

    if (sw == dw && sh == dh) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * 4u);
        return;
    }

    int32_t crop_x = 0, crop_y = 0, crop_w = sw, crop_h = sh;
    int32_t dst_x = 0, dst_y = 0, dst_w = dw, dst_h = dh;

    if (mode == S3_ASPECT_FIT) {
        double sar = (double)sw / (double)sh;
        double dar = (double)dw / (double)dh;
        if (sar > dar) {
            dst_w = dw;
            dst_h = (int32_t)llround((double)dw / sar);
            dst_y = (dh - dst_h) / 2;
        } else {
            dst_h = dh;
            dst_w = (int32_t)llround((double)dh * sar);
            dst_x = (dw - dst_w) / 2;
        }
    } else if (mode == S3_ASPECT_FILL) {
        double sar = (double)sw / (double)sh;
        double dar = (double)dw / (double)dh;
        if (sar > dar) {
            crop_h = sh;
            crop_w = (int32_t)llround((double)sh * dar);
            crop_x = (sw - crop_w) / 2;
        } else {
            crop_w = sw;
            crop_h = (int32_t)llround((double)sw / dar);
            crop_y = (sh - crop_h) / 2;
        }
    } else if (mode == S3_ASPECT_PAD) {
        int32_t cw = sw < dw ? sw : dw;
        int32_t ch = sh < dh ? sh : dh;
        crop_x = (sw - cw) / 2;
        crop_y = (sh - ch) / 2;
        crop_w = cw;
        crop_h = ch;
        dst_x = (dw - cw) / 2;
        dst_y = (dh - ch) / 2;
        dst_w = cw;
        dst_h = ch;
    }

    struct SwsContext *sws = sws_getContext(
        crop_w, crop_h, AV_PIX_FMT_RGBA,
        dst_w, dst_h, AV_PIX_FMT_RGBA,
        SWS_BICUBIC | SWS_ACCURATE_RND, NULL, NULL, NULL);
    if (!sws) return;

    const uint8_t *src_planes[4] = {
        src + ((size_t)crop_y * (size_t)sw + (size_t)crop_x) * 4u, NULL, NULL, NULL
    };
    int src_stride[4] = { sw * 4, 0, 0, 0 };
    uint8_t *dst_planes[4] = {
        dst + ((size_t)dst_y * (size_t)dw + (size_t)dst_x) * 4u, NULL, NULL, NULL
    };
    int dst_stride[4] = { dw * 4, 0, 0, 0 };
    sws_scale(sws, src_planes, src_stride, 0, crop_h, dst_planes, dst_stride);
    sws_freeContext(sws);
}

S3Result s3_export_preflight(const S3VideoInfo *src_info,
                             const S3ExportConfig *cfg,
                             int32_t *out_effective_w,
                             int32_t *out_effective_h,
                             char *err_buf,
                             size_t err_cap) {
    if (!src_info || !cfg || !cfg->output_path[0]) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Output path is empty.");
        return S3_ERR_INVALID_ARG;
    }
    int32_t w = cfg->target_width > 0 ? cfg->target_width : src_info->width;
    int32_t h = cfg->target_height > 0 ? cfg->target_height : src_info->height;
    if (w < 16 || h < 16 || w > 16384 || h > 16384) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Resolution %dx%d out of range.", w, h);
        return S3_ERR_INVALID_ARG;
    }
    if (s3_export_codec_requires_even_dims(cfg->codec)) {
        w &= ~1;
        h &= ~1;
    }
    if (cfg->codec == S3_CODEC_STACKED_MATTE) {
        h *= 2;
    }
    if (out_effective_w) *out_effective_w = w;
    if (out_effective_h) *out_effective_h = h;
    return S3_OK;
}

typedef struct S3FpsFilter {
    AVFilterGraph *graph;
    AVFilterContext *src_ctx;
    AVFilterContext *sink_ctx;
} S3FpsFilter;

static S3Result create_fps_filter(int32_t w, int32_t h, AVRational src_tb,
                                  AVRational dst_fps, S3FpsResampleMode mode,
                                  bool include_gif_palette, S3FpsFilter *out) {
    memset(out, 0, sizeof(*out));
    out->graph = avfilter_graph_alloc();
    if (!out->graph) return S3_ERR_NOMEM;

    const AVFilter *buf_src = avfilter_get_by_name("buffer");
    const AVFilter *buf_sink = avfilter_get_by_name("buffersink");
    char args[256];
    snprintf(args, sizeof(args),
             "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1",
             w, h, (int)AV_PIX_FMT_RGBA, src_tb.num, src_tb.den);

    if (avfilter_graph_create_filter(&out->src_ctx, buf_src, "in", args, NULL, out->graph) < 0 ||
        avfilter_graph_create_filter(&out->sink_ctx, buf_sink, "out", NULL, NULL, out->graph) < 0) {
        avfilter_graph_free(&out->graph);
        return S3_ERR_FFMPEG;
    }

    char desc[512];
    if (include_gif_palette) {
        snprintf(desc, sizeof(desc),
                 "fps=fps=%d/%d,split[s0][s1];[s0]palettegen=reserve_transparent=1[p];[s1][p]paletteuse",
                 dst_fps.num, dst_fps.den);
    } else if (mode == S3_FPS_MINTERPOLATE) {
        snprintf(desc, sizeof(desc), "minterpolate=fps=%d/%d:mi_mode=mci", dst_fps.num, dst_fps.den);
    } else if (mode == S3_FPS_BLEND) {
        snprintf(desc, sizeof(desc), "tblend=all_mode=average,fps=fps=%d/%d", dst_fps.num, dst_fps.den);
    } else {
        snprintf(desc, sizeof(desc), "fps=fps=%d/%d", dst_fps.num, dst_fps.den);
    }

    AVFilterInOut *outputs = avfilter_inout_alloc();
    AVFilterInOut *inputs = avfilter_inout_alloc();
    outputs->name = av_strdup("in");
    outputs->filter_ctx = out->src_ctx;
    outputs->pad_idx = 0;
    outputs->next = NULL;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = out->sink_ctx;
    inputs->pad_idx = 0;
    inputs->next = NULL;

    int ret = avfilter_graph_parse_ptr(out->graph, desc, &inputs, &outputs, NULL);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (ret < 0 || avfilter_graph_config(out->graph, NULL) < 0) {
        avfilter_graph_free(&out->graph);
        return S3_ERR_FFMPEG;
    }
    return S3_OK;
}

static void convert_and_encode_video_frame(AVCodecContext *enc_ctx,
                                           AVFormatContext *out_fmt,
                                           AVStream *v_stream,
                                           AVFrame *enc_frame,
                                           AVPacket *enc_pkt,
                                           enum AVPixelFormat enc_pix,
                                           struct SwsContext *to_enc_sws,
                                           const uint8_t *rgba_or_null,
                                           AVFrame *flt_out_or_null,
                                           int32_t enc_w,
                                           int32_t enc_h,
                                           S3AudioPipeline *audio_pipe,
                                           AVRational us_tb,
                                           int64_t *io_enc_pts) {
    av_frame_make_writable(enc_frame);
    if (flt_out_or_null) {
        if (enc_pix == AV_PIX_FMT_RGBA || enc_pix == AV_PIX_FMT_PAL8) {
            av_frame_copy(enc_frame, flt_out_or_null);
        } else if (to_enc_sws) {
            sws_scale(to_enc_sws,
                      (const uint8_t *const *)flt_out_or_null->data, flt_out_or_null->linesize,
                      0, enc_h, enc_frame->data, enc_frame->linesize);
        }
    } else if (rgba_or_null) {
        if (enc_pix == AV_PIX_FMT_RGBA || enc_pix == AV_PIX_FMT_PAL8) {
            for (int32_t row = 0; row < enc_h; ++row) {
                memcpy(enc_frame->data[0] + (size_t)row * (size_t)enc_frame->linesize[0],
                       rgba_or_null + (size_t)row * (size_t)enc_w * 4u,
                       (size_t)enc_w * 4u);
            }
        } else if (to_enc_sws) {
            const uint8_t *src_planes[4] = { rgba_or_null, NULL, NULL, NULL };
            int src_strides[4] = { enc_w * 4, 0, 0, 0 };
            sws_scale(to_enc_sws, src_planes, src_strides, 0, enc_h,
                      enc_frame->data, enc_frame->linesize);
        }
    }

    enc_frame->pts = (*io_enc_pts)++;
    if (avcodec_send_frame(enc_ctx, enc_frame) >= 0) {
        while (avcodec_receive_packet(enc_ctx, enc_pkt) >= 0) {
            av_packet_rescale_ts(enc_pkt, enc_ctx->time_base, v_stream->time_base);
            enc_pkt->stream_index = v_stream->index;
            av_interleaved_write_frame(out_fmt, enc_pkt);
            av_packet_unref(enc_pkt);
        }
    }
    if (audio_pipe) {
        int64_t vid_us = av_rescale_q(*io_enc_pts, enc_ctx->time_base, us_tb);
        s3_audio_pipeline_pump(audio_pipe, vid_us, false);
    }
}

static const AVCodec *open_export_video_encoder(const S3ExportConfig *cfg,
                                                int32_t enc_w, int32_t enc_h,
                                                AVRational fps, AVFormatContext *fmt,
                                                AVCodecContext **out_ctx,
                                                enum AVPixelFormat *out_pix_fmt) {
    const char *candidates[4] = { NULL, NULL, NULL, NULL };
    enum AVPixelFormat pix_candidates[4] = { AV_PIX_FMT_NONE, AV_PIX_FMT_NONE, AV_PIX_FMT_NONE, AV_PIX_FMT_NONE };

    switch (cfg->codec) {
    case S3_CODEC_H264_NVENC:
    case S3_CODEC_STACKED_MATTE:
        candidates[0] = "h264_nvenc"; pix_candidates[0] = AV_PIX_FMT_NV12;
        candidates[1] = "libx264";    pix_candidates[1] = AV_PIX_FMT_YUV420P;
        candidates[2] = "libopenh264";pix_candidates[2] = AV_PIX_FMT_YUV420P;
        break;
    case S3_CODEC_HEVC_NVENC:
        candidates[0] = "hevc_nvenc"; pix_candidates[0] = AV_PIX_FMT_NV12;
        candidates[1] = "libx265";    pix_candidates[1] = AV_PIX_FMT_YUV420P;
        break;
    case S3_CODEC_AV1_NVENC:
        candidates[0] = "av1_nvenc";  pix_candidates[0] = AV_PIX_FMT_NV12;
        candidates[1] = "libsvtav1";  pix_candidates[1] = AV_PIX_FMT_YUV420P;
        candidates[2] = "libaom-av1"; pix_candidates[2] = AV_PIX_FMT_YUV420P;
        break;
    case S3_CODEC_PRORES_4444:
        candidates[0] = "prores_ks";  pix_candidates[0] = AV_PIX_FMT_YUVA444P10LE;
        break;
    case S3_CODEC_PRORES_422_HQ:
        candidates[0] = "prores_ks";  pix_candidates[0] = AV_PIX_FMT_YUV422P10LE;
        break;
    case S3_CODEC_VP9_ALPHA:
        candidates[0] = "libvpx-vp9"; pix_candidates[0] = AV_PIX_FMT_YUVA420P;
        break;
    case S3_CODEC_FFV1_ALPHA:
        candidates[0] = "ffv1";       pix_candidates[0] = AV_PIX_FMT_BGRA;
        break;
    case S3_CODEC_WEBP_ANIM:
        candidates[0] = "libwebp_anim"; pix_candidates[0] = AV_PIX_FMT_BGRA;
        candidates[1] = "libwebp";      pix_candidates[1] = AV_PIX_FMT_BGRA;
        break;
    case S3_CODEC_GIF:
        candidates[0] = "gif";        pix_candidates[0] = AV_PIX_FMT_PAL8;
        break;
    case S3_CODEC_PNG_SEQ:
        candidates[0] = "png";        pix_candidates[0] = AV_PIX_FMT_RGBA;
        break;
    case S3_CODEC_EXR_SEQ:
        candidates[0] = "exr";        pix_candidates[0] = AV_PIX_FMT_GBRAPF32LE;
        break;
    }

    for (int i = 0; candidates[i] != NULL; ++i) {
        const AVCodec *c = avcodec_find_encoder_by_name(candidates[i]);
        if (!c) continue;
        AVCodecContext *ctx = avcodec_alloc_context3(c);
        if (!ctx) continue;

        ctx->width = enc_w;
        ctx->height = enc_h;
        ctx->pix_fmt = pix_candidates[i];
        ctx->time_base = av_inv_q(fps);
        ctx->framerate = fps;
        ctx->gop_size = fps.num / (fps.den > 0 ? fps.den : 1);
        if (ctx->gop_size < 12) ctx->gop_size = 12;

        if (fmt && (fmt->oformat->flags & AVFMT_GLOBALHEADER)) {
            ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }

        if (cfg->quality_mode == S3_QUALITY_BITRATE && cfg->bitrate_kbps > 0) {
            ctx->bit_rate = (int64_t)cfg->bitrate_kbps * 1000;
        } else if (strcmp(candidates[i], "h264_nvenc") == 0 ||
                   strcmp(candidates[i], "hevc_nvenc") == 0 ||
                   strcmp(candidates[i], "av1_nvenc") == 0) {
            char cq[16];
            snprintf(cq, sizeof(cq), "%d", cfg->crf_or_cq > 0 ? cfg->crf_or_cq : 19);
            av_opt_set(ctx->priv_data, "rc", "vbr", 0);
            av_opt_set(ctx->priv_data, "cq", cq, 0);
            av_opt_set(ctx->priv_data, "preset",
                       cfg->speed_preset == 0 ? "p2" : (cfg->speed_preset == 2 ? "p6" : "p4"), 0);
        } else if (strcmp(candidates[i], "libx264") == 0 ||
                   strcmp(candidates[i], "libx265") == 0) {
            char crf[16];
            snprintf(crf, sizeof(crf), "%d", cfg->crf_or_cq > 0 ? cfg->crf_or_cq : 18);
            av_opt_set(ctx->priv_data, "crf", crf, 0);
            av_opt_set(ctx->priv_data, "preset",
                       cfg->speed_preset == 0 ? "veryfast" : (cfg->speed_preset == 2 ? "slow" : "medium"), 0);
        } else if (strcmp(candidates[i], "prores_ks") == 0) {
            av_opt_set_int(ctx->priv_data, "profile",
                           cfg->codec == S3_CODEC_PRORES_4444 ? 4 : 3, 0);
        } else if (strcmp(candidates[i], "libvpx-vp9") == 0) {
            av_opt_set_int(ctx->priv_data, "crf", cfg->crf_or_cq > 0 ? cfg->crf_or_cq : 24, 0);
            av_opt_set_int(ctx->priv_data, "auto-alt-ref", 0, 0);
            av_opt_set(ctx->priv_data, "deadline", "good", 0);
            av_opt_set_int(ctx->priv_data, "cpu-used", cfg->speed_preset == 0 ? 4 : 2, 0);
        }

        if (avcodec_open2(ctx, c, NULL) >= 0) {
            *out_ctx = ctx;
            *out_pix_fmt = pix_candidates[i];
            return c;
        }
        avcodec_free_context(&ctx);
    }
    return NULL;
}

S3Result s3_export_run(S3VideoDecoder *src_dec,
                       S3MaskCache *mask_cache,
                       const int32_t *enabled_obj_ids,
                       size_t enabled_obj_count,
                       S3MattingContext *opt_matting,
                       const S3ExportConfig *cfg,
                       S3ExportProgressCb progress_cb,
                       S3CancelCheckCb cancel_cb,
                       void *userdata) {
    if (!src_dec || !cfg) return S3_ERR_INVALID_ARG;
    const S3VideoInfo *inf = s3_video_dec_info(src_dec);
    if (!inf || inf->frame_count <= 0) return S3_ERR_INVALID_ARG;

    char err_buf[256] = { 0 };
    int32_t enc_w = 0, enc_h = 0;
    S3Result pf = s3_export_preflight(inf, cfg, &enc_w, &enc_h, err_buf, sizeof(err_buf));
    if (pf != S3_OK) {
        S3_LOGE("export", "Preflight failed: %s", err_buf);
        return pf;
    }

    int32_t out_w = enc_w;
    int32_t out_h = (cfg->codec == S3_CODEC_STACKED_MATTE) ? (enc_h / 2) : enc_h;

    int64_t f_start = cfg->trim_in_frame > 0 ? cfg->trim_in_frame : 0;
    int64_t f_end = (cfg->trim_out_frame >= f_start && cfg->trim_out_frame < inf->frame_count)
        ? cfg->trim_out_frame : (inf->frame_count - 1);
    int64_t total_src_frames = f_end - f_start + 1;

    AVRational dst_fps = {
        cfg->target_fps_num > 0 ? cfg->target_fps_num : inf->fps_num,
        cfg->target_fps_den > 0 ? cfg->target_fps_den : inf->fps_den
    };
    if (dst_fps.num <= 0 || dst_fps.den <= 0) dst_fps = (AVRational){ 30, 1 };

    bool is_seq = (cfg->codec == S3_CODEC_PNG_SEQ || cfg->codec == S3_CODEC_EXR_SEQ);
    AVFormatContext *out_fmt = NULL;
    if (is_seq) {
        s3_mkdir_recursive(cfg->output_path);
        char pattern[S3_MAX_PATH_UTF8];
        snprintf(pattern, sizeof(pattern), "%s\\frame_%%06d.%s",
                 cfg->output_path, cfg->codec == S3_CODEC_PNG_SEQ ? "png" : "exr");
        avformat_alloc_output_context2(&out_fmt, NULL, "image2", pattern);
    } else {
        avformat_alloc_output_context2(&out_fmt, NULL, NULL, cfg->output_path);
    }
    if (!out_fmt) return S3_ERR_FFMPEG;

    AVCodecContext *enc_ctx = NULL;
    enum AVPixelFormat enc_pix = AV_PIX_FMT_NONE;
    if (!open_export_video_encoder(cfg, enc_w, enc_h, dst_fps, out_fmt, &enc_ctx, &enc_pix)) {
        avformat_free_context(out_fmt);
        S3_LOGE("export", "Could not initialize encoder for %s", s3_export_codec_name(cfg->codec));
        return S3_ERR_FFMPEG;
    }

    AVStream *v_stream = avformat_new_stream(out_fmt, NULL);
    avcodec_parameters_from_context(v_stream->codecpar, enc_ctx);
    v_stream->time_base = enc_ctx->time_base;
    if (cfg->codec == S3_CODEC_VP9_ALPHA) {
        av_dict_set(&v_stream->metadata, "alpha_mode", "1", 0);
    }

    /* Audio pipeline (skipped for image sequences / GIF / WebP) */
    const S3FrameEntry *e0 = s3_video_dec_frame_entry(src_dec, f_start);
    const S3FrameEntry *e1 = s3_video_dec_frame_entry(src_dec, f_end);
    int64_t trim_start_us = e0 ? e0->pts_us : 0;
    int64_t trim_end_us = e1 ? (e1->pts_us + e1->duration_us) : inf->duration_us;
    S3AudioPipeline *audio_pipe = NULL;
    if (!is_seq) {
        enum AVCodecID acodec = s3_audio_pick_codec_for_export(cfg->codec, cfg->output_path);
        s3_audio_pipeline_open(inf->path, cfg->bg.media_path, &cfg->audio, acodec,
                               trim_start_us, trim_end_us, out_fmt, &audio_pipe);
    }

    if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) {
        if (avio_open(&out_fmt->pb, cfg->output_path, AVIO_FLAG_WRITE) < 0) {
            s3_audio_pipeline_close(audio_pipe);
            avcodec_free_context(&enc_ctx);
            avformat_free_context(out_fmt);
            return S3_ERR_IO;
        }
    }

    AVDictionary *mux_opts = NULL;
    if (cfg->codec == S3_CODEC_H264_NVENC || cfg->codec == S3_CODEC_HEVC_NVENC ||
        cfg->codec == S3_CODEC_AV1_NVENC || cfg->codec == S3_CODEC_STACKED_MATTE) {
        av_dict_set(&mux_opts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(out_fmt, &mux_opts) < 0) {
        av_dict_free(&mux_opts);
        if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&out_fmt->pb);
        s3_audio_pipeline_close(audio_pipe);
        avcodec_free_context(&enc_ctx);
        avformat_free_context(out_fmt);
        return S3_ERR_FFMPEG;
    }
    av_dict_free(&mux_opts);

    AVRational us_tb = { 1, 1000000 };
    /* Preserve exact 1:1 frame count (avoids ffmpeg vf_fps EOF rounding drop) when CFR FPS matches */
    bool bypass_fps = (!inf->is_vfr &&
                       cfg->fps_mode == S3_FPS_DROP_DUP &&
                       cfg->codec != S3_CODEC_GIF &&
                       inf->fps_num > 0 && inf->fps_den > 0 &&
                       ((int64_t)dst_fps.num * (int64_t)inf->fps_den ==
                        (int64_t)inf->fps_num * (int64_t)dst_fps.den));
    S3FpsFilter fps_flt;
    memset(&fps_flt, 0, sizeof(fps_flt));
    if (!bypass_fps &&
        create_fps_filter(enc_w, enc_h, us_tb, dst_fps, cfg->fps_mode,
                          cfg->codec == S3_CODEC_GIF, &fps_flt) != S3_OK) {
        if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&out_fmt->pb);
        s3_audio_pipeline_close(audio_pipe);
        avcodec_free_context(&enc_ctx);
        avformat_free_context(out_fmt);
        return S3_ERR_FFMPEG;
    }

    /* Optional background replacement media */
    S3VideoDecoder *bg_vid = NULL;
    uint8_t *bg_img_rgba = NULL;
    int32_t bg_w = 0, bg_h = 0;
    if (cfg->bg.mode == S3_BG_CUSTOM_MEDIA && cfg->bg.media_path[0]) {
        if (s3_video_dec_open(cfg->bg.media_path, 64u * 1024u * 1024u, false, &bg_vid) == S3_OK &&
            s3_video_dec_frame_count(bg_vid) > 1) {
            const S3VideoInfo *binf = s3_video_dec_info(bg_vid);
            bg_w = binf->width; bg_h = binf->height;
            bg_img_rgba = (uint8_t *)malloc((size_t)bg_w * (size_t)bg_h * 4u);
        } else {
            if (bg_vid) { s3_video_dec_close(bg_vid); bg_vid = NULL; }
            s3_image_load_rgba(cfg->bg.media_path, &bg_w, &bg_h, &bg_img_rgba);
        }
    }

    int32_t mw = mask_cache ? s3_mask_cache_width(mask_cache) : 0;
    int32_t mh = mask_cache ? s3_mask_cache_height(mask_cache) : 0;
    size_t src_rgba_bytes = (size_t)inf->width * (size_t)inf->height * 4u;
    uint8_t *src_rgba = (uint8_t *)malloc(src_rgba_bytes);
    uint8_t *scaled_rgba = (uint8_t *)malloc((size_t)enc_w * (size_t)enc_h * 4u);
    uint8_t *mask_buf = (mw > 0 && mh > 0) ? (uint8_t *)malloc((size_t)mw * (size_t)mh) : NULL;

    /* Prefer D3D11 HLSL GPU compositor when AI hair matting is not requested */
    S3GpuComp *gpu_comp = NULL;
    if (!cfg->edge.ai_hair_matting) {
        if (s3_gpu_comp_create(NULL, &gpu_comp) == S3_OK) {
            S3_LOGI("export", "Using D3D11 HLSL GPU pipeline for export compositing");
        }
    }
    uint8_t *comp_rgba = gpu_comp ? NULL : (uint8_t *)malloc(src_rgba_bytes);
    uint8_t *prev_alpha = gpu_comp ? NULL : (uint8_t *)calloc((size_t)inf->width * (size_t)inf->height, 1);
    uint8_t *cur_alpha = gpu_comp ? NULL : (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height);
    int64_t last_bg_frame = -1;

    struct SwsContext *to_enc_sws = NULL;
    if (enc_pix != AV_PIX_FMT_RGBA && enc_pix != AV_PIX_FMT_PAL8) {
        to_enc_sws = sws_getContext(enc_w, enc_h, AV_PIX_FMT_RGBA,
                                    enc_w, enc_h, enc_pix,
                                    SWS_BILINEAR, NULL, NULL, NULL);
    }

    AVFrame *flt_in = NULL;
    AVFrame *flt_out = NULL;
    if (!bypass_fps) {
        flt_in = av_frame_alloc();
        flt_out = av_frame_alloc();
        flt_in->format = AV_PIX_FMT_RGBA;
        flt_in->width = enc_w;
        flt_in->height = enc_h;
        av_frame_get_buffer(flt_in, 32);
    }
    AVFrame *enc_frame = av_frame_alloc();
    AVPacket *enc_pkt = av_packet_alloc();

    enc_frame->format = enc_pix;
    enc_frame->width = enc_w;
    enc_frame->height = enc_h;
    av_frame_get_buffer(enc_frame, 32);

    int64_t enc_pts = 0;
    bool cancelled = false;
    S3Result final_res = S3_OK;
    LARGE_INTEGER freq, t0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    for (int64_t idx = f_start; idx <= f_end; ++idx) {
        if (cancel_cb && cancel_cb(userdata)) {
            cancelled = true;
            final_res = S3_ERR_CANCELLED;
            break;
        }

        if (s3_video_dec_get_frame(src_dec, idx, src_rgba) != S3_OK) continue;
        bool any_mask = false;
        if (mask_cache && mask_buf && enabled_obj_count > 0) {
            s3_mask_cache_get_combined(mask_cache, enabled_obj_ids, enabled_obj_count,
                                       idx, mask_buf, &any_mask);
        }

        const S3FrameEntry *fe = s3_video_dec_frame_entry(src_dec, idx);
        int64_t rel_pts_us = fe ? (fe->pts_us - trim_start_us) : ((idx - f_start) * 33333);
        bool bg_changed = (idx == f_start);
        if (bg_vid && bg_img_rgba) {
            int64_t bf = s3_video_dec_frame_for_pts(bg_vid, rel_pts_us, cfg->bg.media_loop);
            if (bf != last_bg_frame) {
                s3_video_dec_get_frame(bg_vid, bf, bg_img_rgba);
                last_bg_frame = bf;
                bg_changed = true;
            }
        }

        bool gpu_ok = false;
        if (gpu_comp) {
            if (s3_gpu_comp_process_frame(gpu_comp, src_rgba, inf->width, inf->height,
                                          any_mask ? mask_buf : NULL, mw, mh,
                                          &cfg->bg, &cfg->edge,
                                          bg_img_rgba, bg_w, bg_h, bg_changed,
                                          out_w, out_h, enc_w, enc_h,
                                          cfg->aspect_mode,
                                          cfg->codec == S3_CODEC_STACKED_MATTE,
                                          idx > f_start,
                                          scaled_rgba) == S3_OK) {
                gpu_ok = true;
            }
        }
        if (!gpu_ok) {
            if (!comp_rgba) comp_rgba = (uint8_t *)malloc(src_rgba_bytes);
            if (!prev_alpha) prev_alpha = (uint8_t *)calloc((size_t)inf->width * (size_t)inf->height, 1);
            if (!cur_alpha) cur_alpha = (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height);
            s3_composite_frame_cpu(src_rgba, inf->width, inf->height,
                                   any_mask ? mask_buf : NULL, mw, mh,
                                   (idx > f_start) ? prev_alpha : NULL,
                                   &cfg->bg, &cfg->edge,
                                   bg_img_rgba, bg_w, bg_h,
                                   opt_matting, comp_rgba, cur_alpha);
            memcpy(prev_alpha, cur_alpha, (size_t)inf->width * (size_t)inf->height);

            if (cfg->codec == S3_CODEC_STACKED_MATTE) {
                size_t half_bytes = (size_t)out_w * (size_t)out_h * 4u;
                scale_aspect_rgba(comp_rgba, inf->width, inf->height,
                                  scaled_rgba, out_w, out_h, cfg->aspect_mode, false);
                uint8_t *alpha_rgba = (uint8_t *)malloc(src_rgba_bytes);
                if (alpha_rgba) {
                    for (size_t p = 0; p < (size_t)inf->width * (size_t)inf->height; ++p) {
                        uint8_t a = cur_alpha[p];
                        alpha_rgba[p * 4 + 0] = a;
                        alpha_rgba[p * 4 + 1] = a;
                        alpha_rgba[p * 4 + 2] = a;
                        alpha_rgba[p * 4 + 3] = 255;
                    }
                    scale_aspect_rgba(alpha_rgba, inf->width, inf->height,
                                      scaled_rgba + half_bytes, out_w, out_h, cfg->aspect_mode, false);
                    free(alpha_rgba);
                }
            } else {
                scale_aspect_rgba(comp_rgba, inf->width, inf->height,
                                  scaled_rgba, out_w, out_h, cfg->aspect_mode,
                                  cfg->bg.mode == S3_BG_TRANSPARENT);
            }
        }

        if (bypass_fps) {
            convert_and_encode_video_frame(enc_ctx, out_fmt, v_stream, enc_frame, enc_pkt,
                                           enc_pix, to_enc_sws, scaled_rgba, NULL,
                                           enc_w, enc_h, audio_pipe, us_tb, &enc_pts);
        } else {
            av_frame_make_writable(flt_in);
            for (int32_t row = 0; row < enc_h; ++row) {
                memcpy(flt_in->data[0] + (size_t)row * (size_t)flt_in->linesize[0],
                       scaled_rgba + (size_t)row * (size_t)enc_w * 4u,
                       (size_t)enc_w * 4u);
            }
            flt_in->pts = rel_pts_us;
            flt_in->duration = (fe && fe->duration_us > 0) ? fe->duration_us : 0;

            if (av_buffersrc_add_frame_flags(fps_flt.src_ctx, flt_in, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0) {
                while (av_buffersink_get_frame(fps_flt.sink_ctx, flt_out) >= 0) {
                    convert_and_encode_video_frame(enc_ctx, out_fmt, v_stream, enc_frame, enc_pkt,
                                                   enc_pix, to_enc_sws, NULL, flt_out,
                                                   enc_w, enc_h, audio_pipe, us_tb, &enc_pts);
                    av_frame_unref(flt_out);
                }
            }
        }

        if (progress_cb) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double elapsed = (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
            double fps_rate = elapsed > 0.01 ? ((double)(idx - f_start + 1) / elapsed) : 0.0;
            progress_cb(idx - f_start + 1, total_src_frames, fps_rate, userdata);
        }
    }

    if (!cancelled) {
        /* Flush FPS filter (if active) & video encoder + audio */
        if (!bypass_fps && fps_flt.src_ctx && fps_flt.sink_ctx) {
            av_buffersrc_add_frame_flags(fps_flt.src_ctx, NULL, 0);
            while (av_buffersink_get_frame(fps_flt.sink_ctx, flt_out) >= 0) {
                convert_and_encode_video_frame(enc_ctx, out_fmt, v_stream, enc_frame, enc_pkt,
                                               enc_pix, to_enc_sws, NULL, flt_out,
                                               enc_w, enc_h, audio_pipe, us_tb, &enc_pts);
                av_frame_unref(flt_out);
            }
        }
        avcodec_send_frame(enc_ctx, NULL);
        while (avcodec_receive_packet(enc_ctx, enc_pkt) >= 0) {
            av_packet_rescale_ts(enc_pkt, enc_ctx->time_base, v_stream->time_base);
            enc_pkt->stream_index = v_stream->index;
            av_interleaved_write_frame(out_fmt, enc_pkt);
            av_packet_unref(enc_pkt);
        }
        if (audio_pipe) {
            int64_t final_us = av_rescale_q(enc_pts, enc_ctx->time_base, us_tb);
            s3_audio_pipeline_pump(audio_pipe, final_us, true);
        }
        av_write_trailer(out_fmt);
    }

    av_packet_free(&enc_pkt);
    av_frame_free(&enc_frame);
    if (flt_out) av_frame_free(&flt_out);
    if (flt_in) av_frame_free(&flt_in);
    sws_freeContext(to_enc_sws);
    if (fps_flt.graph) avfilter_graph_free(&fps_flt.graph);
    s3_gpu_comp_destroy(gpu_comp);
    free(mask_buf);
    free(scaled_rgba);
    free(cur_alpha);
    free(prev_alpha);
    free(comp_rgba);
    free(src_rgba);
    free(bg_img_rgba);
    if (bg_vid) s3_video_dec_close(bg_vid);
    s3_audio_pipeline_close(audio_pipe);
    if (!(out_fmt->oformat->flags & AVFMT_NOFILE)) avio_closep(&out_fmt->pb);
    avcodec_free_context(&enc_ctx);
    avformat_free_context(out_fmt);
    return final_res;
}
