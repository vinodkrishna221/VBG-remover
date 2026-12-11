#ifndef S3_MASK_CACHE_H
#define S3_MASK_CACHE_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3MaskCache S3MaskCache;

/* Create/open a mask cache for a clip of canonical dimensions (mask_w x mask_h). */
S3MaskCache *s3_mask_cache_create(const char *cache_dir,
                                  int32_t mask_w,
                                  int32_t mask_h,
                                  int64_t frame_count,
                                  size_t ram_budget_bytes);

void s3_mask_cache_destroy(S3MaskCache *mc);

/* Store an 8-bit soft mask [mask_w * mask_h] into RAM LRU + LZ4 disk cache. */
S3Result s3_mask_cache_put(S3MaskCache *mc,
                           int32_t object_id,
                           int64_t frame_idx,
                           const uint8_t *alpha_u8);

/* Retrieve an 8-bit soft mask into caller-supplied out_buf [mask_w * mask_h].
 * Returns S3_ERR_NOT_FOUND if frame has not been tracked yet. */
S3Result s3_mask_cache_get(S3MaskCache *mc,
                           int32_t object_id,
                           int64_t frame_idx,
                           uint8_t *out_buf);

/* Composite all enabled objects for frame_idx into a single mask (max blend).
 * out_buf must hold mask_w * mask_h bytes. Sets *out_any_tracked = true if >=1 object present. */
S3Result s3_mask_cache_get_combined(S3MaskCache *mc,
                                    const int32_t *object_ids,
                                    size_t object_count,
                                    int64_t frame_idx,
                                    uint8_t *out_buf,
                                    bool *out_any_tracked);

/* Query whether frame_idx has a cached mask for object_id (O(1) without disk read). */
bool s3_mask_cache_has_frame(S3MaskCache *mc, int32_t object_id, int64_t frame_idx);

/* Invalidate all masks for object_id >= start_frame (or all frames if start_frame == 0). */
S3Result s3_mask_cache_invalidate_range(S3MaskCache *mc,
                                        int32_t object_id,
                                        int64_t start_frame,
                                        int64_t end_frame_inclusive);

int32_t s3_mask_cache_width(const S3MaskCache *mc);
int32_t s3_mask_cache_height(const S3MaskCache *mc);
int64_t s3_mask_cache_frame_count(const S3MaskCache *mc);
size_t s3_mask_cache_ram_used(const S3MaskCache *mc);
size_t s3_mask_cache_eviction_count(const S3MaskCache *mc);

#ifdef __cplusplus
}
#endif

#endif /* S3_MASK_CACHE_H */
