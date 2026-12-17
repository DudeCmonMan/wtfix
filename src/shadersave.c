// shadersave's native half, on the thread that saves: the file is replaced by a whole one or not at all.
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "fix.h"

#define HL_PRIM(name) \
    __declspec(dllexport) void *hlp_##name(const char **sign) { *sign = NULL; return (void *)name; }

__declspec(dllimport) void hl_blocking(bool b);

static void shaders_write(const wchar_t *path, const uint8_t *bytes, int size) {
    static SRWLOCK lock = SRWLOCK_INIT; // on a slow disk the save before may still be at it
    wchar_t half[MAX_PATH];
    swprintf(half, MAX_PATH, L"%ls.tmp", path);
    hl_blocking(true); // collections go on meanwhile
    AcquireSRWLockExclusive(&lock);
    DWORD n = 0;
    HANDLE f = CreateFileW(half, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, bytes, size, &n, NULL);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    ok = ok && MoveFileExW(half, path, MOVEFILE_REPLACE_EXISTING);
    DWORD error = GetLastError();
    ReleaseSRWLockExclusive(&lock);
    hl_blocking(false);
    if (!ok) wt_log("shadersave: cannot write %ls (error %lu)", path, error);
}
HL_PRIM(shaders_write)
