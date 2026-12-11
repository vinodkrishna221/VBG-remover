#ifndef S3_LOG_H
#define S3_LOG_H

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum S3LogLevel {
    S3_LOG_DEBUG = 0,
    S3_LOG_INFO  = 1,
    S3_LOG_WARN  = 2,
    S3_LOG_ERROR = 3
} S3LogLevel;

typedef void (*S3LogCallback)(S3LogLevel level, const char *tag, const char *msg, void *userdata);

void s3_log_init(S3LogLevel min_level);
void s3_log_shutdown(void);
void s3_log_set_callback(S3LogCallback cb, void *userdata);
void s3_log_write(S3LogLevel level, const char *tag, const char *fmt, ...);
void s3_log_dump_recent(FILE *out);

#define S3_LOGD(tag, ...) s3_log_write(S3_LOG_DEBUG, (tag), __VA_ARGS__)
#define S3_LOGI(tag, ...) s3_log_write(S3_LOG_INFO,  (tag), __VA_ARGS__)
#define S3_LOGW(tag, ...) s3_log_write(S3_LOG_WARN,  (tag), __VA_ARGS__)
#define S3_LOGE(tag, ...) s3_log_write(S3_LOG_ERROR, (tag), __VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* S3_LOG_H */
