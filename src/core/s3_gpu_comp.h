#ifndef S3_GPU_COMP_H
#define S3_GPU_COMP_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3GpuComp S3GpuComp;

/* Create an offscreen Direct3D 11 shader compositor for fast GPU video export.
 * Loads shaders from shaders_dir (or executable directory's shaders/ folder). */
S3Result s3_gpu_comp_create(const char *shaders_dir, S3GpuComp **out_gpu);
void s3_gpu_comp_destroy(S3GpuComp *gpu);

/* Render guided edge refinement + despill + background composite + aspect scaling on GPU
 * and read back out_scaled_rgba [enc_w * enc_h * 4].
 * If out_refined_alpha_u8 != NULL, also reads back refined [src_w * src_h] alpha. */
S3Result s3_gpu_comp_process_frame(S3GpuComp *gpu,
                                   const uint8_t *src_rgba,
                                   int32_t src_w,
                                   int32_t src_h,
                                   const uint8_t *mask_u8,
                                   int32_t mask_w,
                                   int32_t mask_h,
                                   const S3BgConfig *bg,
                                   const S3EdgeConfig *edge,
                                   const uint8_t *bg_media_rgba,
                                   int32_t bg_media_w,
                                   int32_t bg_media_h,
                                   bool bg_media_changed,
                                   int32_t out_w,
                                   int32_t out_h,
                                   int32_t enc_w,
                                   int32_t enc_h,
                                   S3AspectMode aspect_mode,
                                   bool stacked_matte,
                                   bool has_prev_mask,
                                   uint8_t *out_scaled_rgba);

#ifdef __cplusplus
}
#endif

#endif /* S3_GPU_COMP_H */
