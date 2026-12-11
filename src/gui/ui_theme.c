#include "ui_theme.h"

#include <string.h>

void s3_ui_apply_theme(struct nk_context *ctx) {
    struct nk_color table[NK_COLOR_COUNT];
    table[NK_COLOR_TEXT] = S3_COL_TEXT_PRI;
    table[NK_COLOR_WINDOW] = S3_COL_PANEL;
    table[NK_COLOR_HEADER] = S3_COL_CARD;
    table[NK_COLOR_BORDER] = S3_COL_BORDER;
    table[NK_COLOR_BUTTON] = S3_COL_CARD;
    table[NK_COLOR_BUTTON_HOVER] = S3_COL_HOVER;
    table[NK_COLOR_BUTTON_ACTIVE] = S3_COL_ACTIVE;
    table[NK_COLOR_TOGGLE] = S3_COL_CARD;
    table[NK_COLOR_TOGGLE_HOVER] = S3_COL_HOVER;
    table[NK_COLOR_TOGGLE_CURSOR] = S3_COL_CYAN;
    table[NK_COLOR_SELECT] = S3_COL_CARD;
    table[NK_COLOR_SELECT_ACTIVE] = S3_COL_ACTIVE;
    table[NK_COLOR_SLIDER] = S3_COL_INPUT;
    table[NK_COLOR_SLIDER_CURSOR] = S3_COL_CYAN;
    table[NK_COLOR_SLIDER_CURSOR_HOVER] = S3_COL_CYAN_HOVER;
    table[NK_COLOR_SLIDER_CURSOR_ACTIVE] = S3_COL_CYAN;
    table[NK_COLOR_PROPERTY] = S3_COL_INPUT;
    table[NK_COLOR_EDIT] = S3_COL_INPUT;
    table[NK_COLOR_EDIT_CURSOR] = S3_COL_CYAN;
    table[NK_COLOR_COMBO] = S3_COL_INPUT;
    table[NK_COLOR_CHART] = S3_COL_INPUT;
    table[NK_COLOR_CHART_COLOR] = S3_COL_CYAN;
    table[NK_COLOR_CHART_COLOR_HIGHLIGHT] = S3_COL_CYAN_HOVER;
    table[NK_COLOR_SCROLLBAR] = S3_COL_OBSIDIAN;
    table[NK_COLOR_SCROLLBAR_CURSOR] = S3_COL_HOVER;
    table[NK_COLOR_SCROLLBAR_CURSOR_HOVER] = S3_COL_ACTIVE;
    table[NK_COLOR_SCROLLBAR_CURSOR_ACTIVE] = S3_COL_CYAN;
    table[NK_COLOR_TAB_HEADER] = S3_COL_CARD;
    table[NK_COLOR_KNOB] = S3_COL_CARD;
    table[NK_COLOR_KNOB_CURSOR] = S3_COL_CYAN;
    table[NK_COLOR_KNOB_CURSOR_HOVER] = S3_COL_CYAN_HOVER;
    table[NK_COLOR_KNOB_CURSOR_ACTIVE] = S3_COL_CYAN;

    nk_style_from_table(ctx, table);

    ctx->style.window.padding = nk_vec2(10.0f, 8.0f);
    ctx->style.window.spacing = nk_vec2(6.0f, 8.0f);
    ctx->style.window.border = 1.0f;
    ctx->style.window.rounding = 4.0f;
    ctx->style.window.group_border = 1.0f;
    ctx->style.window.group_padding = nk_vec2(8.0f, 8.0f);

    ctx->style.button.rounding = 4.0f;
    ctx->style.button.border = 1.0f;
    ctx->style.button.padding = nk_vec2(8.0f, 4.0f);

    ctx->style.edit.rounding = 4.0f;
    ctx->style.edit.border = 1.0f;
    ctx->style.edit.padding = nk_vec2(8.0f, 5.0f);

    ctx->style.combo.rounding = 4.0f;
    ctx->style.combo.border = 1.0f;

    ctx->style.slider.bar_height = 6.0f;
    ctx->style.slider.cursor_size = nk_vec2(14.0f, 14.0f);
    ctx->style.slider.rounding = 3.0f;

    ctx->style.checkbox.border = 1.0f;
    ctx->style.checkbox.border_color = S3_COL_TEXT_MUTED;
    ctx->style.checkbox.spacing = 6.0f;

    ctx->style.progress.rounding = 4.0f;
    ctx->style.progress.cursor_normal = nk_style_item_color(S3_COL_CYAN);
    ctx->style.progress.cursor_hover = nk_style_item_color(S3_COL_CYAN_HOVER);
    ctx->style.progress.cursor_active = nk_style_item_color(S3_COL_CYAN);
}

bool s3_ui_primary_button(struct nk_context *ctx, const char *label) {
    struct nk_style_button st = ctx->style.button;
    st.normal = nk_style_item_color(S3_COL_CYAN);
    st.hover = nk_style_item_color(S3_COL_CYAN_HOVER);
    st.active = nk_style_item_color(S3_COL_CYAN);
    st.border_color = S3_COL_CYAN;
    st.text_normal = S3_COL_CYAN_TEXT;
    st.text_hover = S3_COL_CYAN_TEXT;
    st.text_active = S3_COL_CYAN_TEXT;
    st.text_background = S3_COL_CYAN;
    return nk_button_label_styled(ctx, &st, label) != 0;
}

bool s3_ui_tool_button(struct nk_context *ctx, const char *label, bool active) {
    if (!active) return nk_button_label(ctx, label) != 0;
    struct nk_style_button st = ctx->style.button;
    st.normal = nk_style_item_color(S3_COL_ACTIVE);
    st.hover = nk_style_item_color(S3_COL_ACTIVE);
    st.border_color = S3_COL_CYAN;
    st.border = 1.5f;
    st.text_normal = S3_COL_CYAN;
    st.text_hover = S3_COL_CYAN_HOVER;
    return nk_button_label_styled(ctx, &st, label) != 0;
}

void s3_ui_badge(struct nk_context *ctx, const char *text, struct nk_color bg, struct nk_color fg) {
    struct nk_rect bounds;
    enum nk_widget_layout_states state = nk_widget(&bounds, ctx);
    if (state == NK_WIDGET_INVALID) return;
    struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
    nk_fill_rect(canvas, bounds, bounds.h * 0.5f, bg);
    const struct nk_user_font *f = ctx->style.font;
    float tw = f->width(f->userdata, f->height, text, (int)strlen(text));
    struct nk_rect tr = nk_rect(
        bounds.x + (bounds.w - tw) * 0.5f,
        bounds.y + (bounds.h - f->height) * 0.5f,
        tw + 2.0f, f->height + 2.0f);
    nk_draw_text(canvas, tr, text, (int)strlen(text), f, bg, fg);
}
