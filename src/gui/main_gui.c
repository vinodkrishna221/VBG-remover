#define SDL_MAIN_HANDLED
#include "s3_crash.h"
#include "s3_log.h"
#include "ui_state.h"
#include "ui_theme.h"
#include "win_dialogs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void resolve_exe_dir(char out_dir[S3_MAX_PATH_UTF8]) {
    wchar_t wexe[S3_MAX_PATH_UTF8] = { 0 };
    GetModuleFileNameW(NULL, wexe, S3_MAX_PATH_UTF8);
    s3_wide_to_utf8(wexe, out_dir, S3_MAX_PATH_UTF8);
    char *slash = strrchr(out_dir, '\\');
    if (slash) *slash = '\0';
}

static bool dir_has_file(const char *dir, const char *fname) {
    char p[S3_MAX_PATH_UTF8];
    snprintf(p, sizeof(p), "%s\\%s", dir, fname);
    return s3_file_exists(p);
}

static void find_models_dir(const char *exe_dir, char out_models[S3_MAX_PATH_UTF8]) {
    const char *rels[4] = {
        "models\\sam3_fp16",
        "..\\models\\sam3_fp16",
        "..\\..\\models\\sam3_fp16",
        "..\\..\\..\\models\\sam3_fp16"
    };
    for (int i = 0; i < 4; ++i) {
        char cand[S3_MAX_PATH_UTF8];
        snprintf(cand, sizeof(cand), "%s\\%s", exe_dir, rels[i]);
        if (dir_has_file(cand, "sam3_image_encoder_inst.onnx")) {
            snprintf(out_models, S3_MAX_PATH_UTF8, "%s", cand);
            return;
        }
    }
    snprintf(out_models, S3_MAX_PATH_UTF8, "%s\\models\\sam3_fp16", exe_dir);
}

static void reset_session_buffers(S3GuiState *st) {
    free(st->preview_rgba);
    st->preview_rgba = NULL;
    free(st->preview_mask);
    st->preview_mask = NULL;
    st->preview_w = 0;
    st->preview_h = 0;
    st->preview_mw = 0;
    st->preview_mh = 0;
    st->current_frame = 0;
    st->uploaded_frame = -1;
    st->playing = false;
    st->fit_mode = true;
    st->pan_x = 0.0f;
    st->pan_y = 0.0f;

    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    if (dec) {
        const S3VideoInfo *inf = s3_video_dec_info(dec);
        st->export_cfg = s3_engine_project(st->engine)->last_export;
        st->export_cfg.trim_in_frame = 0;
        st->export_cfg.trim_out_frame = inf->frame_count > 0 ? (inf->frame_count - 1) : 0;
        snprintf(st->custom_w_buf, sizeof(st->custom_w_buf), "%d", inf->width);
        snprintf(st->custom_h_buf, sizeof(st->custom_h_buf), "%d", inf->height);
        snprintf(st->custom_fps_num_buf, sizeof(st->custom_fps_num_buf), "%d", inf->fps_num);
        snprintf(st->custom_fps_den_buf, sizeof(st->custom_fps_den_buf), "%d", inf->fps_den);
    }
}

void s3_gui_open_video_dialog(S3GuiState *st) {
    char path[S3_MAX_PATH_UTF8] = { 0 };
    if (s3_dialog_open_file(st->hwnd, L"Open Any Video or Image",
                            L"Video & Media Files\0*.mp4;*.mov;*.mkv;*.webm;*.avi;*.mxf;*.ts;*.m2ts;*.flv;*.gif;*.png;*.jpg\0All Files\0*.*\0",
                            path, sizeof(path))) {
        if (s3_engine_open_video(st->engine, path) == S3_OK) {
            reset_session_buffers(st);
        }
    }
}

void s3_gui_open_project_dialog(S3GuiState *st) {
    char path[S3_MAX_PATH_UTF8] = { 0 };
    if (s3_dialog_open_file(st->hwnd, L"Open SAM3 BG Studio Project",
                            L"SAM3 BG Project (*.s3bg)\0*.s3bg\0All Files\0*.*\0",
                            path, sizeof(path))) {
        if (s3_engine_open_project(st->engine, path) == S3_OK) {
            reset_session_buffers(st);
        }
    }
}

void s3_gui_save_project_dialog(S3GuiState *st) {
    S3Project *proj = s3_engine_project(st->engine);
    if (proj->project_path[0]) {
        s3_engine_save_project(st->engine, proj->project_path);
        return;
    }
    char path[S3_MAX_PATH_UTF8] = { 0 };
    if (s3_dialog_save_file(st->hwnd, L"Save SAM3 BG Studio Project",
                            L"SAM3 BG Project (*.s3bg)\0*.s3bg\0", L"s3bg", "project.s3bg",
                            path, sizeof(path))) {
        s3_engine_save_project(st->engine, path);
    }
}

void s3_gui_open_bg_media_dialog(S3GuiState *st) {
    char path[S3_MAX_PATH_UTF8] = { 0 };
    if (s3_dialog_open_file(st->hwnd, L"Select Background Image or Video",
                            L"Media Files\0*.mp4;*.mov;*.mkv;*.webm;*.png;*.jpg;*.jpeg;*.webp\0All Files\0*.*\0",
                            path, sizeof(path))) {
        S3Project *proj = s3_engine_project(st->engine);
        snprintf(proj->bg.media_path, sizeof(proj->bg.media_path), "%s", path);
        proj->bg.mode = S3_BG_CUSTOM_MEDIA;
        proj->dirty = true;
    }
}

void s3_gui_open_export_modal(S3GuiState *st) {
    if (!s3_engine_decoder(st->engine)) return;
    st->export_modal_open = true;
}

void s3_gui_sync_bg_media(S3GuiState *st) {
    S3Project *proj = s3_engine_project(st->engine);
    if (proj->bg.mode != S3_BG_CUSTOM_MEDIA || !proj->bg.media_path[0]) {
        if (st->loaded_bg_path[0]) {
            if (st->bg_vid) { s3_video_dec_close(st->bg_vid); st->bg_vid = NULL; }
            free(st->bg_rgba); st->bg_rgba = NULL;
            st->loaded_bg_path[0] = '\0';
            s3_d3d11_clear_bg_media(st->d3d);
        }
        return;
    }

    if (strcmp(st->loaded_bg_path, proj->bg.media_path) != 0) {
        if (st->bg_vid) { s3_video_dec_close(st->bg_vid); st->bg_vid = NULL; }
        free(st->bg_rgba); st->bg_rgba = NULL;
        st->bg_uploaded_frame = -1;
        snprintf(st->loaded_bg_path, sizeof(st->loaded_bg_path), "%s", proj->bg.media_path);

        if (s3_video_dec_open(proj->bg.media_path, 64u * 1024u * 1024u, false, &st->bg_vid) == S3_OK &&
            s3_video_dec_frame_count(st->bg_vid) > 1) {
            const S3VideoInfo *binf = s3_video_dec_info(st->bg_vid);
            st->bg_w = binf->width;
            st->bg_h = binf->height;
            st->bg_rgba = (uint8_t *)malloc((size_t)st->bg_w * (size_t)st->bg_h * 4u);
        } else {
            if (st->bg_vid) { s3_video_dec_close(st->bg_vid); st->bg_vid = NULL; }
            if (s3_image_load_rgba(proj->bg.media_path, &st->bg_w, &st->bg_h, &st->bg_rgba) == S3_OK) {
                s3_d3d11_upload_bg_media_rgba(st->d3d, st->bg_rgba, st->bg_w, st->bg_h);
            }
        }
    }

    if (st->bg_vid && st->bg_rgba) {
        S3VideoDecoder *src_dec = s3_engine_decoder(st->engine);
        const S3FrameEntry *fe = src_dec ? s3_video_dec_frame_entry(src_dec, st->current_frame) : NULL;
        int64_t pts = fe ? fe->pts_us : (st->current_frame * 33333);
        int64_t bf = s3_video_dec_frame_for_pts(st->bg_vid, pts, proj->bg.media_loop);
        if (bf != st->bg_uploaded_frame) {
            if (s3_video_dec_get_frame(st->bg_vid, bf, st->bg_rgba) == S3_OK) {
                s3_d3d11_upload_bg_media_rgba(st->d3d, st->bg_rgba, st->bg_w, st->bg_h);
                st->bg_uploaded_frame = bf;
            }
        }
    }
}

void s3_gui_sync_frame_textures(S3GuiState *st) {
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    S3MaskCache *mc = s3_engine_mask_cache(st->engine);
    S3Project *proj = s3_engine_project(st->engine);
    if (!dec) return;

    const S3VideoInfo *inf = s3_video_dec_info(dec);
    uint64_t mgen = s3_engine_mask_generation(st->engine);

    if (st->uploaded_frame != st->current_frame) {
        if (st->preview_w != inf->width || st->preview_h != inf->height || !st->preview_rgba) {
            free(st->preview_rgba);
            st->preview_w = inf->width;
            st->preview_h = inf->height;
            st->preview_rgba = (uint8_t *)malloc((size_t)inf->width * (size_t)inf->height * 4u);
        }
        if (st->preview_rgba && s3_video_dec_get_frame(dec, st->current_frame, st->preview_rgba) == S3_OK) {
            s3_d3d11_upload_source_rgba(st->d3d, st->preview_rgba, st->preview_w, st->preview_h);
            st->uploaded_frame = st->current_frame;
            st->uploaded_mask_gen = (uint64_t)-1; /* Force mask check for newly scrubbed frame */
        }
    }

    if (mc && st->uploaded_mask_gen != mgen) {
        int32_t mw = s3_mask_cache_width(mc);
        int32_t mh = s3_mask_cache_height(mc);
        if (st->preview_mw != mw || st->preview_mh != mh || !st->preview_mask) {
            free(st->preview_mask);
            st->preview_mw = mw;
            st->preview_mh = mh;
            st->preview_mask = (uint8_t *)malloc((size_t)mw * (size_t)mh);
        }
        int32_t ids[S3_MAX_OBJECTS];
        size_t cnt = 0;
        for (size_t i = 0; i < proj->object_count; ++i) {
            if (proj->objects[i].enabled) ids[cnt++] = proj->objects[i].object_id;
        }
        bool any = false;
        if (st->preview_mask &&
            s3_mask_cache_get_combined(mc, ids, cnt, st->current_frame, st->preview_mask, &any) == S3_OK &&
            any) {
            s3_d3d11_upload_mask_r8(st->d3d, st->preview_mask, mw, mh);
            st->preview_has_mask = true;
        } else {
            st->preview_has_mask = false;
        }
        st->uploaded_mask_gen = mgen;
    }

    s3_gui_sync_bg_media(st);

    const S3ObjectDef *act = s3_project_find_object(proj, proj->active_object_id);
    uint32_t tint = act ? act->color_rgba : 0x22D3EEFFu;
    s3_d3d11_render_composite(st->d3d, st->preview_has_mask, &proj->bg, &proj->edge,
                              tint, (int32_t)st->view_mode, st->split_pos);
}

static void handle_global_shortcut(S3GuiState *st, const SDL_Event *ev) {
    if (ev->type != SDL_EVENT_KEY_DOWN) return;
    /* Do not hijack keys while user is editing text inputs */
    if (st->nk.ctx.active && st->nk.ctx.active->edit.active) return;

    SDL_Keycode k = ev->key.key;
    SDL_Keymod mod = ev->key.mod;
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;

    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    int64_t fcount = dec ? s3_video_dec_frame_count(dec) : 0;
    S3Project *proj = s3_engine_project(st->engine);

    if (k == SDLK_SPACE && fcount > 0) {
        st->playing = !st->playing;
        st->last_play_ticks_ns = SDL_GetTicksNS();
    } else if (k == SDLK_LEFT && fcount > 0) {
        st->playing = false;
        st->current_frame -= shift ? 10 : 1;
        if (st->current_frame < 0) st->current_frame = 0;
    } else if (k == SDLK_RIGHT && fcount > 0) {
        st->playing = false;
        st->current_frame += shift ? 10 : 1;
        if (st->current_frame >= fcount) st->current_frame = fcount - 1;
    } else if (k == SDLK_M) {
        st->view_mode = (S3ViewportMode)(((int)st->view_mode + 1) % 4);
    } else if (k == SDLK_F) {
        st->fit_mode = true;
        st->pan_x = 0.0f;
        st->pan_y = 0.0f;
    } else if (k == SDLK_1) {
        st->fit_mode = false;
        st->zoom = 1.0f;
    } else if (k == SDLK_I && fcount > 0) {
        st->export_cfg.trim_in_frame = st->current_frame;
    } else if (k == SDLK_O && fcount > 0) {
        st->export_cfg.trim_out_frame = st->current_frame;
    } else if (k == SDLK_T && fcount > 0) {
        S3ObjectDef *act = s3_project_find_object(proj, proj->active_object_id);
        if (act) s3_engine_request_track(st->engine, act->object_id, st->current_frame, true, true);
    } else if (ctrl && k == SDLK_E) {
        s3_gui_open_export_modal(st);
    } else if (ctrl && k == SDLK_S) {
        s3_gui_save_project_dialog(st);
    } else if (ctrl && k == SDLK_Z && fcount > 0) {
        S3ObjectDef *act = s3_project_find_object(proj, proj->active_object_id);
        S3PromptKeyframe *kf = act ? (S3PromptKeyframe *)s3_object_find_keyframe(act, st->current_frame) : NULL;
        S3PromptPoint rem;
        if (kf && s3_keyframe_pop_point(kf, &rem)) {
            s3_engine_request_segment_frame(st->engine, act->object_id, st->current_frame);
        }
    }
}

static void gui_crash_context_cb(char *out_buf, size_t out_cap, void *ud) {
    S3GuiState *st = (S3GuiState *)ud;
    if (!st || !out_buf || out_cap == 0) return;
    S3Project *proj = st->engine ? s3_engine_project(st->engine) : NULL;
    S3EngineStatus est;
    memset(&est, 0, sizeof(est));
    if (st->engine) s3_engine_get_status(st->engine, &est);

    snprintf(out_buf, out_cap,
             "  Source Video   : %s\n"
             "  Resolution/FPS : %dx%d (%d/%d fps, vfr=%d)\n"
             "  Active Frame   : %lld (view_mode=%d, bg_mode=%d)\n"
             "  Models Ready   : %d (loading=%d)\n"
             "  Engine Task    : %d (%s)",
             (proj && proj->source.path[0]) ? proj->source.path : "(none)",
             proj ? proj->source.width : 0,
             proj ? proj->source.height : 0,
             proj ? proj->source.fps_num : 0,
             proj ? proj->source.fps_den : 0,
             (proj && proj->source.is_vfr) ? 1 : 0,
             (long long)st->current_frame,
             (int)st->view_mode,
             proj ? (int)proj->bg.mode : 0,
             est.model_ready ? 1 : 0,
             est.models_loading ? 1 : 0,
             (int)est.active_task,
             est.message);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmdLine, int nShowCmd) {
    (void)hInst; (void)hPrev; (void)lpCmdLine; (void)nShowCmd;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    s3_log_init(S3_LOG_INFO);

    int smoke_frames = -1;
    const char *initial_open = NULL;
    for (int i = 1; i < __argc; ++i) {
        if (strcmp(__argv[i], "--smoke-frames") == 0 && i + 1 < __argc) {
            smoke_frames = atoi(__argv[++i]);
        } else if (!initial_open && __argv[i][0] != '-') {
            initial_open = __argv[i];
        }
    }
    s3_crash_install("SAM3 BG Studio", NULL, smoke_frames <= 0);

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        S3_LOGE("gui", "SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    SDL_Rect usable = { 0, 0, 1440, 820 };
    SDL_DisplayID disp = SDL_GetPrimaryDisplay();
    if (disp && SDL_GetDisplayUsableBounds(disp, &usable)) {
        /* Keep default window comfortably inside desktop bounds at any DPI */
    }
    int init_w = usable.w > 1480 ? 1440 : (usable.w - 40);
    int init_h = usable.h > 880 ? 820 : (usable.h - 40);
    if (init_w < 1200) init_w = 1200;
    if (init_h < 700) init_h = 700;

    SDL_Window *window = SDL_CreateWindow(
        "SAM3 BG Studio", init_w, init_h,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window) {
        S3_LOGE("gui", "SDL_CreateWindow failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 1180, 700);

    HWND hwnd = (HWND)SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);

    char exe_dir[S3_MAX_PATH_UTF8];
    char shaders_dir[S3_MAX_PATH_UTF8];
    char models_dir[S3_MAX_PATH_UTF8];
    resolve_exe_dir(exe_dir);
    snprintf(shaders_dir, sizeof(shaders_dir), "%s\\shaders", exe_dir);
    find_models_dir(exe_dir, models_dir);

    RECT cr = { 0, 0, init_w, init_h };
    GetClientRect(hwnd, &cr);
    int pw = (cr.right - cr.left) > 0 ? (cr.right - cr.left) : init_w;
    int ph = (cr.bottom - cr.top) > 0 ? (cr.bottom - cr.top) : init_h;
    float dpi = SDL_GetWindowDisplayScale(window);

    S3GuiState *st = (S3GuiState *)calloc(1, sizeof(S3GuiState));
    st->hwnd = hwnd;
    st->uploaded_frame = -1;
    st->bg_uploaded_frame = -1;
    st->fit_mode = true;
    st->zoom = 1.0f;
    st->split_pos = 0.5f;
    st->export_cfg.crf_or_cq = 18;
    st->export_cfg.bitrate_kbps = 16000;
    st->export_cfg.speed_preset = 1;
    st->export_cfg.trim_out_frame = -1;

    if (s3_d3d11_create(hwnd, pw, ph, shaders_dir, &st->d3d) != S3_OK) {
        SDL_DestroyWindow(window);
        SDL_Quit();
        free(st);
        return 1;
    }
    s3_nk_init(&st->nk, window, st->d3d, shaders_dir, dpi);
    s3_ui_apply_theme(&st->nk.ctx);
    s3_engine_create(models_dir, true, &st->engine);
    s3_crash_set_context_callback(gui_crash_context_cb, st);

    if (initial_open) {
        const char *ext = strrchr(initial_open, '.');
        if (ext && _stricmp(ext, ".s3bg") == 0) s3_engine_open_project(st->engine, initial_open);
        else s3_engine_open_video(st->engine, initial_open);
        reset_session_buffers(st);
    }

    bool running = true;
    int rendered_frames = 0;
    while (running) {
        s3_nk_begin_input(&st->nk);
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (ev.type == SDL_EVENT_WINDOW_RESIZED ||
                       ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                int nw = 0, nh = 0;
                SDL_GetWindowSizeInPixels(window, &nw, &nh);
                s3_d3d11_resize(st->d3d, nw, nh);
            } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
                const char *ext = strrchr(ev.drop.data, '.');
                if (ext && _stricmp(ext, ".s3bg") == 0) s3_engine_open_project(st->engine, ev.drop.data);
                else s3_engine_open_video(st->engine, ev.drop.data);
                reset_session_buffers(st);
            } else {
                handle_global_shortcut(st, &ev);
                s3_nk_handle_sdl_event(&st->nk, &ev);
            }
        }
        s3_nk_end_input(&st->nk);

        /* Advance real-time PTS playback */
        S3VideoDecoder *dec = s3_engine_decoder(st->engine);
        if (st->playing && dec) {
            uint64_t now = SDL_GetTicksNS();
            const S3FrameEntry *cur_e = s3_video_dec_frame_entry(dec, st->current_frame);
            uint64_t step_ns = (uint64_t)((cur_e && cur_e->duration_us > 0) ? cur_e->duration_us : 33333) * 1000ULL;
            if (now - st->last_play_ticks_ns >= step_ns) {
                st->last_play_ticks_ns = now;
                if (st->current_frame + 1 < s3_video_dec_frame_count(dec)) st->current_frame++;
                else st->current_frame = 0;
            }
        }

        s3_gui_sync_frame_textures(st);

        RECT cur_cr = { 0, 0, 0, 0 };
        if (GetClientRect(hwnd, &cur_cr)) {
            int cw = cur_cr.right - cur_cr.left;
            int ch = cur_cr.bottom - cur_cr.top;
            if (cw > 0 && ch > 0 && (cw != st->d3d->win_w || ch != st->d3d->win_h)) {
                s3_d3d11_resize(st->d3d, cw, ch);
            }
        }
        int lw_i = 0, lh_i = 0;
        SDL_GetWindowSize(window, &lw_i, &lh_i);
        float win_w = lw_i > 0 ? (float)lw_i : (float)st->d3d->win_w;
        float win_h = lh_i > 0 ? (float)lh_i : (float)st->d3d->win_h;
        float top_h = 44.0f;
        float left_w = 300.0f;
        float right_w = 320.0f;
        float bot_h = 152.0f;
        float mid_h = win_h - top_h - bot_h;
        if (mid_h < 180.0f) mid_h = 180.0f;
        float center_w = win_w - left_w - right_w;
        if (center_w < 200.0f) center_w = 200.0f;

        s3_ui_draw_topbar(st, win_w);
        s3_ui_draw_left_inspector(st, 0.0f, top_h, left_w, mid_h);
        s3_ui_draw_viewport(st, left_w, top_h, center_w, mid_h);
        s3_ui_draw_right_inspector(st, left_w + center_w, top_h, right_w, mid_h);
        s3_ui_draw_timeline_dock(st, 0.0f, top_h + mid_h, win_w, bot_h);
        s3_ui_draw_export_modal(st, win_w, win_h);

        s3_d3d11_begin_ui_pass(st->d3d);
        s3_nk_render(&st->nk, win_w, win_h);
        s3_d3d11_present(st->d3d);

        rendered_frames++;
        if (smoke_frames > 0 && rendered_frames >= smoke_frames) running = false;
    }

    s3_crash_set_context_callback(NULL, NULL);
    if (st->bg_vid) s3_video_dec_close(st->bg_vid);
    free(st->bg_rgba);
    free(st->preview_mask);
    free(st->preview_rgba);
    s3_engine_destroy(st->engine);
    s3_nk_shutdown(&st->nk);
    s3_d3d11_destroy(st->d3d);
    free(st);
    SDL_DestroyWindow(window);
    SDL_Quit();
    s3_log_shutdown();
    CoUninitialize();
    return 0;
}
