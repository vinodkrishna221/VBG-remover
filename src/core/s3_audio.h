#ifndef S3_AUDIO_H
#define S3_AUDIO_H

#include "s3_types.h"
#include <libavformat/avformat.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3AudioPipeline S3AudioPipeline;

/* Determine best audio codec ID for target export container & video codec. */
enum AVCodecID s3_audio_pick_codec_for_export(S3ExportCodec video_codec, const char *output_path);

/* Open primary/bg audio inputs and create an audio output stream in out_fmt if needed.
 * Returns S3_OK even if neither input has audio (disables audio output cleanly). */
S3Result s3_audio_pipeline_open(const char *src_path,
                                const char *bg_media_path,
                                const S3AudioConfig *cfg,
                                enum AVCodecID target_codec_id,
                                int64_t trim_start_us,
                                int64_t trim_end_us,
                                AVFormatContext *out_fmt,
                                S3AudioPipeline **out_pipe);

/* Interleave encoded audio packets up to video_pts_us (or flush all remaining if flush == true). */
S3Result s3_audio_pipeline_pump(S3AudioPipeline *pipe, int64_t up_to_pts_us, bool flush);

void s3_audio_pipeline_close(S3AudioPipeline *pipe);

#ifdef __cplusplus
}
#endif

#endif /* S3_AUDIO_H */
