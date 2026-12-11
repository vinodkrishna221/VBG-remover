#include "s3_log.h"
#include "s3_mask_cache.h"
#include "s3_video_dec.h"
#include "s3_video_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S3_CHECK(expr) \
    do { \
        if (!(expr)) { \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            exit(1); \
        } \
    } while (0)

static void test_preflight_even_guard(void) {
    S3VideoInfo inf;
    memset(&inf, 0, sizeof(inf));
    inf.width = 1081;
    inf.height = 1921;
    inf.frame_count = 30;
    inf.fps_num = 30;
    inf.fps_den = 1;

    S3ExportConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.output_path, sizeof(cfg.output_path), "out.mp4");
    cfg.codec = S3_CODEC_H264_NVENC;

    int32_t ew = 0, eh = 0;
    S3_CHECK(s3_export_preflight(&inf, &cfg, &ew, &eh, NULL, 0) == S3_OK);
    S3_CHECK(ew == 1080 && eh == 1920);

    cfg.codec = S3_CODEC_STACKED_MATTE;
    S3_CHECK(s3_export_preflight(&inf, &cfg, &ew, &eh, NULL, 0) == S3_OK);
    S3_CHECK(ew == 1080 && eh == 3840);
    printf("[PASS] test_preflight_even_guard\n");
}

static void test_cpu_composite_modes(void) {
    int32_t w = 64, h = 64;
    uint8_t *src = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    uint8_t *mask = (uint8_t *)malloc((size_t)w * (size_t)h);
    uint8_t *out = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    S3_CHECK(src && mask && out);

    for (int i = 0; i < w * h; ++i) {
        src[i * 4 + 0] = 200;
        src[i * 4 + 1] = 100;
        src[i * 4 + 2] = 50;
        src[i * 4 + 3] = 255;
        mask[i] = (i % w < 32) ? 255 : 0;
    }

    S3BgConfig bg;
    memset(&bg, 0, sizeof(bg));
    bg.mode = S3_BG_TRANSPARENT;
    S3EdgeConfig edge;
    memset(&edge, 0, sizeof(edge));
    edge.guided_radius = 1;
    edge.guided_eps = 0.001f;

    S3_CHECK(s3_composite_frame_cpu(src, w, h, mask, w, h, NULL, &bg, &edge,
                                    NULL, 0, 0, NULL, out, NULL) == S3_OK);
    S3_CHECK(out[4] == 200 && out[7] == 255);
    S3_CHECK(out[60 * 4 + 3] == 0);

    bg.mode = S3_BG_SOLID_COLOR;
    bg.solid_rgba[0] = 0.0f; bg.solid_rgba[1] = 1.0f; bg.solid_rgba[2] = 0.0f; bg.solid_rgba[3] = 1.0f;
    S3_CHECK(s3_composite_frame_cpu(src, w, h, mask, w, h, NULL, &bg, &edge,
                                    NULL, 0, 0, NULL, out, NULL) == S3_OK);
    S3_CHECK(out[60 * 4 + 1] == 255 && out[60 * 4 + 3] == 255);

    free(src); free(mask); free(out);
    printf("[PASS] test_cpu_composite_modes\n");
}

static void test_ffmpeg_decode_and_arbitrary_export(void) {
    char tmp[S3_MAX_PATH_UTF8];
    GetTempPathA(sizeof(tmp), tmp);
    char in_mp4[S3_MAX_PATH_UTF8];
    char out_mp4[S3_MAX_PATH_UTF8];
    char out_mov[S3_MAX_PATH_UTF8];
    char out_webm[S3_MAX_PATH_UTF8];
    char cache_dir[S3_MAX_PATH_UTF8];
    snprintf(in_mp4, sizeof(in_mp4), "%ss3_synth_in.mp4", tmp);
    snprintf(out_mp4, sizeof(out_mp4), "%ss3_synth_out_48fps.mp4", tmp);
    snprintf(out_mov, sizeof(out_mov), "%ss3_synth_alpha.mov", tmp);
    snprintf(out_webm, sizeof(out_webm), "%ss3_synth_alpha.webm", tmp);
    snprintf(cache_dir, sizeof(cache_dir), "%ss3_vid_test_cache", tmp);

    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "ffmpeg -y -f lavfi -i testsrc=duration=1:size=320x240:rate=30 "
             "-f lavfi -i sine=frequency=440:duration=1 "
             "-c:v libx264 -pix_fmt yuv420p -c:a aac \"%s\" >nul 2>&1",
             in_mp4);
    int sys_rc = system(cmd);
    if (sys_rc != 0 || !s3_file_exists(in_mp4)) {
        printf("[SKIP] test_ffmpeg_decode_and_arbitrary_export (ffmpeg testsrc unavailable)\n");
        return;
    }

    S3VideoDecoder *dec = NULL;
    S3_CHECK(s3_video_dec_open(in_mp4, 16u * 1024u * 1024u, false, &dec) == S3_OK);
    const S3VideoInfo *inf = s3_video_dec_info(dec);
    S3_CHECK(inf->width == 320 && inf->height == 240);
    S3_CHECK(inf->frame_count == 30);
    S3_CHECK(inf->has_audio == true);

    S3MaskCache *mc = s3_mask_cache_create(cache_dir, 320, 240, 30, 8u * 1024u * 1024u);
    uint8_t *mask = (uint8_t *)calloc(320u * 240u, 1);
    for (int y = 40; y < 200; ++y) {
        memset(mask + y * 320 + 60, 255, 200);
    }
    for (int f = 0; f < 30; ++f) {
        S3_CHECK(s3_mask_cache_put(mc, 1, f, mask) == S3_OK);
    }
    free(mask);

    int32_t obj_ids[1] = { 1 };
    S3ExportConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.output_path, sizeof(cfg.output_path), "%s", out_mp4);
    cfg.codec = S3_CODEC_H264_NVENC;
    cfg.target_width = 480;
    cfg.target_height = 270;
    cfg.aspect_mode = S3_ASPECT_FIT;
    cfg.target_fps_num = 48;
    cfg.target_fps_den = 1;
    cfg.crf_or_cq = 23;
    cfg.trim_out_frame = -1;
    cfg.bg.mode = S3_BG_SOLID_COLOR;
    cfg.bg.solid_rgba[1] = 1.0f; cfg.bg.solid_rgba[3] = 1.0f;
    cfg.edge.guided_radius = 2;
    cfg.edge.guided_eps = 0.001f;
    cfg.audio.mode = S3_AUDIO_KEEP_SOURCE;

    S3_CHECK(s3_export_run(dec, mc, obj_ids, 1, NULL, &cfg, NULL, NULL, NULL) == S3_OK);
    S3_CHECK(s3_file_exists(out_mp4));

    snprintf(cfg.output_path, sizeof(cfg.output_path), "%s", out_mov);
    cfg.codec = S3_CODEC_PRORES_4444;
    cfg.target_width = 0;
    cfg.target_height = 0;
    cfg.target_fps_num = 0;
    cfg.bg.mode = S3_BG_TRANSPARENT;
    S3_CHECK(s3_export_run(dec, mc, obj_ids, 1, NULL, &cfg, NULL, NULL, NULL) == S3_OK);
    S3_CHECK(s3_file_exists(out_mov));

    snprintf(cfg.output_path, sizeof(cfg.output_path), "%s", out_webm);
    cfg.codec = S3_CODEC_VP9_ALPHA;
    cfg.target_width = 640;
    cfg.target_height = 360;
    cfg.target_fps_num = 24;
    cfg.target_fps_den = 1;
    S3_CHECK(s3_export_run(dec, mc, obj_ids, 1, NULL, &cfg, NULL, NULL, NULL) == S3_OK);
    S3_CHECK(s3_file_exists(out_webm));

    s3_mask_cache_destroy(mc);
    s3_video_dec_close(dec);
    printf("[PASS] test_ffmpeg_decode_and_arbitrary_export\n");
}

int main(void) {
    s3_log_init(S3_LOG_WARN);
    test_preflight_even_guard();
    test_cpu_composite_modes();
    test_ffmpeg_decode_and_arbitrary_export();
    s3_log_shutdown();
    return 0;
}
