#include "s3_log.h"
#include "s3_types.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S3_LOG_RING_CAP 64
#define S3_LOG_LINE_CAP 320

static S3Mutex g_log_mutex;
static S3LogLevel g_min_level = S3_LOG_INFO;
static S3LogCallback g_log_cb = NULL;
static void *g_log_ud = NULL;
static bool g_log_ready = false;
static char g_log_ring[S3_LOG_RING_CAP][S3_LOG_LINE_CAP];
static size_t g_log_ring_head = 0;
static size_t g_log_ring_count = 0;

const char *s3_result_str(S3Result r) {
    switch (r) {
    case S3_OK: return "OK";
    case S3_ERR_INVALID_ARG: return "Invalid argument";
    case S3_ERR_NOMEM: return "Out of memory";
    case S3_ERR_IO: return "I/O failure";
    case S3_ERR_FFMPEG: return "FFmpeg pipeline error";
    case S3_ERR_ORT: return "ONNX Runtime inference error";
    case S3_ERR_NOT_FOUND: return "Resource not found";
    case S3_ERR_CANCELLED: return "Operation cancelled";
    case S3_ERR_VRAM_LIMIT: return "VRAM safety limit exceeded";
    case S3_ERR_UNSUPPORTED: return "Unsupported format or feature";
    default: return "Unknown error";
    }
}

void s3_mutex_init(S3Mutex *m) {
    if (!m) return;
    InitializeCriticalSection(&m->cs);
    m->initialized = true;
}

void s3_mutex_destroy(S3Mutex *m) {
    if (!m || !m->initialized) return;
    DeleteCriticalSection(&m->cs);
    m->initialized = false;
}

void s3_mutex_lock(S3Mutex *m) {
    if (m && m->initialized) EnterCriticalSection(&m->cs);
}

void s3_mutex_unlock(S3Mutex *m) {
    if (m && m->initialized) LeaveCriticalSection(&m->cs);
}

void s3_cond_init(S3Cond *c) {
    if (c) InitializeConditionVariable(&c->cv);
}

void s3_cond_wait(S3Cond *c, S3Mutex *m) {
    if (c && m && m->initialized) SleepConditionVariableCS(&c->cv, &m->cs, INFINITE);
}

bool s3_cond_wait_ms(S3Cond *c, S3Mutex *m, uint32_t timeout_ms) {
    if (!c || !m || !m->initialized) return false;
    return SleepConditionVariableCS(&c->cv, &m->cs, timeout_ms) != 0;
}

void s3_cond_signal(S3Cond *c) {
    if (c) WakeConditionVariable(&c->cv);
}

void s3_cond_broadcast(S3Cond *c) {
    if (c) WakeAllConditionVariable(&c->cv);
}

int s3_utf8_to_wide(const char *utf8, wchar_t *wide_out, int wide_cap) {
    if (!utf8 || !wide_out || wide_cap <= 0) return 0;
    return MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide_out, wide_cap);
}

int s3_wide_to_utf8(const wchar_t *wide, char *utf8_out, int utf8_cap) {
    if (!wide || !utf8_out || utf8_cap <= 0) return 0;
    return WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8_out, utf8_cap, NULL, NULL);
}

bool s3_file_exists(const char *utf8_path) {
    wchar_t wpath[S3_MAX_PATH_UTF8];
    if (!utf8_path || !utf8_path[0]) return false;
    if (s3_utf8_to_wide(utf8_path, wpath, S3_MAX_PATH_UTF8) <= 0) return false;
    DWORD attr = GetFileAttributesW(wpath);
    return (attr != INVALID_FILE_ATTRIBUTES) && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

S3Result s3_mkdir_recursive(const char *utf8_dir) {
    if (!utf8_dir || !utf8_dir[0]) return S3_ERR_INVALID_ARG;
    char tmp[S3_MAX_PATH_UTF8];
    size_t len = strlen(utf8_dir);
    if (len >= sizeof(tmp)) return S3_ERR_INVALID_ARG;
    memcpy(tmp, utf8_dir, len + 1);

    for (size_t i = 0; i < len; ++i) {
        if (tmp[i] == '/') tmp[i] = '\\';
    }
    if (len > 1 && tmp[len - 1] == '\\') tmp[len - 1] = '\0';

    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '\\') {
            /* Skip drive root like "C:\" */
            if (p - tmp == 2 && tmp[1] == ':') continue;
            *p = '\0';
            wchar_t wpart[S3_MAX_PATH_UTF8];
            if (s3_utf8_to_wide(tmp, wpart, S3_MAX_PATH_UTF8) > 0) {
                CreateDirectoryW(wpart, NULL);
            }
            *p = '\\';
        }
    }
    wchar_t wfull[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(tmp, wfull, S3_MAX_PATH_UTF8) <= 0) return S3_ERR_IO;
    if (!CreateDirectoryW(wfull, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) return S3_ERR_IO;
    }
    return S3_OK;
}

void s3_log_init(S3LogLevel min_level) {
    if (!g_log_ready) {
        s3_mutex_init(&g_log_mutex);
        g_log_ready = true;
    }
    g_min_level = min_level;
}

void s3_log_shutdown(void) {
    if (g_log_ready) {
        s3_mutex_destroy(&g_log_mutex);
        g_log_ready = false;
    }
}

void s3_log_set_callback(S3LogCallback cb, void *userdata) {
    s3_mutex_lock(&g_log_mutex);
    g_log_cb = cb;
    g_log_ud = userdata;
    s3_mutex_unlock(&g_log_mutex);
}

void s3_log_write(S3LogLevel level, const char *tag, const char *fmt, ...) {
    if (level < g_min_level) return;

    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = '\0';

    static const char *names[] = { "DBG", "INF", "WRN", "ERR" };
    const char *lvl_str = (level >= 0 && level <= 3) ? names[level] : "LOG";

    if (g_log_ready) s3_mutex_lock(&g_log_mutex);
    snprintf(g_log_ring[g_log_ring_head], S3_LOG_LINE_CAP,
             "[%s][%s] %s", lvl_str, tag ? tag : "core", buf);
    g_log_ring_head = (g_log_ring_head + 1) % S3_LOG_RING_CAP;
    if (g_log_ring_count < S3_LOG_RING_CAP) g_log_ring_count++;

    FILE *out = (level >= S3_LOG_WARN) ? stderr : stdout;
    fprintf(out, "[%s][%s] %s\n", lvl_str, tag ? tag : "core", buf);
    fflush(out);
    if (g_log_cb) {
        g_log_cb(level, tag ? tag : "core", buf, g_log_ud);
    }
    if (g_log_ready) s3_mutex_unlock(&g_log_mutex);
}

void s3_log_dump_recent(FILE *out) {
    if (!out) return;
    bool locked = false;
    if (g_log_ready) {
        locked = TryEnterCriticalSection(&g_log_mutex.cs) != 0;
    }
    size_t count = g_log_ring_count;
    size_t start = (g_log_ring_head + S3_LOG_RING_CAP - count) % S3_LOG_RING_CAP;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (start + i) % S3_LOG_RING_CAP;
        fprintf(out, "  %s\n", g_log_ring[idx]);
    }
    if (count == 0) {
        fprintf(out, "  (no log entries recorded)\n");
    }
    if (locked) {
        LeaveCriticalSection(&g_log_mutex.cs);
    }
}
