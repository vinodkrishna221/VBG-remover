#ifndef S3_SAM3_ORT_H
#define S3_SAM3_ORT_H

#include "s3_mask_cache.h"
#include "s3_types.h"
#include "s3_video_dec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3Sam3Engine S3Sam3Engine;

typedef struct S3VramStats {
    uint64_t used_bytes;
    uint64_t budget_bytes;
    bool dxgi_valid;
} S3VramStats;

typedef void (*S3TrackProgressCb)(int64_t completed_frames,
                                  int64_t total_frames,
                                  int64_t last_frame_idx,
                                  void *userdata);

/* Query live DXGI adapter VRAM usage & budget (device 0 / high-perf GPU). */
S3VramStats s3_query_vram_stats(void);

/* Compute proportional canonical mask dimensions (longest side <= 1008, matching source aspect). */
void s3_compute_canonical_mask_dims(int32_t src_w, int32_t src_h,
                                    int32_t *out_mask_w, int32_t *out_mask_h);

/* Initialize SAM 3 DirectML inference engine from models_dir (containing *.onnx + tokenizer.json). */
S3Result s3_sam3_create(const char *models_dir,
                        bool use_directml,
                        int32_t memory_bank_size,
                        S3Sam3Engine **out_engine);

void s3_sam3_destroy(S3Sam3Engine *eng);

bool s3_sam3_is_ready(const S3Sam3Engine *eng);
const char *s3_sam3_backend_name(const S3Sam3Engine *eng);

/* Run segmentation on a single frame using prompt keyframe (text + points + box).
 * Caches image embeddings for frame_idx so interactive click refinements reuse backbone features.
 * out_mask_u8 must hold mask_w * mask_h bytes. */
S3Result s3_sam3_segment_frame(S3Sam3Engine *eng,
                               int64_t frame_idx,
                               const uint8_t *src_rgba,
                               int32_t src_w,
                               int32_t src_h,
                               const S3PromptKeyframe *kf,
                               int32_t mask_w,
                               int32_t mask_h,
                               uint8_t *out_mask_u8);

/* Track an object from anchor_frame forward and/or backward, writing masks to MaskCache. */
S3Result s3_sam3_track_object(S3Sam3Engine *eng,
                              S3VideoDecoder *dec,
                              S3MaskCache *cache,
                              const S3ObjectDef *obj,
                              int64_t anchor_frame,
                              bool track_forward,
                              bool track_backward,
                              S3TrackProgressCb progress_cb,
                              bool (*cancel_cb)(void *),
                              void *userdata);

/* Extended tracker supporting adaptive keyframe stride (1 = every frame, 2..8 = SAM3 keyframes + optical flow). */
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
                                 void *userdata);

#ifdef __cplusplus
}
#endif

#endif /* S3_SAM3_ORT_H */
