#ifndef S3_UI_STATE_H
#define S3_UI_STATE_H

#include "d3d11_ctx.h"
#include "nk_sdl3_d3d11.h"
#include "s3_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum S3PromptTool {
    S3_TOOL_POINT = 0,
    S3_TOOL_BOX   = 1
} S3PromptTool;

typedef enum S3ViewportMode {
    S3_VIEW_COMPOSITE = 0,
    S3_VIEW_ALPHA     = 1,
    S3_VIEW_OVERLAY   = 2,
    S3_VIEW_SPLIT     = 3
} S3ViewportMode;

typedef struct S3GuiState {
    HWND hwnd;
    S3Engine *engine;
    S3D3D11Context *d3d;
    S3NuklearBackend nk;

    /* Playback & active frame */
    int64_t current_frame;
    int64_t uploaded_frame;
    uint64_t uploaded_mask_gen;
    bool playing;
    uint64_t last_play_ticks_ns;

    /* Viewport camera & overlay */
    float zoom;          /* 1.0 = Fit, >0 = multiplier */
    bool fit_mode;
    float pan_x;
    float pan_y;
    S3ViewportMode view_mode;
    float split_pos;
    bool dragging_split;

    /* Interactive SAM 3 Prompting */
    S3PromptTool active_tool;
    char text_prompt_buf[S3_MAX_PROMPT_TEXT];
    int text_prompt_len;
    bool dragging_box;
    float box_start_x;
    float box_start_y;
    float box_cur_x;
    float box_cur_y;
    bool panning;
    float pan_last_mx;
    float pan_last_my;

    /* Cached CPU buffers for current preview frame */
    uint8_t *preview_rgba;
    int32_t preview_w;
    int32_t preview_h;
    uint8_t *preview_mask;
    int32_t preview_mw;
    int32_t preview_mh;
    bool preview_has_mask;

    /* Background replacement media preview */
    S3VideoDecoder *bg_vid;
    uint8_t *bg_rgba;
    int32_t bg_w;
    int32_t bg_h;
    int64_t bg_uploaded_frame;
    char loaded_bg_path[S3_MAX_PATH_UTF8];

    /* Export modal state */
    bool export_modal_open;
    S3ExportConfig export_cfg;
    char custom_w_buf[16];
    char custom_h_buf[16];
    char custom_fps_num_buf[16];
    char custom_fps_den_buf[16];
    int32_t res_preset_idx;
    int32_t fps_preset_idx;
    int32_t codec_idx;
    bool export_queue_expanded;
    char toast_msg[256];
} S3GuiState;

void s3_gui_sync_frame_textures(S3GuiState *st);
void s3_gui_sync_bg_media(S3GuiState *st);
void s3_gui_open_video_dialog(S3GuiState *st);
void s3_gui_open_project_dialog(S3GuiState *st);
void s3_gui_save_project_dialog(S3GuiState *st);
void s3_gui_open_bg_media_dialog(S3GuiState *st);
void s3_gui_open_export_modal(S3GuiState *st);

void s3_ui_draw_topbar(S3GuiState *st, float win_w);
void s3_ui_draw_left_inspector(S3GuiState *st, float x, float y, float w, float h);
void s3_ui_draw_viewport(S3GuiState *st, float x, float y, float w, float h);
void s3_ui_draw_right_inspector(S3GuiState *st, float x, float y, float w, float h);
void s3_ui_draw_timeline_dock(S3GuiState *st, float x, float y, float w, float h);
void s3_ui_draw_export_modal(S3GuiState *st, float win_w, float win_h);

#ifdef __cplusplus
}
#endif

#endif /* S3_UI_STATE_H */
