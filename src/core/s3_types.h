#ifndef S3_TYPES_H
#define S3_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define S3_MAX_PATH_UTF8   1024
#define S3_MAX_OBJECTS     16
#define S3_MAX_PROMPT_TEXT 512
#define S3_SAM3_INPUT_SIZE 1008
#define S3_MAX_TOKENS      32

typedef enum S3Result {
    S3_OK = 0,
    S3_ERR_INVALID_ARG = -1,
    S3_ERR_NOMEM       = -2,
    S3_ERR_IO          = -3,
    S3_ERR_FFMPEG      = -4,
    S3_ERR_ORT         = -5,
    S3_ERR_NOT_FOUND   = -6,
    S3_ERR_CANCELLED   = -7,
    S3_ERR_VRAM_LIMIT  = -8,
    S3_ERR_UNSUPPORTED = -9
} S3Result;

const char *s3_result_str(S3Result r);

/* Lightweight C11 Win32 synchronization primitives */
typedef struct S3Mutex {
    CRITICAL_SECTION cs;
    bool initialized;
} S3Mutex;

typedef struct S3Cond {
    CONDITION_VARIABLE cv;
} S3Cond;

void s3_mutex_init(S3Mutex *m);
void s3_mutex_destroy(S3Mutex *m);
void s3_mutex_lock(S3Mutex *m);
void s3_mutex_unlock(S3Mutex *m);
void s3_cond_init(S3Cond *c);
void s3_cond_wait(S3Cond *c, S3Mutex *m);
bool s3_cond_wait_ms(S3Cond *c, S3Mutex *m, uint32_t timeout_ms);
void s3_cond_signal(S3Cond *c);
void s3_cond_broadcast(S3Cond *c);

/* UTF-8 <-> UTF-16 Windows path helpers */
int s3_utf8_to_wide(const char *utf8, wchar_t *wide_out, int wide_cap);
int s3_wide_to_utf8(const wchar_t *wide, char *utf8_out, int utf8_cap);
bool s3_file_exists(const char *utf8_path);
S3Result s3_mkdir_recursive(const char *utf8_dir);

/* Prompt & Object definitions */
typedef struct S3PromptPoint {
    float x;       /* normalized [0..1] in display coordinates */
    float y;       /* normalized [0..1] in display coordinates */
    int32_t label; /* 1 = positive foreground, 0 = negative background */
} S3PromptPoint;

typedef struct S3PromptBox {
    float x1;
    float y1;
    float x2;
    float y2;
    bool valid;
} S3PromptBox;

typedef struct S3PromptKeyframe {
    int64_t frame_idx;
    char text_prompt[S3_MAX_PROMPT_TEXT];
    S3PromptPoint *points;
    size_t point_count;
    size_t point_cap;
    S3PromptBox box;
} S3PromptKeyframe;

typedef struct S3ObjectDef {
    int32_t object_id;     /* 1..S3_MAX_OBJECTS */
    char name[64];
    uint32_t color_rgba;   /* 0xRRGGBBAA per DESIGN_SYSTEM.md */
    bool enabled;
    S3PromptKeyframe *keyframes;
    size_t keyframe_count;
    size_t keyframe_cap;
} S3ObjectDef;

/* Background & Edge Refinement configuration */
typedef enum S3BgMode {
    S3_BG_TRANSPARENT = 0,
    S3_BG_SOLID_COLOR = 1,
    S3_BG_BLUR_BOKEH  = 2,
    S3_BG_CUSTOM_MEDIA = 3,
    S3_BG_INVERT_OBJECT = 4
} S3BgMode;

typedef enum S3MediaFitMode {
    S3_FIT_COVER = 0,
    S3_FIT_CONTAIN = 1,
    S3_FIT_STRETCH = 2
} S3MediaFitMode;

typedef struct S3BgConfig {
    S3BgMode mode;
    float solid_rgba[4];      /* linear or sRGB [0..1], default green #00FF00 */
    float blur_radius;        /* 0..64 px */
    float bg_desaturate;      /* 0..1 */
    float bg_dim;             /* 0..1 */
    bool invert_mask;
    char media_path[S3_MAX_PATH_UTF8];
    S3MediaFitMode media_fit;
    bool media_loop;
} S3BgConfig;

typedef struct S3EdgeConfig {
    int32_t guided_radius;    /* 1..16 px */
    float guided_eps;         /* 0.0001..0.05 */
    float erode_dilate_px;    /* -10..+10 px */
    float feather_px;         /* 0..25 px */
    float despill_strength;   /* 0..1 */
    float temporal_smooth;    /* 0..0.9 */
    bool ai_hair_matting;     /* optional Tier-2 ViTMatte pass */
    int32_t trimap_band_px;   /* default 12 px */
} S3EdgeConfig;

typedef enum S3AudioMode {
    S3_AUDIO_KEEP_SOURCE = 0,
    S3_AUDIO_USE_BG      = 1,
    S3_AUDIO_MIX_BOTH    = 2,
    S3_AUDIO_MUTE        = 3
} S3AudioMode;

typedef struct S3AudioConfig {
    S3AudioMode mode;
    float source_gain_db;
    float bg_gain_db;
} S3AudioConfig;

/* Video info & PTS frame index */
typedef struct S3FrameEntry {
    int64_t pts_us;
    int64_t dts_us;
    int64_t duration_us;
    int64_t stream_pts;
    uint8_t is_keyframe;
} S3FrameEntry;

typedef struct S3VideoInfo {
    char path[S3_MAX_PATH_UTF8];
    int32_t width;
    int32_t height;
    int64_t frame_count;
    int32_t fps_num;
    int32_t fps_den;
    int64_t duration_us;
    bool is_vfr;
    bool is_hdr;
    bool has_audio;
    int32_t rotation_deg;
    char codec_name[64];
    char pix_fmt_name[64];
} S3VideoInfo;

/* Export configuration */
typedef enum S3ExportCodec {
    S3_CODEC_H264_NVENC = 0,
    S3_CODEC_HEVC_NVENC = 1,
    S3_CODEC_AV1_NVENC  = 2,
    S3_CODEC_PRORES_4444 = 3,
    S3_CODEC_PRORES_422_HQ = 4,
    S3_CODEC_VP9_ALPHA  = 5,
    S3_CODEC_FFV1_ALPHA = 6,
    S3_CODEC_PNG_SEQ    = 7,
    S3_CODEC_EXR_SEQ    = 8,
    S3_CODEC_WEBP_ANIM  = 9,
    S3_CODEC_GIF        = 10,
    S3_CODEC_STACKED_MATTE = 11
} S3ExportCodec;

typedef enum S3AspectMode {
    S3_ASPECT_FIT     = 0,
    S3_ASPECT_FILL    = 1,
    S3_ASPECT_STRETCH = 2,
    S3_ASPECT_PAD     = 3
} S3AspectMode;

typedef enum S3FpsResampleMode {
    S3_FPS_DROP_DUP     = 0,
    S3_FPS_BLEND        = 1,
    S3_FPS_MINTERPOLATE = 2
} S3FpsResampleMode;

typedef enum S3QualityMode {
    S3_QUALITY_CRF = 0,
    S3_QUALITY_BITRATE = 1
} S3QualityMode;

typedef struct S3ExportConfig {
    char output_path[S3_MAX_PATH_UTF8];
    S3ExportCodec codec;
    int32_t target_width;     /* 0 = match source */
    int32_t target_height;    /* 0 = match source */
    S3AspectMode aspect_mode;
    int32_t target_fps_num;   /* 0 = match source */
    int32_t target_fps_den;   /* 1 if integer */
    S3FpsResampleMode fps_mode;
    S3QualityMode quality_mode;
    int32_t crf_or_cq;        /* default 18 */
    int32_t bitrate_kbps;     /* e.g., 16000 */
    int32_t speed_preset;     /* 0=fast, 1=balanced, 2=high quality */
    int64_t trim_in_frame;    /* 0 default */
    int64_t trim_out_frame;   /* -1 = end of clip */
    S3BgConfig bg;
    S3EdgeConfig edge;
    S3AudioConfig audio;
} S3ExportConfig;

#ifdef __cplusplus
}
#endif

#endif /* S3_TYPES_H */
