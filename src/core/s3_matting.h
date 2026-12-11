#ifndef S3_MATTING_H
#define S3_MATTING_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3MattingContext S3MattingContext;

S3Result s3_matting_create(const char *vitmatte_onnx_path,
                           bool use_directml,
                           S3MattingContext **out_ctx);

void s3_matting_destroy(S3MattingContext *ctx);

/* Generate 3-class trimap from binary/soft mask and refine unknown boundary pixels via ViTMatte.
 * Falls back cleanly to original alpha if ViTMatte model isn't loaded. */
S3Result s3_matting_refine(S3MattingContext *ctx,
                           const uint8_t *src_rgba,
                           int32_t w,
                           int32_t h,
                           const uint8_t *coarse_alpha_u8,
                           int32_t trimap_band_px,
                           uint8_t *out_refined_u8);

#ifdef __cplusplus
}
#endif

#endif /* S3_MATTING_H */
