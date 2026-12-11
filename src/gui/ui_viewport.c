#include "ui_state.h"
#include "ui_theme.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static struct nk_color u32_to_nk(uint32_t rgba) {
    return nk_rgba((int)((rgba >> 24) & 0xFFu),
                   (int)((rgba >> 16) & 0xFFu),
                   (int)((rgba >> 8) & 0xFFu),
                   255);
}

void s3_ui_draw_viewport(S3GuiState *st, float x, float y, float w, float h) {
    struct nk_context *ctx = &st->nk.ctx;
    S3Project *proj = s3_engine_project(st->engine);
    S3VideoDecoder *dec = s3_engine_decoder(st->engine);

    struct nk_style_window win_st = ctx->style.window;
    ctx->style.window.fixed_background = nk_style_item_color(S3_COL_OBSIDIAN);
    ctx->style.window.padding = nk_vec2(0.0f, 0.0f);
    ctx->style.window.spacing = nk_vec2(0.0f, 0.0f);
    ctx->style.window.border = 0.0f;

    if (nk_begin(ctx, "Viewport", nk_rect(x, y, w, h),
                 NK_WINDOW_NO_SCROLLBAR | NK_WINDOW_NO_INPUT * 0)) {
        float toolbar_h = 36.0f;
        float canvas_h = h - toolbar_h;
        if (canvas_h < 64.0f) canvas_h = 64.0f;

        struct nk_rect canvas_rect = nk_rect(x, y, w, canvas_h);
        struct nk_command_buffer *cmd = nk_window_get_canvas(ctx);
        nk_fill_rect(cmd, canvas_rect, 0.0f, S3_COL_OBSIDIAN);

        if (dec && st->d3d->composite_srv && st->preview_w > 0 && st->preview_h > 0) {
            float src_ar = (float)st->preview_w / (float)st->preview_h;
            float pad = 16.0f;
            float avail_w = w - pad * 2.0f;
            float avail_h = canvas_h - pad * 2.0f;
            float fit_w = avail_w;
            float fit_h = fit_w / src_ar;
            if (fit_h > avail_h) {
                fit_h = avail_h;
                fit_w = fit_h * src_ar;
            }
            float draw_w = st->fit_mode ? fit_w : (float)st->preview_w * st->zoom;
            float draw_h = st->fit_mode ? fit_h : (float)st->preview_h * st->zoom;
            float img_x = x + (w - draw_w) * 0.5f + (st->fit_mode ? 0.0f : st->pan_x);
            float img_y = y + (canvas_h - draw_h) * 0.5f + (st->fit_mode ? 0.0f : st->pan_y);
            struct nk_rect img_rect = nk_rect(img_x, img_y, draw_w, draw_h);

            struct nk_image comp_img = nk_image_ptr(st->d3d->composite_srv);
            nk_draw_image(cmd, img_rect, &comp_img, nk_rgba(255, 255, 255, 255));
            nk_stroke_rect(cmd, img_rect, 0.0f, 1.0f, S3_COL_BORDER);

            /* Mouse interactions inside canvas */
            struct nk_input *inp = &ctx->input;
            float mx = inp->mouse.pos.x;
            float my = inp->mouse.pos.y;
            bool in_canvas = nk_input_is_mouse_hovering_rect(inp, canvas_rect);
            bool in_img = (mx >= img_rect.x && mx <= img_rect.x + img_rect.w &&
                           my >= img_rect.y && my <= img_rect.y + img_rect.h);

            /* Zoom with scroll wheel over canvas */
            if (in_canvas && fabsf(inp->mouse.scroll_delta.y) > 0.01f) {
                if (st->fit_mode) {
                    st->fit_mode = false;
                    st->zoom = draw_w / (float)st->preview_w;
                }
                float factor = inp->mouse.scroll_delta.y > 0.0f ? 1.12f : 0.89f;
                st->zoom *= factor;
                if (st->zoom < 0.1f) st->zoom = 0.1f;
                if (st->zoom > 8.0f) st->zoom = 8.0f;
            }

            /* Middle-click pan */
            if (in_canvas && nk_input_is_mouse_pressed(inp, NK_BUTTON_MIDDLE)) {
                st->panning = true;
                st->pan_last_mx = mx;
                st->pan_last_my = my;
            }
            if (st->panning) {
                if (nk_input_is_mouse_down(inp, NK_BUTTON_MIDDLE)) {
                    st->fit_mode = false;
                    st->pan_x += mx - st->pan_last_mx;
                    st->pan_y += my - st->pan_last_my;
                    st->pan_last_mx = mx;
                    st->pan_last_my = my;
                } else {
                    st->panning = false;
                }
            }

            float nx = (mx - img_rect.x) / img_rect.w;
            float ny = (my - img_rect.y) / img_rect.h;
            if (nx < 0.0f) nx = 0.0f; if (nx > 1.0f) nx = 1.0f;
            if (ny < 0.0f) ny = 0.0f; if (ny > 1.0f) ny = 1.0f;

            /* Split wipe handle drag */
            if (st->view_mode == S3_VIEW_SPLIT && in_img) {
                float sx = img_rect.x + st->split_pos * img_rect.w;
                if (fabsf(mx - sx) < 10.0f && nk_input_is_mouse_pressed(inp, NK_BUTTON_LEFT)) {
                    st->dragging_split = true;
                }
            }
            if (st->dragging_split) {
                if (nk_input_is_mouse_down(inp, NK_BUTTON_LEFT)) {
                    st->split_pos = nx;
                } else {
                    st->dragging_split = false;
                }
            }

            /* SAM 3 Prompt clicks & bounding box */
            S3ObjectDef *obj = s3_project_find_object(proj, proj->active_object_id);
            if (!st->dragging_split && !st->panning && obj && in_img) {
                if (st->active_tool == S3_TOOL_POINT) {
                    int32_t lbl = -1;
                    if (nk_input_is_mouse_pressed(inp, NK_BUTTON_LEFT)) lbl = 1;
                    else if (nk_input_is_mouse_pressed(inp, NK_BUTTON_RIGHT)) lbl = 0;

                    if (lbl >= 0) {
                        S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(obj, st->current_frame);
                        if (kf && s3_keyframe_add_point(kf, nx, ny, lbl) == S3_OK) {
                            proj->dirty = true;
                            s3_engine_request_segment_frame(st->engine, obj->object_id, st->current_frame);
                        }
                    }
                } else if (st->active_tool == S3_TOOL_BOX) {
                    if (nk_input_is_mouse_pressed(inp, NK_BUTTON_LEFT)) {
                        st->dragging_box = true;
                        st->box_start_x = nx;
                        st->box_start_y = ny;
                        st->box_cur_x = nx;
                        st->box_cur_y = ny;
                    }
                }
            }

            if (st->dragging_box) {
                if (nk_input_is_mouse_down(inp, NK_BUTTON_LEFT)) {
                    st->box_cur_x = nx;
                    st->box_cur_y = ny;
                } else {
                    st->dragging_box = false;
                    if (obj && fabsf(st->box_cur_x - st->box_start_x) > 0.01f &&
                        fabsf(st->box_cur_y - st->box_start_y) > 0.01f) {
                        S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(obj, st->current_frame);
                        if (kf) {
                            s3_keyframe_set_box(kf, st->box_start_x, st->box_start_y,
                                                st->box_cur_x, st->box_cur_y);
                            proj->dirty = true;
                            s3_engine_request_segment_frame(st->engine, obj->object_id, st->current_frame);
                        }
                    }
                }
            }

            /* Draw active bounding box preview during drag */
            if (st->dragging_box) {
                float x1 = img_rect.x + (st->box_start_x < st->box_cur_x ? st->box_start_x : st->box_cur_x) * img_rect.w;
                float y1 = img_rect.y + (st->box_start_y < st->box_cur_y ? st->box_start_y : st->box_cur_y) * img_rect.h;
                float bw = fabsf(st->box_cur_x - st->box_start_x) * img_rect.w;
                float bh = fabsf(st->box_cur_y - st->box_start_y) * img_rect.h;
                nk_stroke_rect(cmd, nk_rect(x1, y1, bw, bh), 0.0f, 2.0f, S3_COL_CYAN);
            }

            /* Draw prompt pins & box for active keyframe */
            for (size_t oi = 0; oi < proj->object_count; ++oi) {
                const S3ObjectDef *o = &proj->objects[oi];
                if (!o->enabled) continue;
                const S3PromptKeyframe *kf = s3_object_find_keyframe(o, st->current_frame);
                if (!kf) continue;

                if (kf->box.valid) {
                    struct nk_rect br = nk_rect(
                        img_rect.x + kf->box.x1 * img_rect.w,
                        img_rect.y + kf->box.y1 * img_rect.h,
                        (kf->box.x2 - kf->box.x1) * img_rect.w,
                        (kf->box.y2 - kf->box.y1) * img_rect.h);
                    nk_stroke_rect(cmd, br, 0.0f, 2.0f, u32_to_nk(o->color_rgba));
                }
                for (size_t p = 0; p < kf->point_count; ++p) {
                    float px = img_rect.x + kf->points[p].x * img_rect.w;
                    float py = img_rect.y + kf->points[p].y * img_rect.h;
                    struct nk_color pc = kf->points[p].label ? S3_COL_POS : S3_COL_NEG;
                    struct nk_rect dot = nk_rect(px - 6.0f, py - 6.0f, 12.0f, 12.0f);
                    nk_fill_circle(cmd, dot, pc);
                    nk_stroke_circle(cmd, dot, 1.5f, S3_COL_TEXT_PRI);
                }
            }
        } else {
            /* Empty state drop/open card */
            struct nk_rect msg_r = nk_rect(x + w * 0.5f - 180.0f, y + canvas_h * 0.5f - 40.0f, 360.0f, 80.0f);
            nk_fill_rect(cmd, msg_r, 6.0f, S3_COL_PANEL);
            nk_stroke_rect(cmd, msg_r, 6.0f, 1.0f, S3_COL_BORDER);
            const char *msg = "Click 'Open Video' or drag & drop any video file";
            nk_draw_text(cmd, msg_r, msg, (int)strlen(msg), &st->nk.font_body->handle, S3_COL_PANEL, S3_COL_TEXT_SEC);
        }

        /* Bottom viewport toolbar strip (Fit / 100% / View Modes) */
        nk_layout_space_begin(ctx, NK_STATIC, toolbar_h, 8);
        nk_layout_space_push(ctx, nk_rect(8.0f, canvas_h + 4.0f, 54.0f, 26.0f));
        if (s3_ui_tool_button(ctx, "Fit", st->fit_mode)) {
            st->fit_mode = true;
            st->pan_x = 0.0f;
            st->pan_y = 0.0f;
        }
        nk_layout_space_push(ctx, nk_rect(66.0f, canvas_h + 4.0f, 54.0f, 26.0f));
        if (s3_ui_tool_button(ctx, "100%", !st->fit_mode && fabsf(st->zoom - 1.0f) < 0.05f)) {
            st->fit_mode = false;
            st->zoom = 1.0f;
            st->pan_x = 0.0f;
            st->pan_y = 0.0f;
        }

        static const char *vlabels[4] = { "Composite", "Alpha B&W", "Mask Overlay", "Split Wipe" };
        float vx = 140.0f;
        for (int m = 0; m < 4; ++m) {
            nk_layout_space_push(ctx, nk_rect(vx, canvas_h + 4.0f, 92.0f, 26.0f));
            if (s3_ui_tool_button(ctx, vlabels[m], (int)st->view_mode == m)) {
                st->view_mode = (S3ViewportMode)m;
            }
            vx += 96.0f;
        }

        if (st->preview_w > 0) {
            char hint[96];
            snprintf(hint, sizeof(hint), "LMB:+Pt  RMB:-Pt  Wheel:Zoom  MMB:Pan");
            nk_layout_space_push(ctx, nk_rect(w - 260.0f, canvas_h + 7.0f, 250.0f, 22.0f));
            nk_style_push_font(ctx, &st->nk.font_caption->handle);
            nk_label_colored(ctx, hint, NK_TEXT_RIGHT, S3_COL_TEXT_MUTED);
            nk_style_pop_font(ctx);
        }
        nk_layout_space_end(ctx);
    }
    nk_end(ctx);
    ctx->style.window = win_st;
}
