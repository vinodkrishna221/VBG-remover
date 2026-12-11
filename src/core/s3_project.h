#ifndef S3_PROJECT_H
#define S3_PROJECT_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3Project {
    uint32_t schema_version;
    char project_id[64];
    char project_path[S3_MAX_PATH_UTF8];
    char mask_cache_dir[S3_MAX_PATH_UTF8];
    S3VideoInfo source;
    S3ObjectDef objects[S3_MAX_OBJECTS];
    size_t object_count;
    int32_t active_object_id;
    S3BgConfig bg;
    S3EdgeConfig edge;
    S3AudioConfig audio;
    S3ExportConfig last_export;
    int32_t track_stride; /* 1=every frame, 2/4/6=adaptive SAM3 keyframe + flow propagation */
    bool dirty;
} S3Project;

void s3_project_init_defaults(S3Project *proj);
void s3_project_free(S3Project *proj);

/* Add/remove/find objects (1..S3_MAX_OBJECTS) */
S3ObjectDef *s3_project_add_object(S3Project *proj, const char *name);
S3Result s3_project_remove_object(S3Project *proj, int32_t object_id);
S3ObjectDef *s3_project_find_object(S3Project *proj, int32_t object_id);

/* Keyframe prompt editing */
S3PromptKeyframe *s3_object_get_or_create_keyframe(S3ObjectDef *obj, int64_t frame_idx);
const S3PromptKeyframe *s3_object_find_keyframe(const S3ObjectDef *obj, int64_t frame_idx);
S3Result s3_keyframe_add_point(S3PromptKeyframe *kf, float x, float y, int32_t label);
bool s3_keyframe_pop_point(S3PromptKeyframe *kf, S3PromptPoint *out_removed);
void s3_keyframe_set_box(S3PromptKeyframe *kf, float x1, float y1, float x2, float y2);
void s3_keyframe_clear_box(S3PromptKeyframe *kf);
void s3_keyframe_set_text(S3PromptKeyframe *kf, const char *text);

/* Save/Load .s3bg JSON project */
S3Result s3_project_save(S3Project *proj, const char *utf8_path);
S3Result s3_project_load(S3Project *proj, const char *utf8_path);

#ifdef __cplusplus
}
#endif

#endif /* S3_PROJECT_H */
