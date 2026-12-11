#ifndef S3_CRASH_H
#define S3_CRASH_H

#include "s3_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*S3CrashContextCb)(char *out_buf, size_t out_cap, void *userdata);

/* Install Windows SEH, CRT, and signal crash handlers writing .dmp + .txt under crash_dir.
 * If crash_dir == NULL, defaults to "<exe_dir>\crash_reports" (fallback "%LOCALAPPDATA%\SAM3BGStudio\crash_reports"). */
S3Result s3_crash_install(const char *app_name, const char *crash_dir, bool show_dialog);

void s3_crash_set_show_dialog(bool show);
void s3_crash_set_context_callback(S3CrashContextCb cb, void *userdata);
const char *s3_crash_get_report_dir(void);

/* Capture a diagnostic snapshot manually (useful for support bundles or automated tests). */
S3Result s3_crash_write_diagnostic_snapshot(const char *reason,
                                            char *out_txt_path, size_t txt_cap,
                                            char *out_dmp_path, size_t dmp_cap);

#ifdef __cplusplus
}
#endif

#endif /* S3_CRASH_H */
