#include "s3_crash.h"
#include "s3_log.h"
#include "s3_mask_cache.h"
#include "s3_project.h"
#include "s3_tokenizer.h"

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

static void test_tokenizer_synthetic(void) {
    const char *json =
        "{"
        "  \"model\": {"
        "    \"vocab\": {"
        "      \"r\": 1, \"e\": 2, \"d</w>\": 3, \"re\": 4, \"red</w>\": 5,"
        "      \"<|startoftext|>\": 49406, \"<|endoftext|>\": 49407"
        "    },"
        "    \"merges\": [\"r e\", \"re d</w>\"]"
        "  }"
        "}";
    S3Tokenizer *tok = s3_tokenizer_load_from_memory(json);
    S3_CHECK(tok != NULL);

    int64_t ids[S3_MAX_TOKENS];
    int64_t mask[S3_MAX_TOKENS];
    size_t n = s3_tokenizer_encode(tok, "Red", ids, mask, S3_MAX_TOKENS);
    S3_CHECK(n == 3);
    S3_CHECK(ids[0] == 49406);
    S3_CHECK(ids[1] == 5);
    S3_CHECK(ids[2] == 49407);
    S3_CHECK(mask[0] == 1 && mask[1] == 1 && mask[2] == 1 && mask[3] == 0);
    S3_CHECK(ids[3] == 0 && ids[31] == 0);
    s3_tokenizer_destroy(tok);
    printf("[PASS] test_tokenizer_synthetic\n");
}

static void test_tokenizer_real_if_present(void) {
    const char *paths[4] = {
        "models\\sam3_fp16\\tokenizer.json",
        "..\\models\\sam3_fp16\\tokenizer.json",
        "..\\..\\models\\sam3_fp16\\tokenizer.json",
        "..\\..\\..\\models\\sam3_fp16\\tokenizer.json"
    };
    const char *found = NULL;
    for (int i = 0; i < 4; ++i) {
        if (s3_file_exists(paths[i])) { found = paths[i]; break; }
    }
    if (!found) {
        printf("[SKIP] test_tokenizer_real_if_present (tokenizer.json not found)\n");
        return;
    }
    S3Tokenizer *tok = s3_tokenizer_load(found);
    S3_CHECK(tok != NULL);
    S3_CHECK(s3_tokenizer_vocab_size(tok) >= 49000);

    int64_t ids[S3_MAX_TOKENS];
    int64_t mask[S3_MAX_TOKENS];
    size_t n = s3_tokenizer_encode(tok, "red baseball cap", ids, mask, S3_MAX_TOKENS);
    S3_CHECK(n == 5);
    S3_CHECK(ids[0] == 49406);
    S3_CHECK(ids[4] == 49407);
    S3_CHECK(mask[4] == 1 && mask[5] == 0);
    s3_tokenizer_destroy(tok);
    printf("[PASS] test_tokenizer_real_if_present\n");
}

static void test_mask_cache_lru_and_lz4(void) {
    char dir[S3_MAX_PATH_UTF8];
    GetTempPathA(sizeof(dir), dir);
    strncat(dir, "s3_test_mask_cache", sizeof(dir) - strlen(dir) - 1);

    int32_t mw = 128, mh = 128;
    S3MaskCache *mc = s3_mask_cache_create(dir, mw, mh, 16, 40 * 1024);
    S3_CHECK(mc != NULL);

    uint8_t *buf = (uint8_t *)malloc((size_t)mw * (size_t)mh);
    uint8_t *out = (uint8_t *)malloc((size_t)mw * (size_t)mh);
    S3_CHECK(buf && out);

    for (int f = 0; f < 6; ++f) {
        memset(buf, (uint8_t)(20 + f * 30), (size_t)mw * (size_t)mh);
        S3_CHECK(s3_mask_cache_put(mc, 1, f, buf) == S3_OK);
        S3_CHECK(s3_mask_cache_has_frame(mc, 1, f));
    }
    S3_CHECK(s3_mask_cache_eviction_count(mc) >= 3);

    S3_CHECK(s3_mask_cache_get(mc, 1, 0, out) == S3_OK);
    S3_CHECK(out[0] == 20 && out[mw * mh - 1] == 20);

    memset(buf, 210, (size_t)mw * (size_t)mh);
    S3_CHECK(s3_mask_cache_put(mc, 2, 0, buf) == S3_OK);
    int32_t ids[2] = { 1, 2 };
    bool any = false;
    S3_CHECK(s3_mask_cache_get_combined(mc, ids, 2, 0, out, &any) == S3_OK);
    S3_CHECK(any && out[100] == 210);

    S3_CHECK(s3_mask_cache_invalidate_range(mc, 1, 0, 2) == S3_OK);
    S3_CHECK(!s3_mask_cache_has_frame(mc, 1, 0));

    free(buf);
    free(out);
    s3_mask_cache_destroy(mc);
    printf("[PASS] test_mask_cache_lru_and_lz4\n");
}

static void test_project_roundtrip(void) {
    char ppath[S3_MAX_PATH_UTF8];
    GetTempPathA(sizeof(ppath), ppath);
    strncat(ppath, "s3_roundtrip_test.s3bg", sizeof(ppath) - strlen(ppath) - 1);

    S3Project p1;
    s3_project_init_defaults(&p1);
    S3ObjectDef *o1 = s3_project_find_object(&p1, 1);
    S3PromptKeyframe *kf = s3_object_get_or_create_keyframe(o1, 12);
    s3_keyframe_set_text(kf, "person");
    s3_keyframe_add_point(kf, 0.25f, 0.50f, 1);
    s3_keyframe_set_box(kf, 0.1f, 0.1f, 0.8f, 0.9f);
    p1.bg.mode = S3_BG_BLUR_BOKEH;
    p1.bg.blur_radius = 32.0f;
    p1.edge.ai_hair_matting = true;
    S3_CHECK(s3_project_save(&p1, ppath) == S3_OK);
    s3_project_free(&p1);

    S3Project p2;
    memset(&p2, 0, sizeof(p2));
    S3_CHECK(s3_project_load(&p2, ppath) == S3_OK);
    S3_CHECK(p2.bg.mode == S3_BG_BLUR_BOKEH);
    S3_CHECK(p2.bg.blur_radius > 31.5f);
    S3_CHECK(p2.edge.ai_hair_matting == true);
    const S3PromptKeyframe *rkf = s3_object_find_keyframe(&p2.objects[0], 12);
    S3_CHECK(rkf != NULL && strcmp(rkf->text_prompt, "person") == 0);
    S3_CHECK(rkf->point_count == 1 && rkf->box.valid);
    s3_project_free(&p2);
    printf("[PASS] test_project_roundtrip\n");
}

static void test_ctx_cb(char *out, size_t cap, void *ud) {
    (void)ud;
    snprintf(out, cap, "  Source Video   : D:\\test_clip.mp4\n  Active Frame   : 42");
}

static void verify_crash_files_in_dir(const char *dir, const char *expected_substr) {
    char pat_txt[S3_MAX_PATH_UTF8];
    char pat_dmp[S3_MAX_PATH_UTF8];
    snprintf(pat_txt, sizeof(pat_txt), "%s\\crash_*.txt", dir);
    snprintf(pat_dmp, sizeof(pat_dmp), "%s\\crash_*.dmp", dir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat_txt, &fd);
    S3_CHECK(h != INVALID_HANDLE_VALUE);
    char txt_full[S3_MAX_PATH_UTF8];
    snprintf(txt_full, sizeof(txt_full), "%s\\%s", dir, fd.cFileName);
    FindClose(h);

    FILE *fp = fopen(txt_full, "rb");
    S3_CHECK(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    S3_CHECK(sz > 100);
    char *txt_buf = (char *)malloc((size_t)sz + 1);
    S3_CHECK(txt_buf != NULL);
    size_t got = fread(txt_buf, 1, (size_t)sz, fp);
    fclose(fp);
    txt_buf[got] = '\0';
    S3_CHECK(strstr(txt_buf, expected_substr) != NULL);
    S3_CHECK(strstr(txt_buf, "[Call Stack]") != NULL);
    S3_CHECK(strstr(txt_buf, "[Recent Engine Logs]") != NULL);
    S3_CHECK(strstr(txt_buf, "test_clip.mp4") != NULL);
    free(txt_buf);

    h = FindFirstFileA(pat_dmp, &fd);
    S3_CHECK(h != INVALID_HANDLE_VALUE);
    char dmp_full[S3_MAX_PATH_UTF8];
    snprintf(dmp_full, sizeof(dmp_full), "%s\\%s", dir, fd.cFileName);
    FindClose(h);

    fp = fopen(dmp_full, "rb");
    S3_CHECK(fp != NULL);
    char magic[4] = { 0 };
    S3_CHECK(fread(magic, 1, 4, fp) == 4);
    fclose(fp);
    S3_CHECK(memcmp(magic, "MDMP", 4) == 0);
}

static void test_crash_reporter(const char *exe_path) {
    char tmp[S3_MAX_PATH_UTF8];
    GetTempPathA(sizeof(tmp), tmp);
    char crash_dir[S3_MAX_PATH_UTF8];
    snprintf(crash_dir, sizeof(crash_dir), "%ss3_test_crash_%lu", tmp, (unsigned long)GetCurrentProcessId());
    s3_mkdir_recursive(crash_dir);

    /* Launch child process that triggers real unhandled EXCEPTION_ACCESS_VIOLATION */
    char cmdline[2048];
    snprintf(cmdline, sizeof(cmdline), "\"%s\" --crash-child \"%s\"", exe_path, crash_dir);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    S3_CHECK(CreateProcessA(NULL, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi) != 0);
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    S3_CHECK(exit_code != 0);

    verify_crash_files_in_dir(crash_dir, "EXCEPTION_ACCESS_VIOLATION");

    /* Clean up generated test crash folder */
    char pat[S3_MAX_PATH_UTF8];
    snprintf(pat, sizeof(pat), "%s\\*", crash_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] != '.') {
                char fp[S3_MAX_PATH_UTF8];
                snprintf(fp, sizeof(fp), "%s\\%s", crash_dir, fd.cFileName);
                DeleteFileA(fp);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(crash_dir);
    printf("[PASS] test_crash_reporter (SEH .dmp + .txt verified)\n");
}

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "--crash-child") == 0) {
        s3_log_init(S3_LOG_INFO);
        s3_crash_install("SAM3 BG Studio Test", argv[2], false);
        s3_crash_set_context_callback(test_ctx_cb, NULL);
        S3_LOGI("crash_test", "About to trigger controlled access violation");
        volatile uintptr_t bad_addr = 0x10;
        *(volatile int *)bad_addr = 0xDEADBEEF;
        return 0;
    }

    s3_log_init(S3_LOG_WARN);
    test_tokenizer_synthetic();
    test_tokenizer_real_if_present();
    test_mask_cache_lru_and_lz4();
    test_project_roundtrip();
    test_crash_reporter(argv[0]);
    s3_log_shutdown();
    return 0;
}
