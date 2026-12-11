#ifndef S3_VIDEO_DEC_H
#define S3_VIDEO_DEC_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3VideoDecoder S3VideoDecoder;

/* Open any video/image/sequence supported by FFmpeg and index all frame PTS timestamps.
 * max_lru_bytes: LRU RGBA8 frame cache cap (0 defaults to 512 MB). */
S3Result s3_video_dec_open(const char *utf8_path,
                           size_t max_lru_bytes,
                           bool enable_hwaccel,
                           S3VideoDecoder **out_dec);

void s3_video_dec_close(S3VideoDecoder *dec);

const S3VideoInfo *s3_video_dec_info(const S3VideoDecoder *dec);
int64_t s3_video_dec_frame_count(const S3VideoDecoder *dec);
const S3FrameEntry *s3_video_dec_frame_entry(const S3VideoDecoder *dec, int64_t frame_idx);

/* Decode frame_idx into caller-supplied RGBA8 buffer [width * height * 4] (top-down). */
S3Result s3_video_dec_get_frame(S3VideoDecoder *dec,
                                int64_t frame_idx,
                                uint8_t *out_rgba);

/* Resolve frame closest to target_pts_us (loops modulo duration if loop == true). */
int64_t s3_video_dec_frame_for_pts(const S3VideoDecoder *dec,
                                   int64_t target_pts_us,
                                   bool loop);

/* Lightweight single-image loader (PNG/JPG/BMP/WebP/TIFF/EXR via FFmpeg) -> RGBA8. */
S3Result s3_image_load_rgba(const char *utf8_path,
                            int32_t *out_w,
                            int32_t *out_h,
                            uint8_t **out_rgba);

#ifdef __cplusplus
}
#endif

#endif /* S3_VIDEO_DEC_H */
