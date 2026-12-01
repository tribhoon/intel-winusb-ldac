// LdacSource: logging to LdacSource.log (next to the exe) and the console, one
// timestamped line per call, like the driver's C:\Windows\Temp\LdacA2dp.log.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include "ldacsrc.h"

#define LOG_MAX_BYTES   (4u << 20)     // then LdacSource.log becomes LdacSource.old.log

static CRITICAL_SECTION g_LogLock;
static HANDLE g_LogFile = INVALID_HANDLE_VALUE;
static bool g_LogInit;
static char g_LogPath[MAX_PATH];
static uint64_t g_LogSize;

// Under g_LogLock (or before any thread logs). FILE_APPEND_DATA: every write
// is an atomic append, and FILE_SHARE_DELETE lets another process (the tray
// and a console LdacSource share the file) roll it over while we have it open.
static void
LogOpenFile(void)
{
    LARGE_INTEGER size;
    g_LogFile = CreateFileA(g_LogPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    g_LogSize = (g_LogFile != INVALID_HANDLE_VALUE && GetFileSizeEx(g_LogFile, &size)) ? (uint64_t)size.QuadPart : 0;
}

// Keep the log to two files of at most LOG_MAX_BYTES.
static void
RollOver(void)
{
    char old[MAX_PATH + 8];
    size_t n = strlen(g_LogPath);
    if (n < 4 || _stricmp(g_LogPath + n - 4, ".log")) {
        return;
    }
    snprintf(old, sizeof(old), "%.*s.old.log", (int)(n - 4), g_LogPath);
    if (g_LogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_LogFile);
    }
    MoveFileExA(g_LogPath, old, MOVEFILE_REPLACE_EXISTING);   // if it fails: carry on in the big one
    LogOpenFile();
    if (g_LogSize >= LOG_MAX_BYTES) {
        g_LogSize = 0;      // couldn't roll over: don't try on every line
    }
}

uint64_t
NowTicks(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
    }
    QueryPerformanceCounter(&c);
    // 100 ns units without overflow: split into seconds and remainder.
    return (uint64_t)(c.QuadPart / freq.QuadPart) * TICKS_PER_SEC +
           (uint64_t)(c.QuadPart % freq.QuadPart) * TICKS_PER_SEC / (uint64_t)freq.QuadPart;
}

void
LogOpen(const char *Path)
{
    if (!g_LogInit) {
        InitializeCriticalSection(&g_LogLock);
        g_LogInit = true;
    }
    EnterCriticalSection(&g_LogLock);
    snprintf(g_LogPath, sizeof(g_LogPath), "%s", Path);
    LogOpenFile();
    if (g_LogSize >= LOG_MAX_BYTES) {
        RollOver();
    }
    LeaveCriticalSection(&g_LogLock);
}

void
LogClose(void)
{
    if (!g_LogInit) {
        return;
    }
    EnterCriticalSection(&g_LogLock);
    if (g_LogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_LogFile);
        g_LogFile = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_LogLock);
}

void
LdacLog(const char *Format, ...)
{
    char line[1024];
    SYSTEMTIME st;
    int n, m;
    va_list args;
    DWORD written;

    if (!g_LogInit) {
        InitializeCriticalSection(&g_LogLock);
        g_LogInit = true;
    }
    GetLocalTime(&st);
    n = _snprintf_s(line, sizeof(line), _TRUNCATE, "%04u-%02u-%02u %02u:%02u:%02u.%03u ",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0) {
        n = 0;
    }
    va_start(args, Format);
    m = _vsnprintf_s(line + n, sizeof(line) - n - 2, _TRUNCATE, Format, args);
    va_end(args);
    n = (m < 0) ? (int)strlen(line) : n + m;
    line[n++] = '\r';
    line[n++] = '\n';
    line[n] = '\0';

    EnterCriticalSection(&g_LogLock);
    if (g_LogFile != INVALID_HANDLE_VALUE) {
        WriteFile(g_LogFile, line, (DWORD)n, &written, NULL);
        g_LogSize += (uint64_t)n;
        if (g_LogSize >= LOG_MAX_BYTES) {
            RollOver();
        }
    }
    // Console: without the date, plain \n (stdout is in text mode).
    fwrite(line + 24, 1, (size_t)(n - 24 - 2), stdout);
    fputc('\n', stdout);
    LeaveCriticalSection(&g_LogLock);
}

void
LogHex(const char *Prefix, const uint8_t *Data, uint32_t Len)
{
    char line[3 * 32 + 1];
    uint32_t i, n = 0;
    static const char hex[] = "0123456789ABCDEF";

    for (i = 0; i < Len && i < 32; i++) {
        line[n++] = hex[Data[i] >> 4];
        line[n++] = hex[Data[i] & 0xF];
        line[n++] = ' ';
    }
    line[n] = '\0';
    LOG("%s%s%s", Prefix, line, Len > 32 ? "..." : "");
}
