#include "s3_engine.h"
#include "s3_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S3_MAX_EXPORT_QUEUE 16

typedef struct S3PendingWork {
    S3TaskKind kind;
    int32_t object_id;
    int64_t frame_idx;
    bool forward;
    bool backward;
    bool pending;
} S3PendingWork;

struct S3Engine {
    S3Project project;
    S3VideoDecoder *dec;
    S3MaskCache *mask_cache;
    S3Sam3Engine *sam3;
    S3MattingContext *matting;
    char models_dir[S3_MAX_PATH_UTF8];
    bool use_directml;
    bool models_load_pending;

    S3Mutex lock;
    S3Cond wake_cv;
    HANDLE worker_thread;
    bool shutting_down;
    volatile LONG cancel_flag;
    volatile LONG64 mask_gen;

    S3PendingWork pending_work;
    S3ExportJob export_queue[S3_MAX_EXPORT_QUEUE];
    size_t export_count;
    int32_t next_job_id;
    LARGE_INTEGER track_freq;
    LARGE_INTEGER track_t0;

    S3EngineStatus status;
};

static bool worker_is_cancelled(void *ud) {
    S3Engine *eng = (S3Engine *)ud;
    return InterlockedCompareExchange(&eng->cancel_flag, 0, 0) != 0 || eng->shutting_down;
}

static void on_track_progress(int64_t done, int64_t total, int64_t last_frame, void *ud) {
    S3Engine *eng = (S3Engine *)ud;
    (void)last_frame;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double elapsed = eng->track_freq.QuadPart > 0
        ? (double)(now.QuadPart - eng->track_t0.QuadPart) / (double)eng->track_freq.QuadPart : 0.0;
    double fps = elapsed > 0.05 ? ((double)done / elapsed) : 0.0;
    s3_mutex_lock(&eng->lock);
    eng->status.progress_cur = done;
    eng->status.progress_total = total;
    eng->status.speed_fps = fps;
    snprintf(eng->status.message, sizeof(eng->status.message),
             "Tracking %lld / %lld (%.1f fps)", (long long)done, (long long)total, fps);
    s3_mutex_unlock(&eng->lock);
    InterlockedIncrement64(&eng->mask_gen);
}

static void on_export_progress(int64_t cur, int64_t total, double fps, void *ud) {
    S3Engine *eng = (S3Engine *)ud;
    s3_mutex_lock(&eng->lock);
    eng->status.progress_cur = cur;
    eng->status.progress_total = total;
    eng->status.speed_fps = fps;
    snprintf(eng->status.message, sizeof(eng->status.message),
             "Exporting %lld / %lld (%.1f fps)", (long long)cur, (long long)total, fps);
    s3_mutex_unlock(&eng->lock);
}

static DWORD WINAPI worker_proc(LPVOID arg) {
    S3Engine *eng = (S3Engine *)arg;
    if (eng->models_load_pending && !eng->shutting_down) {
        s3_mutex_lock(&eng->lock);
        snprintf(eng->status.message, sizeof(eng->status.message), "Loading SAM 3 DirectML models...");
        s3_mutex_unlock(&eng->lock);

        S3Sam3Engine *sam = NULL;
        s3_sam3_create(eng->models_dir, eng->use_directml, 7, &sam);

        s3_mutex_lock(&eng->lock);
        eng->sam3 = sam;
        eng->matting = NULL; /* Lazy-loaded only when AI Hair Matting export is requested */
        eng->status.models_loading = false;
        eng->status.model_ready = s3_sam3_is_ready(sam);
        if (eng->dec) {
            const S3VideoInfo *inf = s3_video_dec_info(eng->dec);
            snprintf(eng->status.message, sizeof(eng->status.message),
                     eng->status.model_ready ? "SAM 3 Ready (%dx%d, %lld frames)" : "Models missing — run tools/setup_models.py",
                     inf->width, inf->height, (long long)inf->frame_count);
        } else {
            snprintf(eng->status.message, sizeof(eng->status.message),
                     eng->status.model_ready ? "SAM 3 Ready — Open a video to begin" : "Models missing — run tools/setup_models.py");
        }
        s3_mutex_unlock(&eng->lock);
    }

    while (true) {
        s3_mutex_lock(&eng->lock);
        while (!eng->shutting_down && !eng->pending_work.pending) {
            bool has_export = false;
            for (size_t i = 0; i < eng->export_count; ++i) {
                if (!eng->export_queue[i].completed && !eng->export_queue[i].failed) {
                    has_export = true;
                    break;
                }
            }
            if (has_export) break;
            s3_cond_wait(&eng->wake_cv, &eng->lock);
        }
        if (eng->shutting_down) {
            s3_mutex_unlock(&eng->lock);
            break;
        }

        InterlockedExchange(&eng->cancel_flag, 0);

        if (eng->pending_work.pending) {
            S3PendingWork w = eng->pending_work;
            eng->pending_work.pending = false;
            eng->status.active_task = w.kind;
            eng->status.progress_cur = 0;
            eng->status.progress_total = 1;
            eng->status.last_error = S3_OK;
            snprintf(eng->status.message, sizeof(eng->status.message),
                     w.kind == S3_TASK_SEGMENT_FRAME ? "Segmenting frame..." : "Tracking clip...");

            S3VideoDecoder *dec = eng->dec;
            S3MaskCache *mc = eng->mask_cache;
            S3ObjectDef obj_copy = { 0 };
            bool obj_found = false;
            S3ObjectDef *src_obj = s3_project_find_object(&eng->project, w.object_id);
            if (src_obj) {
                memset(&obj_copy, 0, sizeof(obj_copy));
                obj_copy.object_id = src_obj->object_id;
                obj_copy.color_rgba = src_obj->color_rgba;
                obj_copy.enabled = src_obj->enabled;
                snprintf(obj_copy.name, sizeof(obj_copy.name), "%s", src_obj->name);
                if (src_obj->keyframe_count > 0) {
                    obj_copy.keyframes = (S3PromptKeyframe *)calloc(
                        src_obj->keyframe_count, sizeof(S3PromptKeyframe));
                    if (obj_copy.keyframes) {
                        obj_copy.keyframe_count = src_obj->keyframe_count;
                        for (size_t k = 0; k < src_obj->keyframe_count; ++k) {
                            obj_copy.keyframes[k] = src_obj->keyframes[k];
                            if (src_obj->keyframes[k].point_count > 0) {
                                size_t pb = src_obj->keyframes[k].point_count * sizeof(S3PromptPoint);
                                obj_copy.keyframes[k].points = (S3PromptPoint *)malloc(pb);
                                if (obj_copy.keyframes[k].points) {
                                    memcpy(obj_copy.keyframes[k].points, src_obj->keyframes[k].points, pb);
                                }
                            } else {
                                obj_copy.keyframes[k].points = NULL;
                            }
                        }
                    }
                }
                obj_found = true;
            }
            s3_mutex_unlock(&eng->lock);

            S3Result r = S3_ERR_INVALID_ARG;
            if (dec && mc && obj_found) {
                if (w.kind == S3_TASK_SEGMENT_FRAME) {
                    const S3PromptKeyframe *kf = s3_object_find_keyframe(&obj_copy, w.frame_idx);
                    const S3VideoInfo *inf = s3_video_dec_info(dec);
                    int32_t mw = s3_mask_cache_width(mc);
                    int32_t mh = s3_mask_cache_height(mc);
                    if (kf && inf) {
                        uint8_t *rgba = (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height * 4u);
                        uint8_t *mask = (uint8_t *)malloc((size_t)mw * (size_t)mh);
                        if (rgba && mask) {
                            r = s3_video_dec_get_frame(dec, w.frame_idx, rgba);
                            if (r == S3_OK) {
                                r = s3_sam3_segment_frame(eng->sam3, w.frame_idx, rgba,
                                                          inf->width, inf->height, kf, mw, mh, mask);
                            }
                            if (r == S3_OK) {
                                r = s3_mask_cache_put(mc, obj_copy.object_id, w.frame_idx, mask);
                                InterlockedIncrement64(&eng->mask_gen);
                            }
                        } else {
                            r = S3_ERR_NOMEM;
                        }
                        free(rgba);
                        free(mask);
                    }
                } else if (w.kind == S3_TASK_TRACK_OBJECT) {
                    QueryPerformanceFrequency(&eng->track_freq);
                    QueryPerformanceCounter(&eng->track_t0);
                    int32_t stride = eng->project.track_stride > 0 ? eng->project.track_stride : 4;
                    r = s3_sam3_track_object_ex(eng->sam3, dec, mc, &obj_copy, w.frame_idx,
                                                w.forward, w.backward, stride,
                                                on_track_progress, worker_is_cancelled, eng);
                }
            }

            if (obj_found) {
                for (size_t k = 0; k < obj_copy.keyframe_count; ++k) free(obj_copy.keyframes[k].points);
                free(obj_copy.keyframes);
            }

            s3_mutex_lock(&eng->lock);
            eng->status.active_task = S3_TASK_NONE;
            eng->status.last_error = r;
            snprintf(eng->status.message, sizeof(eng->status.message),
                     r == S3_OK ? "Ready" : s3_result_str(r));
            s3_mutex_unlock(&eng->lock);
            continue;
        }

        /* Process next pending export job */
        int job_idx = -1;
        S3ExportConfig cfg_copy;
        memset(&cfg_copy, 0, sizeof(cfg_copy));
        for (size_t i = 0; i < eng->export_count; ++i) {
            if (!eng->export_queue[i].completed && !eng->export_queue[i].failed) {
                job_idx = (int)i;
                cfg_copy = eng->export_queue[i].cfg;
                break;
            }
        }
        if (job_idx >= 0) {
            eng->status.active_task = S3_TASK_EXPORT;
            eng->status.progress_cur = 0;
            eng->status.progress_total = 1;
            eng->status.last_error = S3_OK;
            int32_t obj_ids[S3_MAX_OBJECTS];
            size_t obj_cnt = 0;
            for (size_t i = 0; i < eng->project.object_count; ++i) {
                if (eng->project.objects[i].enabled) {
                    obj_ids[obj_cnt++] = eng->project.objects[i].object_id;
                }
            }
            S3VideoDecoder *dec = eng->dec;
            S3MaskCache *mc = eng->mask_cache;
            S3MattingContext *mat = eng->matting;
            bool need_mat = cfg_copy.edge.ai_hair_matting;
            char mdir_copy[S3_MAX_PATH_UTF8];
            snprintf(mdir_copy, sizeof(mdir_copy), "%s", eng->models_dir);
            bool use_dml_copy = eng->use_directml;
            s3_mutex_unlock(&eng->lock);

            if (need_mat && !mat && mdir_copy[0]) {
                char p_mat[S3_MAX_PATH_UTF8];
                snprintf(p_mat, sizeof(p_mat), "%s\\vitmatte_small.onnx", mdir_copy);
                if (s3_file_exists(p_mat) && s3_matting_create(p_mat, use_dml_copy, &mat) == S3_OK) {
                    s3_mutex_lock(&eng->lock);
                    eng->matting = mat;
                    s3_mutex_unlock(&eng->lock);
                }
            }

            S3Result r = s3_export_run(dec, mc, obj_ids, obj_cnt, mat, &cfg_copy,
                                       on_export_progress, worker_is_cancelled, eng);

            s3_mutex_lock(&eng->lock);
            if (r == S3_OK) {
                eng->export_queue[job_idx].completed = true;
            } else {
                eng->export_queue[job_idx].failed = true;
            }
            eng->export_queue[job_idx].result = r;
            eng->status.active_task = S3_TASK_NONE;
            eng->status.last_error = r;
            snprintf(eng->status.message, sizeof(eng->status.message),
                     r == S3_OK ? "Export complete" : s3_result_str(r));
            s3_mutex_unlock(&eng->lock);
        } else {
            s3_mutex_unlock(&eng->lock);
        }
    }
    return 0;
}

S3Result s3_engine_create(const char *models_dir, bool use_directml, S3Engine **out_eng) {
    if (!out_eng) return S3_ERR_INVALID_ARG;
    *out_eng = NULL;

    S3Engine *eng = (S3Engine *)calloc(1, sizeof(S3Engine));
    if (!eng) return S3_ERR_NOMEM;
    s3_mutex_init(&eng->lock);
    s3_cond_init(&eng->wake_cv);
    s3_project_init_defaults(&eng->project);
    eng->next_job_id = 1;
    snprintf(eng->status.message, sizeof(eng->status.message), "Ready — Open a video to begin");

    if (models_dir && models_dir[0]) {
        snprintf(eng->models_dir, sizeof(eng->models_dir), "%s", models_dir);
        eng->use_directml = use_directml;
        eng->models_load_pending = true;
        eng->status.models_loading = true;
    }
    eng->worker_thread = CreateThread(NULL, 0, worker_proc, eng, 0, NULL);
    *out_eng = eng;
    return S3_OK;
}

void s3_engine_destroy(S3Engine *eng) {
    if (!eng) return;
    s3_mutex_lock(&eng->lock);
    eng->shutting_down = true;
    InterlockedExchange(&eng->cancel_flag, 1);
    s3_cond_broadcast(&eng->wake_cv);
    s3_mutex_unlock(&eng->lock);

    if (eng->worker_thread) {
        WaitForSingleObject(eng->worker_thread, INFINITE);
        CloseHandle(eng->worker_thread);
    }
    if (eng->mask_cache) s3_mask_cache_destroy(eng->mask_cache);
    if (eng->dec) s3_video_dec_close(eng->dec);
    s3_matting_destroy(eng->matting);
    s3_sam3_destroy(eng->sam3);
    s3_project_free(&eng->project);
    s3_mutex_destroy(&eng->lock);
    free(eng);
}

S3Result s3_engine_open_video(S3Engine *eng, const char *video_path) {
    if (!eng || !video_path) return S3_ERR_INVALID_ARG;
    s3_engine_cancel_active_task(eng);

    S3VideoDecoder *new_dec = NULL;
    S3Result r = s3_video_dec_open(video_path, 512u * 1024u * 1024u, true, &new_dec);
    if (r != S3_OK) return r;

    const S3VideoInfo *inf = s3_video_dec_info(new_dec);
    int32_t mw = 0, mh = 0;
    s3_compute_canonical_mask_dims(inf->width, inf->height, &mw, &mh);

    s3_mutex_lock(&eng->lock);
    if (eng->mask_cache) {
        s3_mask_cache_destroy(eng->mask_cache);
        eng->mask_cache = NULL;
    }
    if (eng->dec) {
        s3_video_dec_close(eng->dec);
        eng->dec = NULL;
    }
    s3_project_free(&eng->project);
    s3_project_init_defaults(&eng->project);
    eng->project.source = *inf;
    eng->project.last_export.trim_out_frame = inf->frame_count - 1;
    eng->dec = new_dec;
    eng->mask_cache = s3_mask_cache_create(eng->project.mask_cache_dir, mw, mh,
                                           inf->frame_count, 256u * 1024u * 1024u);
    snprintf(eng->status.message, sizeof(eng->status.message),
             "Loaded %dx%d (%lld frames)", inf->width, inf->height, (long long)inf->frame_count);
    InterlockedIncrement64(&eng->mask_gen);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

S3Result s3_engine_open_project(S3Engine *eng, const char *s3bg_path) {
    if (!eng || !s3bg_path) return S3_ERR_INVALID_ARG;
    S3Project loaded;
    memset(&loaded, 0, sizeof(loaded));
    S3Result r = s3_project_load(&loaded, s3bg_path);
    if (r != S3_OK) return r;

    S3VideoDecoder *new_dec = NULL;
    r = s3_video_dec_open(loaded.source.path, 512u * 1024u * 1024u, true, &new_dec);
    if (r != S3_OK) {
        s3_project_free(&loaded);
        return r;
    }
    const S3VideoInfo *inf = s3_video_dec_info(new_dec);
    int32_t mw = 0, mh = 0;
    s3_compute_canonical_mask_dims(inf->width, inf->height, &mw, &mh);

    s3_mutex_lock(&eng->lock);
    if (eng->mask_cache) s3_mask_cache_destroy(eng->mask_cache);
    if (eng->dec) s3_video_dec_close(eng->dec);
    s3_project_free(&eng->project);
    eng->project = loaded;
    eng->project.source = *inf;
    eng->dec = new_dec;
    eng->mask_cache = s3_mask_cache_create(eng->project.mask_cache_dir, mw, mh,
                                           inf->frame_count, 256u * 1024u * 1024u);
    InterlockedIncrement64(&eng->mask_gen);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

S3Result s3_engine_save_project(S3Engine *eng, const char *s3bg_path) {
    if (!eng || !s3bg_path) return S3_ERR_INVALID_ARG;
    s3_mutex_lock(&eng->lock);
    S3Result r = s3_project_save(&eng->project, s3bg_path);
    s3_mutex_unlock(&eng->lock);
    return r;
}

S3Project *s3_engine_project(S3Engine *eng) { return eng ? &eng->project : NULL; }
S3VideoDecoder *s3_engine_decoder(S3Engine *eng) { return eng ? eng->dec : NULL; }
S3MaskCache *s3_engine_mask_cache(S3Engine *eng) { return eng ? eng->mask_cache : NULL; }
S3Sam3Engine *s3_engine_sam3(S3Engine *eng) { return eng ? eng->sam3 : NULL; }
S3MattingContext *s3_engine_matting(S3Engine *eng) { return eng ? eng->matting : NULL; }

S3Result s3_engine_request_segment_frame(S3Engine *eng, int32_t object_id, int64_t frame_idx) {
    if (!eng) return S3_ERR_INVALID_ARG;
    s3_mutex_lock(&eng->lock);
    eng->pending_work.kind = S3_TASK_SEGMENT_FRAME;
    eng->pending_work.object_id = object_id;
    eng->pending_work.frame_idx = frame_idx;
    eng->pending_work.pending = true;
    s3_cond_signal(&eng->wake_cv);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

S3Result s3_engine_request_track(S3Engine *eng, int32_t object_id, int64_t anchor_frame,
                                 bool forward, bool backward) {
    if (!eng) return S3_ERR_INVALID_ARG;
    s3_mutex_lock(&eng->lock);
    eng->pending_work.kind = S3_TASK_TRACK_OBJECT;
    eng->pending_work.object_id = object_id;
    eng->pending_work.frame_idx = anchor_frame;
    eng->pending_work.forward = forward;
    eng->pending_work.backward = backward;
    eng->pending_work.pending = true;
    s3_cond_signal(&eng->wake_cv);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

S3Result s3_engine_enqueue_export(S3Engine *eng, const S3ExportConfig *cfg) {
    if (!eng || !cfg) return S3_ERR_INVALID_ARG;
    s3_mutex_lock(&eng->lock);
    if (eng->export_count >= S3_MAX_EXPORT_QUEUE) {
        /* Compact finished jobs */
        size_t w = 0;
        for (size_t i = 0; i < eng->export_count; ++i) {
            if (!eng->export_queue[i].completed && !eng->export_queue[i].failed) {
                eng->export_queue[w++] = eng->export_queue[i];
            }
        }
        eng->export_count = w;
        if (eng->export_count >= S3_MAX_EXPORT_QUEUE) {
            s3_mutex_unlock(&eng->lock);
            return S3_ERR_NOMEM;
        }
    }
    S3ExportJob *job = &eng->export_queue[eng->export_count++];
    memset(job, 0, sizeof(*job));
    job->id = eng->next_job_id++;
    job->cfg = *cfg;
    s3_cond_signal(&eng->wake_cv);
    s3_mutex_unlock(&eng->lock);
    return S3_OK;
}

void s3_engine_cancel_active_task(S3Engine *eng) {
    if (!eng) return;
    InterlockedExchange(&eng->cancel_flag, 1);
}

void s3_engine_get_status(S3Engine *eng, S3EngineStatus *out_status) {
    if (!eng || !out_status) return;
    s3_mutex_lock(&eng->lock);
    *out_status = eng->status;
    out_status->model_ready = s3_sam3_is_ready(eng->sam3);
    s3_mutex_unlock(&eng->lock);
    out_status->vram = s3_query_vram_stats();
}

size_t s3_engine_get_export_queue(S3Engine *eng, S3ExportJob *out_jobs, size_t max_jobs) {
    if (!eng || !out_jobs || max_jobs == 0) return 0;
    s3_mutex_lock(&eng->lock);
    size_t n = eng->export_count < max_jobs ? eng->export_count : max_jobs;
    memcpy(out_jobs, eng->export_queue, n * sizeof(S3ExportJob));
    s3_mutex_unlock(&eng->lock);
    return n;
}

uint64_t s3_engine_mask_generation(S3Engine *eng) {
    return eng ? (uint64_t)InterlockedCompareExchange64(&eng->mask_gen, 0, 0) : 0ULL;
}
