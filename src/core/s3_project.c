#include "s3_project.h"
#include "s3_log.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_obj_palette[8] = {
    0x22D3EEFFu, /* Cyan */
    0xA78BFAFFu, /* Violet */
    0x34D399FFu, /* Mint */
    0xFB923CFFu, /* Orange */
    0xF472B6FFu, /* Pink */
    0xFACC15FFu, /* Yellow */
    0x60A5FAFFu, /* Sky Blue */
    0xF87171FFu  /* Coral */
};

static void generate_project_id(char out[64]) {
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    uint64_t v = (uint64_t)qpc.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 32) ^ GetTickCount64();
    snprintf(out, 64, "s3-%016llx", (unsigned long long)v);
}

static void rgba_to_hex(const float rgba[4], char out[16]) {
    int r = (int)(rgba[0] * 255.0f + 0.5f);
    int g = (int)(rgba[1] * 255.0f + 0.5f);
    int b = (int)(rgba[2] * 255.0f + 0.5f);
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    snprintf(out, 16, "#%02X%02X%02X", r, g, b);
}

static void hex_to_rgba(const char *hex, float out[4]) {
    unsigned int r = 0, g = 255, b = 0;
    if (hex && hex[0] == '#' && strlen(hex) >= 7) {
        sscanf(hex + 1, "%02x%02x%02x", &r, &g, &b);
    }
    out[0] = (float)r / 255.0f;
    out[1] = (float)g / 255.0f;
    out[2] = (float)b / 255.0f;
    out[3] = 1.0f;
}

static const char *bg_mode_to_str(S3BgMode m) {
    switch (m) {
    case S3_BG_TRANSPARENT: return "transparent";
    case S3_BG_SOLID_COLOR: return "solid_color";
    case S3_BG_BLUR_BOKEH:  return "blur_bokeh";
    case S3_BG_CUSTOM_MEDIA: return "custom_media";
    case S3_BG_INVERT_OBJECT: return "invert_object";
    default: return "transparent";
    }
}

static S3BgMode str_to_bg_mode(const char *s) {
    if (!s) return S3_BG_TRANSPARENT;
    if (strcmp(s, "solid_color") == 0) return S3_BG_SOLID_COLOR;
    if (strcmp(s, "blur_bokeh") == 0) return S3_BG_BLUR_BOKEH;
    if (strcmp(s, "custom_media") == 0) return S3_BG_CUSTOM_MEDIA;
    if (strcmp(s, "invert_object") == 0) return S3_BG_INVERT_OBJECT;
    return S3_BG_TRANSPARENT;
}

static const char *fit_mode_to_str(S3MediaFitMode m) {
    switch (m) {
    case S3_FIT_COVER: return "cover";
    case S3_FIT_CONTAIN: return "contain";
    case S3_FIT_STRETCH: return "stretch";
    default: return "cover";
    }
}

static S3MediaFitMode str_to_fit_mode(const char *s) {
    if (!s) return S3_FIT_COVER;
    if (strcmp(s, "contain") == 0) return S3_FIT_CONTAIN;
    if (strcmp(s, "stretch") == 0) return S3_FIT_STRETCH;
    return S3_FIT_COVER;
}

static const char *audio_mode_to_str(S3AudioMode m) {
    switch (m) {
    case S3_AUDIO_KEEP_SOURCE: return "keep_source";
    case S3_AUDIO_USE_BG: return "use_bg";
    case S3_AUDIO_MIX_BOTH: return "mix_both";
    case S3_AUDIO_MUTE: return "mute";
    default: return "keep_source";
    }
}

static S3AudioMode str_to_audio_mode(const char *s) {
    if (!s) return S3_AUDIO_KEEP_SOURCE;
    if (strcmp(s, "use_bg") == 0) return S3_AUDIO_USE_BG;
    if (strcmp(s, "mix_both") == 0) return S3_AUDIO_MIX_BOTH;
    if (strcmp(s, "mute") == 0) return S3_AUDIO_MUTE;
    return S3_AUDIO_KEEP_SOURCE;
}

void s3_project_init_defaults(S3Project *proj) {
    if (!proj) return;
    memset(proj, 0, sizeof(*proj));
    proj->schema_version = 1;
    generate_project_id(proj->project_id);

    char temp_dir[S3_MAX_PATH_UTF8] = ".";
    DWORD n = GetTempPathA(sizeof(temp_dir), temp_dir);
    if (n > 0 && n < sizeof(temp_dir) - 64) {
        snprintf(proj->mask_cache_dir, sizeof(proj->mask_cache_dir),
                 "%ssam3bg_cache\\%s", temp_dir, proj->project_id);
    } else {
        snprintf(proj->mask_cache_dir, sizeof(proj->mask_cache_dir),
                 ".s3bg_cache\\%s", proj->project_id);
    }

    proj->bg.mode = S3_BG_TRANSPARENT;
    proj->bg.solid_rgba[0] = 0.0f;
    proj->bg.solid_rgba[1] = 1.0f;
    proj->bg.solid_rgba[2] = 0.0f;
    proj->bg.solid_rgba[3] = 1.0f;
    proj->bg.blur_radius = 24.0f;
    proj->bg.bg_desaturate = 0.0f;
    proj->bg.bg_dim = 0.0f;
    proj->bg.media_fit = S3_FIT_COVER;
    proj->bg.media_loop = true;

    proj->edge.guided_radius = 4;
    proj->edge.guided_eps = 0.001f;
    proj->edge.erode_dilate_px = 0.0f;
    proj->edge.feather_px = 1.5f;
    proj->edge.despill_strength = 0.35f;
    proj->edge.temporal_smooth = 0.25f;
    proj->edge.ai_hair_matting = false;
    proj->edge.trimap_band_px = 12;

    proj->audio.mode = S3_AUDIO_KEEP_SOURCE;
    proj->audio.source_gain_db = 0.0f;
    proj->audio.bg_gain_db = -12.0f;

    proj->last_export.codec = S3_CODEC_H264_NVENC;
    proj->last_export.aspect_mode = S3_ASPECT_FIT;
    proj->last_export.fps_mode = S3_FPS_DROP_DUP;
    proj->last_export.quality_mode = S3_QUALITY_CRF;
    proj->last_export.crf_or_cq = 18;
    proj->last_export.bitrate_kbps = 16000;
    proj->last_export.speed_preset = 1;
    proj->last_export.trim_out_frame = -1;
    proj->track_stride = 4; /* Fast Adaptive (4x Optical-Flow + Guided Edge Snap) */

    /* Create default Subject 1 */
    s3_project_add_object(proj, "Subject 1");
    proj->dirty = false;
}

static void free_object_keyframes(S3ObjectDef *obj) {
    for (size_t i = 0; i < obj->keyframe_count; ++i) {
        free(obj->keyframes[i].points);
    }
    free(obj->keyframes);
    obj->keyframes = NULL;
    obj->keyframe_count = 0;
    obj->keyframe_cap = 0;
}

void s3_project_free(S3Project *proj) {
    if (!proj) return;
    for (size_t i = 0; i < proj->object_count; ++i) {
        free_object_keyframes(&proj->objects[i]);
    }
    proj->object_count = 0;
}

S3ObjectDef *s3_project_add_object(S3Project *proj, const char *name) {
    if (!proj || proj->object_count >= S3_MAX_OBJECTS) return NULL;
    int32_t next_id = 1;
    for (int32_t cand = 1; cand <= S3_MAX_OBJECTS; ++cand) {
        if (!s3_project_find_object(proj, cand)) {
            next_id = cand;
            break;
        }
    }
    S3ObjectDef *obj = &proj->objects[proj->object_count++];
    memset(obj, 0, sizeof(*obj));
    obj->object_id = next_id;
    if (name && name[0]) {
        snprintf(obj->name, sizeof(obj->name), "%s", name);
    } else {
        snprintf(obj->name, sizeof(obj->name), "Subject %d", next_id);
    }
    obj->color_rgba = k_obj_palette[(size_t)(next_id - 1) % 8];
    obj->enabled = true;
    proj->active_object_id = next_id;
    proj->dirty = true;
    return obj;
}

S3Result s3_project_remove_object(S3Project *proj, int32_t object_id) {
    if (!proj) return S3_ERR_INVALID_ARG;
    for (size_t i = 0; i < proj->object_count; ++i) {
        if (proj->objects[i].object_id == object_id) {
            free_object_keyframes(&proj->objects[i]);
            for (size_t j = i + 1; j < proj->object_count; ++j) {
                proj->objects[j - 1] = proj->objects[j];
            }
            proj->object_count--;
            if (proj->active_object_id == object_id) {
                proj->active_object_id = proj->object_count > 0 ? proj->objects[0].object_id : 0;
            }
            proj->dirty = true;
            return S3_OK;
        }
    }
    return S3_ERR_NOT_FOUND;
}

S3ObjectDef *s3_project_find_object(S3Project *proj, int32_t object_id) {
    if (!proj) return NULL;
    for (size_t i = 0; i < proj->object_count; ++i) {
        if (proj->objects[i].object_id == object_id) return &proj->objects[i];
    }
    return NULL;
}

S3PromptKeyframe *s3_object_get_or_create_keyframe(S3ObjectDef *obj, int64_t frame_idx) {
    if (!obj || frame_idx < 0) return NULL;
    for (size_t i = 0; i < obj->keyframe_count; ++i) {
        if (obj->keyframes[i].frame_idx == frame_idx) return &obj->keyframes[i];
    }
    if (obj->keyframe_count >= obj->keyframe_cap) {
        size_t new_cap = obj->keyframe_cap ? obj->keyframe_cap * 2 : 8;
        S3PromptKeyframe *arr = (S3PromptKeyframe *)realloc(
            obj->keyframes, new_cap * sizeof(S3PromptKeyframe));
        if (!arr) return NULL;
        obj->keyframes = arr;
        obj->keyframe_cap = new_cap;
    }
    /* Keep sorted by frame_idx */
    size_t ins = obj->keyframe_count;
    while (ins > 0 && obj->keyframes[ins - 1].frame_idx > frame_idx) {
        obj->keyframes[ins] = obj->keyframes[ins - 1];
        --ins;
    }
    S3PromptKeyframe *kf = &obj->keyframes[ins];
    memset(kf, 0, sizeof(*kf));
    kf->frame_idx = frame_idx;
    obj->keyframe_count++;
    return kf;
}

const S3PromptKeyframe *s3_object_find_keyframe(const S3ObjectDef *obj, int64_t frame_idx) {
    if (!obj) return NULL;
    for (size_t i = 0; i < obj->keyframe_count; ++i) {
        if (obj->keyframes[i].frame_idx == frame_idx) return &obj->keyframes[i];
    }
    return NULL;
}

S3Result s3_keyframe_add_point(S3PromptKeyframe *kf, float x, float y, int32_t label) {
    if (!kf) return S3_ERR_INVALID_ARG;
    if (kf->point_count >= kf->point_cap) {
        size_t new_cap = kf->point_cap ? kf->point_cap * 2 : 8;
        S3PromptPoint *arr = (S3PromptPoint *)realloc(
            kf->points, new_cap * sizeof(S3PromptPoint));
        if (!arr) return S3_ERR_NOMEM;
        kf->points = arr;
        kf->point_cap = new_cap;
    }
    S3PromptPoint *pt = &kf->points[kf->point_count++];
    pt->x = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
    pt->y = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
    pt->label = label ? 1 : 0;
    return S3_OK;
}

bool s3_keyframe_pop_point(S3PromptKeyframe *kf, S3PromptPoint *out_removed) {
    if (!kf || kf->point_count == 0) return false;
    kf->point_count--;
    if (out_removed) *out_removed = kf->points[kf->point_count];
    return true;
}

void s3_keyframe_set_box(S3PromptKeyframe *kf, float x1, float y1, float x2, float y2) {
    if (!kf) return;
    kf->box.x1 = x1 < x2 ? x1 : x2;
    kf->box.y1 = y1 < y2 ? y1 : y2;
    kf->box.x2 = x1 > x2 ? x1 : x2;
    kf->box.y2 = y1 > y2 ? y1 : y2;
    kf->box.valid = true;
}

void s3_keyframe_clear_box(S3PromptKeyframe *kf) {
    if (!kf) return;
    memset(&kf->box, 0, sizeof(kf->box));
}

void s3_keyframe_set_text(S3PromptKeyframe *kf, const char *text) {
    if (!kf) return;
    if (!text) kf->text_prompt[0] = '\0';
    else snprintf(kf->text_prompt, sizeof(kf->text_prompt), "%s", text);
}

S3Result s3_project_save(S3Project *proj, const char *utf8_path) {
    if (!proj || !utf8_path || !utf8_path[0]) return S3_ERR_INVALID_ARG;

    cJSON *root = cJSON_CreateObject();
    if (!root) return S3_ERR_NOMEM;

    cJSON_AddNumberToObject(root, "schema_version", (double)proj->schema_version);
    cJSON_AddStringToObject(root, "project_id", proj->project_id);
    cJSON_AddStringToObject(root, "mask_cache_dir", proj->mask_cache_dir);
    cJSON_AddNumberToObject(root, "active_object_id", proj->active_object_id);

    cJSON *src = cJSON_AddObjectToObject(root, "source");
    cJSON_AddStringToObject(src, "path", proj->source.path);
    cJSON_AddNumberToObject(src, "width", proj->source.width);
    cJSON_AddNumberToObject(src, "height", proj->source.height);
    cJSON_AddNumberToObject(src, "frame_count", (double)proj->source.frame_count);
    cJSON_AddNumberToObject(src, "fps_num", proj->source.fps_num);
    cJSON_AddNumberToObject(src, "fps_den", proj->source.fps_den);
    cJSON_AddBoolToObject(src, "is_vfr", proj->source.is_vfr);
    cJSON_AddNumberToObject(src, "duration_us", (double)proj->source.duration_us);

    cJSON *objs = cJSON_AddArrayToObject(root, "objects");
    for (size_t i = 0; i < proj->object_count; ++i) {
        const S3ObjectDef *o = &proj->objects[i];
        cJSON *jo = cJSON_CreateObject();
        cJSON_AddNumberToObject(jo, "object_id", o->object_id);
        cJSON_AddStringToObject(jo, "name", o->name);
        char chex[16];
        snprintf(chex, sizeof(chex), "#%08X", o->color_rgba);
        cJSON_AddStringToObject(jo, "color_rgba", chex);
        cJSON_AddBoolToObject(jo, "enabled", o->enabled);

        cJSON *jkfs = cJSON_AddArrayToObject(jo, "keyframes");
        for (size_t k = 0; k < o->keyframe_count; ++k) {
            const S3PromptKeyframe *kf = &o->keyframes[k];
            cJSON *jkf = cJSON_CreateObject();
            cJSON_AddNumberToObject(jkf, "frame_idx", (double)kf->frame_idx);
            if (kf->text_prompt[0]) cJSON_AddStringToObject(jkf, "text", kf->text_prompt);
            if (kf->box.valid) {
                cJSON *jb = cJSON_AddObjectToObject(jkf, "box");
                cJSON_AddNumberToObject(jb, "x1", kf->box.x1);
                cJSON_AddNumberToObject(jb, "y1", kf->box.y1);
                cJSON_AddNumberToObject(jb, "x2", kf->box.x2);
                cJSON_AddNumberToObject(jb, "y2", kf->box.y2);
            }
            if (kf->point_count > 0) {
                cJSON *jpts = cJSON_AddArrayToObject(jkf, "points");
                for (size_t p = 0; p < kf->point_count; ++p) {
                    cJSON *jpt = cJSON_CreateObject();
                    cJSON_AddNumberToObject(jpt, "x", kf->points[p].x);
                    cJSON_AddNumberToObject(jpt, "y", kf->points[p].y);
                    cJSON_AddNumberToObject(jpt, "label", kf->points[p].label);
                    cJSON_AddItemToArray(jpts, jpt);
                }
            }
            cJSON_AddItemToArray(jkfs, jkf);
        }
        cJSON_AddItemToArray(objs, jo);
    }

    cJSON *jbg = cJSON_AddObjectToObject(root, "background");
    cJSON_AddStringToObject(jbg, "mode", bg_mode_to_str(proj->bg.mode));
    char solid_hex[16];
    rgba_to_hex(proj->bg.solid_rgba, solid_hex);
    cJSON_AddStringToObject(jbg, "solid_color", solid_hex);
    cJSON_AddNumberToObject(jbg, "blur_radius", proj->bg.blur_radius);
    cJSON_AddNumberToObject(jbg, "bg_desaturate", proj->bg.bg_desaturate);
    cJSON_AddNumberToObject(jbg, "bg_dim", proj->bg.bg_dim);
    cJSON_AddBoolToObject(jbg, "invert_mask", proj->bg.invert_mask);
    cJSON_AddStringToObject(jbg, "media_path", proj->bg.media_path);
    cJSON_AddStringToObject(jbg, "media_fit", fit_mode_to_str(proj->bg.media_fit));
    cJSON_AddBoolToObject(jbg, "media_loop", proj->bg.media_loop);

    cJSON *jedge = cJSON_AddObjectToObject(root, "edge_refinement");
    cJSON_AddNumberToObject(jedge, "guided_radius", proj->edge.guided_radius);
    cJSON_AddNumberToObject(jedge, "guided_eps", proj->edge.guided_eps);
    cJSON_AddNumberToObject(jedge, "erode_dilate_px", proj->edge.erode_dilate_px);
    cJSON_AddNumberToObject(jedge, "feather_px", proj->edge.feather_px);
    cJSON_AddNumberToObject(jedge, "despill_strength", proj->edge.despill_strength);
    cJSON_AddNumberToObject(jedge, "temporal_smooth", proj->edge.temporal_smooth);
    cJSON_AddBoolToObject(jedge, "ai_hair_matting", proj->edge.ai_hair_matting);
    cJSON_AddNumberToObject(jedge, "trimap_band_px", proj->edge.trimap_band_px);

    cJSON *jaud = cJSON_AddObjectToObject(root, "audio");
    cJSON_AddStringToObject(jaud, "mode", audio_mode_to_str(proj->audio.mode));
    cJSON_AddNumberToObject(jaud, "source_gain_db", proj->audio.source_gain_db);
    cJSON_AddNumberToObject(jaud, "bg_gain_db", proj->audio.bg_gain_db);
    cJSON_AddNumberToObject(root, "track_stride", proj->track_stride);

    char *printed = cJSON_Print(root);
    cJSON_Delete(root);
    if (!printed) return S3_ERR_NOMEM;

    wchar_t wpath[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(utf8_path, wpath, S3_MAX_PATH_UTF8) <= 0) {
        cJSON_free(printed);
        return S3_ERR_IO;
    }
    FILE *fp = _wfopen(wpath, L"wb");
    if (!fp) {
        cJSON_free(printed);
        return S3_ERR_IO;
    }
    size_t len = strlen(printed);
    bool ok = fwrite(printed, 1, len, fp) == len;
    fclose(fp);
    cJSON_free(printed);
    if (!ok) return S3_ERR_IO;

    snprintf(proj->project_path, sizeof(proj->project_path), "%s", utf8_path);
    proj->dirty = false;
    return S3_OK;
}

S3Result s3_project_load(S3Project *proj, const char *utf8_path) {
    if (!proj || !utf8_path || !utf8_path[0]) return S3_ERR_INVALID_ARG;
    wchar_t wpath[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(utf8_path, wpath, S3_MAX_PATH_UTF8) <= 0) return S3_ERR_IO;
    FILE *fp = _wfopen(wpath, L"rb");
    if (!fp) return S3_ERR_NOT_FOUND;

    _fseeki64(fp, 0, SEEK_END);
    int64_t sz = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 64 * 1024 * 1024) {
        fclose(fp);
        return S3_ERR_IO;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return S3_ERR_NOMEM;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return S3_ERR_IO;

    s3_project_free(proj);
    s3_project_init_defaults(proj);
    proj->object_count = 0;

    cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "project_id");
    if (cJSON_IsString(jid)) snprintf(proj->project_id, sizeof(proj->project_id), "%s", jid->valuestring);
    cJSON *jcdir = cJSON_GetObjectItemCaseSensitive(root, "mask_cache_dir");
    if (cJSON_IsString(jcdir)) snprintf(proj->mask_cache_dir, sizeof(proj->mask_cache_dir), "%s", jcdir->valuestring);
    cJSON *jact = cJSON_GetObjectItemCaseSensitive(root, "active_object_id");
    if (cJSON_IsNumber(jact)) proj->active_object_id = (int32_t)jact->valuedouble;

    cJSON *src = cJSON_GetObjectItemCaseSensitive(root, "source");
    if (cJSON_IsObject(src)) {
        cJSON *sp = cJSON_GetObjectItemCaseSensitive(src, "path");
        if (cJSON_IsString(sp)) snprintf(proj->source.path, sizeof(proj->source.path), "%s", sp->valuestring);
        cJSON *sw = cJSON_GetObjectItemCaseSensitive(src, "width");
        cJSON *sh = cJSON_GetObjectItemCaseSensitive(src, "height");
        cJSON *sf = cJSON_GetObjectItemCaseSensitive(src, "frame_count");
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(src, "fps_num");
        cJSON *fd = cJSON_GetObjectItemCaseSensitive(src, "fps_den");
        cJSON *fv = cJSON_GetObjectItemCaseSensitive(src, "is_vfr");
        cJSON *du = cJSON_GetObjectItemCaseSensitive(src, "duration_us");
        if (cJSON_IsNumber(sw)) proj->source.width = (int32_t)sw->valuedouble;
        if (cJSON_IsNumber(sh)) proj->source.height = (int32_t)sh->valuedouble;
        if (cJSON_IsNumber(sf)) proj->source.frame_count = (int64_t)sf->valuedouble;
        if (cJSON_IsNumber(fn)) proj->source.fps_num = (int32_t)fn->valuedouble;
        if (cJSON_IsNumber(fd)) proj->source.fps_den = (int32_t)fd->valuedouble;
        if (cJSON_IsBool(fv)) proj->source.is_vfr = cJSON_IsTrue(fv);
        if (cJSON_IsNumber(du)) proj->source.duration_us = (int64_t)du->valuedouble;
    }

    cJSON *objs = cJSON_GetObjectItemCaseSensitive(root, "objects");
    cJSON *jo = NULL;
    cJSON_ArrayForEach(jo, objs) {
        if (proj->object_count >= S3_MAX_OBJECTS) break;
        S3ObjectDef *o = &proj->objects[proj->object_count++];
        memset(o, 0, sizeof(*o));
        cJSON *oid = cJSON_GetObjectItemCaseSensitive(jo, "object_id");
        cJSON *oname = cJSON_GetObjectItemCaseSensitive(jo, "name");
        cJSON *ocol = cJSON_GetObjectItemCaseSensitive(jo, "color_rgba");
        cJSON *oen = cJSON_GetObjectItemCaseSensitive(jo, "enabled");
        o->object_id = cJSON_IsNumber(oid) ? (int32_t)oid->valuedouble : (int32_t)proj->object_count;
        snprintf(o->name, sizeof(o->name), "%s", cJSON_IsString(oname) ? oname->valuestring : "Subject");
        o->color_rgba = k_obj_palette[(size_t)(o->object_id - 1) % 8];
        if (cJSON_IsString(ocol) && ocol->valuestring[0] == '#') {
            unsigned int val = 0;
            if (sscanf(ocol->valuestring + 1, "%x", &val) == 1) o->color_rgba = val;
        }
        o->enabled = cJSON_IsBool(oen) ? cJSON_IsTrue(oen) : true;

        cJSON *jkfs = cJSON_GetObjectItemCaseSensitive(jo, "keyframes");
        cJSON *jkf = NULL;
        cJSON_ArrayForEach(jkf, jkfs) {
            cJSON *jfi = cJSON_GetObjectItemCaseSensitive(jkf, "frame_idx");
            int64_t fidx = cJSON_IsNumber(jfi) ? (int64_t)jfi->valuedouble : 0;
            S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(o, fidx);
            if (!kf) continue;
            cJSON *jt = cJSON_GetObjectItemCaseSensitive(jkf, "text");
            if (cJSON_IsString(jt)) s3_keyframe_set_text(kf, jt->valuestring);
            cJSON *jb = cJSON_GetObjectItemCaseSensitive(jkf, "box");
            if (cJSON_IsObject(jb)) {
                cJSON *x1 = cJSON_GetObjectItemCaseSensitive(jb, "x1");
                cJSON *y1 = cJSON_GetObjectItemCaseSensitive(jb, "y1");
                cJSON *x2 = cJSON_GetObjectItemCaseSensitive(jb, "x2");
                cJSON *y2 = cJSON_GetObjectItemCaseSensitive(jb, "y2");
                if (cJSON_IsNumber(x1) && cJSON_IsNumber(y1) && cJSON_IsNumber(x2) && cJSON_IsNumber(y2)) {
                    s3_keyframe_set_box(kf, (float)x1->valuedouble, (float)y1->valuedouble,
                                        (float)x2->valuedouble, (float)y2->valuedouble);
                }
            }
            cJSON *jpts = cJSON_GetObjectItemCaseSensitive(jkf, "points");
            cJSON *jpt = NULL;
            cJSON_ArrayForEach(jpt, jpts) {
                cJSON *px = cJSON_GetObjectItemCaseSensitive(jpt, "x");
                cJSON *py = cJSON_GetObjectItemCaseSensitive(jpt, "y");
                cJSON *pl = cJSON_GetObjectItemCaseSensitive(jpt, "label");
                if (cJSON_IsNumber(px) && cJSON_IsNumber(py)) {
                    s3_keyframe_add_point(kf, (float)px->valuedouble, (float)py->valuedouble,
                                          cJSON_IsNumber(pl) ? (int32_t)pl->valuedouble : 1);
                }
            }
        }
    }
    if (proj->object_count == 0) {
        s3_project_add_object(proj, "Subject 1");
    }

    cJSON *jbg = cJSON_GetObjectItemCaseSensitive(root, "background");
    if (cJSON_IsObject(jbg)) {
        cJSON *m = cJSON_GetObjectItemCaseSensitive(jbg, "mode");
        cJSON *sc = cJSON_GetObjectItemCaseSensitive(jbg, "solid_color");
        cJSON *br = cJSON_GetObjectItemCaseSensitive(jbg, "blur_radius");
        cJSON *ds = cJSON_GetObjectItemCaseSensitive(jbg, "bg_desaturate");
        cJSON *dm = cJSON_GetObjectItemCaseSensitive(jbg, "bg_dim");
        cJSON *iv = cJSON_GetObjectItemCaseSensitive(jbg, "invert_mask");
        cJSON *mp = cJSON_GetObjectItemCaseSensitive(jbg, "media_path");
        cJSON *mf = cJSON_GetObjectItemCaseSensitive(jbg, "media_fit");
        cJSON *ml = cJSON_GetObjectItemCaseSensitive(jbg, "media_loop");
        if (cJSON_IsString(m)) proj->bg.mode = str_to_bg_mode(m->valuestring);
        if (cJSON_IsString(sc)) hex_to_rgba(sc->valuestring, proj->bg.solid_rgba);
        if (cJSON_IsNumber(br)) proj->bg.blur_radius = (float)br->valuedouble;
        if (cJSON_IsNumber(ds)) proj->bg.bg_desaturate = (float)ds->valuedouble;
        if (cJSON_IsNumber(dm)) proj->bg.bg_dim = (float)dm->valuedouble;
        if (cJSON_IsBool(iv)) proj->bg.invert_mask = cJSON_IsTrue(iv);
        if (cJSON_IsString(mp)) snprintf(proj->bg.media_path, sizeof(proj->bg.media_path), "%s", mp->valuestring);
        if (cJSON_IsString(mf)) proj->bg.media_fit = str_to_fit_mode(mf->valuestring);
        if (cJSON_IsBool(ml)) proj->bg.media_loop = cJSON_IsTrue(ml);
    }

    cJSON *jedge = cJSON_GetObjectItemCaseSensitive(root, "edge_refinement");
    if (cJSON_IsObject(jedge)) {
        cJSON *gr = cJSON_GetObjectItemCaseSensitive(jedge, "guided_radius");
        cJSON *ge = cJSON_GetObjectItemCaseSensitive(jedge, "guided_eps");
        cJSON *ed = cJSON_GetObjectItemCaseSensitive(jedge, "erode_dilate_px");
        cJSON *jfp = cJSON_GetObjectItemCaseSensitive(jedge, "feather_px");
        cJSON *dp = cJSON_GetObjectItemCaseSensitive(jedge, "despill_strength");
        cJSON *ts = cJSON_GetObjectItemCaseSensitive(jedge, "temporal_smooth");
        cJSON *hm = cJSON_GetObjectItemCaseSensitive(jedge, "ai_hair_matting");
        cJSON *tb = cJSON_GetObjectItemCaseSensitive(jedge, "trimap_band_px");
        if (cJSON_IsNumber(gr)) proj->edge.guided_radius = (int32_t)gr->valuedouble;
        if (cJSON_IsNumber(ge)) proj->edge.guided_eps = (float)ge->valuedouble;
        if (cJSON_IsNumber(ed)) proj->edge.erode_dilate_px = (float)ed->valuedouble;
        if (cJSON_IsNumber(jfp)) proj->edge.feather_px = (float)jfp->valuedouble;
        if (cJSON_IsNumber(dp)) proj->edge.despill_strength = (float)dp->valuedouble;
        if (cJSON_IsNumber(ts)) proj->edge.temporal_smooth = (float)ts->valuedouble;
        if (cJSON_IsBool(hm)) proj->edge.ai_hair_matting = cJSON_IsTrue(hm);
        if (cJSON_IsNumber(tb)) proj->edge.trimap_band_px = (int32_t)tb->valuedouble;
    }

    cJSON *jaud = cJSON_GetObjectItemCaseSensitive(root, "audio");
    if (cJSON_IsObject(jaud)) {
        cJSON *am = cJSON_GetObjectItemCaseSensitive(jaud, "mode");
        cJSON *sg = cJSON_GetObjectItemCaseSensitive(jaud, "source_gain_db");
        cJSON *bg = cJSON_GetObjectItemCaseSensitive(jaud, "bg_gain_db");
        if (cJSON_IsString(am)) proj->audio.mode = str_to_audio_mode(am->valuestring);
        if (cJSON_IsNumber(sg)) proj->audio.source_gain_db = (float)sg->valuedouble;
        if (cJSON_IsNumber(bg)) proj->audio.bg_gain_db = (float)bg->valuedouble;
    }

    cJSON *jts = cJSON_GetObjectItemCaseSensitive(root, "track_stride");
    if (cJSON_IsNumber(jts)) {
        int32_t ts = (int32_t)jts->valuedouble;
        if (ts >= 1 && ts <= 8) proj->track_stride = ts;
    }

    cJSON_Delete(root);
    snprintf(proj->project_path, sizeof(proj->project_path), "%s", utf8_path);
    proj->dirty = false;
    return S3_OK;
}
