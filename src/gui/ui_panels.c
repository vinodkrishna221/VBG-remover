#include "ui_state.h"
#include "ui_theme.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static void format_timecode(int64_t pts_us, int32_t fps_num, int32_t fps_den, char out[32]) {
    if (pts_us < 0) pts_us = 0;
    double fps = (fps_num > 0 && fps_den > 0) ? ((double)fps_num / (double)fps_den) : 30.0;
    int64_t total_sec = pts_us / 1000000;
    int hh = (int)(total_sec / 3600);
    int mm = (int)((total_sec / 60) % 60);
    int ss = (int)(total_sec % 60);
    int ff = (int)(((double)(pts_us % 1000000) / 1000000.0) * fps);
    snprintf(out, 32, "%02d:%02d:%02d:%02d", hh, mm, ss, ff);
}

void s3_ui_draw_topbar(S3GuiState *st, float win_w) {
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    S3EngineStatus est;
    s3_engine_get_status(st->engine, &est);

    struct nk_style_window win_st = ctx->style.window;
    ctx->style.window.fixed_background = nk_style_item_color(S3_COL_PANEL);
    ctx->style.window.padding = nk_vec2(10.0f, 6.0f);
    ctx->style.window.border = 1.0f;

    if (nk_begin(ctx, "TopBar", nk_rect(0.0f, 0.0f, win_w, 44.0f), NK_WINDOW_NO_SCROLLBAR | NK_WINDOW_BORDER)) {
        nk_layout_row_begin(ctx, NK_STATIC, 28.0f, 8);

        nk_layout_row_push(ctx, 96.0f);
        if (nk_button_label(ctx, "Open Video")) s3_gui_open_video_dialog(st);

        nk_layout_row_push(ctx, 96.0f);
        if (nk_button_label(ctx, "Open .s3bg")) s3_gui_open_project_dialog(st);

        nk_layout_row_push(ctx, 88.0f);
        if (nk_button_label(ctx, proj->dirty ? "Save *" : "Save")) s3_gui_save_project_dialog(st);

        /* Clip metadata pill */
        nk_layout_row_push(ctx, 250.0f);
        if (dec) {
            const S3VideoInfo *inf = s3_video_dec_info(dec);
            double fps = inf->fps_den > 0 ? (double)inf->fps_num / (double)inf->fps_den : 30.0;
            char meta[128];
            snprintf(meta, sizeof(meta), "%dx%d  %.2f fps  %s",
                     inf->width, inf->height, fps, inf->is_vfr ? "[VFR]" : "[CFR]");
            nk_style_push_font(ctx, &st->nk.font_mono->handle);
            nk_label_colored(ctx, meta, NK_TEXT_CENTERED,
                             inf->is_vfr ? S3_COL_WARN : S3_COL_TEXT_SEC);
            nk_style_pop_font(ctx);
        } else {
            nk_label_colored(ctx, "No clip loaded", NK_TEXT_CENTERED, S3_COL_TEXT_MUTED);
        }

        /* Model status badge */
        nk_layout_row_push(ctx, 134.0f);
        if (est.model_ready) {
            s3_ui_badge(ctx, "SAM 3 DML READY", nk_rgba(16, 185, 129, 45), S3_COL_POS);
        } else if (est.models_loading) {
            s3_ui_badge(ctx, "LOADING SAM 3...", nk_rgba(34, 211, 238, 45), S3_COL_CYAN);
        } else {
            s3_ui_badge(ctx, "MODELS MISSING", nk_rgba(245, 158, 11, 45), S3_COL_WARN);
        }

        /* Live DXGI VRAM telemetry */
        nk_layout_row_push(ctx, 150.0f);
        char vram_txt[64];
        if (est.vram.dxgi_valid) {
            double used_gb = (double)est.vram.used_bytes / (1024.0 * 1024.0 * 1024.0);
            double bud_gb = (double)est.vram.budget_bytes / (1024.0 * 1024.0 * 1024.0);
            snprintf(vram_txt, sizeof(vram_txt), "VRAM %.1f/%.1f GB", used_gb, bud_gb);
            nk_style_push_font(ctx, &st->nk.font_mono->handle);
            nk_label_colored(ctx, vram_txt, NK_TEXT_RIGHT,
                             used_gb > 5.0 ? S3_COL_WARN : S3_COL_TEXT_SEC);
            nk_style_pop_font(ctx);
        } else {
            nk_label(ctx, "", NK_TEXT_RIGHT);
        }

        /* Flexible spacer */
        float used_w = 20.0f + 96 + 96 + 88 + 250 + 134 + 150 + 114 + 48;
        float spacer = win_w - used_w;
        if (spacer < 8.0f) spacer = 8.0f;
        nk_layout_row_push(ctx, spacer);
        nk_spacing(ctx, 1);

        nk_layout_row_push(ctx, 114.0f);
        if (s3_ui_primary_button(ctx, "Export...")) {
            s3_gui_open_export_modal(st);
        }
        nk_layout_row_end(ctx);
    }
    nk_end(ctx);
    ctx->style.window = win_st;
}

void s3_ui_draw_left_inspector(S3GuiState *st, float x, float y, float w, float h) {
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    S3EngineStatus est;
    s3_engine_get_status(st->engine, &est);

    if (nk_begin(ctx, "SAM3Prompts", nk_rect(x, y, w, h), NK_WINDOW_BORDER)) {
        nk_style_push_font(ctx, &st->nk.font_h1->handle);
        nk_layout_row_dynamic(ctx, 22.0f, 1);
        nk_label(ctx, "SAM 3 Detection & Prompts", NK_TEXT_LEFT);
        nk_style_pop_font(ctx);

        /* Text Concept Prompt */
        nk_layout_row_dynamic(ctx, 18.0f, 1);
        nk_label_colored(ctx, "Concept Text Prompt (e.g. \"person\"):", NK_TEXT_LEFT, S3_COL_TEXT_SEC);

        nk_layout_row_dynamic(ctx, 28.0f, 1);
        nk_edit_string(ctx, NK_EDIT_FIELD, st->text_prompt_buf, &st->text_prompt_len,
                       S3_MAX_PROMPT_TEXT - 1, nk_filter_default);
        st->text_prompt_buf[st->text_prompt_len] = '\0';

        S3ObjectDef *active_obj = s3_project_find_object(proj, proj->active_object_id);
        nk_layout_row_dynamic(ctx, 30.0f, 1);
        if (s3_ui_primary_button(ctx, "Detect Text / Prompts on Frame") && dec && active_obj) {
            S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(active_obj, st->current_frame);
            if (kf) {
                s3_keyframe_set_text(kf, st->text_prompt_buf);
                proj->dirty = true;
                s3_engine_request_segment_frame(st->engine, active_obj->object_id, st->current_frame);
            }
        }

        /* Interactive Visual Prompt Tools */
        nk_layout_row_dynamic(ctx, 10.0f, 1);
        nk_spacing(ctx, 1);
        nk_layout_row_dynamic(ctx, 18.0f, 1);
        nk_label_colored(ctx, "Visual Refinement Tools:", NK_TEXT_LEFT, S3_COL_TEXT_SEC);

        nk_layout_row_dynamic(ctx, 28.0f, 2);
        if (s3_ui_tool_button(ctx, "Point (+ / -)", st->active_tool == S3_TOOL_POINT)) {
            st->active_tool = S3_TOOL_POINT;
        }
        if (s3_ui_tool_button(ctx, "Bounding Box", st->active_tool == S3_TOOL_BOX)) {
            st->active_tool = S3_TOOL_BOX;
        }

        nk_layout_row_dynamic(ctx, 26.0f, 2);
        if (nk_button_label(ctx, "Undo Point") && dec && active_obj) {
            S3PromptKeyframe *kf = (S3PromptKeyframe *)s3_object_find_keyframe(active_obj, st->current_frame);
            S3PromptPoint rem;
            if (kf && s3_keyframe_pop_point(kf, &rem)) {
                proj->dirty = true;
                if (kf->point_count > 0 || kf->box.valid || kf->text_prompt[0]) {
                    s3_engine_request_segment_frame(st->engine, active_obj->object_id, st->current_frame);
                }
            }
        }
        if (nk_button_label(ctx, "Clear Frame") && dec && active_obj) {
            S3PromptKeyframe *kf = (S3PromptKeyframe *)s3_object_find_keyframe(active_obj, st->current_frame);
            if (kf) {
                kf->point_count = 0;
                s3_keyframe_clear_box(kf);
                s3_keyframe_set_text(kf, "");
                st->text_prompt_buf[0] = '\0';
                st->text_prompt_len = 0;
                S3MaskCache *mc = s3_engine_mask_cache(st->engine);
                if (mc) s3_mask_cache_invalidate_range(mc, active_obj->object_id,
                                                       st->current_frame, st->current_frame);
                st->uploaded_frame = -1;
            }
        }

        /* Multi-Object List */
        nk_layout_row_dynamic(ctx, 10.0f, 1);
        nk_spacing(ctx, 1);
        nk_layout_row_begin(ctx, NK_DYNAMIC, 24.0f, 2);
        nk_layout_row_push(ctx, 0.55f);
        nk_label_colored(ctx, "Tracked Objects:", NK_TEXT_LEFT, S3_COL_TEXT_SEC);
        nk_layout_row_push(ctx, 0.45f);
        if (nk_button_label(ctx, "+ Add Subject")) {
            s3_project_add_object(proj, NULL);
        }
        nk_layout_row_end(ctx);

        nk_layout_row_dynamic(ctx, 140.0f, 1);
        if (nk_group_begin(ctx, "ObjList", NK_WINDOW_BORDER)) {
            for (size_t i = 0; i < proj->object_count; ++i) {
                S3ObjectDef *o = &proj->objects[i];
                nk_layout_row_begin(ctx, NK_DYNAMIC, 26.0f, 4);

                nk_layout_row_push(ctx, 0.12f);
                nk_bool en = o->enabled ? nk_true : nk_false;
                if (nk_checkbox_label(ctx, "", &en)) {
                    o->enabled = (en == nk_true);
                    st->uploaded_frame = -1;
                }

                nk_layout_row_push(ctx, 0.10f);
                struct nk_color sw = nk_rgba((int)((o->color_rgba >> 24) & 0xFFu),
                                             (int)((o->color_rgba >> 16) & 0xFFu),
                                             (int)((o->color_rgba >> 8) & 0xFFu), 255);
                nk_button_color(ctx, sw);

                nk_layout_row_push(ctx, 0.60f);
                bool sel = (o->object_id == proj->active_object_id);
                if (s3_ui_tool_button(ctx, o->name, sel)) {
                    proj->active_object_id = o->object_id;
                    const S3PromptKeyframe *kf = s3_object_find_keyframe(o, st->current_frame);
                    if (kf) {
                        snprintf(st->text_prompt_buf, sizeof(st->text_prompt_buf), "%s", kf->text_prompt);
                        st->text_prompt_len = (int)strlen(st->text_prompt_buf);
                    }
                }

                nk_layout_row_push(ctx, 0.18f);
                if (proj->object_count > 1 && nk_button_label(ctx, "X")) {
                    S3MaskCache *mc = s3_engine_mask_cache(st->engine);
                    if (mc) s3_mask_cache_invalidate_range(mc, o->object_id, 0, -1);
                    s3_project_remove_object(proj, o->object_id);
                    st->uploaded_frame = -1;
                    nk_layout_row_end(ctx);
                    break;
                }
                nk_layout_row_end(ctx);
            }
            nk_group_end(ctx);
        }

        /* Video Tracking Propagation */
        nk_layout_row_dynamic(ctx, 10.0f, 1);
        nk_spacing(ctx, 1);
        nk_layout_row_dynamic(ctx, 18.0f, 1);
        nk_label_colored(ctx, "Video Tracking Propagation:", NK_TEXT_LEFT, S3_COL_TEXT_SEC);

        static const char *track_modes[4] = {
            "Fast Adaptive (4x Flow)",
            "Balanced Adaptive (2x Flow)",
            "Turbo Adaptive (6x Flow)",
            "Every Frame (Exact 1x)"
        };
        static const int32_t track_strides[4] = { 4, 2, 6, 1 };
        int tm_idx = 0;
        for (int i = 0; i < 4; ++i) {
            if (proj->track_stride == track_strides[i]) { tm_idx = i; break; }
        }
        nk_layout_row_dynamic(ctx, 26.0f, 1);
        int next_tm = nk_combo(ctx, track_modes, 4, tm_idx, 24, nk_vec2(w - 24.0f, 120.0f));
        if (next_tm != tm_idx) {
            proj->track_stride = track_strides[next_tm];
            proj->dirty = true;
        }

        if (est.active_task == S3_TASK_TRACK_OBJECT || est.active_task == S3_TASK_SEGMENT_FRAME) {
            nk_layout_row_dynamic(ctx, 28.0f, 1);
            if (nk_button_label(ctx, "Cancel Active Tracking")) {
                s3_engine_cancel_active_task(st->engine);
            }
        } else {
            nk_layout_row_dynamic(ctx, 28.0f, 2);
            if (nk_button_label(ctx, "< Track Back") && dec && active_obj) {
                s3_engine_request_track(st->engine, active_obj->object_id, st->current_frame, false, true);
            }
            if (nk_button_label(ctx, "Track Fwd >") && dec && active_obj) {
                s3_engine_request_track(st->engine, active_obj->object_id, st->current_frame, true, false);
            }
            nk_layout_row_dynamic(ctx, 32.0f, 1);
            if (s3_ui_primary_button(ctx, "Track Whole Clip (< Both >)") && dec && active_obj) {
                S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(active_obj, st->current_frame);
                if (kf && st->text_prompt_buf[0] && !kf->text_prompt[0]) {
                    s3_keyframe_set_text(kf, st->text_prompt_buf);
                }
                s3_engine_request_track(st->engine, active_obj->object_id, st->current_frame, true, true);
            }
        }
    }
    nk_end(ctx);
}

void s3_ui_draw_right_inspector(S3GuiState *st, float x, float y, float w, float h) {
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);

    if (nk_begin(ctx, "BgAndEdges", nk_rect(x, y, w, h), NK_WINDOW_BORDER)) {
        nk_style_push_font(ctx, &st->nk.font_h1->handle);
        nk_layout_row_dynamic(ctx, 22.0f, 1);
        nk_label(ctx, "Background & Edge Matting", NK_TEXT_LEFT);
        nk_style_pop_font(ctx);

        /* Background Mode Selector */
        nk_layout_row_dynamic(ctx, 18.0f, 1);
        nk_label_colored(ctx, "Background Mode:", NK_TEXT_LEFT, S3_COL_TEXT_SEC);

        static const char *bg_names[5] = {
            "Transparent Alpha",
            "Solid / Chroma Color",
            "Background Blur / Bokeh",
            "Image / Video Replacement",
            "Invert (Erase Object)"
        };
        nk_layout_row_dynamic(ctx, 28.0f, 1);
        int bg_idx = (int)proj->bg.mode;
        int next_bg = nk_combo(ctx, bg_names, 5, bg_idx, 26, nk_vec2(w - 24.0f, 180.0f));
        if (next_bg != bg_idx) {
            proj->bg.mode = (S3BgMode)next_bg;
            proj->dirty = true;
        }

        if (proj->bg.mode == S3_BG_SOLID_COLOR) {
            nk_layout_row_dynamic(ctx, 24.0f, 3);
            if (nk_button_label(ctx, "Green")) {
                proj->bg.solid_rgba[0] = 0.0f; proj->bg.solid_rgba[1] = 1.0f; proj->bg.solid_rgba[2] = 0.0f;
            }
            if (nk_button_label(ctx, "Blue")) {
                proj->bg.solid_rgba[0] = 0.0f; proj->bg.solid_rgba[1] = 0.0f; proj->bg.solid_rgba[2] = 1.0f;
            }
            if (nk_button_label(ctx, "White")) {
                proj->bg.solid_rgba[0] = 1.0f; proj->bg.solid_rgba[1] = 1.0f; proj->bg.solid_rgba[2] = 1.0f;
            }
            nk_layout_row_dynamic(ctx, 22.0f, 1);
            proj->bg.solid_rgba[0] = nk_propertyf(ctx, "#R:", 0.0f, proj->bg.solid_rgba[0], 1.0f, 0.01f, 0.005f);
            proj->bg.solid_rgba[1] = nk_propertyf(ctx, "#G:", 0.0f, proj->bg.solid_rgba[1], 1.0f, 0.01f, 0.005f);
            proj->bg.solid_rgba[2] = nk_propertyf(ctx, "#B:", 0.0f, proj->bg.solid_rgba[2], 1.0f, 0.01f, 0.005f);
        } else if (proj->bg.mode == S3_BG_BLUR_BOKEH) {
            nk_layout_row_dynamic(ctx, 22.0f, 1);
            proj->bg.blur_radius = nk_propertyf(ctx, "Blur Radius (px):", 0.0f, proj->bg.blur_radius, 64.0f, 0.5f, 0.25f);
            proj->bg.bg_desaturate = nk_propertyf(ctx, "Desaturate:", 0.0f, proj->bg.bg_desaturate, 1.0f, 0.02f, 0.01f);
            proj->bg.bg_dim = nk_propertyf(ctx, "Dim BG:", 0.0f, proj->bg.bg_dim, 1.0f, 0.02f, 0.01f);
        } else if (proj->bg.mode == S3_BG_CUSTOM_MEDIA) {
            nk_layout_row_dynamic(ctx, 28.0f, 1);
            if (nk_button_label(ctx, "Browse Image / Video BG...")) {
                s3_gui_open_bg_media_dialog(st);
            }
            static const char *fit_names[3] = { "Cover (Crop)", "Contain (Fit)", "Stretch" };
            nk_layout_row_dynamic(ctx, 26.0f, 1);
            proj->bg.media_fit = (S3MediaFitMode)nk_combo(
                ctx, fit_names, 3, (int)proj->bg.media_fit, 24, nk_vec2(w - 24.0f, 110.0f));
            nk_bool lp = proj->bg.media_loop ? nk_true : nk_false;
            nk_layout_row_dynamic(ctx, 22.0f, 1);
            if (nk_checkbox_label(ctx, "Loop Background Video", &lp)) {
                proj->bg.media_loop = (lp == nk_true);
            }
        }

        nk_bool inv = proj->bg.invert_mask ? nk_true : nk_false;
        nk_layout_row_dynamic(ctx, 22.0f, 1);
        if (nk_checkbox_label(ctx, "Invert Selection Mask", &inv)) {
            proj->bg.invert_mask = (inv == nk_true);
        }

        /* Edge Refinement Controls */
        nk_layout_row_dynamic(ctx, 10.0f, 1);
        nk_spacing(ctx, 1);
        nk_style_push_font(ctx, &st->nk.font_h1->handle);
        nk_layout_row_dynamic(ctx, 22.0f, 1);
        nk_label(ctx, "Edge Refinement", NK_TEXT_LEFT);
        nk_style_pop_font(ctx);

        nk_layout_row_dynamic(ctx, 22.0f, 1);
        proj->edge.guided_radius = nk_propertyi(ctx, "Guided Filter (px):", 0, proj->edge.guided_radius, 12, 1, 0.2f);
        proj->edge.erode_dilate_px = nk_propertyf(ctx, "Grow / Shrink (px):", -10.0f, proj->edge.erode_dilate_px, 10.0f, 0.25f, 0.1f);
        proj->edge.feather_px = nk_propertyf(ctx, "Edge Feather (px):", 0.0f, proj->edge.feather_px, 24.0f, 0.25f, 0.1f);
        proj->edge.despill_strength = nk_propertyf(ctx, "Color Despill:", 0.0f, proj->edge.despill_strength, 1.0f, 0.02f, 0.01f);
        proj->edge.temporal_smooth = nk_propertyf(ctx, "Temporal Smooth:", 0.0f, proj->edge.temporal_smooth, 0.9f, 0.02f, 0.01f);

        nk_bool hair = proj->edge.ai_hair_matting ? nk_true : nk_false;
        nk_layout_row_dynamic(ctx, 24.0f, 1);
        if (nk_checkbox_label(ctx, "AI Hair Matting on Export (ViTMatte)", &hair)) {
            proj->edge.ai_hair_matting = (hair == nk_true);
        }

        /* Audio Mix Controls */
        nk_layout_row_dynamic(ctx, 10.0f, 1);
        nk_spacing(ctx, 1);
        nk_style_push_font(ctx, &st->nk.font_h1->handle);
        nk_layout_row_dynamic(ctx, 22.0f, 1);
        nk_label(ctx, "Audio Pipeline", NK_TEXT_LEFT);
        nk_style_pop_font(ctx);

        static const char *aud_names[4] = {
            "Keep Source Audio",
            "Use Background Audio",
            "Mix Source + Background",
            "Mute Audio"
        };
        nk_layout_row_dynamic(ctx, 26.0f, 1);
        proj->audio.mode = (S3AudioMode)nk_combo(
            ctx, aud_names, 4, (int)proj->audio.mode, 24, nk_vec2(w - 24.0f, 140.0f));
        if (proj->audio.mode == S3_AUDIO_KEEP_SOURCE || proj->audio.mode == S3_AUDIO_MIX_BOTH) {
            nk_layout_row_dynamic(ctx, 22.0f, 1);
            proj->audio.source_gain_db = nk_propertyf(ctx, "Source Gain (dB):", -36.0f, proj->audio.source_gain_db, 12.0f, 0.5f, 0.2f);
        }
        if (proj->audio.mode == S3_AUDIO_USE_BG || proj->audio.mode == S3_AUDIO_MIX_BOTH) {
            nk_layout_row_dynamic(ctx, 22.0f, 1);
            proj->audio.bg_gain_db = nk_propertyf(ctx, "BG Gain (dB):", -36.0f, proj->audio.bg_gain_db, 12.0f, 0.5f, 0.2f);
        }
    }
    nk_end(ctx);
}

void s3_ui_draw_timeline_dock(S3GuiState *st, float x, float y, float w, float h) {
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    S3MaskCache *mc = s3_engine_mask_cache(st->engine);
    S3EngineStatus est;
    s3_engine_get_status(st->engine, &est);

    if (nk_begin(ctx, "TimelineDock", nk_rect(x, y, w, h), NK_WINDOW_BORDER | NK_WINDOW_NO_SCROLLBAR)) {
        int64_t fcount = dec ? s3_video_dec_frame_count(dec) : 0;
        const S3VideoInfo *inf = dec ? s3_video_dec_info(dec) : NULL;

        /* Row 1: Transport & Monospace Timecode */
        nk_layout_row_begin(ctx, NK_STATIC, 28.0f, 9);
        nk_layout_row_push(ctx, 36.0f);
        if (nk_button_label(ctx, "|<") && fcount > 0) { st->current_frame = 0; st->playing = false; }
        nk_layout_row_push(ctx, 36.0f);
        if (nk_button_label(ctx, "<1") && fcount > 0 && st->current_frame > 0) { st->current_frame--; st->playing = false; }
        nk_layout_row_push(ctx, 74.0f);
        if (s3_ui_tool_button(ctx, st->playing ? "Pause" : "Play", st->playing) && fcount > 0) {
            st->playing = !st->playing;
            st->last_play_ticks_ns = SDL_GetTicksNS();
        }
        nk_layout_row_push(ctx, 36.0f);
        if (nk_button_label(ctx, "1>") && fcount > 0 && st->current_frame + 1 < fcount) { st->current_frame++; st->playing = false; }
        nk_layout_row_push(ctx, 36.0f);
        if (nk_button_label(ctx, ">|") && fcount > 0) { st->current_frame = fcount - 1; st->playing = false; }
        nk_layout_row_push(ctx, 48.0f);
        if (nk_button_label(ctx, "In [") && fcount > 0) st->export_cfg.trim_in_frame = st->current_frame;
        nk_layout_row_push(ctx, 48.0f);
        if (nk_button_label(ctx, "] Out") && fcount > 0) st->export_cfg.trim_out_frame = st->current_frame;

        nk_layout_row_push(ctx, 280.0f);
        if (dec && inf) {
            const S3FrameEntry *fe = s3_video_dec_frame_entry(dec, st->current_frame);
            char tc[32];
            format_timecode(fe ? fe->pts_us : 0, inf->fps_num, inf->fps_den, tc);
            char lbl[96];
            snprintf(lbl, sizeof(lbl), "  %s   Frame %lld / %lld", tc, (long long)st->current_frame, (long long)fcount);
            nk_style_push_font(ctx, &st->nk.font_mono->handle);
            nk_label_colored(ctx, lbl, NK_TEXT_LEFT, S3_COL_TEXT_PRI);
            nk_style_pop_font(ctx);
        } else {
            nk_label_colored(ctx, "  00:00:00:00   Frame 0 / 0", NK_TEXT_LEFT, S3_COL_TEXT_MUTED);
        }

        nk_layout_row_push(ctx, w - 660.0f > 80.0f ? w - 660.0f : 80.0f);
        nk_label_colored(ctx, est.message, NK_TEXT_RIGHT,
                         est.last_error != S3_OK ? S3_COL_NEG : S3_COL_TEXT_SEC);
        nk_layout_row_end(ctx);

        /* Row 2: Timeline Scrubber with Tracked Range + Keyframe Diamonds */
        nk_layout_row_dynamic(ctx, 56.0f, 1);
        struct nk_rect bar;
        if (nk_widget(&bar, ctx) != NK_WIDGET_INVALID) {
            struct nk_command_buffer *cmd = nk_window_get_canvas(ctx);
            nk_fill_rect(cmd, bar, 4.0f, S3_COL_INPUT);
            nk_stroke_rect(cmd, bar, 4.0f, 1.0f, S3_COL_BORDER);

            if (fcount > 1) {
                /* Draw tracked-frame coverage strip */
                float strip_y = bar.y + bar.h - 14.0f;
                int buckets = (int)bar.w / 4;
                if (buckets < 1) buckets = 1;
                if (mc) {
                    for (int b = 0; b < buckets; ++b) {
                        int64_t f_sample = ((int64_t)b * fcount) / buckets;
                        if (s3_mask_cache_has_frame(mc, proj->active_object_id, f_sample)) {
                            float bx = bar.x + ((float)b / (float)buckets) * bar.w;
                            float bw = (bar.w / (float)buckets) + 1.0f;
                            nk_fill_rect(cmd, nk_rect(bx, strip_y, bw, 8.0f), 1.0f, S3_COL_POS);
                        }
                    }
                }

                /* Trim In/Out bar */
                int64_t t_in = st->export_cfg.trim_in_frame > 0 ? st->export_cfg.trim_in_frame : 0;
                int64_t t_out = (st->export_cfg.trim_out_frame >= t_in && st->export_cfg.trim_out_frame < fcount)
                    ? st->export_cfg.trim_out_frame : (fcount - 1);
                float x_in = bar.x + ((float)t_in / (float)(fcount - 1)) * bar.w;
                float x_out = bar.x + ((float)t_out / (float)(fcount - 1)) * bar.w;
                nk_fill_rect(cmd, nk_rect(x_in, bar.y + 4.0f, x_out - x_in, 4.0f), 2.0f, nk_rgba(34, 211, 238, 120));

                /* Prompt keyframe diamonds for active object */
                const S3ObjectDef *o = s3_project_find_object(proj, proj->active_object_id);
                if (o) {
                    for (size_t k = 0; k < o->keyframe_count; ++k) {
                        float kx = bar.x + ((float)o->keyframes[k].frame_idx / (float)(fcount - 1)) * bar.w;
                        float ky = bar.y + 22.0f;
                        nk_fill_polygon(cmd, (float[]){ kx, ky - 6, kx + 6, ky, kx, ky + 6, kx - 6, ky },
                                        4, S3_COL_CYAN);
                    }
                }

                /* Interactive scrub */
                struct nk_input *inp = &ctx->input;
                if (nk_input_is_mouse_hovering_rect(inp, bar) && nk_input_is_mouse_down(inp, NK_BUTTON_LEFT)) {
                    float t = (inp->mouse.pos.x - bar.x) / bar.w;
                    if (t < 0.0f) t = 0.0f; if (t > 1.0f) t = 1.0f;
                    st->current_frame = (int64_t)llround((double)t * (double)(fcount - 1));
                    st->playing = false;
                }

                /* Playhead needle */
                float px = bar.x + ((float)st->current_frame / (float)(fcount - 1)) * bar.w;
                nk_stroke_line(cmd, px, bar.y, px, bar.y + bar.h, 2.0f, S3_COL_PLAYHEAD);
                nk_fill_rect(cmd, nk_rect(px - 5.0f, bar.y, 10.0f, 10.0f), 2.0f, S3_COL_PLAYHEAD);
            }
        }

        /* Row 3: Active Background Task Progress + Export Queue Summary */
        S3ExportJob jobs[8];
        size_t qn = s3_engine_get_export_queue(st->engine, jobs, 8);
        nk_layout_row_begin(ctx, NK_DYNAMIC, 22.0f, 3);
        nk_layout_row_push(ctx, 0.55f);
        nk_size p_cur = (nk_size)(est.progress_cur > 0 ? est.progress_cur : 0);
        nk_size p_tot = (nk_size)(est.progress_total > 0 ? est.progress_total : 1);
        nk_progress(ctx, &p_cur, p_tot, nk_false);

        nk_layout_row_push(ctx, 0.30f);
        int active_jobs = 0, done_jobs = 0;
        for (size_t i = 0; i < qn; ++i) {
            if (jobs[i].completed) done_jobs++;
            else if (!jobs[i].failed) active_jobs++;
        }
        char qtxt[96];
        snprintf(qtxt, sizeof(qtxt), "Export Queue: %d pending, %d done", active_jobs, done_jobs);
        nk_label_colored(ctx, qtxt, NK_TEXT_CENTERED, S3_COL_TEXT_SEC);

        nk_layout_row_push(ctx, 0.15f);
        if (est.active_task == S3_TASK_EXPORT && nk_button_label(ctx, "Stop Export")) {
            s3_engine_cancel_active_task(st->engine);
        } else {
            nk_label(ctx, "", NK_TEXT_RIGHT);
        }
        nk_layout_row_end(ctx);
    }
    nk_end(ctx);
}
