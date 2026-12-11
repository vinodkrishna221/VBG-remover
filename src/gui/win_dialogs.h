#ifndef S3_WIN_DIALOGS_H
#define S3_WIN_DIALOGS_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

bool s3_dialog_open_file(HWND owner, const wchar_t *title, const wchar_t *filter,
                         char *out_utf8, size_t out_cap);

bool s3_dialog_save_file(HWND owner, const wchar_t *title, const wchar_t *filter,
                         const wchar_t *default_ext, const char *initial_name_utf8,
                         char *out_utf8, size_t out_cap);

bool s3_dialog_pick_folder(HWND owner, const wchar_t *title,
                           char *out_utf8, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* S3_WIN_DIALOGS_H */
