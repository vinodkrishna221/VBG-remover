#include "ui_state.h"
#include "ui_theme.h"
#include "win_dialogs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const int32_t k_res_w[] = { 0, 854, 1280, 1920, 2560, 3840, 7680, 1080, 1080, -1 };
static const int32_t k_res_h[] = { 0, 480,  720, 1080, 1440, 2160, 4320, 1920, 1080, -1 };
static const char *k_res_names[] = {
    "Match Source",
    "480p (854x480)",
    "720p HD (1280x720)",
    "1080p FHD (1920x1080)",
    "1440p QHD (2560x1440)",
    "4K UHD (3840x2160)",
    "8K UHD (7680x4320)",
    "Vertical 9:16 (1080x1920)",
    "Square 1:1 (1080x1080)",
    "Custom WxH..."
};

static const int32_t k_fps_num[] = { 0, 24000, 24, 25, 30000, 30, 50, 60000, 60, 120, -1 };
static const int32_t k_fps_den[] = { 0,  1001,  1,  1,  1001,  1,  1,  1001,  1,   1, -1 };
static const char *k_fps_names[] = {
    "Match Source FPS",
    "23.976 fps (Film NTSC)",
    "24 fps (Cinema)",
    "25 fps (PAL)",
    "29.97 fps (NTSC)",
    "30 fps",
    "50 fps",
    "59.94 fps",
    "60 fps",
    "120 fps",
    "Custom Rational (num/den)..."
};

static const char *default_ext_for_codec(S3ExportCodec c) {
    switch (c) {
    case S3_CODEC_PRORES_4444:
    case S3_CODEC_PRORES_422_HQ: return "mov";
    case S3_CODEC_VP9_ALPHA:     return "webm";
    case S3_CODEC_FFV1_ALPHA:    return "mkv";
    case S3_CODEC_WEBP_ANIM:     return "webp";
    case S3_CODEC_GIF:           return "gif";
    default:                     return "mp4";
    }
}

void s3_ui_draw_export_modal(S3GuiState *st, float win_w, float win_h) {
    if (!st->export_modal_open) return;
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);
    const S3VideoInfo *inf = dec ? s3_video_dec_info(dec) : NULL;

    float mw = 620.0f;
    float mh = 540.0f;
    float mx = (win_w - mw) * 0.5f;
    float my = (win_h - mh) * 0.5f;

    if (nk_begin(ctx, "Export Video — Any Resolution, FPS & Format",
                 nk_rect(mx, my, mw, mh),
                 NK_WINDOW_TITLE | NK_WINDOW_BORDER | NK_WINDOW_MOVABLE)) {
        /* 1. Format / Codec */
        static const char *codec_labels[12] = {
            "MP4 H.264 (NVENC / x264)",
            "MP4 HEVC / H.265 (NVENC / x265)",
            "MP4 AV1 (NVENC / SVT-AV1)",
            "MOV Apple ProRes 4444 (True Alpha)",
            "MOV Apple ProRes 422 HQ",
            "WebM VP9 (True Alpha)",
            "MKV FFV1 Lossless (True Alpha)",
            "PNG Image Sequence (RGBA Folder)",
            "OpenEXR Sequence (RGBA Folder)",
            "Animated WebP (Alpha)",
            "Animated GIF (Alpha)",
            "Stacked RGB + Luma Matte (MP4)"
        };

        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "Output Format / Codec:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        int next_c = nk_combo(ctx, codec_labels, 12, st->codec_idx, 24, nk_vec2(400.0f, 240.0f));
        if (next_c != st->codec_idx) {
            st->codec_idx = next_c;
            st->export_cfg.codec = (S3ExportCodec)next_c;
            st->export_cfg.output_path[0] = '\0';
        }
        nk_layout_row_end(ctx);

        if (proj->bg.mode == S3_BG_TRANSPARENT && !s3_export_codec_supports_alpha(st->export_cfg.codec)) {
            nk_layout_row_dynamic(ctx, 20.0f, 1);
            nk_label_colored(ctx, "Note: Selected codec has no alpha channel (transparent BG renders over black).",
                             NK_TEXT_LEFT, S3_COL_WARN);
        }

        /* 2. Arbitrary Resolution + Aspect Scaling */
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "Target Resolution:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        int next_r = nk_combo(ctx, k_res_names, 10, st->res_preset_idx, 24, nk_vec2(400.0f, 220.0f));
        if (next_r != st->res_preset_idx) {
            st->res_preset_idx = next_r;
            if (k_res_w[next_r] >= 0) {
                st->export_cfg.target_width = k_res_w[next_r];
                st->export_cfg.target_height = k_res_h[next_r];
                snprintf(st->custom_w_buf, sizeof(st->custom_w_buf), "%d",
                         k_res_w[next_r] > 0 ? k_res_w[next_r] : (inf ? inf->width : 1920));
                snprintf(st->custom_h_buf, sizeof(st->custom_h_buf), "%d",
                         k_res_h[next_r] > 0 ? k_res_h[next_r] : (inf ? inf->height : 1080));
            }
        }
        nk_layout_row_end(ctx);

        if (st->res_preset_idx == 9) {
            nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 4);
            nk_layout_row_push(ctx, 0.30f);
            nk_label(ctx, "Custom W x H:", NK_TEXT_LEFT);
            nk_layout_row_push(ctx, 0.30f);
            nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, st->custom_w_buf, sizeof(st->custom_w_buf), nk_filter_decimal);
            nk_layout_row_push(ctx, 0.10f);
            nk_label(ctx, "x", NK_TEXT_CENTERED);
            nk_layout_row_push(ctx, 0.30f);
            nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, st->custom_h_buf, sizeof(st->custom_h_buf), nk_filter_decimal);
            nk_layout_row_end(ctx);
            st->export_cfg.target_width = atoi(st->custom_w_buf);
            st->export_cfg.target_height = atoi(st->custom_h_buf);
        }

        static const char *asp_names[4] = { "Fit (Letterbox)", "Fill (Center Crop)", "Stretch", "Pad (1:1 Center)" };
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "Aspect Scaling:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        st->export_cfg.aspect_mode = (S3AspectMode)nk_combo(
            ctx, asp_names, 4, (int)st->export_cfg.aspect_mode, 24, nk_vec2(400.0f, 130.0f));
        nk_layout_row_end(ctx);

        /* 3. Arbitrary FPS & Resampling */
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "Target Frame Rate:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        int next_f = nk_combo(ctx, k_fps_names, 11, st->fps_preset_idx, 24, nk_vec2(400.0f, 220.0f));
        if (next_f != st->fps_preset_idx) {
            st->fps_preset_idx = next_f;
            if (k_fps_num[next_f] >= 0) {
                st->export_cfg.target_fps_num = k_fps_num[next_f];
                st->export_cfg.target_fps_den = k_fps_den[next_f];
            }
        }
        nk_layout_row_end(ctx);

        if (st->fps_preset_idx == 10) {
            nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 4);
            nk_layout_row_push(ctx, 0.30f);
            nk_label(ctx, "Custom FPS (Num/Den):", NK_TEXT_LEFT);
            nk_layout_row_push(ctx, 0.30f);
            nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, st->custom_fps_num_buf, sizeof(st->custom_fps_num_buf), nk_filter_decimal);
            nk_layout_row_push(ctx, 0.10f);
            nk_label(ctx, "/", NK_TEXT_CENTERED);
            nk_layout_row_push(ctx, 0.30f);
            nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, st->custom_fps_den_buf, sizeof(st->custom_fps_den_buf), nk_filter_decimal);
            nk_layout_row_end(ctx);
            st->export_cfg.target_fps_num = atoi(st->custom_fps_num_buf);
            st->export_cfg.target_fps_den = atoi(st->custom_fps_den_buf);
            if (st->export_cfg.target_fps_den <= 0) st->export_cfg.target_fps_den = 1;
        }

        static const char *fps_modes[3] = { "Drop / Duplicate (Fast CFR)", "Frame Blend (Smooth Downsample)", "Motion Interpolation (Slow)" };
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "FPS Resampling:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        st->export_cfg.fps_mode = (S3FpsResampleMode)nk_combo(
            ctx, fps_modes, 3, (int)st->export_cfg.fps_mode, 24, nk_vec2(400.0f, 110.0f));
        nk_layout_row_end(ctx);

        /* 4. Quality & Speed */
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 2);
        nk_layout_row_push(ctx, 0.30f);
        nk_label(ctx, "Quality (CRF / CQ):", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.70f);
        st->export_cfg.crf_or_cq = nk_propertyi(ctx, "#", 1, st->export_cfg.crf_or_cq, 51, 1, 0.2f);
        nk_layout_row_end(ctx);

        /* 5. Output Path */
        nk_layout_row_begin(ctx, NK_DYNAMIC, 28.0f, 3);
        nk_layout_row_push(ctx, 0.25f);
        nk_label(ctx, "Output Path:", NK_TEXT_LEFT);
        nk_layout_row_push(ctx, 0.55f);
        int plen = (int)strlen(st->export_cfg.output_path);
        nk_edit_string(ctx, NK_EDIT_FIELD, st->export_cfg.output_path, &plen,
                       S3_MAX_PATH_UTF8 - 1, nk_filter_default);
        st->export_cfg.output_path[plen] = '\0';
        nk_layout_row_push(ctx, 0.20f);
        if (nk_button_label(ctx, "Browse...")) {
            if (st->export_cfg.codec == S3_CODEC_PNG_SEQ || st->export_cfg.codec == S3_CODEC_EXR_SEQ) {
                s3_dialog_pick_folder(st->hwnd, L"Select Output Sequence Folder",
                                      st->export_cfg.output_path, sizeof(st->export_cfg.output_path));
            } else {
                char ext_w[16];
                snprintf(ext_w, sizeof(ext_w), "%s", default_ext_for_codec(st->export_cfg.codec));
                wchar_t wext[16];
                s3_utf8_to_wide(ext_w, wext, 16);
                s3_dialog_save_file(st->hwnd, L"Export Video",
                                    L"Media Files\0*.mp4;*.mov;*.webm;*.mkv;*.webp;*.gif\0All Files\0*.*\0",
                                    wext, "export_output",
                                    st->export_cfg.output_path, sizeof(st->export_cfg.output_path));
            }
        }
        nk_layout_row_end(ctx);

        /* Pre-flight dimension display */
        if (inf) {
            int32_t eff_w = 0, eff_h = 0;
            char err[128] = { 0 };
            S3Result pf = s3_export_preflight(inf, &st->export_cfg, &eff_w, &eff_h, err, sizeof(err));
            char info_line[160];
            if (pf == S3_OK || !st->export_cfg.output_path[0]) {
                int32_t cw = st->export_cfg.target_width > 0 ? st->export_cfg.target_width : inf->width;
                int32_t ch = st->export_cfg.target_height > 0 ? st->export_cfg.target_height : inf->height;
                if (s3_export_codec_requires_even_dims(st->export_cfg.codec)) { cw &= ~1; ch &= ~1; }
                snprintf(info_line, sizeof(info_line), "Effective Output: %dx%d  |  Frames: %lld -> %lld",
                         cw, ch, (long long)st->export_cfg.trim_in_frame,
                         (long long)(st->export_cfg.trim_out_frame >= 0 ? st->export_cfg.trim_out_frame : inf->frame_count - 1));
                nk_layout_row_dynamic(ctx, 22.0f, 1);
                nk_style_push_font(ctx, &st->nk.font_mono->handle);
                nk_label_colored(ctx, info_line, NK_TEXT_LEFT, S3_COL_TEXT_SEC);
                nk_style_pop_font(ctx);
            }
        }

        nk_layout_row_dynamic(ctx, 16.0f, 1);
        nk_spacing(ctx, 1);

        nk_layout_row_begin(ctx, NK_DYNAMIC, 34.0f, 2);
        nk_layout_row_push(ctx, 0.5f);
        if (nk_button_label(ctx, "Cancel")) {
            st->export_modal_open = false;
        }
        nk_layout_row_push(ctx, 0.5f);
        if (s3_ui_primary_button(ctx, "Add to Export Queue")) {
            if (!st->export_cfg.output_path[0]) {
                snprintf(st->export_cfg.output_path, sizeof(st->export_cfg.output_path),
                         "sam3_export.%s", default_ext_for_codec(st->export_cfg.codec));
            }
            st->export_cfg.bg = proj->bg;
            st->export_cfg.edge = proj->edge;
            st->export_cfg.audio = proj->audio;
            s3_engine_enqueue_export(st->engine, &st->export_cfg);
            st->export_modal_open = false;
        }
        nk_layout_row_end(ctx);
    }
    nk_end(ctx);
}
