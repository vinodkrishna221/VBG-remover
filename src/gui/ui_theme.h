#ifndef S3_UI_THEME_H
#define S3_UI_THEME_H

#include "nk_shared.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact color tokens from DESIGN_SYSTEM.md */
#define S3_COL_OBSIDIAN      nk_rgba(11, 13, 16, 255)
#define S3_COL_PANEL         nk_rgba(19, 23, 29, 255)
#define S3_COL_CARD          nk_rgba(27, 33, 41, 255)
#define S3_COL_INPUT         nk_rgba(15, 19, 24, 255)
#define S3_COL_HOVER         nk_rgba(36, 44, 55, 255)
#define S3_COL_ACTIVE        nk_rgba(45, 55, 70, 255)
#define S3_COL_BORDER        nk_rgba(37, 45, 56, 255)

#define S3_COL_TEXT_PRI      nk_rgba(241, 245, 249, 255)
#define S3_COL_TEXT_SEC      nk_rgba(148, 163, 184, 255)
#define S3_COL_TEXT_MUTED    nk_rgba(100, 116, 139, 255)

#define S3_COL_CYAN          nk_rgba(34, 211, 238, 255)
#define S3_COL_CYAN_HOVER    nk_rgba(103, 232, 249, 255)
#define S3_COL_CYAN_TEXT     nk_rgba(6, 19, 24, 255)

#define S3_COL_POS           nk_rgba(16, 185, 129, 255)
#define S3_COL_NEG           nk_rgba(239, 68, 68, 255)
#define S3_COL_WARN          nk_rgba(245, 158, 11, 255)
#define S3_COL_PLAYHEAD      nk_rgba(244, 63, 94, 255)

void s3_ui_apply_theme(struct nk_context *ctx);
bool s3_ui_primary_button(struct nk_context *ctx, const char *label);
bool s3_ui_tool_button(struct nk_context *ctx, const char *label, bool active);
void s3_ui_badge(struct nk_context *ctx, const char *text, struct nk_color bg, struct nk_color fg);

#ifdef __cplusplus
}
#endif

#endif /* S3_UI_THEME_H */
