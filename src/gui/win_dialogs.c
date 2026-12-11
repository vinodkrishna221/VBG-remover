#include "win_dialogs.h"

#include <commdlg.h>
#include <shlobj.h>
#include <string.h>

bool s3_dialog_open_file(HWND owner, const wchar_t *title, const wchar_t *filter,
                         char *out_utf8, size_t out_cap) {
    if (!out_utf8 || out_cap == 0) return false;
    wchar_t buf[S3_MAX_PATH_UTF8] = { 0 };
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = S3_MAX_PATH_UTF8;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    return s3_wide_to_utf8(buf, out_utf8, (int)out_cap) > 0;
}

bool s3_dialog_save_file(HWND owner, const wchar_t *title, const wchar_t *filter,
                         const wchar_t *default_ext, const char *initial_name_utf8,
                         char *out_utf8, size_t out_cap) {
    if (!out_utf8 || out_cap == 0) return false;
    wchar_t buf[S3_MAX_PATH_UTF8] = { 0 };
    if (initial_name_utf8 && initial_name_utf8[0]) {
        s3_utf8_to_wide(initial_name_utf8, buf, S3_MAX_PATH_UTF8);
    }
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = S3_MAX_PATH_UTF8;
    ofn.lpstrDefExt = default_ext;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return false;
    return s3_wide_to_utf8(buf, out_utf8, (int)out_cap) > 0;
}

bool s3_dialog_pick_folder(HWND owner, const wchar_t *title,
                           char *out_utf8, size_t out_cap) {
    if (!out_utf8 || out_cap == 0) return false;
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = owner;
    bi.lpszTitle = title;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return false;
    wchar_t wpath[S3_MAX_PATH_UTF8] = { 0 };
    BOOL ok = SHGetPathFromIDListW(pidl, wpath);
    CoTaskMemFree(pidl);
    if (!ok) return false;
    return s3_wide_to_utf8(wpath, out_utf8, (int)out_cap) > 0;
}
