#include "s3_matting.h"
#include "s3_log.h"

#include "onnxruntime_c_api.h"
#include "dml_provider_factory.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct S3MattingContext {
    const OrtApi *ort;
    OrtEnv *env;
    OrtMemoryInfo *cpu_mem;
    OrtSession *sess;
    S3Mutex lock;
};

S3Result s3_matting_create(const char *vitmatte_onnx_path,
                           bool use_directml,
                           S3MattingContext **out_ctx) {
    if (!vitmatte_onnx_path || !vitmatte_onnx_path[0] || !out_ctx) return S3_ERR_INVALID_ARG;
    *out_ctx = NULL;
    if (!s3_file_exists(vitmatte_onnx_path)) return S3_ERR_NOT_FOUND;

    S3MattingContext *ctx = (S3MattingContext *)calloc(1, sizeof(S3MattingContext));
    if (!ctx) return S3_ERR_NOMEM;
    s3_mutex_init(&ctx->lock);
    ctx->ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!ctx->ort) {
        s3_matting_destroy(ctx);
        return S3_ERR_ORT;
    }
    OrtStatus *st = ctx->ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "s3matting", &ctx->env);
    if (st) {
        ctx->ort->ReleaseStatus(st);
        s3_matting_destroy(ctx);
        return S3_ERR_ORT;
    }
    st = ctx->ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &ctx->cpu_mem);
    if (st) {
        ctx->ort->ReleaseStatus(st);
        s3_matting_destroy(ctx);
        return S3_ERR_ORT;
    }

    OrtSessionOptions *opts = NULL;
    ctx->ort->CreateSessionOptions(&opts);
    ctx->ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    if (use_directml) {
        ctx->ort->DisableMemPattern(opts);
        ctx->ort->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
        const OrtDmlApi *dml_api = NULL;
        OrtStatus *gst = ctx->ort->GetExecutionProviderApi("DML", ORT_API_VERSION, (const void **)&dml_api);
        if (!gst && dml_api) {
            OrtDmlDeviceOptions dopt = { HighPerformance, Gpu };
            OrtStatus *dst = dml_api->SessionOptionsAppendExecutionProvider_DML2(opts, &dopt);
            if (dst) {
                ctx->ort->ReleaseStatus(dst);
                dst = dml_api->SessionOptionsAppendExecutionProvider_DML(opts, 0);
                if (dst) ctx->ort->ReleaseStatus(dst);
            }
        } else if (gst) {
            ctx->ort->ReleaseStatus(gst);
        }
    }

    wchar_t wpath[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(vitmatte_onnx_path, wpath, S3_MAX_PATH_UTF8);
    st = ctx->ort->CreateSession(ctx->env, wpath, opts, &ctx->sess);
    ctx->ort->ReleaseSessionOptions(opts);
    if (st) {
        S3_LOGW("matting", "Failed to load ViTMatte session: %s", ctx->ort->GetErrorMessage(st));
        ctx->ort->ReleaseStatus(st);
        s3_matting_destroy(ctx);
        return S3_ERR_ORT;
    }

    S3_LOGI("matting", "Loaded ViTMatte hair-matting session from '%s'", vitmatte_onnx_path);
    *out_ctx = ctx;
    return S3_OK;
}

void s3_matting_destroy(S3MattingContext *ctx) {
    if (!ctx) return;
    if (ctx->sess) ctx->ort->ReleaseSession(ctx->sess);
    if (ctx->cpu_mem) ctx->ort->ReleaseMemoryInfo(ctx->cpu_mem);
    if (ctx->env) ctx->ort->ReleaseEnv(ctx->env);
    s3_mutex_destroy(&ctx->lock);
    free(ctx);
}

S3Result s3_matting_refine(S3MattingContext *ctx,
                           const uint8_t *src_rgba,
                           int32_t w,
                           int32_t h,
                           const uint8_t *coarse_alpha_u8,
                           int32_t trimap_band_px,
                           uint8_t *out_refined_u8) {
    if (!src_rgba || !coarse_alpha_u8 || !out_refined_u8 || w <= 0 || h <= 0) {
        return S3_ERR_INVALID_ARG;
    }
    memcpy(out_refined_u8, coarse_alpha_u8, (size_t)w * (size_t)h);
    if (!ctx || !ctx->sess) return S3_OK;

    int32_t rad = trimap_band_px > 2 ? trimap_band_px : 10;
    size_t n = (size_t)w * (size_t)h;
    uint8_t *trimap = (uint8_t *)malloc(n); /* 0 = bg, 128 = unknown, 255 = fg */
    int32_t *fg_h = (int32_t *)malloc(n * sizeof(int32_t));
    int32_t *fg_sum = (int32_t *)malloc(n * sizeof(int32_t));
    if (!trimap || !fg_h || !fg_sum) {
        free(trimap); free(fg_h); free(fg_sum);
        return S3_ERR_NOMEM;
    }

    /* O(W*H) separable box sum of foreground binary mask to detect boundaries within radius rad */
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t *row = coarse_alpha_u8 + (size_t)y * (size_t)w;
        int32_t *hrow = fg_h + (size_t)y * (size_t)w;
        int32_t s = 0;
        for (int32_t k = -rad; k <= rad; ++k) {
            int32_t cx = k < 0 ? 0 : (k >= w ? w - 1 : k);
            s += (row[cx] >= 128) ? 1 : 0;
        }
        for (int32_t x = 0; x < w; ++x) {
            hrow[x] = s;
            int32_t sx = x - rad < 0 ? 0 : x - rad;
            int32_t ax = x + rad + 1 >= w ? w - 1 : x + rad + 1;
            s += ((row[ax] >= 128) ? 1 : 0) - ((row[sx] >= 128) ? 1 : 0);
        }
    }
    for (int32_t x = 0; x < w; ++x) {
        int32_t s = 0;
        for (int32_t k = -rad; k <= rad; ++k) {
            int32_t cy = k < 0 ? 0 : (k >= h ? h - 1 : k);
            s += fg_h[(size_t)cy * (size_t)w + (size_t)x];
        }
        for (int32_t y = 0; y < h; ++y) {
            fg_sum[(size_t)y * (size_t)w + (size_t)x] = s;
            int32_t sy = y - rad < 0 ? 0 : y - rad;
            int32_t ay = y + rad + 1 >= h ? h - 1 : y + rad + 1;
            s += fg_h[(size_t)ay * (size_t)w + (size_t)x] - fg_h[(size_t)sy * (size_t)w + (size_t)x];
        }
    }
    free(fg_h);

    int32_t full_win = (2 * rad + 1) * (2 * rad + 1);
    int32_t min_x = w, min_y = h, max_x = -1, max_y = -1;
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            size_t idx = (size_t)y * (size_t)w + (size_t)x;
            uint8_t a = coarse_alpha_u8[idx];
            int32_t cnt = fg_sum[idx];
            if ((a > 8 && a < 247) || (cnt > 0 && cnt < full_win)) {
                trimap[idx] = 128;
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            } else {
                trimap[idx] = (a >= 128) ? 255 : 0;
            }
        }
    }
    free(fg_sum);

    if (max_x <= min_x || max_y <= min_y) {
        free(trimap);
        return S3_OK;
    }

    /* Pad crop region around unknown edges, downscaling if > 1024 px for 6 GB VRAM safety */
    min_x = (min_x - rad * 2 < 0) ? 0 : min_x - rad * 2;
    min_y = (min_y - rad * 2 < 0) ? 0 : min_y - rad * 2;
    max_x = (max_x + rad * 2 >= w) ? (w - 1) : max_x + rad * 2;
    max_y = (max_y + rad * 2 >= h) ? (h - 1) : max_y + rad * 2;

    int32_t cw = max_x - min_x + 1;
    int32_t ch = max_y - min_y + 1;
    float scale = 1.0f;
    if (cw > 1024 || ch > 1024) {
        float sx = 1024.0f / (float)cw;
        float sy = 1024.0f / (float)ch;
        scale = sx < sy ? sx : sy;
    }
    int32_t rw = (int32_t)ceilf((float)cw * scale);
    int32_t rh = (int32_t)ceilf((float)ch * scale);
    int32_t pw = (rw + 31) & ~31;
    int32_t ph = (rh + 31) & ~31;

    size_t plane = (size_t)pw * (size_t)ph;
    float *tensor_buf = (float *)calloc(4u * plane, sizeof(float));
    if (!tensor_buf) {
        free(trimap);
        return S3_ERR_NOMEM;
    }

    for (int32_t y = 0; y < rh; ++y) {
        int32_t sy = min_y + (int32_t)((float)y / scale);
        if (sy >= h) sy = h - 1;
        for (int32_t x = 0; x < rw; ++x) {
            int32_t sx = min_x + (int32_t)((float)x / scale);
            if (sx >= w) sx = w - 1;
            const uint8_t *px = src_rgba + ((size_t)sy * (size_t)w + (size_t)sx) * 4u;
            size_t di = (size_t)y * (size_t)pw + (size_t)x;
            tensor_buf[0 * plane + di] = ((float)px[0] / 255.0f - 0.5f) / 0.5f;
            tensor_buf[1 * plane + di] = ((float)px[1] / 255.0f - 0.5f) / 0.5f;
            tensor_buf[2 * plane + di] = ((float)px[2] / 255.0f - 0.5f) / 0.5f;
            uint8_t tv = trimap[(size_t)sy * (size_t)w + (size_t)sx];
            tensor_buf[3 * plane + di] = (tv == 255) ? 1.0f : (tv == 128 ? 0.5f : 0.0f);
        }
    }

    int64_t in_shape[4] = { 1, 4, ph, pw };
    OrtValue *v_in = NULL;
    s3_mutex_lock(&ctx->lock);
    OrtStatus *st = ctx->ort->CreateTensorWithDataAsOrtValue(
        ctx->cpu_mem, tensor_buf, 4u * plane * sizeof(float),
        in_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &v_in);
    if (!st) {
        const char *in_names[1] = { "pixel_values" };
        const char *out_names[1] = { "alphas" };
        OrtValue *v_out = NULL;
        st = ctx->ort->Run(ctx->sess, NULL, in_names, (const OrtValue *const *)&v_in, 1,
                           out_names, 1, &v_out);
        ctx->ort->ReleaseValue(v_in);
        if (!st && v_out) {
            float *alphas = NULL;
            ctx->ort->GetTensorMutableData(v_out, (void **)&alphas);
            for (int32_t sy = min_y; sy <= max_y; ++sy) {
                int32_t ry = (int32_t)((float)(sy - min_y) * scale);
                if (ry >= rh) ry = rh - 1;
                for (int32_t sx = min_x; sx <= max_x; ++sx) {
                    size_t idx = (size_t)sy * (size_t)w + (size_t)sx;
                    if (trimap[idx] == 128) {
                        int32_t rx = (int32_t)((float)(sx - min_x) * scale);
                        if (rx >= rw) rx = rw - 1;
                        float av = alphas[(size_t)ry * (size_t)pw + (size_t)rx];
                        int q = (int)(av * 255.0f + 0.5f);
                        out_refined_u8[idx] = (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
                    }
                }
            }
            ctx->ort->ReleaseValue(v_out);
        }
    }
    if (st) ctx->ort->ReleaseStatus(st);
    s3_mutex_unlock(&ctx->lock);

    free(tensor_buf);
    free(trimap);
    return S3_OK;
}
