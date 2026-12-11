#include "s3_sam3_ort.h"
#include "s3_log.h"
#include "s3_project.h"
#include "s3_tokenizer.h"

#include "onnxruntime_c_api.h"
#include "dml_provider_factory.h"
#include <libswscale/swscale.h>
#include <dxgi1_4.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAM3_LOWRES_SZ 288
#define SAM3_DECODER_QUERIES 200
#define S3_SIGMOID_LUT_N 4096
#define S3_SIGMOID_LUT_RANGE 12.0f
#define S3_PREFETCH_CAP 8
#define S3_WRITE_CAP 16

typedef struct S3Letterbox {
    int32_t src_w;
    int32_t src_h;
    int32_t scaled_w;
    int32_t scaled_h;
    int32_t pad_x;
    int32_t pad_y;
    float scale;
} S3Letterbox;

typedef struct S3CachedTextEmbed {
    char prompt[S3_MAX_PROMPT_TEXT];
    bool valid;
    uint8_t text_mask[S3_MAX_TOKENS];
    uint16_t text_memory_f16[S3_MAX_TOKENS * 256];
} S3CachedTextEmbed;

struct S3Sam3Engine {
    const OrtApi *ort;
    OrtEnv *env;
    OrtMemoryInfo *cpu_mem;
    OrtMemoryInfo *dml_mem;
    OrtAllocator *allocator;

    OrtSession *sess_img_inst;
    OrtSession *sess_lang;
    OrtSession *sess_dec_static;
    OrtSession *sess_inst_dec;
    S3Tokenizer *tokenizer;

    OrtIoBinding *ib_img_3;
    OrtIoBinding *ib_dec_inst;

    bool use_dml;
    int32_t memory_bank_size;
    char backend_label[64];
    S3Mutex lock;

    /* Persistent preprocessing buffers & cached SwsContext */
    struct SwsContext *sws_enc;
    int32_t sws_src_w;
    int32_t sws_src_h;
    int32_t sws_dst_w;
    int32_t sws_dst_h;
    int32_t prev_pad_x;
    int32_t prev_pad_y;
    uint8_t *scaled_rgba_buf;
    uint8_t *chw_u8_buf;
    OrtValue *img_in_tensor;

    /* Reusable interactive decoder & segmenter scratch (heap, avoids Windows 1MB stack overflow) */
    float *dec_mask_in_buf;
    float *seg_logits_buf;
    float *seg_refined_buf;
    float *prop_next_buf;
    float *prop_damped_buf;

    /* Single-frame image encoder cache */
    int64_t cached_frame_idx;
    int32_t cached_src_w;
    int32_t cached_src_h;
    uint64_t cached_pixel_sig;
    bool cached_has_all9;
    OrtValue *cached_img_outs[9]; /* [0..5]=FPN/pos, [6..8]=inst_embed/s0/s1 */
    S3Letterbox cached_lb;

    /* Cached text embedding */
    S3CachedTextEmbed cached_text;

    /* Scratch low-res logits from latest inference [288x288] */
    float last_logits[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float last_best_iou;
    bool has_last_logits;
};

static uint8_t g_sigmoid_lut_u8[S3_SIGMOID_LUT_N];
static volatile LONG g_sigmoid_lut_init = 0;

static void init_sigmoid_lut(void) {
    if (InterlockedCompareExchange(&g_sigmoid_lut_init, 0, 0) == 2) return;
    for (int i = 0; i < S3_SIGMOID_LUT_N; ++i) {
        float x = -S3_SIGMOID_LUT_RANGE +
                  (2.0f * S3_SIGMOID_LUT_RANGE) * ((float)i / (float)(S3_SIGMOID_LUT_N - 1));
        float p = 1.0f / (1.0f + expf(-x));
        int q = (int)(p * 255.0f + 0.5f);
        g_sigmoid_lut_u8[i] = (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
    }
    InterlockedExchange(&g_sigmoid_lut_init, 2);
}

static inline uint8_t fast_sigmoid_u8(float x) {
    if (x >= S3_SIGMOID_LUT_RANGE) return 255;
    if (x <= -S3_SIGMOID_LUT_RANGE) return 0;
    float t = (x + S3_SIGMOID_LUT_RANGE) *
              ((float)(S3_SIGMOID_LUT_N - 1) / (2.0f * S3_SIGMOID_LUT_RANGE));
    int idx = (int)(t + 0.5f);
    if (idx < 0) idx = 0;
    if (idx >= S3_SIGMOID_LUT_N) idx = S3_SIGMOID_LUT_N - 1;
    return g_sigmoid_lut_u8[idx];
}

static uint16_t f32_to_f16(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x00800000u) >> (1 - exp);
        return (uint16_t)(sign | (mant >> 13));
    } else if (exp >= 31) {
        return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static float f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t f;
    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03FFu;
            f = sign | ((exp + 127 - 15) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float res;
    memcpy(&res, &f, 4);
    return res;
}

static float sigmoidf(float x) {
    if (x > 20.0f) return 1.0f;
    if (x < -20.0f) return 0.0f;
    return 1.0f / (1.0f + expf(-x));
}

S3VramStats s3_query_vram_stats(void) {
    S3VramStats st;
    memset(&st, 0, sizeof(st));
    IDXGIFactory4 *factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory)) || !factory) {
        return st;
    }
    IDXGIAdapter1 *best_adapter = NULL;
    SIZE_T best_vram = 0;
    for (UINT i = 0; ; ++i) {
        IDXGIAdapter1 *ad = NULL;
        if (factory->lpVtbl->EnumAdapters1(factory, i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc;
        ad->lpVtbl->GetDesc1(ad, &desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.DedicatedVideoMemory > best_vram) {
            if (best_adapter) best_adapter->lpVtbl->Release(best_adapter);
            best_adapter = ad;
            best_vram = desc.DedicatedVideoMemory;
        } else {
            ad->lpVtbl->Release(ad);
        }
    }
    if (best_adapter) {
        IDXGIAdapter3 *ad3 = NULL;
        if (SUCCEEDED(best_adapter->lpVtbl->QueryInterface(best_adapter, &IID_IDXGIAdapter3, (void **)&ad3)) && ad3) {
            DXGI_QUERY_VIDEO_MEMORY_INFO info;
            if (SUCCEEDED(ad3->lpVtbl->QueryVideoMemoryInfo(ad3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                st.used_bytes = info.CurrentUsage;
                st.budget_bytes = info.Budget > 0 ? info.Budget : (uint64_t)best_vram;
                st.dxgi_valid = true;
            }
            ad3->lpVtbl->Release(ad3);
        }
        best_adapter->lpVtbl->Release(best_adapter);
    }
    factory->lpVtbl->Release(factory);
    return st;
}

void s3_compute_canonical_mask_dims(int32_t src_w, int32_t src_h,
                                    int32_t *out_mask_w, int32_t *out_mask_h) {
    if (src_w <= 0 || src_h <= 0) {
        if (out_mask_w) *out_mask_w = S3_SAM3_INPUT_SIZE;
        if (out_mask_h) *out_mask_h = S3_SAM3_INPUT_SIZE;
        return;
    }
    if (src_w >= src_h) {
        int32_t mw = src_w > S3_SAM3_INPUT_SIZE ? S3_SAM3_INPUT_SIZE : src_w;
        int32_t mh = (int32_t)llround((double)mw * (double)src_h / (double)src_w);
        if (mh < 1) mh = 1;
        if (out_mask_w) *out_mask_w = mw;
        if (out_mask_h) *out_mask_h = mh;
    } else {
        int32_t mh = src_h > S3_SAM3_INPUT_SIZE ? S3_SAM3_INPUT_SIZE : src_h;
        int32_t mw = (int32_t)llround((double)mh * (double)src_w / (double)src_h);
        if (mw < 1) mw = 1;
        if (out_mask_w) *out_mask_w = mw;
        if (out_mask_h) *out_mask_h = mh;
    }
}

static bool ort_ok(const OrtApi *ort, OrtStatus *st, const char *ctx) {
    if (!st) return true;
    S3_LOGE("sam3_ort", "%s: %s", ctx, ort->GetErrorMessage(st));
    ort->ReleaseStatus(st);
    return false;
}

static OrtSession *load_ort_session(const OrtApi *ort, OrtEnv *env, const char *utf8_path,
                                    bool use_dml, bool is_language_model, bool fix_batch_dim) {
    if (!s3_file_exists(utf8_path)) {
        S3_LOGW("sam3_ort", "Model file not found: %s", utf8_path);
        return NULL;
    }

    OrtSessionOptions *opts = NULL;
    if (!ort_ok(ort, ort->CreateSessionOptions(&opts), "CreateSessionOptions")) return NULL;
    ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
    ort->AddSessionConfigEntry(opts, "optimization.enable_gelu_approximation", "1");
    ort->AddSessionConfigEntry(opts, "optimization.enable_cast_chain_elimination", "1");
    ort->AddSessionConfigEntry(opts, "session.disable_prepacking", "0");

    if (fix_batch_dim) {
        ort->AddFreeDimensionOverrideByName(opts, "B", 1);
    }

    /* Keep 809 MB language encoder on CPU to reserve 6 GB VRAM strictly for vision/decoder */
    if (use_dml && !is_language_model) {
        ort->DisableMemPattern(opts);
        ort->SetSessionExecutionMode(opts, ORT_SEQUENTIAL);
        const OrtDmlApi *dml_api = NULL;
        OrtStatus *gst = ort->GetExecutionProviderApi("DML", ORT_API_VERSION, (const void **)&dml_api);
        if (!gst && dml_api) {
            OrtDmlDeviceOptions dopt;
            dopt.Preference = HighPerformance;
            dopt.Filter = Gpu;
            OrtStatus *ast = dml_api->SessionOptionsAppendExecutionProvider_DML2(opts, &dopt);
            if (!ort_ok(ort, ast, "AppendDML2")) {
                ort_ok(ort, dml_api->SessionOptionsAppendExecutionProvider_DML(opts, 0), "AppendDML0");
            }
        } else {
            if (gst) ort->ReleaseStatus(gst);
            S3_LOGW("sam3_ort", "DirectML EP API unavailable; falling back to CPU");
        }
    }

    wchar_t wpath[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(utf8_path, wpath, S3_MAX_PATH_UTF8);
    OrtSession *sess = NULL;
    if (!ort_ok(ort, ort->CreateSession(env, wpath, opts, &sess), utf8_path)) {
        ort->ReleaseSessionOptions(opts);
        return NULL;
    }
    ort->ReleaseSessionOptions(opts);
    return sess;
}

static void release_cached_img_features(S3Sam3Engine *eng) {
    for (int i = 0; i < 9; ++i) {
        if (eng->cached_img_outs[i]) {
            eng->ort->ReleaseValue(eng->cached_img_outs[i]);
            eng->cached_img_outs[i] = NULL;
        }
    }
    eng->cached_frame_idx = -1;
    eng->cached_has_all9 = false;
}

S3Result s3_sam3_create(const char *models_dir,
                        bool use_directml,
                        int32_t memory_bank_size,
                        S3Sam3Engine **out_engine) {
    if (!models_dir || !models_dir[0] || !out_engine) return S3_ERR_INVALID_ARG;
    *out_engine = NULL;
    init_sigmoid_lut();

    S3Sam3Engine *eng = (S3Sam3Engine *)calloc(1, sizeof(S3Sam3Engine));
    if (!eng) return S3_ERR_NOMEM;
    s3_mutex_init(&eng->lock);
    eng->cached_frame_idx = -1;
    eng->prev_pad_x = -1;
    eng->prev_pad_y = -1;
    eng->use_dml = use_directml;
    eng->memory_bank_size = (memory_bank_size > 0 && memory_bank_size <= 15) ? memory_bank_size : 7;
    snprintf(eng->backend_label, sizeof(eng->backend_label), "%s",
             use_directml ? "ONNX Runtime DirectML (FP16)" : "ONNX Runtime CPU");

    eng->scaled_rgba_buf = (uint8_t *)malloc((size_t)S3_SAM3_INPUT_SIZE * S3_SAM3_INPUT_SIZE * 4u);
    eng->chw_u8_buf = (uint8_t *)calloc(3u * S3_SAM3_INPUT_SIZE * S3_SAM3_INPUT_SIZE, 1);
    eng->dec_mask_in_buf = (float *)calloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ, sizeof(float));
    eng->seg_logits_buf = (float *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    eng->seg_refined_buf = (float *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    eng->prop_next_buf = (float *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    eng->prop_damped_buf = (float *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    if (!eng->scaled_rgba_buf || !eng->chw_u8_buf || !eng->dec_mask_in_buf ||
        !eng->seg_logits_buf || !eng->seg_refined_buf || !eng->prop_next_buf || !eng->prop_damped_buf) {
        s3_sam3_destroy(eng);
        return S3_ERR_NOMEM;
    }

    eng->ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!eng->ort) {
        s3_sam3_destroy(eng);
        return S3_ERR_ORT;
    }
    if (!ort_ok(eng->ort, eng->ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "sam3bg", &eng->env), "CreateEnv")) {
        s3_sam3_destroy(eng);
        return S3_ERR_ORT;
    }
    ort_ok(eng->ort, eng->ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &eng->cpu_mem), "CpuMemInfo");
    ort_ok(eng->ort, eng->ort->GetAllocatorWithDefaultOptions(&eng->allocator), "GetAllocator");

    if (use_directml) {
        OrtStatus *dmst = eng->ort->CreateMemoryInfo("DML", OrtDeviceAllocator, 0, OrtMemTypeDefault, &eng->dml_mem);
        if (dmst) {
            eng->ort->ReleaseStatus(dmst);
            eng->dml_mem = NULL;
        }
    }

    int64_t img_shape[3] = { 3, S3_SAM3_INPUT_SIZE, S3_SAM3_INPUT_SIZE };
    size_t img_bytes = 3u * S3_SAM3_INPUT_SIZE * S3_SAM3_INPUT_SIZE;
    if (!ort_ok(eng->ort,
                eng->ort->CreateTensorWithDataAsOrtValue(
                    eng->cpu_mem, eng->chw_u8_buf, img_bytes, img_shape, 3,
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, &eng->img_in_tensor),
                "CreatePersistentImgTensor")) {
        s3_sam3_destroy(eng);
        return S3_ERR_ORT;
    }

    char p_tok[S3_MAX_PATH_UTF8];
    char p_img[S3_MAX_PATH_UTF8];
    char p_lang[S3_MAX_PATH_UTF8];
    char p_dec_s[S3_MAX_PATH_UTF8];
    char p_dec_i[S3_MAX_PATH_UTF8];
    snprintf(p_tok, sizeof(p_tok), "%s\\tokenizer.json", models_dir);
    snprintf(p_img, sizeof(p_img), "%s\\sam3_image_encoder_inst.onnx", models_dir);
    snprintf(p_lang, sizeof(p_lang), "%s\\sam3_language_encoder.onnx", models_dir);
    snprintf(p_dec_s, sizeof(p_dec_s), "%s\\sam3_decoder_static.onnx", models_dir);
    snprintf(p_dec_i, sizeof(p_dec_i), "%s\\sam3_inst_decoder.onnx", models_dir);

    eng->tokenizer = s3_tokenizer_load(p_tok);
    eng->sess_img_inst = load_ort_session(eng->ort, eng->env, p_img, use_directml, false, false);
    eng->sess_inst_dec = load_ort_session(eng->ort, eng->env, p_dec_i, use_directml, false, true);
    eng->sess_dec_static = load_ort_session(eng->ort, eng->env, p_dec_s, use_directml, false, false);
    eng->sess_lang = load_ort_session(eng->ort, eng->env, p_lang, false, true, false);

    /* Configure GPU-resident IoBinding between 3-output image encoder and instance decoder */
    if (eng->sess_img_inst && eng->sess_inst_dec && eng->dml_mem) {
        if (eng->ort->CreateIoBinding(eng->sess_img_inst, &eng->ib_img_3) == NULL &&
            eng->ort->CreateIoBinding(eng->sess_inst_dec, &eng->ib_dec_inst) == NULL) {
            static const char *out3[3] = { "inst_embed", "inst_feat_s0", "inst_feat_s1" };
            eng->ort->BindInput(eng->ib_img_3, "image", eng->img_in_tensor);
            for (int i = 0; i < 3; ++i) {
                eng->ort->BindOutputToDevice(eng->ib_img_3, out3[i], eng->dml_mem);
            }
            eng->ort->BindOutputToDevice(eng->ib_dec_inst, "masks", eng->cpu_mem);
            eng->ort->BindOutputToDevice(eng->ib_dec_inst, "iou_predictions", eng->cpu_mem);
            S3_LOGI("sam3_ort", "Enabled GPU IoBinding + 3-output pruning on DirectML");
        } else {
            if (eng->ib_img_3) { eng->ort->ReleaseIoBinding(eng->ib_img_3); eng->ib_img_3 = NULL; }
            if (eng->ib_dec_inst) { eng->ort->ReleaseIoBinding(eng->ib_dec_inst); eng->ib_dec_inst = NULL; }
        }
    }

    if (!eng->sess_img_inst || !eng->sess_inst_dec) {
        S3_LOGW("sam3_ort", "SAM 3 models incomplete in '%s' — run tools/setup_models.py", models_dir);
    } else {
        S3VramStats vs = s3_query_vram_stats();
        S3_LOGI("sam3_ort", "Loaded SAM 3 sessions (%s). VRAM: %.2f / %.2f GB",
                eng->backend_label,
                (double)vs.used_bytes / (1024.0 * 1024.0 * 1024.0),
                (double)vs.budget_bytes / (1024.0 * 1024.0 * 1024.0));
    }

    *out_engine = eng;
    return S3_OK;
}

void s3_sam3_destroy(S3Sam3Engine *eng) {
    if (!eng) return;
    s3_mutex_lock(&eng->lock);
    release_cached_img_features(eng);
    if (eng->ib_dec_inst) eng->ort->ReleaseIoBinding(eng->ib_dec_inst);
    if (eng->ib_img_3) eng->ort->ReleaseIoBinding(eng->ib_img_3);
    if (eng->img_in_tensor) eng->ort->ReleaseValue(eng->img_in_tensor);
    if (eng->sws_enc) sws_freeContext(eng->sws_enc);
    free(eng->scaled_rgba_buf);
    free(eng->chw_u8_buf);
    free(eng->dec_mask_in_buf);
    free(eng->seg_logits_buf);
    free(eng->seg_refined_buf);
    free(eng->prop_next_buf);
    free(eng->prop_damped_buf);
    if (eng->sess_inst_dec) eng->ort->ReleaseSession(eng->sess_inst_dec);
    if (eng->sess_dec_static) eng->ort->ReleaseSession(eng->sess_dec_static);
    if (eng->sess_lang) eng->ort->ReleaseSession(eng->sess_lang);
    if (eng->sess_img_inst) eng->ort->ReleaseSession(eng->sess_img_inst);
    s3_tokenizer_destroy(eng->tokenizer);
    if (eng->dml_mem) eng->ort->ReleaseMemoryInfo(eng->dml_mem);
    if (eng->cpu_mem) eng->ort->ReleaseMemoryInfo(eng->cpu_mem);
    if (eng->env) eng->ort->ReleaseEnv(eng->env);
    s3_mutex_unlock(&eng->lock);
    s3_mutex_destroy(&eng->lock);
    free(eng);
}

bool s3_sam3_is_ready(const S3Sam3Engine *eng) {
    return eng && eng->sess_img_inst && eng->sess_inst_dec;
}

const char *s3_sam3_backend_name(const S3Sam3Engine *eng) {
    return eng ? eng->backend_label : "Uninitialized";
}

static S3Letterbox compute_letterbox(int32_t w, int32_t h) {
    S3Letterbox lb;
    lb.src_w = w;
    lb.src_h = h;
    float sx = (float)S3_SAM3_INPUT_SIZE / (float)w;
    float sy = (float)S3_SAM3_INPUT_SIZE / (float)h;
    lb.scale = sx < sy ? sx : sy;
    lb.scaled_w = (int32_t)lroundf((float)w * lb.scale);
    lb.scaled_h = (int32_t)lroundf((float)h * lb.scale);
    if (lb.scaled_w > S3_SAM3_INPUT_SIZE) lb.scaled_w = S3_SAM3_INPUT_SIZE;
    if (lb.scaled_h > S3_SAM3_INPUT_SIZE) lb.scaled_h = S3_SAM3_INPUT_SIZE;
    lb.pad_x = (S3_SAM3_INPUT_SIZE - lb.scaled_w) / 2;
    lb.pad_y = (S3_SAM3_INPUT_SIZE - lb.scaled_h) / 2;
    return lb;
}

static S3Result encode_image_frame(S3Sam3Engine *eng,
                                   int64_t frame_idx,
                                   const uint8_t *src_rgba,
                                   int32_t src_w,
                                   int32_t src_h,
                                   bool need_all_9) {
    /* Quick 32-tap pixel fingerprint avoids stale features if another clip is loaded */
    uint64_t sig = 14695981039346656037ULL;
    size_t n_px = (size_t)src_w * (size_t)src_h;
    size_t step_px = n_px > 32 ? (n_px / 32) : 1;
    const uint32_t *px32 = (const uint32_t *)src_rgba;
    for (size_t i = 0; i < n_px; i += step_px) {
        sig ^= (uint64_t)px32[i];
        sig *= 1099511628211ULL;
    }

    if (eng->cached_frame_idx == frame_idx &&
        eng->cached_src_w == src_w && eng->cached_src_h == src_h &&
        eng->cached_pixel_sig == sig &&
        eng->cached_img_outs[6] != NULL &&
        (!need_all_9 || eng->cached_has_all9)) {
        return S3_OK;
    }

    release_cached_img_features(eng);
    S3Letterbox lb = compute_letterbox(src_w, src_h);
    eng->cached_lb = lb;

    if (!eng->sws_enc || eng->sws_src_w != src_w || eng->sws_src_h != src_h ||
        eng->sws_dst_w != lb.scaled_w || eng->sws_dst_h != lb.scaled_h) {
        sws_freeContext(eng->sws_enc);
        eng->sws_enc = sws_getContext(
            src_w, src_h, AV_PIX_FMT_RGBA,
            lb.scaled_w, lb.scaled_h, AV_PIX_FMT_RGBA,
            SWS_FAST_BILINEAR, NULL, NULL, NULL);
        if (!eng->sws_enc) return S3_ERR_FFMPEG;
        eng->sws_src_w = src_w;
        eng->sws_src_h = src_h;
        eng->sws_dst_w = lb.scaled_w;
        eng->sws_dst_h = lb.scaled_h;
    }

    if (eng->prev_pad_x != lb.pad_x || eng->prev_pad_y != lb.pad_y) {
        memset(eng->chw_u8_buf, 0, 3u * S3_SAM3_INPUT_SIZE * S3_SAM3_INPUT_SIZE);
        eng->prev_pad_x = lb.pad_x;
        eng->prev_pad_y = lb.pad_y;
    }

    const uint8_t *sp[4] = { src_rgba, NULL, NULL, NULL };
    int ss[4] = { src_w * 4, 0, 0, 0 };
    uint8_t *dp[4] = { eng->scaled_rgba_buf, NULL, NULL, NULL };
    int ds[4] = { lb.scaled_w * 4, 0, 0, 0 };
    sws_scale(eng->sws_enc, sp, ss, 0, src_h, dp, ds);

    size_t plane = (size_t)S3_SAM3_INPUT_SIZE * (size_t)S3_SAM3_INPUT_SIZE;
    uint8_t *dst_r_base = eng->chw_u8_buf + 0 * plane + (size_t)lb.pad_y * S3_SAM3_INPUT_SIZE + (size_t)lb.pad_x;
    uint8_t *dst_g_base = eng->chw_u8_buf + 1 * plane + (size_t)lb.pad_y * S3_SAM3_INPUT_SIZE + (size_t)lb.pad_x;
    uint8_t *dst_b_base = eng->chw_u8_buf + 2 * plane + (size_t)lb.pad_y * S3_SAM3_INPUT_SIZE + (size_t)lb.pad_x;

    for (int32_t y = 0; y < lb.scaled_h; ++y) {
        const uint8_t *px = eng->scaled_rgba_buf + (size_t)y * (size_t)lb.scaled_w * 4u;
        uint8_t *dr = dst_r_base + (size_t)y * S3_SAM3_INPUT_SIZE;
        uint8_t *dg = dst_g_base + (size_t)y * S3_SAM3_INPUT_SIZE;
        uint8_t *db = dst_b_base + (size_t)y * S3_SAM3_INPUT_SIZE;
        for (int32_t x = 0; x < lb.scaled_w; ++x) {
            dr[x] = px[0];
            dg[x] = px[1];
            db[x] = px[2];
            px += 4;
        }
    }

    if (!need_all_9 && eng->ib_img_3) {
        /* Re-bind input and synchronize before/after DML IoBinding to prevent cross-session GPU race */
        static const char *out3[3] = { "inst_embed", "inst_feat_s0", "inst_feat_s1" };
        eng->ort->ClearBoundOutputs(eng->ib_img_3);
        for (int i = 0; i < 3; ++i) {
            eng->ort->BindOutputToDevice(eng->ib_img_3, out3[i], eng->dml_mem);
        }
        eng->ort->BindInput(eng->ib_img_3, "image", eng->img_in_tensor);
        eng->ort->SynchronizeBoundInputs(eng->ib_img_3);
        OrtStatus *st = eng->ort->RunWithBinding(eng->sess_img_inst, NULL, eng->ib_img_3);
        if (!ort_ok(eng->ort, st, "RunImageEncoderInst_IoBind3")) {
            release_cached_img_features(eng);
            return S3_ERR_ORT;
        }
        if (!ort_ok(eng->ort, eng->ort->SynchronizeBoundOutputs(eng->ib_img_3), "SyncBoundImg3")) {
            release_cached_img_features(eng);
            return S3_ERR_ORT;
        }
        OrtValue **bound = NULL;
        size_t bcnt = 0;
        if (!ort_ok(eng->ort,
                    eng->ort->GetBoundOutputValues(eng->ib_img_3, eng->allocator, &bound, &bcnt),
                    "GetBoundImg3") || bcnt != 3) {
            if (bound) {
                for (size_t i = 0; i < bcnt; ++i) if (bound[i]) eng->ort->ReleaseValue(bound[i]);
                eng->ort->AllocatorFree(eng->allocator, bound);
            }
            release_cached_img_features(eng);
            return S3_ERR_ORT;
        }
        eng->cached_img_outs[6] = bound[0];
        eng->cached_img_outs[7] = bound[1];
        eng->cached_img_outs[8] = bound[2];
        eng->ort->AllocatorFree(eng->allocator, bound);
        eng->cached_has_all9 = false;
    } else if (!need_all_9) {
        const char *in_names[1] = { "image" };
        const char *out3[3] = { "inst_embed", "inst_feat_s0", "inst_feat_s1" };
        OrtStatus *st = eng->ort->Run(
            eng->sess_img_inst, NULL,
            in_names, (const OrtValue *const *)&eng->img_in_tensor, 1,
            out3, 3, &eng->cached_img_outs[6]);
        if (!ort_ok(eng->ort, st, "RunImageEncoderInst3")) {
            release_cached_img_features(eng);
            return S3_ERR_ORT;
        }
        eng->cached_has_all9 = false;
    } else {
        const char *in_names[1] = { "image" };
        const char *out_names[9] = {
            "vision_pos_enc_0", "vision_pos_enc_1", "vision_pos_enc_2",
            "backbone_fpn_0",   "backbone_fpn_1",   "backbone_fpn_2",
            "inst_embed",       "inst_feat_s0",     "inst_feat_s1"
        };
        OrtStatus *st = eng->ort->Run(
            eng->sess_img_inst, NULL,
            in_names, (const OrtValue *const *)&eng->img_in_tensor, 1,
            out_names, 9, eng->cached_img_outs);
        if (!ort_ok(eng->ort, st, "RunImageEncoderInst9")) {
            release_cached_img_features(eng);
            return S3_ERR_ORT;
        }
        eng->cached_has_all9 = true;
    }

    eng->cached_frame_idx = frame_idx;
    eng->cached_src_w = src_w;
    eng->cached_src_h = src_h;
    eng->cached_pixel_sig = sig;
    return S3_OK;
}

static S3Result encode_text_prompt(S3Sam3Engine *eng, const char *text) {
    if (!eng->sess_lang || !eng->tokenizer) return S3_ERR_NOT_FOUND;
    if (eng->cached_text.valid && strcmp(eng->cached_text.prompt, text) == 0) {
        return S3_OK;
    }

    int64_t ids[S3_MAX_TOKENS];
    int64_t attn[S3_MAX_TOKENS];
    s3_tokenizer_encode(eng->tokenizer, text, ids, attn, S3_MAX_TOKENS);

    int64_t tok_shape[2] = { 1, S3_MAX_TOKENS };
    OrtValue *in_tok = NULL;
    if (!ort_ok(eng->ort,
                eng->ort->CreateTensorWithDataAsOrtValue(
                    eng->cpu_mem, ids, sizeof(ids), tok_shape, 2,
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &in_tok),
                "CreateTokTensor")) {
        return S3_ERR_ORT;
    }

    const char *in_names[1] = { "tokens" };
    const char *out_names[2] = { "text_attention_mask", "text_memory" };
    OrtValue *outs[2] = { NULL, NULL };

    OrtStatus *st = eng->ort->Run(
        eng->sess_lang, NULL,
        in_names, (const OrtValue *const *)&in_tok, 1,
        out_names, 2, outs);
    eng->ort->ReleaseValue(in_tok);
    if (!ort_ok(eng->ort, st, "RunLangEncoder")) {
        if (outs[0]) eng->ort->ReleaseValue(outs[0]);
        if (outs[1]) eng->ort->ReleaseValue(outs[1]);
        return S3_ERR_ORT;
    }

    void *p_mask = NULL;
    void *p_mem = NULL;
    eng->ort->GetTensorMutableData(outs[0], &p_mask);
    eng->ort->GetTensorMutableData(outs[1], &p_mem);
    memcpy(eng->cached_text.text_mask, p_mask, S3_MAX_TOKENS);
    memcpy(eng->cached_text.text_memory_f16, p_mem, S3_MAX_TOKENS * 256 * sizeof(uint16_t));
    snprintf(eng->cached_text.prompt, sizeof(eng->cached_text.prompt), "%s", text);
    eng->cached_text.valid = true;

    eng->ort->ReleaseValue(outs[0]);
    eng->ort->ReleaseValue(outs[1]);
    return S3_OK;
}

static void unletterbox_logits_to_mask(const float *logits_288,
                                       const S3Letterbox *lb,
                                       int32_t mask_w,
                                       int32_t mask_h,
                                       uint8_t *out_mask_u8) {
    init_sigmoid_lut();
    float x0_lr = (float)lb->pad_x * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE);
    float y0_lr = (float)lb->pad_y * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE);
    float w_lr = (float)lb->scaled_w * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE);
    float h_lr = (float)lb->scaled_h * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE);

    int32_t ix0_lut[S3_SAM3_INPUT_SIZE];
    int32_t ix1_lut[S3_SAM3_INPUT_SIZE];
    float fx_lut[S3_SAM3_INPUT_SIZE];
    int32_t *ix0p = mask_w <= S3_SAM3_INPUT_SIZE ? ix0_lut : (int32_t *)malloc((size_t)mask_w * sizeof(int32_t));
    int32_t *ix1p = mask_w <= S3_SAM3_INPUT_SIZE ? ix1_lut : (int32_t *)malloc((size_t)mask_w * sizeof(int32_t));
    float *fxp = mask_w <= S3_SAM3_INPUT_SIZE ? fx_lut : (float *)malloc((size_t)mask_w * sizeof(float));

    for (int32_t x = 0; x < mask_w; ++x) {
        float lx = x0_lr + (((float)x + 0.5f) / (float)mask_w) * w_lr - 0.5f;
        int32_t ix0 = (int32_t)floorf(lx);
        int32_t ix1 = ix0 + 1;
        float fx = lx - (float)ix0;
        if (ix0 < 0) { ix0 = 0; fx = 0.0f; }
        if (ix1 >= SAM3_LOWRES_SZ) ix1 = SAM3_LOWRES_SZ - 1;
        if (ix0 >= SAM3_LOWRES_SZ) ix0 = SAM3_LOWRES_SZ - 1;
        ix0p[x] = ix0;
        ix1p[x] = ix1;
        fxp[x] = fx;
    }

    for (int32_t y = 0; y < mask_h; ++y) {
        float ly = y0_lr + (((float)y + 0.5f) / (float)mask_h) * h_lr - 0.5f;
        int32_t iy0 = (int32_t)floorf(ly);
        int32_t iy1 = iy0 + 1;
        float fy = ly - (float)iy0;
        if (iy0 < 0) { iy0 = 0; fy = 0.0f; }
        if (iy1 >= SAM3_LOWRES_SZ) iy1 = SAM3_LOWRES_SZ - 1;
        if (iy0 >= SAM3_LOWRES_SZ) iy0 = SAM3_LOWRES_SZ - 1;

        const float *row0 = logits_288 + (size_t)iy0 * SAM3_LOWRES_SZ;
        const float *row1 = logits_288 + (size_t)iy1 * SAM3_LOWRES_SZ;
        uint8_t *dst_row = out_mask_u8 + (size_t)y * (size_t)mask_w;
        for (int32_t x = 0; x < mask_w; ++x) {
            int32_t ix0 = ix0p[x];
            int32_t ix1 = ix1p[x];
            float fx = fxp[x];
            float v0 = row0[ix0] + (row0[ix1] - row0[ix0]) * fx;
            float v1 = row1[ix0] + (row1[ix1] - row1[ix0]) * fx;
            dst_row[x] = fast_sigmoid_u8(v0 + (v1 - v0) * fy);
        }
    }

    if (ix0p != ix0_lut) free(ix0p);
    if (ix1p != ix1_lut) free(ix1p);
    if (fxp != fx_lut) free(fxp);
}

static S3Result run_concept_text_decoder(S3Sam3Engine *eng,
                                         const char *text_prompt,
                                         const S3PromptBox *opt_box,
                                         float out_logits_288[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ]) {
    if (!eng->sess_dec_static || !eng->cached_has_all9) return S3_ERR_NOT_FOUND;
    S3Result tr = encode_text_prompt(eng, text_prompt);
    if (tr != S3_OK) return tr;

    const S3Letterbox *lb = &eng->cached_lb;
    int64_t lmask_shape[2] = { 1, S3_MAX_TOKENS };
    int64_t lfeat_shape[3] = { S3_MAX_TOKENS, 1, 256 };
    int64_t box_c_shape[3] = { 1, 1, 4 };
    int64_t box_l_shape[2] = { 1, 1 };
    int64_t box_m_shape[2] = { 1, 1 };

    uint16_t box_coords_f16[4] = { 0, 0, 0, 0 };
    int64_t box_labels[1] = { 1 };
    uint8_t box_masks[1] = { 1 };
    if (opt_box && opt_box->valid) {
        float x1 = (opt_box->x1 * (float)lb->scaled_w + (float)lb->pad_x) / (float)S3_SAM3_INPUT_SIZE;
        float y1 = (opt_box->y1 * (float)lb->scaled_h + (float)lb->pad_y) / (float)S3_SAM3_INPUT_SIZE;
        float x2 = (opt_box->x2 * (float)lb->scaled_w + (float)lb->pad_x) / (float)S3_SAM3_INPUT_SIZE;
        float y2 = (opt_box->y2 * (float)lb->scaled_h + (float)lb->pad_y) / (float)S3_SAM3_INPUT_SIZE;
        box_coords_f16[0] = f32_to_f16(0.5f * (x1 + x2));
        box_coords_f16[1] = f32_to_f16(0.5f * (y1 + y2));
        box_coords_f16[2] = f32_to_f16(fabsf(x2 - x1));
        box_coords_f16[3] = f32_to_f16(fabsf(y2 - y1));
        box_masks[0] = 0;
    }

    OrtValue *v_lmask = NULL, *v_lfeat = NULL, *v_bc = NULL, *v_bl = NULL, *v_bm = NULL;
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, eng->cached_text.text_mask, S3_MAX_TOKENS,
                                             lmask_shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL, &v_lmask);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, eng->cached_text.text_memory_f16,
                                             S3_MAX_TOKENS * 256 * sizeof(uint16_t),
                                             lfeat_shape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16, &v_lfeat);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, box_coords_f16, sizeof(box_coords_f16),
                                             box_c_shape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16, &v_bc);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, box_labels, sizeof(box_labels),
                                             box_l_shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &v_bl);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, box_masks, sizeof(box_masks),
                                             box_m_shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL, &v_bm);

    const char *in_names[9] = {
        "vision_pos_enc_2", "backbone_fpn_0", "backbone_fpn_1", "backbone_fpn_2",
        "language_mask", "language_features", "box_coords", "box_labels", "box_masks"
    };
    const OrtValue *in_vals[9] = {
        eng->cached_img_outs[2], eng->cached_img_outs[3], eng->cached_img_outs[4], eng->cached_img_outs[5],
        v_lmask, v_lfeat, v_bc, v_bl, v_bm
    };
    const char *out_names[3] = { "scores", "presence", "masks" };
    OrtValue *outs[3] = { NULL, NULL, NULL };

    OrtStatus *st = eng->ort->Run(eng->sess_dec_static, NULL, in_names, in_vals, 9, out_names, 3, outs);
    eng->ort->ReleaseValue(v_lmask);
    eng->ort->ReleaseValue(v_lfeat);
    eng->ort->ReleaseValue(v_bc);
    eng->ort->ReleaseValue(v_bl);
    eng->ort->ReleaseValue(v_bm);

    if (!ort_ok(eng->ort, st, "RunDecoderStatic")) {
        for (int i = 0; i < 3; ++i) if (outs[i]) eng->ort->ReleaseValue(outs[i]);
        return S3_ERR_ORT;
    }

    uint16_t *scores_f16 = NULL;
    uint16_t *pres_f16 = NULL;
    uint16_t *masks_f16 = NULL;
    eng->ort->GetTensorMutableData(outs[0], (void **)&scores_f16);
    eng->ort->GetTensorMutableData(outs[1], (void **)&pres_f16);
    eng->ort->GetTensorMutableData(outs[2], (void **)&masks_f16);

    float presence_raw = f16_to_f32(pres_f16[0]);
    float presence_prob = sigmoidf(presence_raw);
    size_t hw = (size_t)SAM3_LOWRES_SZ * (size_t)SAM3_LOWRES_SZ;
    for (size_t i = 0; i < hw; ++i) out_logits_288[i] = -10.0f;

    int best_q = 0;
    float best_s = -1e9f;
    bool any_kept = false;
    for (int q = 0; q < SAM3_DECODER_QUERIES; ++q) {
        float sc = f16_to_f32(scores_f16[q]);
        if (sc > best_s) { best_s = sc; best_q = q; }
        float combined = sc * presence_prob;
        if (combined >= 0.30f || sc >= 0.45f) {
            any_kept = true;
            const uint16_t *qm = masks_f16 + (size_t)q * hw;
            for (size_t i = 0; i < hw; ++i) {
                float v = f16_to_f32(qm[i]);
                if (v > out_logits_288[i]) out_logits_288[i] = v;
            }
        }
    }
    if (!any_kept && best_s > 0.10f) {
        any_kept = true;
        const uint16_t *qm = masks_f16 + (size_t)best_q * hw;
        for (size_t i = 0; i < hw; ++i) out_logits_288[i] = f16_to_f32(qm[i]);
    }

    for (int i = 0; i < 3; ++i) eng->ort->ReleaseValue(outs[i]);
    return any_kept ? S3_OK : S3_ERR_NOT_FOUND;
}

static S3Result run_interactive_decoder(S3Sam3Engine *eng,
                                        const S3PromptPoint *points,
                                        size_t point_count,
                                        const S3PromptBox *box,
                                        const float *opt_mask_input_288,
                                        float out_logits_288[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ],
                                        float *out_best_iou) {
    if (!eng->sess_inst_dec) return S3_ERR_NOT_FOUND;
    const S3Letterbox *lb = &eng->cached_lb;

    size_t max_pts = point_count + (box && box->valid ? 2 : 0);
    if (max_pts == 0) return S3_ERR_INVALID_ARG;

    float pt_coords_stack[64 * 2];
    float pt_labels_stack[64];
    float *pt_coords = max_pts <= 64 ? pt_coords_stack : (float *)calloc(max_pts * 2, sizeof(float));
    float *pt_labels = max_pts <= 64 ? pt_labels_stack : (float *)calloc(max_pts, sizeof(float));
    if (!pt_coords || !pt_labels) {
        if (pt_coords != pt_coords_stack) free(pt_coords);
        if (pt_labels != pt_labels_stack) free(pt_labels);
        return S3_ERR_NOMEM;
    }

    size_t idx = 0;
    if (box && box->valid) {
        pt_coords[idx * 2 + 0] = box->x1 * (float)lb->scaled_w + (float)lb->pad_x;
        pt_coords[idx * 2 + 1] = box->y1 * (float)lb->scaled_h + (float)lb->pad_y;
        pt_labels[idx++] = 2.0f;
        pt_coords[idx * 2 + 0] = box->x2 * (float)lb->scaled_w + (float)lb->pad_x;
        pt_coords[idx * 2 + 1] = box->y2 * (float)lb->scaled_h + (float)lb->pad_y;
        pt_labels[idx++] = 3.0f;
    }
    for (size_t p = 0; p < point_count; ++p) {
        pt_coords[idx * 2 + 0] = points[p].x * (float)lb->scaled_w + (float)lb->pad_x;
        pt_coords[idx * 2 + 1] = points[p].y * (float)lb->scaled_h + (float)lb->pad_y;
        pt_labels[idx++] = (float)points[p].label;
    }

    float has_mask[1] = { opt_mask_input_288 ? 1.0f : 0.0f };
    if (opt_mask_input_288) {
        memcpy(eng->dec_mask_in_buf, opt_mask_input_288, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    } else {
        memset(eng->dec_mask_in_buf, 0, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    }

    int64_t pc_shape[3] = { 1, (int64_t)idx, 2 };
    int64_t pl_shape[2] = { 1, (int64_t)idx };
    int64_t mi_shape[4] = { 1, 1, SAM3_LOWRES_SZ, SAM3_LOWRES_SZ };
    int64_t hm_shape[1] = { 1 };

    OrtValue *v_pc = NULL, *v_pl = NULL, *v_mi = NULL, *v_hm = NULL;
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, pt_coords, idx * 2 * sizeof(float),
                                             pc_shape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &v_pc);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, pt_labels, idx * sizeof(float),
                                             pl_shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &v_pl);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, eng->dec_mask_in_buf,
                                             SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float),
                                             mi_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &v_mi);
    eng->ort->CreateTensorWithDataAsOrtValue(eng->cpu_mem, has_mask, sizeof(has_mask),
                                             hm_shape, 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &v_hm);

    OrtValue *outs[2] = { NULL, NULL };
    OrtStatus *st = NULL;
    bool used_iobind = false;
    if (eng->ib_dec_inst) {
        eng->ort->BindInput(eng->ib_dec_inst, "inst_embed", eng->cached_img_outs[6]);
        eng->ort->BindInput(eng->ib_dec_inst, "inst_feat_s0", eng->cached_img_outs[7]);
        eng->ort->BindInput(eng->ib_dec_inst, "inst_feat_s1", eng->cached_img_outs[8]);
        eng->ort->BindInput(eng->ib_dec_inst, "point_coords", v_pc);
        eng->ort->BindInput(eng->ib_dec_inst, "point_labels", v_pl);
        eng->ort->BindInput(eng->ib_dec_inst, "mask_input", v_mi);
        eng->ort->BindInput(eng->ib_dec_inst, "has_mask_input", v_hm);
        eng->ort->SynchronizeBoundInputs(eng->ib_dec_inst);
        st = eng->ort->RunWithBinding(eng->sess_inst_dec, NULL, eng->ib_dec_inst);
        if (!st) {
            st = eng->ort->SynchronizeBoundOutputs(eng->ib_dec_inst);
        }
        if (!st) {
            OrtValue **res = NULL;
            size_t rcnt = 0;
            st = eng->ort->GetBoundOutputValues(eng->ib_dec_inst, eng->allocator, &res, &rcnt);
            if (!st && rcnt >= 2) {
                outs[0] = res[0];
                outs[1] = res[1];
                for (size_t i = 2; i < rcnt; ++i) eng->ort->ReleaseValue(res[i]);
                used_iobind = true;
            }
            if (res) eng->ort->AllocatorFree(eng->allocator, res);
        }
        eng->ort->ClearBoundInputs(eng->ib_dec_inst);
    }
    if (!used_iobind && !st) {
        const char *in_names[7] = {
            "inst_embed", "inst_feat_s0", "inst_feat_s1",
            "point_coords", "point_labels", "mask_input", "has_mask_input"
        };
        const OrtValue *in_vals[7] = {
            eng->cached_img_outs[6], eng->cached_img_outs[7], eng->cached_img_outs[8],
            v_pc, v_pl, v_mi, v_hm
        };
        const char *out_names[2] = { "masks", "iou_predictions" };
        st = eng->ort->Run(eng->sess_inst_dec, NULL, in_names, in_vals, 7, out_names, 2, outs);
    }

    eng->ort->ReleaseValue(v_pc);
    eng->ort->ReleaseValue(v_pl);
    eng->ort->ReleaseValue(v_mi);
    eng->ort->ReleaseValue(v_hm);
    if (pt_coords != pt_coords_stack) free(pt_coords);
    if (pt_labels != pt_labels_stack) free(pt_labels);

    if (!ort_ok(eng->ort, st, "RunInstDecoder")) {
        if (outs[0]) eng->ort->ReleaseValue(outs[0]);
        if (outs[1]) eng->ort->ReleaseValue(outs[1]);
        return S3_ERR_ORT;
    }

    OrtTensorTypeAndShapeInfo *sinfo = NULL;
    eng->ort->GetTensorTypeAndShape(outs[0], &sinfo);
    int64_t dims[4] = { 1, 1, SAM3_LOWRES_SZ, SAM3_LOWRES_SZ };
    eng->ort->GetDimensions(sinfo, dims, 4);
    eng->ort->ReleaseTensorTypeAndShapeInfo(sinfo);

    float *masks_f32 = NULL;
    float *ious_f32 = NULL;
    eng->ort->GetTensorMutableData(outs[0], (void **)&masks_f32);
    eng->ort->GetTensorMutableData(outs[1], (void **)&ious_f32);

    int best_tok = 0;
    float best_iou = -1.0f;
    bool have_valid_tok = false;
    int num_toks = (int)dims[1];
    for (int t = 0; t < num_toks; ++t) {
        if (isfinite(ious_f32[t]) && (!have_valid_tok || ious_f32[t] > best_iou)) {
            best_iou = ious_f32[t];
            best_tok = t;
            have_valid_tok = true;
        }
    }
    eng->last_best_iou = have_valid_tok ? best_iou : 0.0f;
    if (out_best_iou) *out_best_iou = eng->last_best_iou;

    int32_t mw = (int32_t)dims[3];
    int32_t mh = (int32_t)dims[2];
    const float *chosen = masks_f32 + (size_t)best_tok * (size_t)mw * (size_t)mh;
    bool has_nan = false;
    for (int i = 0; i < mw * mh; ++i) {
        if (!isfinite(chosen[i])) { has_nan = true; break; }
    }
    if (!have_valid_tok || has_nan) {
        eng->ort->ReleaseValue(outs[0]);
        eng->ort->ReleaseValue(outs[1]);
        return S3_ERR_ORT;
    }
    if (mw == SAM3_LOWRES_SZ && mh == SAM3_LOWRES_SZ) {
        memcpy(out_logits_288, chosen, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    } else {
        for (int y = 0; y < SAM3_LOWRES_SZ; ++y) {
            int sy = (y * mh) / SAM3_LOWRES_SZ;
            for (int x = 0; x < SAM3_LOWRES_SZ; ++x) {
                int sx = (x * mw) / SAM3_LOWRES_SZ;
                out_logits_288[y * SAM3_LOWRES_SZ + x] = chosen[(size_t)sy * (size_t)mw + (size_t)sx];
            }
        }
    }

    eng->ort->ReleaseValue(outs[0]);
    eng->ort->ReleaseValue(outs[1]);
    return S3_OK;
}

S3Result s3_sam3_segment_frame(S3Sam3Engine *eng,
                               int64_t frame_idx,
                               const uint8_t *src_rgba,
                               int32_t src_w,
                               int32_t src_h,
                               const S3PromptKeyframe *kf,
                               int32_t mask_w,
                               int32_t mask_h,
                               uint8_t *out_mask_u8) {
    if (!eng || !src_rgba || !kf || !out_mask_u8 || mask_w <= 0 || mask_h <= 0) {
        return S3_ERR_INVALID_ARG;
    }
    if (!s3_sam3_is_ready(eng)) return S3_ERR_NOT_FOUND;

    bool has_text = kf->text_prompt[0] != '\0';
    bool has_visual = (kf->point_count > 0 || kf->box.valid);
    if (!has_text && !has_visual) return S3_ERR_INVALID_ARG;

    s3_mutex_lock(&eng->lock);
    S3Result r = encode_image_frame(eng, frame_idx, src_rgba, src_w, src_h, has_text);
    if (r != S3_OK) {
        s3_mutex_unlock(&eng->lock);
        return r;
    }

    float *logits_288 = eng->seg_logits_buf;
    bool have_logits = false;

    if (has_text) {
        r = run_concept_text_decoder(eng, kf->text_prompt,
                                     kf->box.valid ? &kf->box : NULL,
                                     logits_288);
        if (r == S3_OK) have_logits = true;
    }

    if (has_visual) {
        float *refined_288 = eng->seg_refined_buf;
        r = run_interactive_decoder(eng, kf->points, kf->point_count,
                                    kf->box.valid ? &kf->box : NULL,
                                    have_logits ? logits_288 : NULL,
                                    refined_288, NULL);
        if (r == S3_OK) {
            memcpy(logits_288, refined_288, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
            have_logits = true;
        }
    }

    if (!have_logits) {
        if (r == S3_ERR_NOT_FOUND && !has_visual) {
            for (size_t i = 0; i < SAM3_LOWRES_SZ * SAM3_LOWRES_SZ; ++i) logits_288[i] = -10.0f;
            have_logits = true;
        } else {
            s3_mutex_unlock(&eng->lock);
            return r != S3_OK ? r : S3_ERR_ORT;
        }
    }

    memcpy(eng->last_logits, logits_288, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    eng->has_last_logits = true;
    unletterbox_logits_to_mask(logits_288, &eng->cached_lb, mask_w, mask_h, out_mask_u8);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

static bool extract_mask_prompts(const uint8_t *mask, int32_t w, int32_t h,
                                 S3PromptBox *out_box, S3PromptPoint *out_pt,
                                 size_t *out_fg_count) {
    int32_t min_x = w, min_y = h, max_x = -1, max_y = -1;
    double sum_x = 0.0, sum_y = 0.0;
    size_t count = 0;

    for (int32_t y = 0; y < h; ++y) {
        const uint8_t *row = mask + (size_t)y * (size_t)w;
        for (int32_t x = 0; x < w; ++x) {
            if (row[x] >= 128) {
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
                sum_x += (double)x;
                sum_y += (double)y;
                count++;
            }
        }
    }
    if (out_fg_count) *out_fg_count = count;
    if (count < 16 || max_x <= min_x || max_y <= min_y) return false;

    float pad_x = 0.06f * (float)(max_x - min_x + 1) / (float)w;
    float pad_y = 0.06f * (float)(max_y - min_y + 1) / (float)h;
    out_box->x1 = (float)min_x / (float)w - pad_x;
    out_box->y1 = (float)min_y / (float)h - pad_y;
    out_box->x2 = (float)(max_x + 1) / (float)w + pad_x;
    out_box->y2 = (float)(max_y + 1) / (float)h + pad_y;
    if (out_box->x1 < 0.0f) out_box->x1 = 0.0f;
    if (out_box->y1 < 0.0f) out_box->y1 = 0.0f;
    if (out_box->x2 > 1.0f) out_box->x2 = 1.0f;
    if (out_box->y2 > 1.0f) out_box->y2 = 1.0f;
    out_box->valid = true;

    int32_t cx = (int32_t)(sum_x / (double)count);
    int32_t cy = (int32_t)(sum_y / (double)count);
    if (mask[(size_t)cy * (size_t)w + (size_t)cx] < 128) {
        cx = (min_x + max_x) / 2;
        cy = (min_y + max_y) / 2;
    }
    out_pt->x = ((float)cx + 0.5f) / (float)w;
    out_pt->y = ((float)cy + 0.5f) / (float)h;
    out_pt->label = 1;
    return true;
}

/* Compute 288x288 anti-aliased letterboxed luma grid matching SAM3_LOWRES_SZ coordinates */
static void compute_luma_288(const uint8_t *src_rgba, int32_t src_w, int32_t src_h,
                             const S3Letterbox *lb, uint8_t out_luma[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ]) {
    memset(out_luma, 0, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ);
    int32_t x0 = (int32_t)lroundf((float)lb->pad_x * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE));
    int32_t y0 = (int32_t)lroundf((float)lb->pad_y * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE));
    int32_t rw = (int32_t)lroundf((float)lb->scaled_w * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE));
    int32_t rh = (int32_t)lroundf((float)lb->scaled_h * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE));
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    if (x0 + rw > SAM3_LOWRES_SZ) rw = SAM3_LOWRES_SZ - x0;
    if (y0 + rh > SAM3_LOWRES_SZ) rh = SAM3_LOWRES_SZ - y0;

    int32_t step_x = src_w / (rw * 3);
    int32_t step_y = src_h / (rh * 3);
    if (step_x < 1) step_x = 1;
    if (step_y < 1) step_y = 1;

    for (int32_t y = 0; y < rh; ++y) {
        int32_t sy0 = (y * src_h) / rh;
        int32_t sy1 = ((y + 1) * src_h) / rh;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > src_h) sy1 = src_h;
        uint8_t *drow = out_luma + (size_t)(y0 + y) * SAM3_LOWRES_SZ + x0;
        for (int32_t x = 0; x < rw; ++x) {
            int32_t sx0 = (x * src_w) / rw;
            int32_t sx1 = ((x + 1) * src_w) / rw;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > src_w) sx1 = src_w;
            uint32_t acc = 0, cnt = 0;
            for (int32_t sy = sy0; sy < sy1; sy += step_y) {
                const uint8_t *srow = src_rgba + (size_t)sy * (size_t)src_w * 4u;
                for (int32_t sx = sx0; sx < sx1; sx += step_x) {
                    const uint8_t *px = srow + (size_t)sx * 4u;
                    acc += (uint32_t)(px[0] * 54u + px[1] * 183u + px[2] * 19u) >> 8;
                    cnt++;
                }
            }
            drow[x] = (uint8_t)(cnt > 0 ? (acc / cnt) : 0);
        }
    }
}

static float compute_roi_luma_mad(const uint8_t *la, const uint8_t *lb,
                                  int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                                  float *out_peak_block_mad) {
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= SAM3_LOWRES_SZ) x1 = SAM3_LOWRES_SZ - 1;
    if (y1 >= SAM3_LOWRES_SZ) y1 = SAM3_LOWRES_SZ - 1;
    uint64_t sum = 0;
    uint64_t cnt = 0;
    float peak_blk = 0.0f;
    for (int32_t by = y0; by <= y1; by += 16) {
        int32_t bye = by + 15; if (bye > y1) bye = y1;
        for (int32_t bx = x0; bx <= x1; bx += 16) {
            int32_t bxe = bx + 15; if (bxe > x1) bxe = x1;
            uint64_t bsum = 0, bcnt = 0;
            for (int32_t y = by; y <= bye; y += 2) {
                size_t row = (size_t)y * SAM3_LOWRES_SZ;
                for (int32_t x = bx; x <= bxe; x += 2) {
                    int d = (int)la[row + (size_t)x] - (int)lb[row + (size_t)x];
                    uint64_t ad = (uint64_t)(d < 0 ? -d : d);
                    bsum += ad;
                    bcnt++;
                }
            }
            if (bcnt > 0) {
                float bmad = (float)bsum / (float)bcnt;
                if (bmad > peak_blk) peak_blk = bmad;
                sum += bsum;
                cnt += bcnt;
            }
        }
    }
    if (out_peak_block_mad) *out_peak_block_mad = peak_blk;
    return cnt > 0 ? ((float)sum / (float)cnt) : 0.0f;
}

static float compute_logit_iou(const float *a, const float *b) {
    size_t inter = 0, uni = 0;
    for (size_t i = 0; i < SAM3_LOWRES_SZ * SAM3_LOWRES_SZ; ++i) {
        bool fa = a[i] >= 0.0f;
        bool fb = b[i] >= 0.0f;
        if (fa && fb) inter++;
        if (fa || fb) uni++;
    }
    return uni > 0 ? ((float)inter / (float)uni) : 1.0f;
}

/* Reusable optical flow pyramid scratch [up to 288x288] */
typedef struct S3FlowScratch {
    float p_src[3][SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float p_dst[3][SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float vx[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float vy[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float vx_tmp[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float vy_tmp[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float gxx[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float gxy[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float gyy[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float gxt[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float gyt[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float box_tmp[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
} S3FlowScratch;

static inline float sample_f32_bilinear(const float *img, int32_t w, int32_t h, float x, float y) {
    if (x < 0.0f) x = 0.0f;
    if (y < 0.0f) y = 0.0f;
    if (x > (float)(w - 1)) x = (float)(w - 1);
    if (y > (float)(h - 1)) y = (float)(h - 1);
    int32_t x0 = (int32_t)x;
    int32_t y0 = (int32_t)y;
    int32_t x1 = x0 + 1 < w ? x0 + 1 : x0;
    int32_t y1 = y0 + 1 < h ? y0 + 1 : y0;
    float fx = x - (float)x0;
    float fy = y - (float)y0;
    const float *r0 = img + (size_t)y0 * (size_t)w;
    const float *r1 = img + (size_t)y1 * (size_t)w;
    float v0 = r0[x0] + (r0[x1] - r0[x0]) * fx;
    float v1 = r1[x0] + (r1[x1] - r1[x0]) * fx;
    return v0 + (v1 - v0) * fy;
}

static void box_sum_roi(const float *src, float *tmp, float *dst,
                        int32_t w, int32_t h, int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1, int32_t rad) {
    int32_t ry0_p = ry0 - rad; if (ry0_p < 0) ry0_p = 0;
    int32_t ry1_p = ry1 + rad; if (ry1_p >= h) ry1_p = h - 1;
    for (int32_t y = ry0_p; y <= ry1_p; ++y) {
        const float *srow = src + (size_t)y * (size_t)w;
        float *trow = tmp + (size_t)y * (size_t)w;
        for (int32_t x = rx0; x <= rx1; ++x) {
            float acc = 0.0f;
            for (int32_t dx = -rad; dx <= rad; ++dx) {
                int32_t cx = x + dx;
                if (cx < 0) cx = 0; else if (cx >= w) cx = w - 1;
                acc += srow[cx];
            }
            trow[x] = acc;
        }
    }
    for (int32_t y = ry0; y <= ry1; ++y) {
        float *drow = dst + (size_t)y * (size_t)w;
        for (int32_t x = rx0; x <= rx1; ++x) {
            float acc = 0.0f;
            for (int32_t dy = -rad; dy <= rad; ++dy) {
                int32_t cy = y + dy;
                if (cy < 0) cy = 0; else if (cy >= h) cy = h - 1;
                acc += tmp[(size_t)cy * (size_t)w + (size_t)x];
            }
            drow[x] = acc;
        }
    }
}

/* Compute backward optical flow from luma_src -> luma_dst and backward-warp logits_src onto dst grid */
static void warp_logits_with_lk_flow(S3FlowScratch *fs,
                                      const uint8_t *luma_src,
                                      const uint8_t *luma_dst,
                                      const float *logits_src,
                                      const S3Letterbox *lb,
                                      int32_t roi_x0, int32_t roi_y0, int32_t roi_x1, int32_t roi_y1,
                                      float *out_warped) {
    const int32_t dims[3] = { SAM3_LOWRES_SZ, SAM3_LOWRES_SZ / 2, SAM3_LOWRES_SZ / 4 };
    for (size_t i = 0; i < SAM3_LOWRES_SZ * SAM3_LOWRES_SZ; ++i) {
        fs->p_src[0][i] = (float)luma_src[i];
        fs->p_dst[0][i] = (float)luma_dst[i];
    }
    for (int lvl = 1; lvl < 3; ++lvl) {
        int32_t pw = dims[lvl - 1], cw = dims[lvl];
        for (int32_t y = 0; y < cw; ++y) {
            for (int32_t x = 0; x < cw; ++x) {
                size_t i00 = (size_t)(2 * y) * (size_t)pw + (size_t)(2 * x);
                fs->p_src[lvl][(size_t)y * (size_t)cw + (size_t)x] =
                    0.25f * (fs->p_src[lvl - 1][i00] + fs->p_src[lvl - 1][i00 + 1] +
                             fs->p_src[lvl - 1][i00 + pw] + fs->p_src[lvl - 1][i00 + pw + 1]);
                fs->p_dst[lvl][(size_t)y * (size_t)cw + (size_t)x] =
                    0.25f * (fs->p_dst[lvl - 1][i00] + fs->p_dst[lvl - 1][i00 + 1] +
                             fs->p_dst[lvl - 1][i00 + pw] + fs->p_dst[lvl - 1][i00 + pw + 1]);
            }
        }
    }

    /* Active video bounds inside 288x288 letterbox so LK never tracks fake black padding borders */
    int32_t lb_x0 = lb ? (int32_t)lroundf((float)lb->pad_x * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE)) + 1 : 1;
    int32_t lb_y0 = lb ? (int32_t)lroundf((float)lb->pad_y * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE)) + 1 : 1;
    int32_t lb_x1 = lb ? (int32_t)lroundf((float)(lb->pad_x + lb->scaled_w) * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE)) - 2 : (SAM3_LOWRES_SZ - 2);
    int32_t lb_y1 = lb ? (int32_t)lroundf((float)(lb->pad_y + lb->scaled_h) * ((float)SAM3_LOWRES_SZ / (float)S3_SAM3_INPUT_SIZE)) - 2 : (SAM3_LOWRES_SZ - 2);
    if (lb_x0 < 1) lb_x0 = 1;
    if (lb_y0 < 1) lb_y0 = 1;
    if (lb_x1 > SAM3_LOWRES_SZ - 2) lb_x1 = SAM3_LOWRES_SZ - 2;
    if (lb_y1 > SAM3_LOWRES_SZ - 2) lb_y1 = SAM3_LOWRES_SZ - 2;

    memset(fs->vx, 0, sizeof(fs->vx));
    memset(fs->vy, 0, sizeof(fs->vy));

    for (int lvl = 2; lvl >= 0; --lvl) {
        int32_t w = dims[lvl];
        int32_t shift = lvl;
        int32_t min_x = (lb_x0 >> shift); if (min_x < 1) min_x = 1;
        int32_t min_y = (lb_y0 >> shift); if (min_y < 1) min_y = 1;
        int32_t max_x = (lb_x1 >> shift); if (max_x > w - 2) max_x = w - 2;
        int32_t max_y = (lb_y1 >> shift); if (max_y > w - 2) max_y = w - 2;
        int32_t rx0 = (roi_x0 >> shift) - 8; if (rx0 < min_x) rx0 = min_x;
        int32_t ry0 = (roi_y0 >> shift) - 8; if (ry0 < min_y) ry0 = min_y;
        int32_t rx1 = (roi_x1 >> shift) + 8; if (rx1 > max_x) rx1 = max_x;
        int32_t ry1 = (roi_y1 >> shift) + 8; if (ry1 > max_y) ry1 = max_y;
        if (rx1 < rx0 || ry1 < ry0) continue;

        if (lvl < 2) {
            int32_t cw = dims[lvl + 1];
            memset(fs->vx_tmp, 0, (size_t)w * (size_t)w * sizeof(float));
            memset(fs->vy_tmp, 0, (size_t)w * (size_t)w * sizeof(float));
            for (int32_t y = ry0; y <= ry1; ++y) {
                int32_t cy = y >> 1; if (cy >= cw) cy = cw - 1;
                for (int32_t x = rx0; x <= rx1; ++x) {
                    int32_t cx = x >> 1; if (cx >= cw) cx = cw - 1;
                    fs->vx_tmp[(size_t)y * (size_t)w + (size_t)x] = fs->vx[(size_t)cy * (size_t)cw + (size_t)cx] * 2.0f;
                    fs->vy_tmp[(size_t)y * (size_t)w + (size_t)x] = fs->vy[(size_t)cy * (size_t)cw + (size_t)cx] * 2.0f;
                }
            }
            memcpy(fs->vx, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));
            memcpy(fs->vy, fs->vy_tmp, (size_t)w * (size_t)w * sizeof(float));
        }

        const float *S = fs->p_src[lvl];
        const float *D = fs->p_dst[lvl];
        int iters = (lvl == 2) ? 3 : 2;
        for (int it = 0; it < iters; ++it) {
            for (int32_t y = ry0; y <= ry1; ++y) {
                for (int32_t x = rx0; x <= rx1; ++x) {
                    size_t idx = (size_t)y * (size_t)w + (size_t)x;
                    float sx = (float)x - fs->vx[idx];
                    float sy = (float)y - fs->vy[idx];
                    float sv = sample_f32_bilinear(S, w, w, sx, sy);
                    float ix = 0.5f * (sample_f32_bilinear(S, w, w, sx + 1.0f, sy) -
                                       sample_f32_bilinear(S, w, w, sx - 1.0f, sy));
                    float iy = 0.5f * (sample_f32_bilinear(S, w, w, sx, sy + 1.0f) -
                                       sample_f32_bilinear(S, w, w, sx, sy - 1.0f));
                    /* S(x - v - dv) - D(x) ~= 0 => -Ix * dv = D(x) - S(x - v), so subtract du below */
                    float it_d = sv - D[idx];
                    fs->gxx[idx] = ix * ix;
                    fs->gxy[idx] = ix * iy;
                    fs->gyy[idx] = iy * iy;
                    fs->gxt[idx] = ix * it_d;
                    fs->gyt[idx] = iy * it_d;
                }
            }
            box_sum_roi(fs->gxx, fs->box_tmp, fs->vx_tmp, w, w, rx0, ry0, rx1, ry1, 2);
            memcpy(fs->gxx, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));
            box_sum_roi(fs->gxy, fs->box_tmp, fs->vx_tmp, w, w, rx0, ry0, rx1, ry1, 2);
            memcpy(fs->gxy, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));
            box_sum_roi(fs->gyy, fs->box_tmp, fs->vx_tmp, w, w, rx0, ry0, rx1, ry1, 2);
            memcpy(fs->gyy, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));
            box_sum_roi(fs->gxt, fs->box_tmp, fs->vx_tmp, w, w, rx0, ry0, rx1, ry1, 2);
            memcpy(fs->gxt, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));
            box_sum_roi(fs->gyt, fs->box_tmp, fs->vx_tmp, w, w, rx0, ry0, rx1, ry1, 2);
            memcpy(fs->gyt, fs->vx_tmp, (size_t)w * (size_t)w * sizeof(float));

            float max_flow = 10.0f / (float)(1 << lvl);
            for (int32_t y = ry0; y <= ry1; ++y) {
                for (int32_t x = rx0; x <= rx1; ++x) {
                    size_t idx = (size_t)y * (size_t)w + (size_t)x;
                    float a11 = fs->gxx[idx] + 250.0f;
                    float a12 = fs->gxy[idx];
                    float a22 = fs->gyy[idx] + 250.0f;
                    float det = a11 * a22 - a12 * a12;
                    if (det > 100.0f) {
                        float du = (a22 * fs->gxt[idx] - a12 * fs->gyt[idx]) / det;
                        float dv = (a11 * fs->gyt[idx] - a12 * fs->gxt[idx]) / det;
                        if (du > 3.0f) du = 3.0f; else if (du < -3.0f) du = -3.0f;
                        if (dv > 3.0f) dv = 3.0f; else if (dv < -3.0f) dv = -3.0f;
                        fs->vx[idx] += du;
                        fs->vy[idx] += dv;
                        if (fs->vx[idx] > max_flow) fs->vx[idx] = max_flow;
                        else if (fs->vx[idx] < -max_flow) fs->vx[idx] = -max_flow;
                        if (fs->vy[idx] > max_flow) fs->vy[idx] = max_flow;
                        else if (fs->vy[idx] < -max_flow) fs->vy[idx] = -max_flow;
                    }
                }
            }
        }
    }

    memcpy(out_warped, logits_src, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    int32_t rx0 = roi_x0 - 8; if (rx0 < lb_x0) rx0 = lb_x0;
    int32_t ry0 = roi_y0 - 8; if (ry0 < lb_y0) ry0 = lb_y0;
    int32_t rx1 = roi_x1 + 8; if (rx1 > lb_x1) rx1 = lb_x1;
    int32_t ry1 = roi_y1 + 8; if (ry1 > lb_y1) ry1 = lb_y1;
    for (int32_t y = ry0; y <= ry1; ++y) {
        for (int32_t x = rx0; x <= rx1; ++x) {
            size_t idx = (size_t)y * SAM3_LOWRES_SZ + (size_t)x;
            float vx = fs->vx[idx];
            float vy = fs->vy[idx];
            float sx = (float)x - vx;
            float sy = (float)y - vy;
            if (sx < (float)lb_x0) sx = (float)lb_x0;
            if (sx > (float)lb_x1) sx = (float)lb_x1;
            if (sy < (float)lb_y0) sy = (float)lb_y0;
            if (sy > (float)lb_y1) sy = (float)lb_y1;
            /* Photometric error gating: reject flow where warping does not improve luma match */
            float err_id = fabsf(fs->p_dst[0][idx] - fs->p_src[0][idx]);
            float err_w = fabsf(fs->p_dst[0][idx] - sample_f32_bilinear(fs->p_src[0], SAM3_LOWRES_SZ, SAM3_LOWRES_SZ, sx, sy));
            if (err_w <= err_id + 1.0f) {
                out_warped[idx] = sample_f32_bilinear(logits_src, SAM3_LOWRES_SZ, SAM3_LOWRES_SZ, sx, sy);
            }
        }
    }
}

/* ---------------- Async Decode Prefetch & MaskCache Writer ---------------- */

typedef struct S3PrefetchSlot {
    int64_t frame_idx;
    uint8_t *rgba;
    uint8_t luma_288[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    bool valid;
} S3PrefetchSlot;

typedef struct S3PrefetchCtx {
    S3VideoDecoder *dec;
    S3Letterbox lb;
    int64_t start_frame;
    int64_t end_frame;
    int step;
    int32_t src_w;
    int32_t src_h;
    bool (*cancel_cb)(void *);
    void *userdata;

    S3PrefetchSlot slots[S3_PREFETCH_CAP];
    size_t head;
    size_t tail;
    size_t count;
    bool done;
    bool stop;
    S3Mutex lock;
    S3Cond not_empty;
    S3Cond not_full;
    HANDLE thread;
} S3PrefetchCtx;

static DWORD WINAPI prefetch_proc(LPVOID arg) {
    S3PrefetchCtx *pf = (S3PrefetchCtx *)arg;
    for (int64_t f = pf->start_frame + pf->step;
         pf->step > 0 ? (f <= pf->end_frame) : (f >= pf->end_frame);
         f += pf->step) {
        s3_mutex_lock(&pf->lock);
        while (!pf->stop && pf->count >= S3_PREFETCH_CAP) {
            s3_cond_wait(&pf->not_full, &pf->lock);
        }
        bool stopped = pf->stop || (pf->cancel_cb && pf->cancel_cb(pf->userdata));
        if (stopped) {
            pf->done = true;
            s3_cond_broadcast(&pf->not_empty);
            s3_mutex_unlock(&pf->lock);
            return 0;
        }
        size_t slot_idx = pf->tail;
        pf->tail = (pf->tail + 1) % S3_PREFETCH_CAP;
        s3_mutex_unlock(&pf->lock);

        S3PrefetchSlot *sl = &pf->slots[slot_idx];
        sl->frame_idx = f;
        sl->valid = (s3_video_dec_get_frame(pf->dec, f, sl->rgba) == S3_OK);
        if (sl->valid) {
            compute_luma_288(sl->rgba, pf->src_w, pf->src_h, &pf->lb, sl->luma_288);
        }

        s3_mutex_lock(&pf->lock);
        pf->count++;
        s3_cond_signal(&pf->not_empty);
        s3_mutex_unlock(&pf->lock);
    }
    s3_mutex_lock(&pf->lock);
    pf->done = true;
    s3_cond_broadcast(&pf->not_empty);
    s3_mutex_unlock(&pf->lock);
    return 0;
}

static bool prefetch_pop(S3PrefetchCtx *pf, S3PrefetchSlot *out_slot) {
    s3_mutex_lock(&pf->lock);
    while (pf->count == 0 && !pf->done && !pf->stop) {
        s3_cond_wait(&pf->not_empty, &pf->lock);
    }
    if (pf->count == 0) {
        s3_mutex_unlock(&pf->lock);
        return false;
    }
    S3PrefetchSlot *src = &pf->slots[pf->head];
    /* Swap pointers for zero-copy handoff */
    uint8_t *tmp_rgba = out_slot->rgba;
    out_slot->rgba = src->rgba;
    src->rgba = tmp_rgba;
    out_slot->frame_idx = src->frame_idx;
    out_slot->valid = src->valid;
    memcpy(out_slot->luma_288, src->luma_288, sizeof(out_slot->luma_288));

    pf->head = (pf->head + 1) % S3_PREFETCH_CAP;
    pf->count--;
    s3_cond_signal(&pf->not_full);
    s3_mutex_unlock(&pf->lock);
    return true;
}

typedef struct S3WriteItem {
    int64_t frame_idx;
    uint8_t *mask;
} S3WriteItem;

typedef struct S3MaskWriterCtx {
    S3MaskCache *cache;
    int32_t object_id;
    size_t mask_bytes;
    S3WriteItem items[S3_WRITE_CAP];
    size_t head;
    size_t tail;
    size_t count;
    bool stop;
    S3Mutex lock;
    S3Cond not_empty;
    S3Cond not_full;
    HANDLE thread;
} S3MaskWriterCtx;

static DWORD WINAPI mask_writer_proc(LPVOID arg) {
    S3MaskWriterCtx *mw = (S3MaskWriterCtx *)arg;
    while (true) {
        s3_mutex_lock(&mw->lock);
        while (mw->count == 0 && !mw->stop) {
            s3_cond_wait(&mw->not_empty, &mw->lock);
        }
        if (mw->count == 0 && mw->stop) {
            s3_mutex_unlock(&mw->lock);
            break;
        }
        S3WriteItem it = mw->items[mw->head];
        mw->items[mw->head].mask = NULL;
        mw->head = (mw->head + 1) % S3_WRITE_CAP;
        mw->count--;
        s3_cond_signal(&mw->not_full);
        s3_mutex_unlock(&mw->lock);

        if (it.mask) {
            s3_mask_cache_put(mw->cache, mw->object_id, it.frame_idx, it.mask);
            free(it.mask);
        }
    }
    return 0;
}

static void mask_writer_push(S3MaskWriterCtx *mw, int64_t frame_idx, const uint8_t *mask) {
    uint8_t *copy = (uint8_t *)malloc(mw->mask_bytes);
    if (!copy) {
        s3_mask_cache_put(mw->cache, mw->object_id, frame_idx, mask);
        return;
    }
    memcpy(copy, mask, mw->mask_bytes);
    s3_mutex_lock(&mw->lock);
    while (mw->count >= S3_WRITE_CAP && !mw->stop) {
        s3_cond_wait(&mw->not_full, &mw->lock);
    }
    mw->items[mw->tail].frame_idx = frame_idx;
    mw->items[mw->tail].mask = copy;
    mw->tail = (mw->tail + 1) % S3_WRITE_CAP;
    mw->count++;
    s3_cond_signal(&mw->not_empty);
    s3_mutex_unlock(&mw->lock);
}

static void find_logits_roi(const float *logits, int32_t *x0, int32_t *y0, int32_t *x1, int32_t *y1) {
    int32_t minx = SAM3_LOWRES_SZ, miny = SAM3_LOWRES_SZ, maxx = -1, maxy = -1;
    for (int32_t y = 0; y < SAM3_LOWRES_SZ; ++y) {
        const float *row = logits + (size_t)y * SAM3_LOWRES_SZ;
        for (int32_t x = 0; x < SAM3_LOWRES_SZ; ++x) {
            if (row[x] >= 0.0f) {
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
        }
    }
    if (maxx < minx) { minx = 0; miny = 0; maxx = SAM3_LOWRES_SZ - 1; maxy = SAM3_LOWRES_SZ - 1; }
    *x0 = minx; *y0 = miny; *x1 = maxx; *y1 = maxy;
}

static void run_sam3_propagate_step(S3Sam3Engine *eng,
                                    int64_t f,
                                    const uint8_t *src_rgba,
                                    int32_t src_w, int32_t src_h,
                                    int32_t mw, int32_t mh,
                                    const char *active_text,
                                    const uint8_t *prev_mask,
                                    const float *prev_logits,
                                    float *out_logits,
                                    uint8_t *out_mask,
                                    size_t *io_anchor_fg_count) {
    S3PromptBox pbox;
    S3PromptPoint ppt;
    size_t prev_fg = 0;
    bool have_vis = extract_mask_prompts(prev_mask, mw, mh, &pbox, &ppt, &prev_fg);
    if (*io_anchor_fg_count == 0 && prev_fg > 0) *io_anchor_fg_count = prev_fg;

    bool area_drift = (*io_anchor_fg_count > 0 && prev_fg > 0) &&
                      (prev_fg * 3 < *io_anchor_fg_count || prev_fg > (*io_anchor_fg_count) * 3);
    bool need_text = (!have_vis || eng->last_best_iou < 0.60f || area_drift) && active_text[0] != '\0';

    s3_mutex_lock(&eng->lock);
    S3Result er = encode_image_frame(eng, f, src_rgba, src_w, src_h, need_text);
    if (er == S3_OK) {
        float *next_logits = eng->prop_next_buf;
        bool ok = false;
        if (need_text) {
            if (run_concept_text_decoder(eng, active_text, have_vis ? &pbox : NULL, next_logits) == S3_OK) {
                ok = true;
            }
        }
        if (have_vis) {
            float *damped = eng->prop_damped_buf;
            for (size_t i = 0; i < SAM3_LOWRES_SZ * SAM3_LOWRES_SZ; ++i) {
                damped[i] = prev_logits[i] * 0.65f;
            }
            if (run_interactive_decoder(eng, &ppt, 1, &pbox,
                                        ok ? next_logits : damped,
                                        next_logits, NULL) == S3_OK) {
                ok = true;
            }
        }
        if (ok) {
            memcpy(out_logits, next_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
            unletterbox_logits_to_mask(next_logits, &eng->cached_lb, mw, mh, out_mask);
        } else {
            memcpy(out_logits, prev_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
            memcpy(out_mask, prev_mask, (size_t)mw * (size_t)mh);
        }
    }
    s3_mutex_unlock(&eng->lock);
}

typedef struct S3TrackWork {
    S3PrefetchSlot win[8];
    float warp_a[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float warp_b[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float blend_logits[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float mid_logits[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    uint8_t prev_luma[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float prev_logits[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
    float key_logits[SAM3_LOWRES_SZ * SAM3_LOWRES_SZ];
} S3TrackWork;

static S3Result track_direction(S3Sam3Engine *eng,
                                S3VideoDecoder *dec,
                                S3MaskCache *cache,
                                const S3ObjectDef *obj,
                                int64_t start_frame,
                                int64_t end_frame,
                                int step,
                                int32_t max_stride,
                                const uint8_t *anchor_mask,
                                const float *anchor_logits,
                                const uint8_t *anchor_luma,
                                int64_t *done_counter,
                                int64_t total_steps,
                                S3TrackProgressCb progress_cb,
                                bool (*cancel_cb)(void *),
                                void *userdata) {
    const S3VideoInfo *inf = s3_video_dec_info(dec);
    int32_t mw = s3_mask_cache_width(cache);
    int32_t mh = s3_mask_cache_height(cache);
    size_t rgba_bytes = (size_t)inf->width * (size_t)inf->height * 4u;
    size_t mask_bytes = (size_t)mw * (size_t)mh;
    if (max_stride < 1) max_stride = 1;
    if (max_stride > 8) max_stride = 8;

    S3PrefetchCtx *pf = (S3PrefetchCtx *)calloc(1, sizeof(S3PrefetchCtx));
    S3MaskWriterCtx *mwr = (S3MaskWriterCtx *)calloc(1, sizeof(S3MaskWriterCtx));
    S3FlowScratch *fs = max_stride > 1 ? (S3FlowScratch *)calloc(1, sizeof(S3FlowScratch)) : NULL;
    S3TrackWork *tw = (S3TrackWork *)calloc(1, sizeof(S3TrackWork));
    uint8_t *prev_mask = (uint8_t *)malloc(mask_bytes);
    uint8_t *cur_mask = (uint8_t *)malloc(mask_bytes);
    if (!pf || !mwr || (max_stride > 1 && !fs) || !tw || !prev_mask || !cur_mask) {
        free(pf); free(mwr); free(fs); free(tw); free(prev_mask); free(cur_mask);
        return S3_ERR_NOMEM;
    }

    /* Init prefetch thread */
    pf->dec = dec;
    pf->lb = compute_letterbox(inf->width, inf->height);
    pf->start_frame = start_frame;
    pf->end_frame = end_frame;
    pf->step = step;
    pf->src_w = inf->width;
    pf->src_h = inf->height;
    pf->cancel_cb = cancel_cb;
    pf->userdata = userdata;
    s3_mutex_init(&pf->lock);
    s3_cond_init(&pf->not_empty);
    s3_cond_init(&pf->not_full);
    for (int i = 0; i < S3_PREFETCH_CAP; ++i) {
        pf->slots[i].rgba = (uint8_t *)malloc(rgba_bytes);
    }
    pf->thread = CreateThread(NULL, 0, prefetch_proc, pf, 0, NULL);

    /* Init async mask writer thread */
    mwr->cache = cache;
    mwr->object_id = obj->object_id;
    mwr->mask_bytes = mask_bytes;
    s3_mutex_init(&mwr->lock);
    s3_cond_init(&mwr->not_empty);
    s3_cond_init(&mwr->not_full);
    mwr->thread = CreateThread(NULL, 0, mask_writer_proc, mwr, 0, NULL);

    /* Batch buffer for adaptive keyframe window */
    int win_alloc = max_stride > 1 ? max_stride : 1;
    for (int i = 0; i < win_alloc; ++i) tw->win[i].rgba = (uint8_t *)malloc(rgba_bytes);

    memcpy(prev_mask, anchor_mask, mask_bytes);
    memcpy(tw->prev_logits, anchor_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    memcpy(tw->prev_luma, anchor_luma, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ);

    const S3PromptKeyframe *anchor_kf = s3_object_find_keyframe(obj, start_frame);
    const char *active_text = (anchor_kf && anchor_kf->text_prompt[0]) ? anchor_kf->text_prompt : "";
    size_t anchor_fg = 0;
    eng->last_best_iou = 1.0f;

    S3Result res = S3_OK;
    while (true) {
        if (cancel_cb && cancel_cb(userdata)) {
            res = S3_ERR_CANCELLED;
            break;
        }

        if (max_stride <= 1) {
            if (!prefetch_pop(pf, &tw->win[0])) break;
            if (!tw->win[0].valid) {
                (*done_counter)++;
                if (progress_cb) progress_cb(*done_counter, total_steps, tw->win[0].frame_idx, userdata);
                continue;
            }
            int64_t f = tw->win[0].frame_idx;
            const S3PromptKeyframe *kf = s3_object_find_keyframe(obj, f);
            if (kf && (kf->text_prompt[0] || kf->point_count > 0 || kf->box.valid)) {
                if (s3_sam3_segment_frame(eng, f, tw->win[0].rgba, inf->width, inf->height, kf, mw, mh, cur_mask) == S3_OK) {
                    memcpy(tw->prev_logits, eng->last_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
                    memcpy(prev_mask, cur_mask, mask_bytes);
                    mask_writer_push(mwr, f, cur_mask);
                    if (kf->text_prompt[0]) active_text = kf->text_prompt;
                }
            } else {
                run_sam3_propagate_step(eng, f, tw->win[0].rgba, inf->width, inf->height, mw, mh,
                                        active_text, prev_mask, tw->prev_logits, tw->key_logits, cur_mask, &anchor_fg);
                memcpy(tw->prev_logits, tw->key_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
                memcpy(prev_mask, cur_mask, mask_bytes);
                mask_writer_push(mwr, f, cur_mask);
            }
            (*done_counter)++;
            if (progress_cb) progress_cb(*done_counter, total_steps, f, userdata);
            continue;
        }

        /* Adaptive keyframe window of up to max_stride frames */
        int win_len = 0;
        int32_t rx0 = 0, ry0 = 0, rx1 = SAM3_LOWRES_SZ - 1, ry1 = SAM3_LOWRES_SZ - 1;
        find_logits_roi(tw->prev_logits, &rx0, &ry0, &rx1, &ry1);

        while (win_len < max_stride) {
            if (!prefetch_pop(pf, &tw->win[win_len])) break;
            int64_t f = tw->win[win_len].frame_idx;
            win_len++;

            const S3PromptKeyframe *kf = s3_object_find_keyframe(obj, f);
            if (kf && (kf->text_prompt[0] || kf->point_count > 0 || kf->box.valid)) {
                break; /* Stop window at user prompt keyframe */
            }
            if (tw->win[win_len - 1].valid && win_len >= 1) {
                float peak_mad = 0.0f;
                float mad = compute_roi_luma_mad(tw->prev_luma, tw->win[win_len - 1].luma_288,
                                                 rx0 - 16, ry0 - 16, rx1 + 16, ry1 + 16, &peak_mad);
                if (mad > 15.0f || peak_mad > 52.0f) break; /* Fast motion / cut / extreme limb sweep */
            }
        }
        if (win_len == 0) break;

        int end_i = win_len - 1;
        S3PrefetchSlot *kf_sl = &tw->win[end_i];
        int64_t f_b = kf_sl->frame_idx;
        const S3PromptKeyframe *user_kf = s3_object_find_keyframe(obj, f_b);

        if (kf_sl->valid) {
            if (user_kf && (user_kf->text_prompt[0] || user_kf->point_count > 0 || user_kf->box.valid)) {
                s3_sam3_segment_frame(eng, f_b, kf_sl->rgba, inf->width, inf->height, user_kf, mw, mh, cur_mask);
                memcpy(tw->key_logits, eng->last_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
                if (user_kf->text_prompt[0]) active_text = user_kf->text_prompt;
            } else {
                run_sam3_propagate_step(eng, f_b, kf_sl->rgba, inf->width, inf->height, mw, mh,
                                        active_text, prev_mask, tw->prev_logits, tw->key_logits, cur_mask, &anchor_fg);
            }
        } else {
            memcpy(tw->key_logits, tw->prev_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
            memcpy(cur_mask, prev_mask, mask_bytes);
        }

        /* Auto-bisect if shape/limb movement occurred across a multi-frame stride */
        int mid_i = -1;
        if (win_len >= 3 && kf_sl->valid && compute_logit_iou(tw->prev_logits, tw->key_logits) < 0.85f) {
            mid_i = win_len / 2 - 1;
            if (mid_i >= 0 && mid_i < end_i && tw->win[mid_i].valid) {
                uint8_t *tmp_m = (uint8_t *)malloc(mask_bytes);
                if (tmp_m) {
                    run_sam3_propagate_step(eng, tw->win[mid_i].frame_idx, tw->win[mid_i].rgba,
                                            inf->width, inf->height, mw, mh,
                                            active_text, prev_mask, tw->prev_logits, tw->mid_logits, tmp_m, &anchor_fg);
                    mask_writer_push(mwr, tw->win[mid_i].frame_idx, tmp_m);
                    free(tmp_m);
                } else {
                    mid_i = -1;
                }
            } else {
                mid_i = -1;
            }
        }

        /* Interpolate intermediate frames using bidirectional Lucas-Kanade optical flow */
        int32_t bx0 = 0, by0 = 0, bx1 = SAM3_LOWRES_SZ - 1, by1 = SAM3_LOWRES_SZ - 1;
        find_logits_roi(tw->key_logits, &bx0, &by0, &bx1, &by1);
        int32_t ux0 = rx0 < bx0 ? rx0 : bx0;
        int32_t uy0 = ry0 < by0 ? ry0 : by0;
        int32_t ux1 = rx1 > bx1 ? rx1 : bx1;
        int32_t uy1 = ry1 > by1 ? ry1 : by1;
        if (mid_i >= 0) {
            int32_t mx0 = 0, my0 = 0, mx1 = SAM3_LOWRES_SZ - 1, my1 = SAM3_LOWRES_SZ - 1;
            find_logits_roi(tw->mid_logits, &mx0, &my0, &mx1, &my1);
            if (mx0 < ux0) ux0 = mx0;
            if (my0 < uy0) uy0 = my0;
            if (mx1 > ux1) ux1 = mx1;
            if (my1 > uy1) uy1 = my1;
        }

        for (int i = 0; i < end_i; ++i) {
            if (i == mid_i) {
                (*done_counter)++;
                if (progress_cb) progress_cb(*done_counter, total_steps, tw->win[i].frame_idx, userdata);
                continue;
            }
            if (tw->win[i].valid) {
                const uint8_t *l_a = (mid_i >= 0 && i > mid_i) ? tw->win[mid_i].luma_288 : tw->prev_luma;
                const float *log_a = (mid_i >= 0 && i > mid_i) ? tw->mid_logits : tw->prev_logits;
                const uint8_t *l_b = (mid_i >= 0 && i < mid_i) ? tw->win[mid_i].luma_288 : kf_sl->luma_288;
                const float *log_b = (mid_i >= 0 && i < mid_i) ? tw->mid_logits : tw->key_logits;
                int span_start = (mid_i >= 0 && i > mid_i) ? mid_i : -1;
                int span_end = (mid_i >= 0 && i < mid_i) ? mid_i : end_i;
                float t = (float)(i - span_start) / (float)(span_end - span_start);

                warp_logits_with_lk_flow(fs, l_a, tw->win[i].luma_288, log_a, &pf->lb, ux0, uy0, ux1, uy1, tw->warp_a);
                warp_logits_with_lk_flow(fs, l_b, tw->win[i].luma_288, log_b, &pf->lb, ux0, uy0, ux1, uy1, tw->warp_b);
                float omt = 1.0f - t;
                for (size_t p = 0; p < SAM3_LOWRES_SZ * SAM3_LOWRES_SZ; ++p) {
                    /* Clamp symmetrically before linear blend so asymmetric -85 bg logits never erode +25 fg edges */
                    float va = tw->warp_a[p]; if (va > 8.0f) va = 8.0f; else if (va < -8.0f) va = -8.0f;
                    float vb = tw->warp_b[p]; if (vb > 8.0f) vb = 8.0f; else if (vb < -8.0f) vb = -8.0f;
                    tw->blend_logits[p] = omt * va + t * vb;
                }
                uint8_t *interp_m = (uint8_t *)malloc(mask_bytes);
                if (interp_m) {
                    unletterbox_logits_to_mask(tw->blend_logits, &pf->lb, mw, mh, interp_m);
                    mask_writer_push(mwr, tw->win[i].frame_idx, interp_m);
                    free(interp_m);
                }
            }
            (*done_counter)++;
            if (progress_cb) progress_cb(*done_counter, total_steps, tw->win[i].frame_idx, userdata);
        }

        if (kf_sl->valid) {
            mask_writer_push(mwr, f_b, cur_mask);
            memcpy(prev_mask, cur_mask, mask_bytes);
            memcpy(tw->prev_logits, tw->key_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
            memcpy(tw->prev_luma, kf_sl->luma_288, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ);
        }
        (*done_counter)++;
        if (progress_cb) progress_cb(*done_counter, total_steps, f_b, userdata);
    }

    /* Stop prefetch & flush async writer */
    s3_mutex_lock(&pf->lock);
    pf->stop = true;
    s3_cond_broadcast(&pf->not_full);
    s3_cond_broadcast(&pf->not_empty);
    s3_mutex_unlock(&pf->lock);
    if (pf->thread) { WaitForSingleObject(pf->thread, INFINITE); CloseHandle(pf->thread); }
    for (int i = 0; i < S3_PREFETCH_CAP; ++i) free(pf->slots[i].rgba);
    s3_mutex_destroy(&pf->lock);
    free(pf);

    s3_mutex_lock(&mwr->lock);
    mwr->stop = true;
    s3_cond_broadcast(&mwr->not_empty);
    s3_cond_broadcast(&mwr->not_full);
    s3_mutex_unlock(&mwr->lock);
    if (mwr->thread) { WaitForSingleObject(mwr->thread, INFINITE); CloseHandle(mwr->thread); }
    for (size_t i = 0; i < S3_WRITE_CAP; ++i) free(mwr->items[i].mask);
    s3_mutex_destroy(&mwr->lock);
    free(mwr);

    for (int i = 0; i < win_alloc; ++i) free(tw->win[i].rgba);
    free(tw);
    free(fs);
    free(prev_mask);
    free(cur_mask);
    return res;
}

S3Result s3_sam3_track_object_ex(S3Sam3Engine *eng,
                                 S3VideoDecoder *dec,
                                 S3MaskCache *cache,
                                 const S3ObjectDef *obj,
                                 int64_t anchor_frame,
                                 bool track_forward,
                                 bool track_backward,
                                 int32_t max_keyframe_stride,
                                 S3TrackProgressCb progress_cb,
                                 bool (*cancel_cb)(void *),
                                 void *userdata) {
    if (!eng || !dec || !cache || !obj) return S3_ERR_INVALID_ARG;
    if (!s3_sam3_is_ready(eng)) return S3_ERR_NOT_FOUND;

    const S3VideoInfo *inf = s3_video_dec_info(dec);
    if (!inf || anchor_frame < 0 || anchor_frame >= inf->frame_count) return S3_ERR_INVALID_ARG;

    const S3PromptKeyframe *kf = s3_object_find_keyframe(obj, anchor_frame);
    if (!kf) return S3_ERR_INVALID_ARG;

    int32_t mw = s3_mask_cache_width(cache);
    int32_t mh = s3_mask_cache_height(cache);

    uint8_t *src_rgba = (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height * 4u);
    uint8_t *anchor_mask = (uint8_t *)malloc((size_t)mw * (size_t)mh);
    float *anchor_logits = (float *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));
    uint8_t *anchor_luma = (uint8_t *)malloc(SAM3_LOWRES_SZ * SAM3_LOWRES_SZ);
    if (!src_rgba || !anchor_mask || !anchor_logits || !anchor_luma) {
        free(src_rgba); free(anchor_mask); free(anchor_logits); free(anchor_luma);
        return S3_ERR_NOMEM;
    }

    S3Result r = s3_video_dec_get_frame(dec, anchor_frame, src_rgba);
    if (r == S3_OK) {
        S3Letterbox lb = compute_letterbox(inf->width, inf->height);
        compute_luma_288(src_rgba, inf->width, inf->height, &lb, anchor_luma);
        r = s3_sam3_segment_frame(eng, anchor_frame, src_rgba, inf->width, inf->height,
                                  kf, mw, mh, anchor_mask);
    }
    free(src_rgba);
    if (r != S3_OK) {
        free(anchor_mask);
        free(anchor_logits);
        free(anchor_luma);
        return r;
    }

    s3_mask_cache_put(cache, obj->object_id, anchor_frame, anchor_mask);
    memcpy(anchor_logits, eng->last_logits, SAM3_LOWRES_SZ * SAM3_LOWRES_SZ * sizeof(float));

    int64_t total_steps = 1 +
        (track_forward ? (inf->frame_count - 1 - anchor_frame) : 0) +
        (track_backward ? anchor_frame : 0);
    int64_t done = 1;
    if (progress_cb) progress_cb(done, total_steps, anchor_frame, userdata);

    if (track_forward && anchor_frame + 1 < inf->frame_count) {
        r = track_direction(eng, dec, cache, obj, anchor_frame, inf->frame_count - 1, +1,
                            max_keyframe_stride, anchor_mask, anchor_logits, anchor_luma,
                            &done, total_steps, progress_cb, cancel_cb, userdata);
    }
    if (r == S3_OK && track_backward && anchor_frame > 0) {
        r = track_direction(eng, dec, cache, obj, anchor_frame, 0, -1,
                            max_keyframe_stride, anchor_mask, anchor_logits, anchor_luma,
                            &done, total_steps, progress_cb, cancel_cb, userdata);
    }

    free(anchor_mask);
    free(anchor_logits);
    free(anchor_luma);
    return r;
}

S3Result s3_sam3_track_object(S3Sam3Engine *eng,
                              S3VideoDecoder *dec,
                              S3MaskCache *cache,
                              const S3ObjectDef *obj,
                              int64_t anchor_frame,
                              bool track_forward,
                              bool track_backward,
                              S3TrackProgressCb progress_cb,
                              bool (*cancel_cb)(void *),
                              void *userdata) {
    return s3_sam3_track_object_ex(eng, dec, cache, obj, anchor_frame,
                                   track_forward, track_backward, 4,
                                   progress_cb, cancel_cb, userdata);
}
