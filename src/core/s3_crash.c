#include "s3_crash.h"
#include "s3_log.h"
#include "s3_sam3_ort.h"

#pragma warning(push, 0)
#include <dbghelp.h>
#pragma warning(pop)

#include <crtdbg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct S3CrashDumpReq {
    EXCEPTION_POINTERS *ep;
    DWORD crashing_tid;
    const char *reason;
    char txt_path[S3_MAX_PATH_UTF8];
    char dmp_path[S3_MAX_PATH_UTF8];
    S3Result result;
} S3CrashDumpReq;

static char g_app_name[128] = "SAM3 BG Studio";
static char g_crash_dir[S3_MAX_PATH_UTF8] = "";
static bool g_show_dialog = true;
static S3CrashContextCb g_ctx_cb = NULL;
static void *g_ctx_ud = NULL;
static volatile LONG g_in_crash = 0;

static const char *exception_code_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:         return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_BREAKPOINT:               return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_DATATYPE_MISALIGNMENT:    return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:       return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_FLT_INVALID_OPERATION:    return "EXCEPTION_FLT_INVALID_OPERATION";
    case EXCEPTION_ILLEGAL_INSTRUCTION:      return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:       return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_PRIV_INSTRUCTION:         return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW:           return "EXCEPTION_STACK_OVERFLOW";
    case STATUS_HEAP_CORRUPTION:             return "STATUS_HEAP_CORRUPTION";
    default:                                 return "UNKNOWN_EXCEPTION";
    }
}

static bool test_dir_writable(const char *dir) {
    if (s3_mkdir_recursive(dir) != S3_OK) return false;
    char probe[S3_MAX_PATH_UTF8];
    snprintf(probe, sizeof(probe), "%s\\.__write_probe_%lu.tmp", dir, (unsigned long)GetCurrentProcessId());
    wchar_t wprobe[S3_MAX_PATH_UTF8];
    if (s3_utf8_to_wide(probe, wprobe, S3_MAX_PATH_UTF8) <= 0) return false;
    HANDLE h = CreateFileW(wprobe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(wprobe);
    return true;
}

static void resolve_default_crash_dir(char out_dir[S3_MAX_PATH_UTF8]) {
    wchar_t wexe[S3_MAX_PATH_UTF8] = { 0 };
    GetModuleFileNameW(NULL, wexe, S3_MAX_PATH_UTF8);
    char exe_dir[S3_MAX_PATH_UTF8] = { 0 };
    s3_wide_to_utf8(wexe, exe_dir, S3_MAX_PATH_UTF8);
    char *slash = strrchr(exe_dir, '\\');
    if (slash) *slash = '\0';

    snprintf(out_dir, S3_MAX_PATH_UTF8, "%s\\crash_reports", exe_dir);
    if (test_dir_writable(out_dir)) return;

    char local_app[S3_MAX_PATH_UTF8] = { 0 };
    if (GetEnvironmentVariableA("LOCALAPPDATA", local_app, S3_MAX_PATH_UTF8) > 0) {
        snprintf(out_dir, S3_MAX_PATH_UTF8, "%s\\SAM3BGStudio\\crash_reports", local_app);
        if (test_dir_writable(out_dir)) return;
    }
    snprintf(out_dir, S3_MAX_PATH_UTF8, ".\\crash_reports");
    s3_mkdir_recursive(out_dir);
}

static void write_stack_walk(FILE *fp, HANDLE proc, DWORD tid, const CONTEXT *ctx_in) {
    if (!ctx_in) {
        fprintf(fp, "  (no CPU context available)\n");
        return;
    }
    CONTEXT ctx = *ctx_in;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, NULL, TRUE);

    STACKFRAME64 sf;
    memset(&sf, 0, sizeof(sf));
    DWORD mach = 0;
#ifdef _M_X64
    mach = IMAGE_FILE_MACHINE_AMD64;
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rsp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;
#elif defined(_M_IX86)
    mach = IMAGE_FILE_MACHINE_I386;
    sf.AddrPC.Offset = ctx.Eip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Ebp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Esp;
    sf.AddrStack.Mode = AddrModeFlat;
#endif

    HANDLE hthread = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!hthread) hthread = GetCurrentThread();

    uint8_t sym_buf[sizeof(SYMBOL_INFO) + 256];
    for (int frame = 0; frame < 48; ++frame) {
        if (!StackWalk64(mach, proc, hthread, &sf, &ctx, NULL,
                         SymFunctionTableAccess64, SymGetModuleBase64, NULL)) {
            break;
        }
        if (sf.AddrPC.Offset == 0) break;

        DWORD64 mod_base = SymGetModuleBase64(proc, sf.AddrPC.Offset);
        char mod_name[MAX_PATH] = "unknown";
        if (mod_base) {
            GetModuleFileNameA((HMODULE)(uintptr_t)mod_base, mod_name, MAX_PATH);
            char *bn = strrchr(mod_name, '\\');
            if (bn) memmove(mod_name, bn + 1, strlen(bn + 1) + 1);
        }

        SYMBOL_INFO *sym = (SYMBOL_INFO *)sym_buf;
        memset(sym, 0, sizeof(SYMBOL_INFO));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        bool have_sym = SymFromAddr(proc, sf.AddrPC.Offset, &disp, sym) != 0;

        IMAGEHLP_LINE64 line;
        memset(&line, 0, sizeof(line));
        line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
        DWORD line_disp = 0;
        bool have_line = SymGetLineFromAddr64(proc, sf.AddrPC.Offset, &line_disp, &line) != 0;

        if (have_sym && have_line) {
            fprintf(fp, "  #%02d 0x%016llX %s!%s+0x%llX (%s:%lu)\n",
                    frame, (unsigned long long)sf.AddrPC.Offset, mod_name,
                    sym->Name, (unsigned long long)disp,
                    line.FileName, (unsigned long)line.LineNumber);
        } else if (have_sym) {
            fprintf(fp, "  #%02d 0x%016llX %s!%s+0x%llX\n",
                    frame, (unsigned long long)sf.AddrPC.Offset, mod_name,
                    sym->Name, (unsigned long long)disp);
        } else {
            fprintf(fp, "  #%02d 0x%016llX %s+0x%llX\n",
                    frame, (unsigned long long)sf.AddrPC.Offset, mod_name,
                    (unsigned long long)(sf.AddrPC.Offset - mod_base));
        }
    }

    if (hthread != GetCurrentThread()) CloseHandle(hthread);
    SymCleanup(proc);
}

static DWORD WINAPI dump_worker_proc(LPVOID arg) {
    S3CrashDumpReq *req = (S3CrashDumpReq *)arg;
    if (!g_crash_dir[0]) resolve_default_crash_dir(g_crash_dir);
    s3_mkdir_recursive(g_crash_dir);

    SYSTEMTIME st_local, st_utc;
    GetLocalTime(&st_local);
    GetSystemTime(&st_utc);
    DWORD pid = GetCurrentProcessId();

    snprintf(req->txt_path, sizeof(req->txt_path),
             "%s\\crash_%04d%02d%02d_%02d%02d%02d_%lu.txt",
             g_crash_dir,
             st_local.wYear, st_local.wMonth, st_local.wDay,
             st_local.wHour, st_local.wMinute, st_local.wSecond,
             (unsigned long)pid);
    snprintf(req->dmp_path, sizeof(req->dmp_path),
             "%s\\crash_%04d%02d%02d_%02d%02d%02d_%lu.dmp",
             g_crash_dir,
             st_local.wYear, st_local.wMonth, st_local.wDay,
             st_local.wHour, st_local.wMinute, st_local.wSecond,
             (unsigned long)pid);

    /* 1. Write Win32 Minidump (.dmp) */
    wchar_t wdmp[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(req->dmp_path, wdmp, S3_MAX_PATH_UTF8);
    HANDLE hdmp = CreateFileW(wdmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    bool dmp_ok = false;
    if (hdmp != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei;
        mei.ThreadId = req->crashing_tid;
        mei.ExceptionPointers = req->ep;
        mei.ClientPointers = FALSE;
        MINIDUMP_TYPE mtype = (MINIDUMP_TYPE)(
            MiniDumpWithDataSegs |
            MiniDumpWithHandleData |
            MiniDumpWithThreadInfo |
            MiniDumpWithUnloadedModules |
            MiniDumpWithProcessThreadData);
        dmp_ok = MiniDumpWriteDump(GetCurrentProcess(), pid, hdmp, mtype,
                                   req->ep ? &mei : NULL, NULL, NULL) != 0;
        CloseHandle(hdmp);
    }

    /* 2. Write Human-Readable Forensic Text Report (.txt) */
    wchar_t wtxt[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(req->txt_path, wtxt, S3_MAX_PATH_UTF8);
    FILE *fp = _wfopen(wtxt, L"wb");
    if (!fp) {
        req->result = S3_ERR_IO;
        return 1;
    }

    fprintf(fp, "========================================================================\n");
    fprintf(fp, "  %s -- CRASH REPORT\n", g_app_name);
    fprintf(fp, "========================================================================\n");
    fprintf(fp, "Timestamp (UTC)   : %04d-%02d-%02d %02d:%02d:%02d.%03d\n",
            st_utc.wYear, st_utc.wMonth, st_utc.wDay,
            st_utc.wHour, st_utc.wMinute, st_utc.wSecond, st_utc.wMilliseconds);
    fprintf(fp, "Timestamp (Local) : %04d-%02d-%02d %02d:%02d:%02d.%03d\n",
            st_local.wYear, st_local.wMonth, st_local.wDay,
            st_local.wHour, st_local.wMinute, st_local.wSecond, st_local.wMilliseconds);
    fprintf(fp, "Process / Thread  : PID=%lu, Crashing TID=%lu\n",
            (unsigned long)pid, (unsigned long)req->crashing_tid);
    fprintf(fp, "Trigger Reason    : %s\n", req->reason ? req->reason : "Unhandled Exception");
    fprintf(fp, "Minidump File     : %s (%s)\n\n", req->dmp_path, dmp_ok ? "WRITTEN" : "FAILED");

    if (req->ep && req->ep->ExceptionRecord) {
        const EXCEPTION_RECORD *er = req->ep->ExceptionRecord;
        fprintf(fp, "[Exception Details]\n");
        fprintf(fp, "  Code    : 0x%08lX (%s)\n", (unsigned long)er->ExceptionCode, exception_code_name(er->ExceptionCode));
        fprintf(fp, "  Address : 0x%p\n", er->ExceptionAddress);
        fprintf(fp, "  Flags   : 0x%08lX\n", (unsigned long)er->ExceptionFlags);
        if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
            const char *op = (er->ExceptionInformation[0] == 0) ? "READ"
                           : (er->ExceptionInformation[0] == 1) ? "WRITE" : "DEP";
            fprintf(fp, "  Access  : %s at 0x%016llX\n", op, (unsigned long long)er->ExceptionInformation[1]);
        }
        fprintf(fp, "\n");
    }

    if (req->ep && req->ep->ContextRecord) {
#ifdef _M_X64
        const CONTEXT *c = req->ep->ContextRecord;
        fprintf(fp, "[x64 Registers]\n");
        fprintf(fp, "  RIP=0x%016llX  RSP=0x%016llX  RBP=0x%016llX\n",
                (unsigned long long)c->Rip, (unsigned long long)c->Rsp, (unsigned long long)c->Rbp);
        fprintf(fp, "  RAX=0x%016llX  RBX=0x%016llX  RCX=0x%016llX  RDX=0x%016llX\n",
                (unsigned long long)c->Rax, (unsigned long long)c->Rbx,
                (unsigned long long)c->Rcx, (unsigned long long)c->Rdx);
        fprintf(fp, "  RSI=0x%016llX  RDI=0x%016llX  R8 =0x%016llX  R9 =0x%016llX\n\n",
                (unsigned long long)c->Rsi, (unsigned long long)c->Rdi,
                (unsigned long long)c->R8,  (unsigned long long)c->R9);
#endif
    }

    fprintf(fp, "[Call Stack]\n");
    if (req->ep && req->ep->ContextRecord) {
        write_stack_walk(fp, GetCurrentProcess(), req->crashing_tid, req->ep->ContextRecord);
    } else {
        CONTEXT cur_ctx;
        RtlCaptureContext(&cur_ctx);
        write_stack_walk(fp, GetCurrentProcess(), GetCurrentThreadId(), &cur_ctx);
    }
    fprintf(fp, "\n");

    MEMORYSTATUSEX mem;
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);
    S3VramStats vram = s3_query_vram_stats();
    fprintf(fp, "[System & GPU Memory]\n");
    fprintf(fp, "  RAM Load : %lu%% (Free: %.2f GB / Total: %.2f GB)\n",
            (unsigned long)mem.dwMemoryLoad,
            (double)mem.ullAvailPhys / (1024.0 * 1024.0 * 1024.0),
            (double)mem.ullTotalPhys / (1024.0 * 1024.0 * 1024.0));
    if (vram.dxgi_valid) {
        fprintf(fp, "  GPU VRAM : Used %.2f GB / Budget %.2f GB\n\n",
                (double)vram.used_bytes / (1024.0 * 1024.0 * 1024.0),
                (double)vram.budget_bytes / (1024.0 * 1024.0 * 1024.0));
    } else {
        fprintf(fp, "  GPU VRAM : (DXGI unavailable)\n\n");
    }

    if (g_ctx_cb) {
        char ctx_buf[1024] = { 0 };
        g_ctx_cb(ctx_buf, sizeof(ctx_buf), g_ctx_ud);
        if (ctx_buf[0]) {
            fprintf(fp, "[Application Session State]\n%s\n\n", ctx_buf);
        }
    }

    fprintf(fp, "[Recent Engine Logs]\n");
    s3_log_dump_recent(fp);
    fclose(fp);

    req->result = S3_OK;
    return 0;
}

static void run_dump_on_helper_thread(S3CrashDumpReq *req) {
    /* Spawn a fresh 1 MB stack thread so even STACK_OVERFLOW dumps cleanly */
    HANDLE h = CreateThread(NULL, 1024u * 1024u, dump_worker_proc, req, 0, NULL);
    if (h) {
        WaitForSingleObject(h, 15000);
        CloseHandle(h);
    } else {
        dump_worker_proc(req);
    }
}

static void show_crash_dialog(const S3CrashDumpReq *req) {
    if (!g_show_dialog) return;
    char msg[2560];
    snprintf(msg, sizeof(msg),
             "%s encountered an unexpected fatal error and had to close.\n\n"
             "Crash reports were saved to:\n"
             "  Report: %s\n"
             "  Minidump: %s\n\n"
             "Please share these files for diagnosis.",
             g_app_name, req->txt_path, req->dmp_path);
    wchar_t wmsg[2560];
    wchar_t wtitle[160];
    s3_utf8_to_wide(msg, wmsg, 2560);
    s3_utf8_to_wide(g_app_name, wtitle, 160);
    MessageBoxW(NULL, wmsg, wtitle, MB_OK | MB_ICONERROR | MB_TASKMODAL);
}

static LONG WINAPI seh_unhandled_filter(EXCEPTION_POINTERS *ep) {
    if (InterlockedCompareExchange(&g_in_crash, 1, 0) != 0) {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    S3CrashDumpReq *req = (S3CrashDumpReq *)calloc(1, sizeof(S3CrashDumpReq));
    if (req) {
        req->ep = ep;
        req->crashing_tid = GetCurrentThreadId();
        req->reason = "Unhandled Win32 Structured Exception";
        run_dump_on_helper_thread(req);
        show_crash_dialog(req);
        free(req);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static void handle_fatal_crt_or_signal(const char *reason) {
    if (InterlockedCompareExchange(&g_in_crash, 1, 0) != 0) {
        _exit(1);
    }
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD er;
    memset(&er, 0, sizeof(er));
    er.ExceptionCode = STATUS_NONCONTINUABLE_EXCEPTION;
    er.ExceptionAddress = (PVOID)(uintptr_t)ctx.Rip;
    EXCEPTION_POINTERS ep = { &er, &ctx };

    S3CrashDumpReq *req = (S3CrashDumpReq *)calloc(1, sizeof(S3CrashDumpReq));
    if (req) {
        req->ep = &ep;
        req->crashing_tid = GetCurrentThreadId();
        req->reason = reason;
        run_dump_on_helper_thread(req);
        show_crash_dialog(req);
        free(req);
    }
    _exit(1);
}

static void on_purecall(void) {
    handle_fatal_crt_or_signal("CRT Pure Virtual Call (_purecall)");
}

static void on_invalid_param(const wchar_t *expr, const wchar_t *func, const wchar_t *file,
                             unsigned int line, uintptr_t reserved) {
    (void)expr; (void)func; (void)file; (void)line; (void)reserved;
    handle_fatal_crt_or_signal("CRT Invalid Parameter Fault");
}

static void on_signal(int sig) {
    const char *name = "Fatal C Signal";
    if (sig == SIGABRT) name = "SIGABRT (Abnormal Termination / Abort)";
    else if (sig == SIGSEGV) name = "SIGSEGV (Segmentation Fault)";
    else if (sig == SIGFPE) name = "SIGFPE (Floating-Point Exception)";
    else if (sig == SIGILL) name = "SIGILL (Illegal Instruction)";
    handle_fatal_crt_or_signal(name);
}

S3Result s3_crash_install(const char *app_name, const char *crash_dir, bool show_dialog) {
    if (app_name && app_name[0]) {
        snprintf(g_app_name, sizeof(g_app_name), "%s", app_name);
    }
    g_show_dialog = show_dialog;

    if (crash_dir && crash_dir[0] && test_dir_writable(crash_dir)) {
        snprintf(g_crash_dir, sizeof(g_crash_dir), "%s", crash_dir);
    } else {
        resolve_default_crash_dir(g_crash_dir);
    }

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(seh_unhandled_filter);
    _set_purecall_handler(on_purecall);
    _set_invalid_parameter_handler(on_invalid_param);
    signal(SIGABRT, on_signal);

    S3_LOGI("crash", "Crash reporter armed -> '%s'", g_crash_dir);
    return S3_OK;
}

void s3_crash_set_show_dialog(bool show) {
    g_show_dialog = show;
}

void s3_crash_set_context_callback(S3CrashContextCb cb, void *userdata) {
    g_ctx_cb = cb;
    g_ctx_ud = userdata;
}

const char *s3_crash_get_report_dir(void) {
    return g_crash_dir;
}

S3Result s3_crash_write_diagnostic_snapshot(const char *reason,
                                            char *out_txt_path, size_t txt_cap,
                                            char *out_dmp_path, size_t dmp_cap) {
    S3CrashDumpReq *req = (S3CrashDumpReq *)calloc(1, sizeof(S3CrashDumpReq));
    if (!req) return S3_ERR_NOMEM;
    req->ep = NULL;
    req->crashing_tid = GetCurrentThreadId();
    req->reason = reason ? reason : "Manual Diagnostic Snapshot";
    run_dump_on_helper_thread(req);
    if (out_txt_path && txt_cap > 0) snprintf(out_txt_path, txt_cap, "%s", req->txt_path);
    if (out_dmp_path && dmp_cap > 0) snprintf(out_dmp_path, dmp_cap, "%s", req->dmp_path);
    S3Result r = req->result;
    free(req);
    return r;
}
