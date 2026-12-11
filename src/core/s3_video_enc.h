#ifndef S3_VIDEO_ENC_H
#define S3_VIDEO_ENC_H

#include "s3_mask_cache.h"
#include "s3_types.h"
#include "s3_video_dec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3MattingContext S3MattingContext;

typedef void (*S3ExportProgressCb)(int64_t current_frame,
                                   int64_t total_frames,
                                   double fps_rate,
                                   void *userdata);

typedef bool (*S3CancelCheckCb)(void *userdata);

/* Pre-flight validation before starting export.
 * Adjusts out_effective_w / out_effective_h for 4:2:0 even alignment and populates err_buf on failure. */
S3Result s3_export_preflight(const S3VideoInfo *src_info,
                             const S3ExportConfig *cfg,
                             int32_t *out_effective_w,
                             int32_t *out_effective_h,
                             char *err_buf,
                             size_t err_cap);

/* Composite a single frame + edge refinement + background replacement on CPU (RGBA8 out).
 * Used both by headless export and automated verification tests. */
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
                                uint8_t *out_refined_alpha_u8);

/* Execute full export pipeline (decode -> composite -> aspect scale -> FPS filter -> encode + audio). */
S3Result s3_export_run(S3VideoDecoder *src_dec,
                       S3MaskCache *mask_cache,
                       const int32_t *enabled_obj_ids,
                       size_t enabled_obj_count,
                       S3MattingContext *opt_matting,
                       const S3ExportConfig *cfg,
                       S3ExportProgressCb progress_cb,
                       S3CancelCheckCb cancel_cb,
                       void *userdata);

const char *s3_export_codec_name(S3ExportCodec c);
bool s3_export_codec_supports_alpha(S3ExportCodec c);
bool s3_export_codec_requires_even_dims(S3ExportCodec c);

#ifdef __cplusplus
}
#endif

#endif /* S3_VIDEO_ENC_H */
