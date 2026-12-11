#ifndef S3_ENGINE_H
#define S3_ENGINE_H

#include "s3_mask_cache.h"
#include "s3_matting.h"
#include "s3_project.h"
#include "s3_sam3_ort.h"
#include "s3_types.h"
#include "s3_video_dec.h"
#include "s3_video_enc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum S3TaskKind {
    S3_TASK_NONE = 0,
    S3_TASK_SEGMENT_FRAME = 1,
    S3_TASK_TRACK_OBJECT  = 2,
    S3_TASK_EXPORT        = 3
} S3TaskKind;

typedef struct S3EngineStatus {
    S3TaskKind active_task;
    int64_t progress_cur;
    int64_t progress_total;
    double speed_fps;
    char message[256];
    S3VramStats vram;
    bool models_loading;
    bool model_ready;
    S3Result last_error;
} S3EngineStatus;

typedef struct S3ExportJob {
    int32_t id;
    S3ExportConfig cfg;
    bool completed;
    bool failed;
    S3Result result;
} S3ExportJob;

typedef struct S3Engine S3Engine;

S3Result s3_engine_create(const char *models_dir, bool use_directml, S3Engine **out_eng);
void s3_engine_destroy(S3Engine *eng);

/* Open a video clip (or .s3bg project) as the active session */
S3Result s3_engine_open_video(S3Engine *eng, const char *video_path);
S3Result s3_engine_open_project(S3Engine *eng, const char *s3bg_path);
S3Result s3_engine_save_project(S3Engine *eng, const char *s3bg_path);

S3Project *s3_engine_project(S3Engine *eng);
S3VideoDecoder *s3_engine_decoder(S3Engine *eng);
S3MaskCache *s3_engine_mask_cache(S3Engine *eng);
S3Sam3Engine *s3_engine_sam3(S3Engine *eng);
S3MattingContext *s3_engine_matting(S3Engine *eng);

/* Async operations executed on background worker thread */
S3Result s3_engine_request_segment_frame(S3Engine *eng, int32_t object_id, int64_t frame_idx);
S3Result s3_engine_request_track(S3Engine *eng,
                                 int32_t object_id,
                                 int64_t anchor_frame,
                                 bool forward,
                                 bool backward);
S3Result s3_engine_enqueue_export(S3Engine *eng, const S3ExportConfig *cfg);

void s3_engine_cancel_active_task(S3Engine *eng);
void s3_engine_get_status(S3Engine *eng, S3EngineStatus *out_status);
size_t s3_engine_get_export_queue(S3Engine *eng, S3ExportJob *out_jobs, size_t max_jobs);

/* Incrementally bumped whenever a new mask frame is written to MaskCache */
uint64_t s3_engine_mask_generation(S3Engine *eng);

#ifdef __cplusplus
}
#endif

#endif /* S3_ENGINE_H */
