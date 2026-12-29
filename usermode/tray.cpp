// LdacSourceTray: LdacSource with a notification-area icon and a small
// flyout, instead of a console.
//
// Threads: the engine (EngineMain: BTstack run loop, as in the console app)
// runs on the main thread. This file's UI runs on its own thread with the
// flyout window, which also receives the tray icon's messages. The engine
// tells the UI that its STATUS snapshot changed (StatusSetNotify ->
// PostMessage); the UI sends commands with EnginePost, which BTstack runs on
// its own thread.
//
// Handing the Bluetooth adapter between Windows and LdacSource needs an
// administrator (it changes the adapter's driver): scripts\switch-bluetooth.ps1
// runs elevated, then LdacSourceTray starts itself again so the engine can
// open the adapter. Settings live in LdacSource.ini next to the exe; command
// line options (the console app's) override them for that run.
#include <windows.h>
#include <objidl.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <setupapi.h>
#include <shellscalingapi.h>
#include <tlhelp32.h>
#include <gdiplus.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ldacsrc.h"

#define APP_CLASS      L"LdacSourceTray"
#define APP_MUTEX      L"Local\\LdacSourceTray"
#define INI_SECTION    "LdacSource"

#define WM_APP_TRAY        (WM_APP + 1)
#define WM_APP_STATUS      (WM_APP + 2)
#define WM_APP_SHOW        (WM_APP + 3)
#define WM_APP_ENGINE_DONE (WM_APP + 4)
#define WM_APP_SWITCH_DONE (WM_APP + 5)
#define WM_APP_QUIT        (WM_APP + 6)
#define WM_APP_COMMAND     (WM_APP + 7)     // wParam: IDM_* (from --connect / --disconnect / --toggle)
#define WM_APP_HEADSETS    (WM_APP + 8)     // a headset search finished: open the headset menu
#define TRAY_ID            1
#define TIMER_LOST         1     // headset gone this long: notify
#define TIMER_FORCE_QUIT   2     // the engine didn't stop: exit anyway
#define LOST_NOTIFY_MS     15000
#define HIST               60    // graph: seconds of history

enum { IDM_SHOW = 100, IDM_TOGGLE, IDM_LOG, IDM_FOLDER, IDM_AUTOSTART, IDM_NOTIFY, IDM_GIVEBACK, IDM_USELDAC,
       IDM_RESTART, IDM_QUIT, IDM_Q_AUTO, IDM_Q_HQ, IDM_Q_SQ, IDM_Q_MQ, IDM_CODEC_LDAC, IDM_CODEC_SBC,
       IDM_DEV_DEFAULT, IDM_CONNECT_ONLY, IDM_DISCONNECT_ONLY, IDM_CODEC_AAC, IDM_AAC_96, IDM_AAC_128,
       IDM_AAC_160, IDM_AAC_192, IDM_RATE_AUTO, IDM_RATE_96, IDM_RATE_48, IDM_SCAN, IDM_LOWLAT, IDM_MUTESIL, IDM_STARTMENU, IDM_ADAPTIVE,
       IDM_BUF_BASE = 180, IDM_DEV_BASE = 200,      // IDM_BUF_BASE + index into g_BufferMs
       IDM_ADAPTER_BASE = 280, IDM_HS_BASE = 300, IDM_FORGET_BASE = 340 };
enum { HIT_NONE = -1, HIT_PRIMARY = 1, HIT_LOG, HIT_MORE, HIT_OUTPUT, HIT_QUALITY, HIT_CODEC, HIT_HEADSET };
#define SCAN_SECONDS       10
#define COPYDATA_HEADSET   0x4C445331      // WM_COPYDATA: --headset <addr>

#define MAX_KNOWN          16
enum { AFTER_NONE, AFTER_QUIT, AFTER_QUIT_REBIND, AFTER_GIVEBACK };
enum { SWITCH_OK, SWITCH_FAILED, SWITCH_CANCELLED, SWITCH_NOSCRIPT };
// Elevated jobs (scripts\*.ps1), reported back with WM_APP_SWITCH_DONE (wParam).
enum { JOB_TO_LDAC, JOB_TO_WINDOWS, JOB_TASK_ON, JOB_TASK_OFF };

// ---------------------------------------------------------------------------
// State

static HINSTANCE g_Inst;
static HWND      g_Wnd;
static HANDLE    g_UiReady, g_EngineDone;
static UINT      g_TaskbarCreated;
static NOTIFYICONDATAW g_Nid;
static HICON     g_Icon;
static LINK_STATE g_IconState = (LINK_STATE)-1;
static bool      g_IconDark;
static STATUS    g_St;
static volatile LONG g_StatusPosted;
static ULONG_PTR g_GdipToken;
static UINT      g_Dpi = 96;
static bool      g_Dark;                 // follows the taskbar (SystemUsesLightTheme)
static HFONT     g_FontTitle, g_FontBody, g_FontBold, g_FontSmall, g_FontIcon;
static WCHAR     g_TextFace[LF_FACESIZE], g_IconFace[LF_FACESIZE];
static DWORD     g_HideTick;
static int       g_Hover = HIT_NONE, g_Pressed = HIT_NONE;
static bool      g_Tracking;
static bool      g_EngineAlive;          // EngineMain is running on the main thread
static int       g_After = AFTER_NONE;
// The adapter dropped off USB: start again, but not for ever.
#define LOST_MAX        5               // times in a row, each within LOST_QUICK_MS
#define LOST_QUICK_MS   60000
static int       g_LostCount;           // --lost: which of those restarts this is, 0 none
static ULONGLONG g_EngineSince;
static bool      g_WasOff;              // turned off, as last seen while the engine ran
static bool      g_QuitAfterSwitch;      // Quit: exit once the adapter is back with Windows
static bool      g_Elevated;             // started elevated (the logon task): no UAC prompts
static bool      g_TaskOn;               // the logon task is registered
static bool      g_TaskBusy;             // logon-task.ps1 is running (about 1.5 s) ...
static bool      g_TaskWant;             // ... to register (true) or remove it: the menu shows that
static bool      g_Switching;            // switch-bluetooth.ps1 is running (the adapter changes hands)
static HMENU     g_OpenMenu;             // the popup menu on screen, to update while it's open
static LINK_STATE g_PrevState = LinkStarting;
static bool      g_WasConnected, g_LostNotified;
static float     g_Hist[HIST];
static int       g_HistN;
static uint32_t  g_HistSeq;
static uint64_t  g_HistSince;

// Saved settings (LdacSource.ini).
static struct {
    char     Device[256];        // selector: the output's name, "" = the default output
    uint32_t Quality;            // LdacQuality value
    uint32_t Codec;              // CODEC_PREF_*
    uint32_t AacKbps;
    uint32_t LdacRate;           // LDAC_RATE_*
    bool     LowLatency;
    bool     Adaptive;
    uint32_t BufferMs;           // 0 automatic
    bool     MuteSilences;
    bool     Notify;
    char     Adapter[10];        // the chosen adapter's USB ID, "8087:0026"; "" = none chosen
    char     HeadsetName[64];
    char     HeadsetAddr[18];    // the chosen headset
} g_Ui;

// Headsets used before ([Headsets] in LdacSource.ini: address=name).
struct KNOWN { char Addr[18]; char Name[64]; };
static KNOWN g_Known[MAX_KNOWN];
static int   g_KnownN;
static bool  g_ScanAsked;          // the search came from the headset menu: reopen it when done
static bool  g_WasScanning;
static bool  g_LowBatteryWarned;

// ---------------------------------------------------------------------------
// Small helpers

static int S(int V) { return MulDiv(V, (int)g_Dpi, 96); }

static void
Wide(const char *Utf8, WCHAR *Out, int Cap)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, Utf8, -1, Out, Cap)) {
        Out[0] = 0;
    }
}

static void
Narrow(const WCHAR *W, char *Out, int Cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, W, -1, Out, Cap, NULL, NULL)) {
        Out[0] = 0;
    }
}

static const char *
QualityKey(uint32_t Q)
{
    return Q == 0 ? "hq" : Q == 1 ? "sq" : Q == 2 ? "mq" : "auto";
}

static const WCHAR *
QualityName(uint32_t Q)
{
    return Q == 0 ? L"990 kbps" : Q == 1 ? L"660 kbps" : Q == 2 ? L"330 kbps" : L"Adaptive (up to 990 kbps)";
}

static void
IniPath(char *Out, size_t Cap)
{
    snprintf(Out, Cap, "%s\\LdacSource.ini", ExeDir());
}

static KNOWN *
FindKnown(const char *Addr)
{
    for (int i = 0; i < g_KnownN; i++) {
        if (!_stricmp(g_Known[i].Addr, Addr)) {
            return &g_Known[i];
        }
    }
    return NULL;
}

// Remember a headset (most recent first); Name "" keeps a known name.
static void
Remember(const char *Addr, const char *Name)
{
    KNOWN k, *old = FindKnown(Addr);
    if (!Addr[0]) {
        return;
    }
    snprintf(k.Addr, sizeof(k.Addr), "%s", Addr);
    snprintf(k.Name, sizeof(k.Name), "%s", Name[0] ? Name : old ? old->Name : "");
    if (old) {
        memmove(old, old + 1, (size_t)(g_Known + g_KnownN - old - 1) * sizeof(KNOWN));
        g_KnownN--;
    }
    if (g_KnownN == MAX_KNOWN) {
        g_KnownN--;
    }
    memmove(g_Known + 1, g_Known, (size_t)g_KnownN * sizeof(KNOWN));
    g_Known[0] = k;
    g_KnownN++;
}

static void
Unremember(const char *Addr)
{
    KNOWN *k = FindKnown(Addr);
    if (k) {
        memmove(k, k + 1, (size_t)(g_Known + g_KnownN - k - 1) * sizeof(KNOWN));
        g_KnownN--;
    }
}

static ADAPTER g_Adapters[MAX_ADAPTERS];       // as in the open menu
static int     g_AdapterN;

// The headset buffer menu: 0 = automatic.
static const uint32_t g_BufferMs[] = { 0, 40, 60, 100, 150, 200, 300, 400 };

// LDAC's bitrate setting as it works out: without adapting, Adaptive is 990k.
static uint32_t
QualityInUse(void)
{
    return g_Ui.Quality == LDAC_QUALITY_AUTO && !g_Ui.Adaptive ? 0 : g_Ui.Quality;
}

static void
SaveIni(void)
{
    char path[MAX_PATH + 32];
    IniPath(path, sizeof(path));
    WritePrivateProfileStringA(INI_SECTION, "Device", g_Ui.Device, path);
    WritePrivateProfileStringA(INI_SECTION, "Quality", QualityKey(g_Ui.Quality), path);
    WritePrivateProfileStringA(INI_SECTION, "Codec", CodecPrefName(g_Ui.Codec), path);
    {
        char k[16];
        snprintf(k, sizeof(k), "%u", g_Ui.AacKbps);
        WritePrivateProfileStringA(INI_SECTION, "AacBitrate", k, path);
    }
    WritePrivateProfileStringA(INI_SECTION, "LdacRate", g_Ui.LdacRate == LDAC_RATE_96 ? "96" :
                               g_Ui.LdacRate == LDAC_RATE_48 ? "48" : "auto", path);
    WritePrivateProfileStringA(INI_SECTION, "Notifications", g_Ui.Notify ? "1" : "0", path);
    WritePrivateProfileStringA(INI_SECTION, "LowLatency", g_Ui.LowLatency ? "1" : "0", path);
    WritePrivateProfileStringA(INI_SECTION, "Adaptive", g_Ui.Adaptive ? "1" : "0", path);
    {
        char k[16];
        snprintf(k, sizeof(k), "%u", g_Ui.BufferMs);
        WritePrivateProfileStringA(INI_SECTION, "BufferMs", k, path);
    }
    WritePrivateProfileStringA(INI_SECTION, "MuteSilences", g_Ui.MuteSilences ? "1" : "0", path);
    if (g_Ui.Adapter[0]) {
        WritePrivateProfileStringA(INI_SECTION, "Adapter", g_Ui.Adapter, path);
    }
    WritePrivateProfileStringA(INI_SECTION, "HeadsetName", g_Ui.HeadsetName, path);
    WritePrivateProfileStringA(INI_SECTION, "Headset", g_Ui.HeadsetAddr, path);
    {
        // [Headsets]: address=name, most recent first.
        char sec[MAX_KNOWN * 96 + 2], *o = sec;
        for (int i = 0; i < g_KnownN; i++) {
            o += snprintf(o, sizeof(sec) - (o - sec) - 1, "%s=%s", g_Known[i].Addr, g_Known[i].Name) + 1;
        }
        *o = 0;                     // the list ends with an empty string
        if (o == sec) {
            sec[1] = 0;
        }
        WritePrivateProfileSectionA("Headsets", sec, path);
    }
}

// Saved settings into g_Set (before the command line is applied).
static void
LoadIni(void)
{
    char path[MAX_PATH + 32], v[256];
    IniPath(path, sizeof(path));

    GetPrivateProfileStringA(INI_SECTION, "Device", "\x01", v, sizeof(v), path);
    if (v[0] == '\x01') {
        // First run: Steam Streaming Speakers if it's there (README: plays
        // nowhere, bit-exact capture), else the default output.
        char names[32][128];
        int def, n = CaptureEnumDevices(names, 32, &def), i;
        v[0] = 0;
        for (i = 0; i < n; i++) {
            if (strstr(names[i], "Steam Streaming Speakers")) {
                snprintf(v, sizeof(v), "%s", names[i]);
                break;
            }
        }
    }
    snprintf(g_Set.Device, sizeof(g_Set.Device), "%s", v);
    GetPrivateProfileStringA(INI_SECTION, "Quality", "auto", v, sizeof(v), path);
    g_Set.LdacQuality = !_stricmp(v, "hq") ? 0 : !_stricmp(v, "sq") ? 1 : !_stricmp(v, "mq") ? 2 : LDAC_QUALITY_AUTO;
    GetPrivateProfileStringA(INI_SECTION, "Codec", "ldac", v, sizeof(v), path);
    g_Set.Codec = !_stricmp(v, "sbc") ? CODEC_PREF_SBC : !_stricmp(v, "aac") ? CODEC_PREF_AAC : CODEC_PREF_LDAC;
    g_Set.AacKbps = AacSnapKbps((uint32_t)GetPrivateProfileIntA(INI_SECTION, "AacBitrate", AAC_DEFAULT_KBPS, path));
    GetPrivateProfileStringA(INI_SECTION, "LdacRate", "auto", v, sizeof(v), path);
    g_Set.LdacRate = !strcmp(v, "96") ? LDAC_RATE_96 : !strcmp(v, "48") ? LDAC_RATE_48 : LDAC_RATE_AUTO;
    g_Ui.Notify = GetPrivateProfileIntA(INI_SECTION, "Notifications", 1, path) != 0;
    g_Set.LowLatency = GetPrivateProfileIntA(INI_SECTION, "LowLatency", 0, path) != 0;
    g_Set.Adaptive = GetPrivateProfileIntA(INI_SECTION, "Adaptive", 1, path) != 0;
    g_Set.LeadMs = GetPrivateProfileIntA(INI_SECTION, "BufferMs", 0, path);
    if (g_Set.LeadMs) {
        g_Set.LeadMs = min(max(g_Set.LeadMs, LEAD_FIXED_MIN_MS), LEAD_FIXED_MAX_MS);
    }
    g_Set.MuteSilences = GetPrivateProfileIntA(INI_SECTION, "MuteSilences", 1, path) != 0;
    GetPrivateProfileStringA(INI_SECTION, "Adapter", "", g_Ui.Adapter, sizeof(g_Ui.Adapter), path);
    {
        unsigned vid, pid;
        if (sscanf(g_Ui.Adapter, "%4x:%4x", &vid, &pid) == 2) {
            AdapterPrefer((uint16_t)vid, (uint16_t)pid);
        }
    }
    GetPrivateProfileStringA(INI_SECTION, "HeadsetName", "", g_Ui.HeadsetName, sizeof(g_Ui.HeadsetName), path);
    GetPrivateProfileStringA(INI_SECTION, "Headset", "", v, sizeof(v), path);
    if (strlen(v) == 17) {
        snprintf(g_Set.RemoteAddr, sizeof(g_Set.RemoteAddr), "%s", v);
    }
    {
        static char sec[MAX_KNOWN * 96 + 2];
        DWORD n = GetPrivateProfileSectionA("Headsets", sec, sizeof(sec), path);
        g_KnownN = 0;
        for (char *p = sec; n && *p && g_KnownN < MAX_KNOWN; p += strlen(p) + 1) {
            char *eq = strchr(p, '=');
            if (eq && eq - p == 17) {
                snprintf(g_Known[g_KnownN].Addr, 18, "%.17s", p);
                snprintf(g_Known[g_KnownN].Name, sizeof(g_Known[0].Name), "%s", eq + 1);
                g_KnownN++;
            }
        }
    }
}

// "Start with Windows" is the elevated "LdacSource" logon task
// (scripts\logon-task.ps1): elevated, the tray swaps the adapter's driver
// without a UAC prompt.
static bool
LogonTaskInstalled(void)
{
    WCHAR cmd[] = L"schtasks.exe /query /tn LdacSource";
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 5000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

static bool
IsElevated(void)
{
    HANDLE tok;
    TOKEN_ELEVATION e = { 0 };
    DWORD cb = sizeof(e);
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        return false;
    }
    GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &cb);
    CloseHandle(tok);
    return e.TokenIsElevated != 0;
}

static bool
SystemDark(void)
{
    DWORD v = 1, cb = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &cb);
    return v == 0;
}

// ---------------------------------------------------------------------------
// Bluetooth adapter: who has it?

static int
AdapterOwner(void)
{
    ADAPTER a;
    AdapterFind(&a);
    return a.Owner;
}

// May the tray move it between WinUSB and Windows by itself? (Not another make
// that wasn't chosen here: that may not work, or was put on WinUSB by hand.)
static bool
AdapterSwitchable(void)
{
    ADAPTER a;
    return AdapterFind(&a) && a.Switchable;
}

// The console LdacSource.exe would hold the adapter: BTstack's WinUSB open is exclusive.
static bool
ConsoleCopyRunning(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe = { sizeof(pe) };
    bool found = false;
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe)) {
        found = !_wcsicmp(pe.szExeFile, L"LdacSource.exe");
    }
    CloseHandle(snap);
    return found;
}

static void
SetState(LINK_STATE State, const char *Msg)
{
    STATUS *st = StatusLock();
    st->State = State;
    snprintf(st->Message, sizeof(st->Message), "%s", Msg ? Msg : "");
    StatusUnlock(true);
}

// ---------------------------------------------------------------------------
// Theme

struct THEME {
    COLORREF Bg, Card, Hover, Press, Border, Text, Text2, Divider, Accent, AccentHover, AccentText,
             Green, Amber, Red, Grey;
};

static const THEME g_DarkTheme = {
    RGB(39, 39, 39), RGB(50, 50, 50), RGB(58, 58, 58), RGB(46, 46, 46), RGB(70, 70, 70), RGB(255, 255, 255),
    RGB(170, 170, 170), RGB(60, 60, 60), RGB(96, 205, 255), RGB(86, 185, 230), RGB(0, 0, 0),
    RGB(108, 203, 95), RGB(252, 225, 0), RGB(255, 153, 164), RGB(140, 140, 140) };
static const THEME g_LightTheme = {
    RGB(243, 243, 243), RGB(251, 251, 251), RGB(240, 240, 240), RGB(235, 235, 235), RGB(222, 222, 222),
    RGB(26, 26, 26), RGB(96, 96, 96), RGB(225, 225, 225), RGB(0, 95, 184), RGB(25, 110, 191), RGB(255, 255, 255),
    RGB(15, 123, 15), RGB(157, 93, 0), RGB(196, 43, 28), RGB(130, 130, 130) };

static const THEME &T(void) { return g_Dark ? g_DarkTheme : g_LightTheme; }

static COLORREF
StateColor(LINK_STATE S)
{
    switch (S) {
    case LinkStreaming:  return T().Green;
    case LinkConnected:  return T().Accent;
    case LinkConnecting: return T().Amber;
    case LinkError:      return T().Red;
    default:             return T().Grey;
    }
}

static const WCHAR *
StateText(LINK_STATE S)
{
    switch (S) {
    case LinkStarting:   return L"Starting\x2026";
    case LinkConnecting: return L"Connecting\x2026";
    case LinkConnected:  return L"Connected";
    case LinkStreaming:  return L"Streaming";
    case LinkOff:        return L"Off";
    case LinkStopping:   return L"Stopping\x2026";
    case LinkError:      return L"Stopped";
    case LinkWindows:    return L"Windows has Bluetooth";
    case LinkSwitching:  return L"Switching\x2026";
    }
    return L"";
}

// Uxtheme's undocumented dark-menu switch (ordinals 135/136, Windows 10 1903+).
static void
ApplyMenuTheme(void)
{
    HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
    typedef int (WINAPI *SetPreferredAppModeFn)(int);
    typedef void (WINAPI *FlushMenuThemesFn)(void);
    if (!ux) {
        ux = LoadLibraryW(L"uxtheme.dll");
    }
    if (ux) {
        SetPreferredAppModeFn set = (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
        FlushMenuThemesFn flush = (FlushMenuThemesFn)GetProcAddress(ux, MAKEINTRESOURCEA(136));
        if (set) {
            set(g_Dark ? 2 : 3);     // ForceDark / ForceLight
        }
        if (flush) {
            flush();
        }
    }
}

static void
ApplyWindowTheme(void)
{
    BOOL dark = g_Dark;
    int corner = 2;                    // DWMWCP_ROUND
    COLORREF border = T().Border;
    DwmSetWindowAttribute(g_Wnd, 20, &dark, sizeof(dark));            // DWMWA_USE_IMMERSIVE_DARK_MODE
    DwmSetWindowAttribute(g_Wnd, 33, &corner, sizeof(corner));        // DWMWA_WINDOW_CORNER_PREFERENCE
    DwmSetWindowAttribute(g_Wnd, 34, &border, sizeof(border));        // DWMWA_BORDER_COLOR
    ApplyMenuTheme();
}

static int CALLBACK
FontExists(const LOGFONTW *Lf, const TEXTMETRICW *Tm, DWORD Type, LPARAM Found)
{
    UNREFERENCED_PARAMETER(Lf);
    UNREFERENCED_PARAMETER(Tm);
    UNREFERENCED_PARAMETER(Type);
    *(bool *)Found = true;
    return 0;
}

static bool
HaveFont(const WCHAR *Face)
{
    LOGFONTW lf = { 0 };
    bool found = false;
    HDC dc = GetDC(NULL);
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, Face, LF_FACESIZE - 1);
    EnumFontFamiliesExW(dc, &lf, FontExists, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static HFONT
MakeFont(int Px, int Weight, const WCHAR *Face)
{
    return CreateFontW(-S(Px), 0, 0, 0, Weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, Face);
}

static void
MakeFonts(void)
{
    HFONT *all[] = { &g_FontTitle, &g_FontBody, &g_FontBold, &g_FontSmall, &g_FontIcon };
    for (HFONT *f : all) {
        if (*f) {
            DeleteObject(*f);
        }
    }
    if (!g_TextFace[0]) {
        wcscpy(g_TextFace, HaveFont(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI");
        wcscpy(g_IconFace, HaveFont(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets");
    }
    g_FontTitle = MakeFont(15, FW_SEMIBOLD, g_TextFace);
    g_FontBody  = MakeFont(14, FW_NORMAL, g_TextFace);
    g_FontBold  = MakeFont(14, FW_SEMIBOLD, g_TextFace);
    g_FontSmall = MakeFont(12, FW_NORMAL, g_TextFace);
    g_FontIcon  = MakeFont(12, FW_NORMAL, g_IconFace);
}

// ---------------------------------------------------------------------------
// Tray icon: a headphones glyph in the taskbar's text colour, with a dot in
// the state's colour.

static HICON
MakeIcon(LINK_STATE State)
{
    int sz = GetSystemMetrics(SM_CXSMICON);
    Gdiplus::Bitmap bmp(sz, sz, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    Gdiplus::FontFamily ff(g_IconFace[0] ? g_IconFace : L"Segoe MDL2 Assets");
    Gdiplus::Font font(&ff, (Gdiplus::REAL)sz * 0.92f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat sf;
    bool dim = State == LinkOff || State == LinkWindows || State == LinkStopping;
    BYTE fg = g_IconDark ? 255 : 0;
    Gdiplus::SolidBrush glyph(Gdiplus::Color(dim ? 150 : 255, fg, fg, fg));
    HICON icon = NULL;

    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    sf.SetAlignment(Gdiplus::StringAlignmentCenter);
    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    g.DrawString(L"\xE7F6", 1, &font, Gdiplus::RectF(0, 0, (Gdiplus::REAL)sz, (Gdiplus::REAL)sz), &sf, &glyph);
    if (!dim) {
        // Status colours as the dark/light taskbar shows them.
        const THEME &t = g_IconDark ? g_DarkTheme : g_LightTheme;
        COLORREF c = State == LinkStreaming ? t.Green : State == LinkConnected ? t.Accent :
                     State == LinkConnecting ? t.Amber : State == LinkError ? t.Red : t.Grey;
        Gdiplus::REAL d = (Gdiplus::REAL)sz * 0.46f, x = sz - d, y = sz - d, ring = (Gdiplus::REAL)sz / 10.0f;
        Gdiplus::SolidBrush clear(Gdiplus::Color(0, 0, 0, 0));
        Gdiplus::SolidBrush dot(Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c)));
        g.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        g.FillEllipse(&clear, x - ring, y - ring, d + 2 * ring, d + 2 * ring);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
        g.FillEllipse(&dot, x, y, d, d);
    }
    bmp.GetHICON(&icon);
    return icon;
}

// Codec of the configured stream, for display.
static const WCHAR *
CodecText(void)
{
    return !strcmp(g_St.Codec, "AAC") ? L"AAC" : !strcmp(g_St.Codec, "SBC") ? L"SBC" : L"LDAC";
}

static void
TipText(WCHAR *Out, size_t Cap)
{
    WCHAR detail[96] = L"";
    if ((g_St.State == LinkStreaming || g_St.State == LinkConnected) && g_St.Bitrate[0]) {
        WCHAR br[16];
        Wide(g_St.Bitrate, br, ARRAYSIZE(br));
        swprintf(detail, ARRAYSIZE(detail), L": %s %s", CodecText(), br);
        if (g_St.Battery >= 0) {
            size_t l = wcslen(detail);
            swprintf(detail + l, ARRAYSIZE(detail) - l, L", battery %d%%", g_St.Battery);
        }
    }
    swprintf(Out, Cap, L"LdacSource\n%s%s", StateText(g_St.State), detail);
}

static void
UpdateTrayIcon(bool Add)
{
    bool dark = g_Dark;         // kept current by WM_SETTINGCHANGE: no registry read per update
    bool changed = false;
    WCHAR tip[ARRAYSIZE(g_Nid.szTip)];
    if (Add || g_IconState != g_St.State || g_IconDark != dark) {
        HICON old = g_Icon;
        changed = true;
        g_IconDark = dark;
        g_IconState = g_St.State;
        g_Icon = MakeIcon(g_St.State);
        g_Nid.hIcon = g_Icon;
        if (old && !Add) {
            DestroyIcon(old);
        }
    }
    TipText(tip, ARRAYSIZE(tip));
    if (!changed && !wcscmp(tip, g_Nid.szTip)) {
        return;                 // status updates come every second: Explorer needn't hear of each
    }
    wcscpy(g_Nid.szTip, tip);
    g_Nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    if (Add) {
        Shell_NotifyIconW(NIM_ADD, &g_Nid);
        g_Nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_Nid);
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &g_Nid);
    }
}

static void
Balloon(const WCHAR *Title, const WCHAR *Text)
{
    NOTIFYICONDATAW n = g_Nid;
    if (!g_Ui.Notify) {
        return;
    }
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_NONE | NIIF_RESPECT_QUIET_TIME;
    wcsncpy(n.szInfoTitle, Title, ARRAYSIZE(n.szInfoTitle) - 1);
    wcsncpy(n.szInfo, Text, ARRAYSIZE(n.szInfo) - 1);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

// ---------------------------------------------------------------------------
// Flyout layout: a display list (shapes drawn with GDI+, text with GDI for
// ClearType) plus the clickable areas.

enum DK { DK_RRECT, DK_DOT, DK_LINE, DK_GRAPH, DK_TEXT };
struct DITEM {
    DK       Kind;
    RECT     R;
    COLORREF Fill, Stroke;      // CLR_NONE: none
    int      Radius;
    HFONT    Font;
    UINT     Fmt;
    WCHAR    Text[256];
};
struct HIT { RECT R; int Id; bool Enabled; };

static DITEM g_Items[80];
static int   g_ItemN;
static HIT   g_Hits[16];
static int   g_HitN;

static DITEM *
Add(DK Kind, int L, int Tp, int R, int B)
{
    DITEM *it;
    if (g_ItemN == ARRAYSIZE(g_Items)) {
        g_ItemN--;
    }
    it = &g_Items[g_ItemN++];
    memset(it, 0, sizeof(*it));
    it->Kind = Kind;
    SetRect(&it->R, L, Tp, R, B);
    it->Fill = it->Stroke = CLR_NONE;
    return it;
}

static void
AddText(int L, int Tp, int R, int B, HFONT Font, COLORREF Color, UINT Fmt, const WCHAR *Text)
{
    DITEM *it = Add(DK_TEXT, L, Tp, R, B);
    it->Font = Font;
    it->Fill = Color;
    it->Fmt = Fmt | DT_NOPREFIX;
    wcsncpy(it->Text, Text, ARRAYSIZE(it->Text) - 1);
}

static void
AddHit(const RECT &R, int Id, bool Enabled)
{
    if (g_HitN < ARRAYSIZE(g_Hits)) {
        g_Hits[g_HitN].R = R;
        g_Hits[g_HitN].Id = Id;
        g_Hits[g_HitN].Enabled = Enabled;
        g_HitN++;
    }
}

static int
TextHeight(HDC Dc, HFONT Font, const WCHAR *Text, int Width)
{
    RECT r = { 0, 0, Width, 0 };
    HGDIOBJ old = SelectObject(Dc, Font);
    DrawTextW(Dc, Text, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(Dc, old);
    return r.bottom;
}

static void
HeadsetLabel(WCHAR *Out, int Cap)
{
    const char *n = g_St.HeadsetName[0] ? g_St.HeadsetName : g_Ui.HeadsetName[0] ? g_Ui.HeadsetName :
                    g_St.HeadsetAddr[0] ? g_St.HeadsetAddr : "Choose a headset";
    Wide(n, Out, Cap);
}

static void
DetailText(WCHAR *Out, size_t Cap)
{
    WCHAR br[16];
    Wide(g_St.Bitrate, br, ARRAYSIZE(br));
    switch (g_St.State) {
    case LinkStreaming:
    case LinkConnected: {
        WCHAR rate[24] = L"";
        if (g_St.Rate) {
            swprintf(rate, ARRAYSIZE(rate), L" \x00B7 %u.%u kHz", g_St.Rate / 1000, (g_St.Rate % 1000) / 100);
            if (g_St.Rate % 1000 == 0) {
                swprintf(rate, ARRAYSIZE(rate), L" \x00B7 %u kHz", g_St.Rate / 1000);
            }
        }
        if (g_St.State == LinkStreaming) {
            swprintf(Out, Cap, L"%s%s%s%s%s%s", CodecText(), br[0] ? L" \x00B7 " : L"", br, rate,
                     g_St.Abr ? L" \x00B7 adaptive" : L"", g_St.LowLatency ? L" \x00B7 low latency" : L"");
            // Audio dropped after a radio stall in the last half minute: say
            // why, and for a fixed LDAC bitrate, that Adaptive would step down.
            if (g_St.StallDropAt && NowTicks() - g_St.StallDropAt < TICKS_PER_SEC * 30) {
                size_t n = wcslen(Out);
                if (!strcmp(g_St.Codec, "LDAC") && !g_St.Abr) {
                    swprintf(Out + n, Cap - n, L"\nDropouts: the radio is too busy for a fixed %s right now "
                             L"(2.4 GHz Wi-Fi?). Adaptive steps down by itself.", br);
                } else {
                    swprintf(Out + n, Cap - n, L"\nDropouts: the radio is busy (2.4 GHz Wi-Fi?).");
                }
            }
        } else {
            swprintf(Out, Cap, L"%s%s \x00B7 nothing playing", CodecText(), rate);
        }
        break;
    }
    case LinkConnecting:
        if (!g_St.HeadsetPaired) {
            swprintf(Out, Cap, L"Not paired yet: put the headset in pairing mode, and LdacSource pairs with it.");
        } else {
            swprintf(Out, Cap, L"Looking for the headset. Turn it on, or bring it closer.");
        }
        break;
    case LinkStarting:
        swprintf(Out, Cap, L"Starting Bluetooth\x2026");
        break;
    case LinkOff:
        swprintf(Out, Cap, L"Disconnected. The headset is free for other devices.");
        break;
    case LinkStopping:
        swprintf(Out, Cap, L"Disconnecting and turning the adapter off\x2026");
        break;
    default:
        Wide(g_St.Message, Out, (int)Cap);
        if (!Out[0] && g_St.State == LinkWindows) {
            swprintf(Out, Cap, g_Elevated ? L"Windows' own Bluetooth has the adapter. LdacSource needs it to itself." :
                               L"Windows' own Bluetooth has the adapter. LdacSource needs it to itself; "
                               L"switching asks for administrator approval.");
        }
        break;
    }
}

static void
StatCell(int L, int Tp, int R, const WCHAR *Label, const WCHAR *Value)
{
    AddText(L, Tp, R, Tp + S(16), g_FontSmall, T().Text2, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS, Label);
    AddText(L, Tp + S(16), R, Tp + S(38), g_FontBold, T().Text, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS, Value);
}

static void
Row(int L, int R, int &Y, int Id, const WCHAR *Label, const WCHAR *Value, bool Enabled)
{
    RECT r = { L - S(8), Y, R + S(8), Y + S(36) };
    if (Enabled && (g_Hover == Id || g_Pressed == Id)) {
        DITEM *bg = Add(DK_RRECT, r.left, r.top, r.right, r.bottom);
        bg->Fill = g_Pressed == Id ? T().Press : T().Hover;
        bg->Radius = S(4);
    }
    AddText(L, Y, L + S(90), Y + S(36), g_FontBody, T().Text2, DT_LEFT | DT_VCENTER | DT_SINGLELINE, Label);
    AddText(L + S(90), Y, R - S(20), Y + S(36), g_FontBody, Enabled ? T().Text : T().Text2,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, Value);
    AddText(R - S(14), Y, R, Y + S(36), g_FontIcon, T().Text2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, L"\xE70D");
    AddHit(r, Id, Enabled);
    Y += S(36);
}

static void
Button(int L, int Tp, int R, int B, int Id, const WCHAR *Text, bool Primary, bool Enabled, HFONT Font)
{
    DITEM *bg = Add(DK_RRECT, L, Tp, R, B);
    bool hot = Enabled && g_Hover == Id, down = Enabled && g_Pressed == Id;
    RECT r = { L, Tp, R, B };
    bg->Radius = S(4);
    if (Primary && Enabled) {
        bg->Fill = hot || down ? T().AccentHover : T().Accent;
    } else {
        bg->Fill = down ? T().Press : hot ? T().Hover : T().Card;
        bg->Stroke = T().Border;
    }
    AddText(L, Tp, R, B, Font, Primary && Enabled ? T().AccentText : Enabled ? T().Text : T().Text2,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE, Text);
    AddHit(r, Id, Enabled);
}

static bool
Linked(void)
{
    return g_St.State == LinkStreaming || g_St.State == LinkConnected;
}

// The AAC bitrate this headset gets: the setting, capped at what it takes
// (snapped to the encoder's steps, like the engine does).
static uint32_t
AacHeadsetKbps(void)            // the highest step the headset takes, 0 unknown or above 192
{
    uint32_t m = g_St.AacMaxKbps;
    return !m || m >= 192 ? 0 : m >= 160 ? 160 : m >= 128 ? 128 : 96;
}

static uint32_t
AacEffectiveKbps(void)
{
    uint32_t h = AacHeadsetKbps();
    return h && h < g_Ui.AacKbps ? h : g_Ui.AacKbps;
}

// Whose bitrate the Bitrate row sets: the codec in use while connected (LDAC
// falls back to AAC or SBC when the headset doesn't offer it), else the choice.
static int
BitrateCodec(void)
{
    if (Linked() && g_St.Codec[0]) {
        return !strcmp(g_St.Codec, "AAC") ? CODEC_PREF_AAC : !strcmp(g_St.Codec, "SBC") ? CODEC_PREF_SBC :
               CODEC_PREF_LDAC;
    }
    return (int)g_Ui.Codec;
}

// Lays out the flyout for the current status; returns its height.
static int
Layout(HDC Dc)
{
    const THEME &t = T();
    int W = S(360), pad = S(16), x0 = pad, x1 = W - pad, y = pad, h;
    WCHAR name[96], detail[300], v[96], dev[160];
    DITEM *it;

    g_ItemN = g_HitN = 0;

    // Header: state dot, headset, state.
    it = Add(DK_DOT, x0, y + S(6), x0 + S(10), y + S(16));
    it->Fill = StateColor(g_St.State);
    HeadsetLabel(name, ARRAYSIZE(name));
    {
        RECT m = { 0, 0, 0, 0 };
        HGDIOBJ of = SelectObject(Dc, g_FontSmall);
        int sw;
        DrawTextW(Dc, StateText(g_St.State), -1, &m, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(Dc, of);
        sw = m.right + S(12);
        AddText(x0 + S(20), y, x1 - sw, y + S(22), g_FontTitle, t.Text, DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                DT_END_ELLIPSIS, name);
        AddText(x1 - sw, y, x1, y + S(22), g_FontSmall, t.Text2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE,
                StateText(g_St.State));
    }
    y += S(24);
    DetailText(detail, ARRAYSIZE(detail));
    h = TextHeight(Dc, g_FontBody, detail, x1 - x0 - S(20));
    AddText(x0 + S(20), y, x1, y + h, g_FontBody, t.Text2, DT_LEFT | DT_WORDBREAK, detail);
    y += h + S(14);

    if (Linked()) {
        // Card: bitrate on air over the last minute.
        int top = y, cardH = S(84);
        it = Add(DK_RRECT, x0, top, x1, top + cardH);
        it->Fill = t.Card;
        it->Stroke = t.Border;
        it->Radius = S(6);
        if (g_St.State == LinkStreaming) {
            swprintf(v, ARRAYSIZE(v), L"%u kbps", g_St.AirKbps);
        } else {
            wcscpy(v, L"Idle");
        }
        AddText(x0 + S(12), top + S(8), x1 - S(12), top + S(28), g_FontBold, t.Text, DT_LEFT | DT_SINGLELINE, v);
        AddText(x0 + S(12), top + S(8), x1 - S(12), top + S(28), g_FontSmall, t.Text2, DT_RIGHT | DT_SINGLELINE |
                DT_VCENTER, L"on air, last minute");
        Add(DK_GRAPH, x0 + S(12), top + S(34), x1 - S(12), top + cardH - S(10));
        y += cardH + S(12);

        // Numbers.
        {
            int cw = (x1 - x0) / 5, c;
            const WCHAR *labels[5] = { L"Battery", L"Backlog", L"Signal", L"Volume", L"Dropped" };
            WCHAR vals[5][32];
            if (g_St.Battery >= 0) {
                swprintf(vals[0], 32, L"%d%%", g_St.Battery);
            } else {
                wcscpy(vals[0], L"\x2014");
            }
            swprintf(vals[1], 32, g_St.State == LinkStreaming ? L"%u ms" : L"\x2014", g_St.BacklogMs);
            if (g_St.Rssi == 127) {
                wcscpy(vals[2], L"\x2014");
            } else {
                // Read RSSI is relative to the controller's golden range: 0 = in it.
                swprintf(vals[2], 32, L"%s", g_St.Rssi >= 0 ? L"Good" : g_St.Rssi >= -8 ? L"Fair" : L"Weak");
            }
            if (g_St.HeadsetVolume >= 0) {
                swprintf(vals[3], 32, L"%d%%", (g_St.HeadsetVolume * 100 + 63) / 127);
            } else {
                wcscpy(vals[3], L"\x2014");
            }
            swprintf(vals[4], 32, L"%u", g_St.Flushes + g_St.StallDrops);
            for (c = 0; c < 5; c++) {
                StatCell(x0 + c * cw, y, x0 + (c + 1) * cw - S(4), labels[c], vals[c]);
            }
            y += S(40) + S(10);
        }
    }

    // Settings.
    it = Add(DK_LINE, x0, y, x1, y + 1);
    it->Fill = t.Divider;
    y += S(6);
    {
        const char *d = Linked() || g_St.Device[0] ? g_St.Device : g_Ui.Device;
        if (!g_Ui.Device[0]) {
            swprintf(dev, ARRAYSIZE(dev), L"Default output");
        } else {
            // "Speakers (Steam Streaming Speakers)": the part in brackets says which one.
            WCHAR *open, *end;
            Wide(d[0] ? d : g_Ui.Device, dev, ARRAYSIZE(dev));
            open = wcsstr(dev, L" (");
            end = dev + wcslen(dev) - 1;
            if (open && end > open + 2 && *end == L')') {
                *end = 0;
                memmove(dev, open + 2, (wcslen(open + 2) + 1) * sizeof(WCHAR));
            }
        }
    }
    {
        WCHAR hs[96];
        if (g_St.Naming) {
            int named = 0;
            for (int i = 0; i < g_St.FoundN; i++) {
                named += !g_St.Found[i].NamePending;
            }
            swprintf(hs, ARRAYSIZE(hs), L"Getting names\x2026 (%d of %d)", named, g_St.FoundN);
        } else if (g_St.Scanning) {
            swprintf(hs, ARRAYSIZE(hs), L"Searching\x2026 (%d found)", g_St.FoundN);
        } else {
            HeadsetLabel(hs, ARRAYSIZE(hs));
        }
        Row(x0, x1, y, HIT_HEADSET, L"Headset", hs, g_EngineAlive);
    }
    Row(x0, x1, y, HIT_OUTPUT, L"Mirror", dev, true);
    Row(x0, x1, y, HIT_CODEC, L"Codec", g_Ui.Codec == CODEC_PREF_SBC ? L"SBC" : g_Ui.Codec == CODEC_PREF_AAC ? L"AAC" :
        L"LDAC", true);
    {
        int bc = BitrateCodec();
        WCHAR aac[40], sbc[40];
        uint32_t ak = AacEffectiveKbps();
        uint32_t sk = Linked() && !strcmp(g_St.Codec, "SBC") && atoi(g_St.Bitrate) > 0 ? (uint32_t)atoi(g_St.Bitrate) :
                      g_St.SbcMaxKbps;
        swprintf(aac, ARRAYSIZE(aac), L"%u kbps%s", ak, ak == AacHeadsetKbps() ? L" (headset max)" : L"");
        if (sk) {
            swprintf(sbc, ARRAYSIZE(sbc), L"%u kbps (%s)", sk, sk * 10 < g_St.SbcMaxKbps * 9 ? L"lowered, weak link" : g_St.SbcHeadsetMax ? L"headset max" : L"fixed");
        } else {
            swprintf(sbc, ARRAYSIZE(sbc), L"SBC (fixed)");
        }
        Row(x0, x1, y, HIT_QUALITY, L"Bitrate", bc == CODEC_PREF_SBC ? sbc : bc == CODEC_PREF_AAC ? aac :
            QualityName(QualityInUse()), bc != CODEC_PREF_SBC);
    }
    y += S(6);
    it = Add(DK_LINE, x0, y, x1, y + 1);
    it->Fill = t.Divider;
    y += S(12);

    // Footer.
    {
        const WCHAR *primary = L"Disconnect";
        bool enabled = true;
        switch (g_St.State) {
        case LinkOff:       primary = L"Connect"; break;
        case LinkWindows:   primary = L"Use LdacSource"; enabled = !g_Switching; break;
        case LinkError:     primary = L"Restart"; break;
        case LinkStarting:
        case LinkStopping:
        case LinkSwitching: enabled = false; break;
        default: break;
        }
        Button(x0, y, x0 + S(140), y + S(32), HIT_PRIMARY, primary, true, enabled, g_FontBody);
        Button(x0 + S(148), y, x0 + S(248), y + S(32), HIT_LOG, L"Open log", false, true, g_FontBody);
        Button(x1 - S(36), y, x1, y + S(32), HIT_MORE, L"\xE712", false, true, g_FontIcon);
        y += S(32);
    }
    return y + pad;
}

static void
RoundPath(Gdiplus::GraphicsPath &P, const RECT &R, int Rad)
{
    Gdiplus::REAL x = (Gdiplus::REAL)R.left + 0.5f, y = (Gdiplus::REAL)R.top + 0.5f;
    Gdiplus::REAL w = (Gdiplus::REAL)(R.right - R.left) - 1, h = (Gdiplus::REAL)(R.bottom - R.top) - 1;
    Gdiplus::REAL d = (Gdiplus::REAL)Rad * 2;
    if (Rad <= 0) {
        P.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    P.AddArc(x, y, d, d, 180, 90);
    P.AddArc(x + w - d, y, d, d, 270, 90);
    P.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    P.AddArc(x, y + h - d, d, d, 90, 90);
    P.CloseFigure();
}

static Gdiplus::Color
GColor(COLORREF C, BYTE A = 255)
{
    return Gdiplus::Color(A, GetRValue(C), GetGValue(C), GetBValue(C));
}

static void
DrawGraph(Gdiplus::Graphics &G, const RECT &R)
{
    Gdiplus::PointF pts[HIST + 2];
    float maxV = 1100.0f;
    int i, n = g_HistN, first = HIST - n;
    Gdiplus::REAL w = (Gdiplus::REAL)(R.right - R.left), h = (Gdiplus::REAL)(R.bottom - R.top);

    for (i = 0; i < n; i++) {
        if (g_Hist[i] > maxV) maxV = g_Hist[i];
    }
    {
        // Baseline.
        Gdiplus::Pen base(GColor(T().Divider), 1.0f);
        G.DrawLine(&base, (Gdiplus::REAL)R.left, (Gdiplus::REAL)R.bottom - 0.5f, (Gdiplus::REAL)R.right,
                   (Gdiplus::REAL)R.bottom - 0.5f);
    }
    if (n < 2) {
        return;
    }
    for (i = 0; i < n; i++) {
        pts[i].X = R.left + w * (first + i) / (HIST - 1);
        pts[i].Y = R.bottom - 1 - (h - 2) * (g_Hist[i] / maxV);
    }
    pts[n].X = pts[n - 1].X;
    pts[n].Y = (Gdiplus::REAL)R.bottom;
    pts[n + 1].X = pts[0].X;
    pts[n + 1].Y = (Gdiplus::REAL)R.bottom;
    {
        Gdiplus::SolidBrush fill(GColor(T().Accent, 48));
        Gdiplus::Pen line(GColor(T().Accent), (Gdiplus::REAL)S(2) * 0.75f);
        line.SetLineJoin(Gdiplus::LineJoinRound);
        G.FillPolygon(&fill, pts, n + 2);
        G.DrawLines(&line, pts, n);
    }
}

static void
Paint(HWND W)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(W, &ps), mem;
    RECT rc;
    HBITMAP bmp;
    HGDIOBJ oldBmp;
    int i;

    GetClientRect(W, &rc);
    mem = CreateCompatibleDC(dc);
    bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    oldBmp = SelectObject(mem, bmp);
    Layout(mem);
    {
        Gdiplus::Graphics g(mem);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.Clear(GColor(T().Bg));
        for (i = 0; i < g_ItemN; i++) {
            DITEM *it = &g_Items[i];
            switch (it->Kind) {
            case DK_RRECT: {
                Gdiplus::GraphicsPath p;
                RoundPath(p, it->R, it->Radius);
                if (it->Fill != CLR_NONE) {
                    Gdiplus::SolidBrush b(GColor(it->Fill));
                    g.FillPath(&b, &p);
                }
                if (it->Stroke != CLR_NONE) {
                    Gdiplus::Pen pen(GColor(it->Stroke), 1.0f);
                    g.DrawPath(&pen, &p);
                }
                break;
            }
            case DK_DOT: {
                Gdiplus::SolidBrush b(GColor(it->Fill));
                g.FillEllipse(&b, (Gdiplus::REAL)it->R.left, (Gdiplus::REAL)it->R.top,
                              (Gdiplus::REAL)(it->R.right - it->R.left), (Gdiplus::REAL)(it->R.bottom - it->R.top));
                break;
            }
            case DK_LINE: {
                Gdiplus::SolidBrush b(GColor(it->Fill));
                g.FillRectangle(&b, it->R.left, it->R.top, it->R.right - it->R.left, 1);
                break;
            }
            case DK_GRAPH:
                DrawGraph(g, it->R);
                break;
            default:
                break;
            }
        }
    }
    SetBkMode(mem, TRANSPARENT);
    for (i = 0; i < g_ItemN; i++) {
        DITEM *it = &g_Items[i];
        if (it->Kind == DK_TEXT) {
            HGDIOBJ of = SelectObject(mem, it->Font);
            SetTextColor(mem, it->Fill);
            DrawTextW(mem, it->Text, -1, &it->R, it->Fmt);
            SelectObject(mem, of);
        }
    }
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(W, &ps);
}

// ---------------------------------------------------------------------------
// Flyout window

static void
PlaceFlyout(bool Show)
{
    NOTIFYICONIDENTIFIER id = { sizeof(id) };
    RECT icon, work, mon;
    POINT anchor;
    MONITORINFO mi = { sizeof(mi) };
    HMONITOR hm;
    UINT dpiX = 96, dpiY = 96;
    HDC dc;
    int w, h, m, x, y;

    id.hWnd = g_Wnd;
    id.uID = TRAY_ID;
    if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &icon))) {
        anchor.x = (icon.left + icon.right) / 2;
        anchor.y = (icon.top + icon.bottom) / 2;
    } else {
        GetCursorPos(&anchor);
    }
    hm = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(hm, &mi);
    work = mi.rcWork;
    mon = mi.rcMonitor;
    if (SUCCEEDED(GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX != g_Dpi) {
        g_Dpi = dpiX;
        MakeFonts();
    }
    dc = GetDC(g_Wnd);
    h = Layout(dc);
    ReleaseDC(g_Wnd, dc);
    w = S(360);
    m = S(12);
    x = work.right - w - m;
    y = work.bottom - h - m;
    if (work.top > mon.top) {
        y = work.top + m;             // taskbar at the top
    }
    if (work.left > mon.left) {
        x = work.left + m;            // taskbar on the left
    }
    // Only showing it raises it: the status updates that resize it while a
    // menu is open must not lift it over the menu (which keeps the clicks).
    SetWindowPos(g_Wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | (Show ? SWP_SHOWWINDOW : SWP_NOZORDER));
}

static void
ShowFlyout(void)
{
    g_Dark = SystemDark();
    ApplyWindowTheme();
    g_Hover = g_Pressed = HIT_NONE;
    PlaceFlyout(true);
    SetForegroundWindow(g_Wnd);
    InvalidateRect(g_Wnd, NULL, FALSE);
}

static void
HideFlyout(void)
{
    if (IsWindowVisible(g_Wnd)) {
        ShowWindow(g_Wnd, SW_HIDE);
        g_HideTick = GetTickCount();
    }
}

// Start menu: %APPDATA%\Microsoft\Windows\Start Menu\Programs\LdacSource.lnk to
// this exe (per user, no administrator needed). Starting it while the tray
// runs opens the flyout.
static bool
StartMenuLinkPath(WCHAR *Out, size_t Cap)
{
    PWSTR dir = NULL;
    bool ok = SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, NULL, &dir));
    if (ok) {
        swprintf(Out, Cap, L"%s\\LdacSource.lnk", dir);
    }
    CoTaskMemFree(dir);
    return ok;
}

static bool
StartMenuLinkExists(void)
{
    WCHAR p[MAX_PATH];
    return StartMenuLinkPath(p, ARRAYSIZE(p)) && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static void
ToggleStartMenuLink(void)
{
    WCHAR lnk[MAX_PATH], exe[MAX_PATH], dir[MAX_PATH], *slash;
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    HRESULT hr;

    if (!StartMenuLinkPath(lnk, ARRAYSIZE(lnk))) {
        return;
    }
    if (GetFileAttributesW(lnk) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(lnk);
        LOG("tray: Start menu shortcut removed");
        return;
    }
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    wcscpy(dir, exe);
    slash = wcsrchr(dir, L'\\');
    if (slash) {
        *slash = 0;
    }
    hr = CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl));
    if (SUCCEEDED(hr)) {
        sl->SetPath(exe);
        sl->SetWorkingDirectory(dir);
        sl->SetDescription(L"LDAC Bluetooth audio for Windows");
        sl->SetIconLocation(exe, 0);
        hr = sl->QueryInterface(IID_PPV_ARGS(&pf));
    }
    if (SUCCEEDED(hr)) {
        hr = pf->Save(lnk, TRUE);
    }
    if (pf) pf->Release();
    if (sl) sl->Release();
    LOG("tray: Start menu shortcut %s (0x%08lX)", SUCCEEDED(hr) ? "created" : "not created", hr);
}

static void
OpenLog(void)
{
    char p[MAX_PATH + 32];
    WCHAR w[MAX_PATH + 32];
    snprintf(p, sizeof(p), "%s\\LdacSource.log", ExeDir());
    Wide(p, w, ARRAYSIZE(w));
    ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
}

// Starts this exe again (after the adapter switched, or to retry), then
// quits; the new copy waits for this one's mutex.
static void
Relaunch(int Lost = 0)
{
    WCHAR exe[MAX_PATH], cmd[MAX_PATH + 64], lost[32] = L"";
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (Lost) {
        swprintf(lost, ARRAYSIZE(lost), L" --lost %d%s", Lost, g_WasOff ? L" --off" : L"");
    }
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\" --relaunch%s", exe, lost);
    LOG("tray: starting again");
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    DestroyWindow(g_Wnd);
}

static DWORD WINAPI
JobThread(LPVOID Arg)
{
    int job = (int)(INT_PTR)Arg, result;
    char script[MAX_PATH + 64];
    WCHAR wscript[MAX_PATH + 64], params[MAX_PATH * 2], adapter[32] = L"";
    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    DWORD code = 1;
    static const WCHAR *args[] = { L"-To LdacSource", L"-To Windows", L"", L"-Remove" };

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    snprintf(script, sizeof(script), "%s\\..\\scripts\\%s", ExeDir(),
             job == JOB_TASK_ON || job == JOB_TASK_OFF ? "logon-task.ps1" : "switch-bluetooth.ps1");
    Wide(script, wscript, ARRAYSIZE(wscript));
    if (GetFileAttributesW(wscript) == INVALID_FILE_ATTRIBUTES) {
        PostMessageW(g_Wnd, WM_APP_SWITCH_DONE, job, SWITCH_NOSCRIPT);
        return 0;
    }
    if (job == JOB_TO_LDAC || job == JOB_TO_WINDOWS) {
        ADAPTER a;
        if (AdapterFind(&a)) {
            swprintf(adapter, ARRAYSIZE(adapter), L" -Adapter %04X:%04X", a.Vid, a.Pid);
        }
    }
    swprintf(params, ARRAYSIZE(params), L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"%s\" %s%s",
             wscript, args[job], adapter);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";               // no prompt when we're elevated already
    sei.lpFile = L"powershell.exe";
    sei.lpParameters = params;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        result = GetLastError() == ERROR_CANCELLED ? SWITCH_CANCELLED : SWITCH_FAILED;
    } else {
        WaitForSingleObject(sei.hProcess, 5 * 60 * 1000);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
        result = code == 0 ? SWITCH_OK : SWITCH_FAILED;
    }
    CoUninitialize();
    PostMessageW(g_Wnd, WM_APP_SWITCH_DONE, job, result);
    return 0;
}

static void
StartJob(int Job)
{
    HANDLE t;
    bool task = Job == JOB_TASK_ON || Job == JOB_TASK_OFF;
    // The two scripts don't touch each other: each only blocks a second copy of itself.
    if (task ? g_TaskBusy : g_Switching) {
        return;
    }
    if (task) {
        g_TaskBusy = true;
        g_TaskWant = Job == JOB_TASK_ON;
    } else {
        g_Switching = true;
    }
    if (!task) {
        bool toLdac = Job == JOB_TO_LDAC;
        LOG("tray: handing Bluetooth to %s", toLdac ? "LdacSource" : "Windows");
        SetState(LinkSwitching, toLdac ? (g_Elevated ? "Handing the Bluetooth adapter to LdacSource..." :
                                          "Handing the Bluetooth adapter to LdacSource. Approve the prompt.") :
                                         (g_Elevated ? "Giving the Bluetooth adapter back to Windows..." :
                                          "Giving the Bluetooth adapter back to Windows. Approve the prompt."));
    } else {
        LOG("tray: %s the logon task", Job == JOB_TASK_ON ? "registering" : "removing");
    }
    t = CreateThread(NULL, 0, JobThread, (LPVOID)(INT_PTR)Job, 0, NULL);
    if (t) {
        CloseHandle(t);
    } else if (task) {
        g_TaskBusy = false;
    } else {
        g_Switching = false;
    }
}

static void StartSwitch(bool ToLdac) { StartJob(ToLdac ? JOB_TO_LDAC : JOB_TO_WINDOWS); }

// Choose the adapter to use. Another make than Intel is asked about first.
static bool
ChooseAdapter(const ADAPTER *A)
{
    if (A->Vid != USB_VID_INTEL && !A->Switchable) {
        WCHAR name[80], q[600];
        Wide(A->Name, name, ARRAYSIZE(name));
        swprintf(q, ARRAYSIZE(q), L"Use %s?\n\nOnly the Intel AX201 is tested. An adapter that gets firmware from its "
                 L"Windows driver (most Realtek and MediaTek ones) won't work.\n\nWhile LdacSource has it, Windows "
                 L"can't use it. If it doesn't work, \"Give Bluetooth back to Windows\" in the \x22EF menu undoes this.",
                 name);
        if (MessageBoxW(g_Wnd, q, L"LdacSource", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) {
            return false;
        }
    }
    snprintf(g_Ui.Adapter, sizeof(g_Ui.Adapter), "%04X:%04X", A->Vid, A->Pid);
    AdapterPrefer(A->Vid, A->Pid);
    LOG("tray: adapter chosen: %s", A->Name);
    SaveIni();
    return true;
}

// "Use LdacSource": hand it the adapter.
static void
TakeAdapter(void)
{
    ADAPTER a;
    if (!g_Switching && (!AdapterFind(&a) || a.Switchable || ChooseAdapter(&a))) {
        StartSwitch(true);
    }
}

// Quit: stop the engine, then (Rebind) give the adapter back to Windows'
// own driver before exiting, so Windows has Bluetooth again.
static void
Quit(bool Rebind)
{
    HideFlyout();
    if (g_EngineAlive) {
        g_After = Rebind && AdapterSwitchable() ? AFTER_QUIT_REBIND : AFTER_QUIT;
        EnginePost(CmdQuit, 0, NULL);
        SetTimer(g_Wnd, TIMER_FORCE_QUIT, 8000, NULL);
    } else if (Rebind && !g_Switching && AdapterOwner() == ADAPTER_WINUSB && AdapterSwitchable()) {
        g_QuitAfterSwitch = true;
        StartSwitch(false);
    } else if (!g_Switching) {
        DestroyWindow(g_Wnd);
    } else {
        g_QuitAfterSwitch = true;      // exit when the switch under way ends
    }
}

static void
GiveBack(void)
{
    HideFlyout();
    if (g_EngineAlive) {
        g_After = AFTER_GIVEBACK;
        EnginePost(CmdQuit, 0, NULL);
    } else {
        StartSwitch(false);
    }
}

static void
SetDevice(const char *Selector)
{
    snprintf(g_Ui.Device, sizeof(g_Ui.Device), "%s", Selector);
    SaveIni();
    if (g_EngineAlive) {
        EnginePost(CmdDevice, 0, Selector);
    } else if (g_St.State == LinkError) {
        Relaunch();
    }
}

// "Adapt the bitrate to the link": not while a fixed LDAC bitrate is in use.
static bool
AdaptiveTicked(void)
{
    return g_Ui.Adaptive && (BitrateCodec() != CODEC_PREF_LDAC ||
                             (g_Ui.Quality == LDAC_QUALITY_AUTO && !g_Ui.LowLatency));
}

static void
Command(int Id)
{
    switch (Id) {
    case IDM_SHOW:      ShowFlyout(); break;
    case IDM_TOGGLE:    EnginePost(g_St.State == LinkOff ? CmdConnect : CmdDisconnect, 0, NULL); break;
    case IDM_LOG:       OpenLog(); break;
    case IDM_FOLDER: {
        WCHAR w[MAX_PATH];
        Wide(ExeDir(), w, MAX_PATH);
        ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
        break;
    }
    case IDM_AUTOSTART: StartJob(g_TaskOn ? JOB_TASK_OFF : JOB_TASK_ON); break;
    case IDM_NOTIFY:    g_Ui.Notify = !g_Ui.Notify; SaveIni(); break;
    case IDM_STARTMENU: ToggleStartMenuLink(); break;
    case IDM_LOWLAT:
        g_Ui.LowLatency = !g_Ui.LowLatency;
        if (g_Ui.LowLatency && g_Ui.BufferMs) {
            g_Ui.BufferMs = 0;          // it brings its own 40 ms
            EnginePost(CmdLead, 0, NULL);
        }
        SaveIni();
        EnginePost(CmdLowLatency, g_Ui.LowLatency, NULL);
        break;
    case IDM_ADAPTIVE:
        g_Ui.Adaptive = !AdaptiveTicked();
        if (g_Ui.Adaptive && BitrateCodec() == CODEC_PREF_LDAC && g_Ui.Quality != LDAC_QUALITY_AUTO) {
            g_Ui.Quality = LDAC_QUALITY_AUTO;       // a fixed LDAC bitrate was chosen
            EnginePost(CmdQuality, (int)g_Ui.Quality, NULL);
        }
        SaveIni();
        EnginePost(CmdAdaptive, g_Ui.Adaptive, NULL);
        break;
    case IDM_MUTESIL:
        g_Ui.MuteSilences = !g_Ui.MuteSilences;
        SaveIni();
        EnginePost(CmdMuteSilences, g_Ui.MuteSilences, NULL);
        break;
    case IDM_GIVEBACK:  GiveBack(); break;
    case IDM_USELDAC:   TakeAdapter(); break;
    case IDM_RESTART:   Relaunch(); break;
    case IDM_QUIT:      Quit(true); break;
    case IDM_Q_AUTO: case IDM_Q_HQ: case IDM_Q_SQ: case IDM_Q_MQ:
        g_Ui.Quality = Id == IDM_Q_AUTO ? LDAC_QUALITY_AUTO : (uint32_t)(Id - IDM_Q_HQ);
        if (Id == IDM_Q_AUTO && !g_Ui.Adaptive) {
            g_Ui.Adaptive = true;
            EnginePost(CmdAdaptive, 1, NULL);
        }
        SaveIni();
        EnginePost(CmdQuality, (int)g_Ui.Quality, NULL);
        break;
    case IDM_CODEC_LDAC: case IDM_CODEC_AAC: case IDM_CODEC_SBC:
        g_Ui.Codec = Id == IDM_CODEC_SBC ? CODEC_PREF_SBC : Id == IDM_CODEC_AAC ? CODEC_PREF_AAC : CODEC_PREF_LDAC;
        SaveIni();
        EnginePost(CmdCodec, (int)g_Ui.Codec, NULL);
        break;
    case IDM_RATE_AUTO: case IDM_RATE_96: case IDM_RATE_48:
        g_Ui.LdacRate = (uint32_t)(Id - IDM_RATE_AUTO);     // same order as LDAC_RATE_*
        SaveIni();
        EnginePost(CmdLdacRate, (int)g_Ui.LdacRate, NULL);
        break;
    case IDM_AAC_96: case IDM_AAC_128: case IDM_AAC_160: case IDM_AAC_192:
        g_Ui.AacKbps = 96 + 32 * (uint32_t)(Id - IDM_AAC_96);
        SaveIni();
        EnginePost(CmdAacKbps, (int)g_Ui.AacKbps, NULL);
        break;
    default:
        if (Id >= IDM_ADAPTER_BASE && Id < IDM_ADAPTER_BASE + g_AdapterN) {
            ChooseAdapter(&g_Adapters[Id - IDM_ADAPTER_BASE]);
        } else if (Id >= IDM_BUF_BASE && Id < IDM_BUF_BASE + (int)ARRAYSIZE(g_BufferMs)) {
            g_Ui.BufferMs = g_BufferMs[Id - IDM_BUF_BASE];
            if (g_Ui.LowLatency) {
                g_Ui.LowLatency = false;            // that sets the buffer itself: one or the other
                EnginePost(CmdLowLatency, 0, NULL);
            }
            SaveIni();
            EnginePost(CmdLead, (int)g_Ui.BufferMs, NULL);
        }
        break;
    }
    InvalidateRect(g_Wnd, NULL, FALSE);
}

static void
AppendMenuItem(HMENU M, UINT Id, const WCHAR *Text, bool Checked, bool Enabled = true)
{
    AppendMenuW(M, MF_STRING | (Checked ? MF_CHECKED : 0) | (Enabled ? 0 : MF_GRAYED), Id, Text);
}

static void
AppendBufferMenu(HMENU M)
{
    HMENU sub = CreatePopupMenu();
    WCHAR t[80];
    bool listed = false;
    for (int i = 0; i < (int)ARRAYSIZE(g_BufferMs); i++) {
        uint32_t ms = g_BufferMs[i];
        if (!ms) {
            swprintf(t, ARRAYSIZE(t), L"Automatic (60 to 120 ms, 200 when the signal is very weak)");
        } else {
            swprintf(t, ARRAYSIZE(t), L"%u ms%s", ms, ms == 40 ? L" (least delay, gaps more likely)" :
                     ms == 400 ? L" (most robust, most delay)" : L"");
        }
        listed |= g_Ui.BufferMs == ms;
        AppendMenuItem(sub, IDM_BUF_BASE + i, t, g_Ui.BufferMs == ms && !(g_Ui.LowLatency && !ms));
        if (!ms) {
            AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
        }
    }
    if (!listed) {              // set in the ini or with --lead
        swprintf(t, ARRAYSIZE(t), L"%u ms", g_Ui.BufferMs);
        AppendMenuItem(sub, 0, t, true, false);
    }
    if (g_Ui.BufferMs) {
        swprintf(t, ARRAYSIZE(t), L"Headset buffer: %u ms", g_Ui.BufferMs);
    } else {
        swprintf(t, ARRAYSIZE(t), L"Headset buffer: %s", g_Ui.LowLatency ? L"low latency" : L"automatic");
    }
    AppendMenuW(M, MF_POPUP | MF_STRING, (UINT_PTR)sub, t);
}

// "Bluetooth adapter": which one. Changed only while Windows has it.
static void
AppendAdapterMenu(HMENU M)
{
    HMENU sub = CreatePopupMenu();
    WCHAR w[80], t[120];
    bool can = g_St.State == LinkWindows && !g_Switching;
    g_AdapterN = AdapterList(g_Adapters, MAX_ADAPTERS);
    if (!g_AdapterN) {
        AppendMenuItem(sub, 0, L"None found", false, false);
    }
    for (int i = 0; i < g_AdapterN; i++) {
        Wide(g_Adapters[i].Name, w, ARRAYSIZE(w));
        swprintf(t, ARRAYSIZE(t), L"%s%s", w, g_Adapters[i].Vid == USB_VID_INTEL ? L"" : L", untested");
        AppendMenuItem(sub, IDM_ADAPTER_BASE + i, t, i == 0, i == 0 || can);
    }
    if (g_AdapterN > 1 && !can) {
        AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
        AppendMenuItem(sub, 0, L"To change it, give Bluetooth back to Windows first", false, false);
    }
    AppendMenuW(M, MF_POPUP | MF_STRING, (UINT_PTR)sub, L"Bluetooth adapter");
}

// The adapter commands that fit the current state.
static void
AppendAdapterItems(HMENU M)
{
    if (g_St.State == LinkWindows) {
        AppendMenuItem(M, IDM_USELDAC, L"Hand Bluetooth to LdacSource\x2026", false, !g_Switching);
    } else {
        AppendMenuItem(M, IDM_GIVEBACK, L"Give Bluetooth back to Windows\x2026", false,
                       !g_Switching && g_St.State != LinkStopping);
    }
}

static int
PopupAt(HMENU M, int X, int Y, UINT Align)
{
    int cmd;
    g_OpenMenu = M;
    cmd = (int)TrackPopupMenuEx(M, TPM_RETURNCMD | TPM_RIGHTBUTTON | Align, X, Y, g_Wnd, NULL);
    g_OpenMenu = NULL;
    return cmd;
}

static BOOL CALLBACK
RedrawMenuWindow(HWND W, LPARAM Lp)
{
    WCHAR cls[16];
    UNREFERENCED_PARAMETER(Lp);
    if (GetClassNameW(W, cls, ARRAYSIZE(cls)) && !wcscmp(cls, L"#32768")) {
        InvalidateRect(W, NULL, TRUE);
    }
    return TRUE;
}

// A script finished while a menu is open (the menu loop still delivers our
// messages): bring its items up to date instead of leaving them greyed.
static void
RefreshOpenMenu(void)
{
    if (!g_OpenMenu) {
        return;
    }
    CheckMenuItem(g_OpenMenu, IDM_AUTOSTART, MF_BYCOMMAND | (g_TaskOn ? MF_CHECKED : MF_UNCHECKED));
    EnableMenuItem(g_OpenMenu, IDM_AUTOSTART, MF_BYCOMMAND | (g_TaskBusy ? MF_GRAYED : MF_ENABLED));
    EnableMenuItem(g_OpenMenu, IDM_USELDAC, MF_BYCOMMAND | (g_Switching ? MF_GRAYED : MF_ENABLED));
    EnableMenuItem(g_OpenMenu, IDM_GIVEBACK,
                   MF_BYCOMMAND | (g_Switching || g_St.State == LinkStopping ? MF_GRAYED : MF_ENABLED));
    EnumThreadWindows(GetCurrentThreadId(), RedrawMenuWindow, 0);
}

// "Start with Windows": while the script runs, the tick already shows where it's going.
static void
AppendAutostartItem(HMENU M)
{
    AppendMenuItem(M, IDM_AUTOSTART, L"Start with Windows", g_TaskBusy ? g_TaskWant : g_TaskOn, !g_TaskBusy);
}

// Escape '&' for a menu item.
static void
MenuText(const char *Utf8, WCHAR *Out, int Cap)
{
    WCHAR w[160], *o = Out;
    Wide(Utf8, w, ARRAYSIZE(w));
    for (WCHAR *s = w; *s && o < Out + Cap - 2; s++) {
        if (*s == L'&') *o++ = L'&';
        *o++ = *s;
    }
    *o = 0;
}

static bool
InList(char (*List)[18], int N, const char *Addr)
{
    for (int i = 0; i < N; i++) {
        if (!_stricmp(List[i], Addr)) {
            return true;
        }
    }
    return false;
}

// Use another headset (or connect the chosen one again).
static void
ChooseHeadset(const char *Addr, const char *Name)
{
    snprintf(g_Ui.HeadsetAddr, sizeof(g_Ui.HeadsetAddr), "%s", Addr);
    Remember(Addr, Name);
    {
        KNOWN *k = FindKnown(Addr);
        snprintf(g_Ui.HeadsetName, sizeof(g_Ui.HeadsetName), "%s", k ? k->Name : "");
    }
    snprintf(g_St.HeadsetAddr, sizeof(g_St.HeadsetAddr), "%s", Addr);
    g_St.HeadsetName[0] = 0;
    SaveIni();
    EnginePost(CmdHeadset, 0, Addr);
}

static bool     g_HsOpen;           // the headset menu is open
static bool     g_HsReopen;         // ... and is being closed to show new finds or names
static uint32_t g_HsSig;            // what it shows (HeadsetMenuSig)

// A hash of the search state the headset menu shows.
static uint32_t
HeadsetMenuSig(void)
{
    uint32_t h = 2166136261u;
    auto mix = [&h](const void *P, size_t N) {
        for (size_t i = 0; i < N; i++) {
            h = (h ^ ((const uint8_t *)P)[i]) * 16777619u;
        }
    };
    mix(&g_St.Scanning, sizeof(g_St.Scanning));
    mix(&g_St.Naming, sizeof(g_St.Naming));
    mix(&g_St.FoundN, sizeof(g_St.FoundN));
    for (int i = 0; i < g_St.FoundN; i++) {
        mix(g_St.Found[i].Addr, strlen(g_St.Found[i].Addr));
        mix(g_St.Found[i].Name, strlen(g_St.Found[i].Name));
        mix(&g_St.Found[i].NamePending, sizeof(g_St.Found[i].NamePending));
        mix(&g_St.Found[i].Paired, sizeof(g_St.Found[i].Paired));
    }
    return h;
}

// The headset menu: headsets used before and ones we're paired with, the
// last search's finds, Search, Forget.
static void
HeadsetMenu(const RECT &R)
{
    HMENU m = CreatePopupMenu(), forget = CreatePopupMenu();
    static char addrs[MAX_KNOWN + MAX_PAIRED + MAX_FOUND][18], names[MAX_KNOWN + MAX_PAIRED + MAX_FOUND][64];
    int n = 0, nForget = 0, i, cmd;
    bool sep = false;
    POINT p;

    for (i = 0; i < g_KnownN && n < ARRAYSIZE(addrs); i++, n++) {
        snprintf(addrs[n], 18, "%s", g_Known[i].Addr);
        snprintf(names[n], 64, "%s", g_Known[i].Name);
    }
    for (i = 0; i < g_St.PairedN && n < ARRAYSIZE(addrs); i++) {
        if (!InList(addrs, n, g_St.Paired[i])) {
            snprintf(addrs[n], 18, "%s", g_St.Paired[i]);
            names[n][0] = 0;
            n++;
        }
    }
    nForget = n;
    for (i = 0; i < nForget; i++) {
        WCHAR t[200], nm[160], ad[24];
        bool cur = !_stricmp(addrs[i], g_Ui.HeadsetAddr);
        bool paired = InList(g_St.Paired, g_St.PairedN, addrs[i]);
        MenuText(names[i][0] ? names[i] : addrs[i], nm, ARRAYSIZE(nm));
        Wide(addrs[i], ad, ARRAYSIZE(ad));
        swprintf(t, ARRAYSIZE(t), L"%s%s%s", nm, paired ? L"" : L"  (not paired)", cur && g_St.State == LinkOff ?
                 L"  \x2014 connect" : L"");
        AppendMenuItem(m, IDM_HS_BASE + i, t, cur);
        swprintf(t, ARRAYSIZE(t), L"%s  (%s)", nm, ad);
        AppendMenuItem(forget, IDM_FORGET_BASE + i, t, false);
    }
    // The last search's finds that aren't listed yet.
    for (i = 0; i < g_St.FoundN && n < ARRAYSIZE(addrs); i++) {
        WCHAR t[200], nm[160];
        if (InList(addrs, n, g_St.Found[i].Addr)) {
            continue;
        }
        if (!sep) {
            AppendMenuW(m, MF_SEPARATOR, 0, NULL);
            AppendMenuItem(m, 0, L"Found nearby (pick one to pair):", false, false);
            sep = true;
        }
        snprintf(addrs[n], 18, "%s", g_St.Found[i].Addr);
        snprintf(names[n], 64, "%s", g_St.Found[i].Name);
        MenuText(g_St.Found[i].Name[0] ? g_St.Found[i].Name : g_St.Found[i].Addr, nm, ARRAYSIZE(nm));
        if (!g_St.Found[i].Name[0] && g_St.Found[i].NamePending) {
            swprintf(t, ARRAYSIZE(t), L"Getting the name\x2026  (%s)", nm);
        } else {
            swprintf(t, ARRAYSIZE(t), L"%s%s", nm, g_St.Found[i].Paired ? L"" : L"  (pair)");
        }
        AppendMenuItem(m, IDM_HS_BASE + n, t, false);
        n++;
    }
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuItem(m, IDM_SCAN, g_St.Naming ? L"Getting the devices' names\x2026" :
                   g_St.Scanning ? L"Searching for headsets\x2026" :
                   L"Search for headsets (put the new one in pairing mode)", false, !g_St.Scanning && g_EngineAlive);
    AppendMenuW(m, MF_POPUP | (nForget ? 0 : MF_GRAYED), (UINT_PTR)forget, L"Forget");
    p.x = R.right;
    p.y = R.bottom;
    ClientToScreen(g_Wnd, &p);
    // While it's open, a new find or name closes it and opens it again
    // updated (OnStatus): an open menu doesn't resize for new text.
    g_HsSig = HeadsetMenuSig();
    g_HsOpen = true;
    cmd = PopupAt(m, p.x, p.y, TPM_RIGHTALIGN | TPM_TOPALIGN);
    g_HsOpen = false;
    DestroyMenu(m);       // destroys the submenu too
    if (g_HsReopen) {
        g_HsReopen = false;
        PostMessageW(g_Wnd, WM_APP_HEADSETS, 0, 0);
        return;
    }
    if (cmd == IDM_SCAN) {
        g_ScanAsked = true;
        EnginePost(CmdScan, SCAN_SECONDS, NULL);
    } else if (cmd >= IDM_FORGET_BASE && cmd < IDM_FORGET_BASE + nForget) {
        const char *a = addrs[cmd - IDM_FORGET_BASE];
        WCHAR q[240], nm[160];
        Wide(names[cmd - IDM_FORGET_BASE][0] ? names[cmd - IDM_FORGET_BASE] : a, nm, ARRAYSIZE(nm));
        swprintf(q, ARRAYSIZE(q), L"Forget %s? LdacSource drops its pairing, so using it again means pairing again.",
                 nm);
        if (MessageBoxW(g_Wnd, q, L"LdacSource", MB_OKCANCEL | MB_ICONQUESTION) == IDOK) {
            EnginePost(CmdForget, 0, a);
            if (_stricmp(a, g_Ui.HeadsetAddr)) {
                Unremember(a);      // the chosen one stays listed (it would pair again)
            }
            SaveIni();
        }
    } else if (cmd >= IDM_HS_BASE && cmd < IDM_HS_BASE + n) {
        ChooseHeadset(addrs[cmd - IDM_HS_BASE], names[cmd - IDM_HS_BASE]);
    }
    InvalidateRect(g_Wnd, NULL, FALSE);
}

static void
MenuForRow(int Hit)
{
    HMENU m = CreatePopupMenu();
    RECT r = { 0 };
    POINT p;
    int i, cmd;
    static char names[32][128];
    int n = 0, def = -1;

    for (i = 0; i < g_HitN; i++) {
        if (g_Hits[i].Id == Hit) {
            r = g_Hits[i].R;
        }
    }
    if (Hit == HIT_HEADSET) {
        DestroyMenu(m);
        HeadsetMenu(r);
        return;
    }
    if (Hit == HIT_OUTPUT) {
        n = CaptureEnumDevices(names, 32, &def);
        AppendMenuItem(m, IDM_DEV_DEFAULT, L"Default output (follows Windows)", !g_Ui.Device[0]);
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        for (i = 0; i < n; i++) {
            WCHAR w[160], esc[320], *o = esc;
            Wide(names[i], w, ARRAYSIZE(w));
            for (WCHAR *s = w; *s && o < esc + ARRAYSIZE(esc) - 2; s++) {
                if (*s == L'&') *o++ = L'&';
                *o++ = *s;
            }
            *o = 0;
            AppendMenuItem(m, IDM_DEV_BASE + i, esc, g_Ui.Device[0] && !strcmp(g_Ui.Device, names[i]));
        }
    } else if (Hit == HIT_QUALITY && BitrateCodec() == CODEC_PREF_AAC) {
        // Steps above what the headset takes are greyed: it would get its maximum anyway.
        uint32_t mx = g_St.AacMaxKbps, ak = AacEffectiveKbps(), hk = AacHeadsetKbps();
        if (hk) {
            WCHAR t[80];
            swprintf(t, ARRAYSIZE(t), L"This headset takes up to %u kbps", mx);
            AppendMenuItem(m, 0, t, false, false);
            AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        }
        AppendMenuItem(m, IDM_AAC_192, L"192 kbps (best quality)", ak == 192, !mx || mx >= 192);
        AppendMenuItem(m, IDM_AAC_160, hk == 160 ? L"160 kbps (headset max)" : L"160 kbps", ak == 160,
                       !mx || mx >= 160);
        AppendMenuItem(m, IDM_AAC_128, hk == 128 ? L"128 kbps (headset max)" : L"128 kbps", ak == 128,
                       !mx || mx >= 128);
        AppendMenuItem(m, IDM_AAC_96, hk == 96 ? L"96 kbps (most robust, headset max)" : L"96 kbps (most robust)",
                       ak == 96);
    } else if (Hit == HIT_QUALITY) {
        AppendMenuItem(m, IDM_Q_AUTO, L"Adaptive (up to 990 kbps, lower when the radio is busy)",
                       QualityInUse() == LDAC_QUALITY_AUTO);
        AppendMenuItem(m, IDM_Q_HQ, L"990 kbps fixed (best quality, stutters if the radio is busy)", QualityInUse() == 0);
        AppendMenuItem(m, IDM_Q_SQ, L"660 kbps fixed", g_Ui.Quality == 1);
        AppendMenuItem(m, IDM_Q_MQ, L"330 kbps fixed (most robust)", g_Ui.Quality == 2);
    } else if (Hit == HIT_CODEC) {
        AppendMenuItem(m, IDM_CODEC_LDAC, L"LDAC (else AAC, else SBC)", g_Ui.Codec == CODEC_PREF_LDAC);
        AppendMenuItem(m, IDM_CODEC_AAC, L"AAC (else SBC)", g_Ui.Codec == CODEC_PREF_AAC);
        AppendMenuItem(m, IDM_CODEC_SBC, L"SBC", g_Ui.Codec == CODEC_PREF_SBC);
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        AppendMenuItem(m, IDM_RATE_AUTO, L"LDAC sample rate: follow the output", g_Ui.LdacRate == LDAC_RATE_AUTO,
                       g_Ui.Codec == CODEC_PREF_LDAC);
        AppendMenuItem(m, IDM_RATE_96, L"LDAC sample rate: 96 kHz (hi-res)", g_Ui.LdacRate == LDAC_RATE_96,
                       g_Ui.Codec == CODEC_PREF_LDAC);
        AppendMenuItem(m, IDM_RATE_48, L"LDAC sample rate: 48 kHz", g_Ui.LdacRate == LDAC_RATE_48,
                       g_Ui.Codec == CODEC_PREF_LDAC);
    } else if (Hit == HIT_MORE) {
        AppendMenuItem(m, IDM_LOWLAT, L"Low latency (games, video: 40 ms lead-in, LDAC 660k)", g_Ui.LowLatency);
        AppendMenuItem(m, IDM_ADAPTIVE, L"Lower the bitrate when the link is weak or busy", AdaptiveTicked(),
                       !(g_Ui.LowLatency && BitrateCodec() == CODEC_PREF_LDAC));
        AppendBufferMenu(m);
        AppendMenuItem(m, IDM_MUTESIL, L"Muting Windows silences the headset", g_Ui.MuteSilences);
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        AppendAutostartItem(m);
        AppendMenuItem(m, IDM_NOTIFY, L"Notifications", g_Ui.Notify);
        AppendMenuItem(m, IDM_STARTMENU, L"Shortcut in the Start menu", StartMenuLinkExists());
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        AppendAdapterMenu(m);
        AppendAdapterItems(m);
        AppendMenuItem(m, IDM_FOLDER, L"Open the LdacSource folder", false);
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        AppendMenuItem(m, IDM_QUIT, L"Quit (Bluetooth back to Windows)", false);
    }
    p.x = r.right;
    p.y = r.bottom;
    ClientToScreen(g_Wnd, &p);
    cmd = PopupAt(m, p.x, p.y, TPM_RIGHTALIGN | TPM_TOPALIGN);
    DestroyMenu(m);
    if (cmd == IDM_DEV_DEFAULT) {
        SetDevice("");
    } else if (cmd >= IDM_DEV_BASE && cmd < IDM_DEV_BASE + n) {
        SetDevice(names[cmd - IDM_DEV_BASE]);
    } else if (cmd) {
        Command(cmd);
    }
}

static void
TrayMenu(int X, int Y)
{
    HMENU m = CreatePopupMenu();
    int cmd;
    bool live = g_EngineAlive && g_St.State != LinkStopping && g_St.State != LinkStarting;

    AppendMenuItem(m, IDM_SHOW, L"Open", false);
    SetMenuDefaultItem(m, IDM_SHOW, FALSE);
    if (g_St.State == LinkError) {
        AppendMenuItem(m, IDM_RESTART, L"Restart", false);
    } else {
        AppendMenuItem(m, IDM_TOGGLE, g_St.State == LinkOff ? L"Connect" : L"Disconnect", false, live);
    }
    AppendMenuItem(m, IDM_LOG, L"Open log", false);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendAutostartItem(m);
    AppendAdapterItems(m);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuItem(m, IDM_QUIT, L"Quit (Bluetooth back to Windows)", false);
    SetForegroundWindow(g_Wnd);
    cmd = PopupAt(m, X, Y, TPM_RIGHTALIGN | TPM_BOTTOMALIGN);
    PostMessageW(g_Wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd) {
        Command(cmd);
    }
}

static void
OnPrimary(void)
{
    switch (g_St.State) {
    case LinkOff:       EnginePost(CmdConnect, 0, NULL); break;
    case LinkWindows:   HideFlyout(); TakeAdapter(); break;
    case LinkError:     Relaunch(); break;
    case LinkStarting:
    case LinkStopping:
    case LinkSwitching: break;
    default:            EnginePost(CmdDisconnect, 0, NULL); break;
    }
}

static void
OnClick(int Hit)
{
    switch (Hit) {
    case HIT_PRIMARY: OnPrimary(); break;
    case HIT_LOG:     OpenLog(); break;
    case HIT_OUTPUT:
    case HIT_QUALITY:
    case HIT_CODEC:
    case HIT_HEADSET:
    case HIT_MORE:    MenuForRow(Hit); break;
    default: break;
    }
}

static int
HitAt(int X, int Y)
{
    POINT p = { X, Y };
    for (int i = 0; i < g_HitN; i++) {
        if (g_Hits[i].Enabled && PtInRect(&g_Hits[i].R, p)) {
            return g_Hits[i].Id;
        }
    }
    return HIT_NONE;
}

// The engine's status changed (posted by StatusNotify).
static void
OnStatus(void)
{
    LINK_STATE prev = g_PrevState;

    InterlockedExchange(&g_StatusPosted, 0);
    StatusGet(&g_St);

    // Graph history: one sample per report while streaming; a new session starts it afresh.
    if (g_St.State == LinkStreaming && g_St.StreamingSince != g_HistSince) {
        g_HistSince = g_St.StreamingSince;
        g_HistN = 0;
    }
    if (g_St.State == LinkStreaming && g_St.StatsSeq != g_HistSeq) {
        g_HistSeq = g_St.StatsSeq;
        if (g_HistN == HIST) {
            memmove(g_Hist, g_Hist + 1, sizeof(g_Hist[0]) * (HIST - 1));
            g_HistN--;
        }
        g_Hist[g_HistN++] = (float)g_St.AirKbps;
    }
    if (g_St.HeadsetName[0] && !_stricmp(g_St.HeadsetAddr, g_Ui.HeadsetAddr) &&
        (strcmp(g_St.HeadsetName, g_Ui.HeadsetName) || !FindKnown(g_Ui.HeadsetAddr) ||
         strcmp(FindKnown(g_Ui.HeadsetAddr)->Name, g_St.HeadsetName))) {
        snprintf(g_Ui.HeadsetName, sizeof(g_Ui.HeadsetName), "%s", g_St.HeadsetName);
        Remember(g_Ui.HeadsetAddr, g_St.HeadsetName);
        SaveIni();
    }
    // The headset menu is open and the search found a device or a name: reopen it.
    if (g_HsOpen && !g_HsReopen && HeadsetMenuSig() != g_HsSig) {
        g_HsReopen = true;
        EndMenu();
    }
    // A search from the headset menu finished: show what it found.
    if (g_WasScanning && !g_St.Scanning && g_ScanAsked) {
        g_ScanAsked = false;
        if (IsWindowVisible(g_Wnd)) {
            PostMessageW(g_Wnd, WM_APP_HEADSETS, 0, 0);
        } else {
            WCHAR t[96];
            swprintf(t, ARRAYSIZE(t), L"Found %d audio device%s. Pick one under Headset.", g_St.FoundN,
                     g_St.FoundN == 1 ? L"" : L"s");
            Balloon(L"Headset search done", t);
        }
    }
    g_WasScanning = g_St.Scanning;
    // Low battery: once at 20% or below, again after it has charged.
    if (g_St.Battery >= 0 && g_St.Battery <= 20 && !g_LowBatteryWarned) {
        WCHAR name[96], t[160];
        g_LowBatteryWarned = true;
        HeadsetLabel(name, ARRAYSIZE(name));
        swprintf(t, ARRAYSIZE(t), L"%s is at %d%%.", name, g_St.Battery);
        Balloon(L"Headset battery low", t);
    } else if (g_St.Battery > 30) {
        g_LowBatteryWarned = false;
    }


    // Notifications: a headset that stays gone, coming back after that, the engine stopping.
    if (g_St.State == LinkOff) {
        g_WasOff = g_Ui.HeadsetAddr[0] != 0;    // else just none chosen yet
    } else if (g_St.State == LinkConnecting || g_St.State == LinkConnected || g_St.State == LinkStreaming) {
        g_WasOff = false;
    }
    if (g_St.State != prev) {
        bool linked = Linked(), wasLinked = prev == LinkStreaming || prev == LinkConnected;
        if (linked) {
            KillTimer(g_Wnd, TIMER_LOST);
            if (g_LostNotified) {
                WCHAR name[96], t[160];
                HeadsetLabel(name, ARRAYSIZE(name));
                swprintf(t, ARRAYSIZE(t), L"%s is connected again.", name);
                Balloon(L"Headset connected", t);
            }
            g_LostNotified = false;
            g_WasConnected = true;
        } else if (wasLinked && g_St.State == LinkConnecting) {
            SetTimer(g_Wnd, TIMER_LOST, LOST_NOTIFY_MS, NULL);
        } else if (g_St.State == LinkError && (!g_LostCount || g_LostCount >= LOST_MAX)) {
            WCHAR msg[200];
            Wide(g_St.Message, msg, ARRAYSIZE(msg));
            Balloon(L"LdacSource stopped", msg);
        }
        g_PrevState = g_St.State;
    }
    UpdateTrayIcon(false);
    if (IsWindowVisible(g_Wnd)) {
        PlaceFlyout(false);
        InvalidateRect(g_Wnd, NULL, FALSE);
    }
}

static void
StatusNotify(void)
{
    if (InterlockedExchange(&g_StatusPosted, 1) == 0 && g_Wnd) {
        PostMessageW(g_Wnd, WM_APP_STATUS, 0, 0);
    }
}

static LRESULT CALLBACK
WndProc(HWND W, UINT Msg, WPARAM Wp, LPARAM Lp)
{
    switch (Msg) {
    case WM_APP_TRAY:
        switch (LOWORD(Lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
            if (IsWindowVisible(W)) {
                HideFlyout();
            } else if (GetTickCount() - g_HideTick > 300) {   // this click just closed it
                ShowFlyout();
            }
            break;
        case WM_CONTEXTMENU:
            HideFlyout();
            TrayMenu((short)LOWORD(Wp), (short)HIWORD(Wp));
            break;
        }
        return 0;

    case WM_APP_STATUS:
        OnStatus();
        return 0;

    case WM_APP_SHOW:
        ShowFlyout();
        return 0;

    case WM_APP_HEADSETS:
        // Not while a menu is open (its loop delivers this too): the headset
        // menu reopens itself with the news.
        if (IsWindowVisible(W) && !g_OpenMenu) {
            MenuForRow(HIT_HEADSET);
        }
        return 0;

    case WM_APP_QUIT:
        Quit(Wp != 0);
        return 0;

    case WM_APP_COMMAND:
        if (Wp == IDM_CONNECT_ONLY) {
            EnginePost(CmdConnect, 0, NULL);
        } else if (Wp == IDM_DISCONNECT_ONLY) {
            EnginePost(CmdDisconnect, 0, NULL);
        } else if (Wp == IDM_TOGGLE || Wp == IDM_USELDAC || Wp == IDM_RESTART) {
            Command((int)Wp);
        } else if (Wp == IDM_SCAN) {
            g_ScanAsked = true;
            EnginePost(CmdScan, SCAN_SECONDS, NULL);
        }
        return 0;

    case WM_COPYDATA: {
        // --headset <addr> from another copy.
        const COPYDATASTRUCT *cd = (const COPYDATASTRUCT *)Lp;
        char a[18];
        if (cd && cd->dwData == COPYDATA_HEADSET && cd->cbData >= 18 && cd->lpData) {
            snprintf(a, sizeof(a), "%.17s", (const char *)cd->lpData);
            LOG("tray: --headset %s", a);
            ChooseHeadset(a, "");
            return TRUE;
        }
        return FALSE;
    }

    case WM_APP_ENGINE_DONE:
        g_EngineAlive = false;
        KillTimer(W, TIMER_FORCE_QUIT);
        if (g_After == AFTER_QUIT) {
            DestroyWindow(W);
        } else if (g_After == AFTER_QUIT_REBIND) {
            g_QuitAfterSwitch = true;
            StartSwitch(false);
        } else if (g_After == AFTER_GIVEBACK) {
            g_After = AFTER_NONE;
            StartSwitch(false);
        } else if ((int)Wp == EXIT_ADAPTER_LOST || (Wp && g_LostCount)) {
            // Lost, or it didn't come up right after that.
            int n = GetTickCount64() - g_EngineSince > LOST_QUICK_MS && (int)Wp == EXIT_ADAPTER_LOST ? 1 :
                    g_LostCount + 1;
            if (n <= LOST_MAX) {
                Relaunch(n);
            } else {
                LOG("tray: the adapter keeps dropping out; not trying again");
                SetState(LinkError, "The Bluetooth adapter keeps dropping out (see the log). Restart tries again.");
            }
        }
        return 0;

    case WM_APP_SWITCH_DONE: {
        bool toLdac = Wp == JOB_TO_LDAC;
        const char *how = Lp == SWITCH_OK ? "done" : Lp == SWITCH_CANCELLED ? "cancelled" :
                          Lp == SWITCH_NOSCRIPT ? "script missing" : "failed";
        if (Wp == JOB_TASK_ON || Wp == JOB_TASK_OFF) {
            LOG("tray: logon task %s: %s", Wp == JOB_TASK_ON ? "registered" : "removed", how);
            g_TaskBusy = false;
            g_TaskOn = LogonTaskInstalled();
            RefreshOpenMenu();
            return 0;
        }
        g_Switching = false;
        RefreshOpenMenu();
        LOG("tray: switch to %s: %s", toLdac ? "LdacSource" : "Windows", how);
        if (g_QuitAfterSwitch && !toLdac && Lp != SWITCH_OK) {
            // Quit couldn't give the adapter back (Intel's driver gone from the
            // driver store, the prompt cancelled): exiting now would leave Windows
            // without Bluetooth and nothing on screen to say so. Stay, and say it.
            g_QuitAfterSwitch = false;
            SetState(LinkError, Lp == SWITCH_CANCELLED ?
                     "Not quit: the prompt was cancelled, so Windows still has no Bluetooth. Quit asks again; "
                     "Restart uses the adapter again." :
                     "Not quit: giving Bluetooth back to Windows failed (is the adapter's own driver installed?). "
                     "See out\\switch-bluetooth.log. Quit tries again; Restart uses the adapter again.");
            Balloon(L"Bluetooth is still with LdacSource", L"Giving it back to Windows failed, so LdacSource stays open.");
            ShowFlyout();
        } else if (g_QuitAfterSwitch) {
            DestroyWindow(W);            // Quit: done
        } else if (Lp == SWITCH_OK && toLdac) {
            Relaunch();
        } else if (Lp == SWITCH_OK) {
            SetState(LinkWindows, "Windows' own Bluetooth has the adapter again. Use LdacSource takes it back "
                                  "(administrator approval).");
            Balloon(L"Bluetooth is back with Windows", L"Connect the headset in Windows' Bluetooth settings.");
        } else if (toLdac) {
            SetState(LinkWindows, Lp == SWITCH_CANCELLED ? "Not switched: the prompt was cancelled." :
                                  "Switching failed. See out\\switch-bluetooth.log.");
        } else {
            SetState(LinkError, Lp == SWITCH_CANCELLED ?
                     "Not switched: the prompt was cancelled. LdacSource still has the adapter; Restart uses it again." :
                     "Giving Bluetooth back failed. See out\\switch-bluetooth.log; Restart uses it again.");
        }
        return 0;
    }

    case WM_TIMER:
        if (Wp == TIMER_LOST) {
            KillTimer(W, TIMER_LOST);
            if (g_St.State == LinkConnecting) {
                WCHAR name[96], t[200];
                HeadsetLabel(name, ARRAYSIZE(name));
                swprintf(t, ARRAYSIZE(t), L"%s is off or out of range. LdacSource keeps trying to reconnect.", name);
                Balloon(L"Headset disconnected", t);
                g_LostNotified = true;
            }
        } else if (Wp == TIMER_FORCE_QUIT) {
            LOG("tray: the engine didn't stop in time; exiting");
            ExitProcess(0);
        }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(Wp) == WA_INACTIVE) {
            HideFlyout();
        }
        return 0;

    case WM_KEYDOWN:
        if (Wp == VK_ESCAPE) {
            HideFlyout();
        }
        return 0;

    case WM_MOUSEMOVE: {
        int h = HitAt((short)LOWORD(Lp), (short)HIWORD(Lp));
        if (!g_Tracking) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, W, 0 };
            TrackMouseEvent(&tme);
            g_Tracking = true;
        }
        if (h != g_Hover) {
            g_Hover = h;
            InvalidateRect(W, NULL, FALSE);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        g_Tracking = false;
        g_Hover = g_Pressed = HIT_NONE;
        InvalidateRect(W, NULL, FALSE);
        return 0;

    case WM_LBUTTONDOWN:
        g_Pressed = HitAt((short)LOWORD(Lp), (short)HIWORD(Lp));
        InvalidateRect(W, NULL, FALSE);
        return 0;

    case WM_LBUTTONUP: {
        int h = HitAt((short)LOWORD(Lp), (short)HIWORD(Lp)), was = g_Pressed;
        g_Pressed = HIT_NONE;
        InvalidateRect(W, NULL, FALSE);
        if (h != HIT_NONE && h == was) {
            OnClick(h);
        }
        return 0;
    }

    case WM_PAINT:
        Paint(W);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SETTINGCHANGE:
        if (Lp && !wcscmp((const WCHAR *)Lp, L"ImmersiveColorSet")) {
            g_Dark = SystemDark();
            ApplyWindowTheme();
            UpdateTrayIcon(false);
            InvalidateRect(W, NULL, FALSE);
        }
        return 0;

    case WM_POWERBROADCAST:
        if (Wp == PBT_APMSUSPEND) {
            LOG("tray: the PC goes to sleep");
            EngineSleep(1500);          // Windows gives us 2 s
        } else if (Wp == PBT_APMRESUMEAUTOMATIC) {
            LOG("tray: the PC woke up");
            EnginePost(CmdWoke, 0, NULL);
        }
        return TRUE;

    case WM_ENDSESSION:
        if (Wp && g_EngineAlive) {
            // Logoff or shutdown: SUSPEND, disconnect, default output back.
            EnginePost(CmdQuit, 0, NULL);
            WaitForSingleObject(g_EngineDone, 4000);
        }
        return 0;

    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_Nid);
        PostQuitMessage(0);
        return 0;

    default:
        if (Msg == g_TaskbarCreated && g_TaskbarCreated) {
            UpdateTrayIcon(true);    // Explorer restarted
            return 0;
        }
        break;
    }
    return DefWindowProcW(W, Msg, Wp, Lp);
}

static DWORD WINAPI
UiThread(LPVOID Arg)
{
    WNDCLASSEXW wc = { sizeof(wc) };
    Gdiplus::GdiplusStartupInput gsi;
    MSG msg;
    UNREFERENCED_PARAMETER(Arg);

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartup(&g_GdipToken, &gsi, NULL);
    g_Dpi = GetDpiForSystem();
    g_Dark = SystemDark();
    MakeFonts();

    wc.lpfnWndProc = WndProc;
    wc.hInstance = g_Inst;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));   // IDC_ARROW
    wc.hIcon = LoadIconW(g_Inst, MAKEINTRESOURCEW(1));          // res\LdacSource.rc (Alt+Tab, message boxes)
    wc.hIconSm = (HICON)LoadImageW(g_Inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);

    wc.lpszClassName = APP_CLASS;
    RegisterClassExW(&wc);
    g_Wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, APP_CLASS, L"LdacSource", WS_POPUP, 0, 0, S(360),
                            S(300), NULL, NULL, g_Inst, NULL);
    g_TaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_Wnd, g_TaskbarCreated, MSGFLT_ALLOW, NULL);
    // Started elevated (logon task): let unelevated Explorer and --show/--quit through.
    {
        UINT msgs[] = { WM_APP_TRAY, WM_APP_SHOW, WM_APP_QUIT, WM_APP_COMMAND, WM_COPYDATA };
        for (UINT m : msgs) {
            ChangeWindowMessageFilterEx(g_Wnd, m, MSGFLT_ALLOW, NULL);
        }
    }
    g_TaskOn = LogonTaskInstalled();
    ApplyWindowTheme();

    g_Nid.cbSize = sizeof(g_Nid);
    g_Nid.hWnd = g_Wnd;
    g_Nid.uID = TRAY_ID;
    g_Nid.uCallbackMessage = WM_APP_TRAY;
    StatusGet(&g_St);
    UpdateTrayIcon(true);
    StatusSetNotify(StatusNotify);
    SetEvent(g_UiReady);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    StatusSetNotify(NULL);
    g_Wnd = NULL;
    if (g_Icon) {
        DestroyIcon(g_Icon);
    }
    Gdiplus::GdiplusShutdown(g_GdipToken);
    CoUninitialize();
    return 0;
}

// ---------------------------------------------------------------------------

int WINAPI
WinMain(HINSTANCE Inst, HINSTANCE Prev, LPSTR CmdLine, int Show)
{
    HANDLE mutex, ui;
    bool relaunch = false, show = false, quit = false, exitOnly = false, list;
    WPARAM remote = 0;      // --connect / --disconnect / --toggle / --search for the running copy
    const char *headset = NULL;     // --headset <addr>: the running copy switches to it
    bool shortcut = false;          // --shortcut: create the Start menu shortcut, exit
    char *args[64];
    int nargs = 0, i, owner;
    UNREFERENCED_PARAMETER(Prev);
    UNREFERENCED_PARAMETER(CmdLine);
    UNREFERENCED_PARAMETER(Show);

    g_Inst = Inst;
    FreeConsole();      // started from a console: its Ctrl+C / close must not reach us
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    args[nargs++] = __argv[0];
    for (i = 1; i < __argc && nargs < 63; i++) {
        if (!strcmp(__argv[i], "--relaunch")) {
            relaunch = true;
        } else if (!strcmp(__argv[i], "--lost") && i + 1 < __argc) {
            g_LostCount = atoi(__argv[++i]);
        } else if (!strcmp(__argv[i], "--show")) {
            show = true;
        } else if (!strcmp(__argv[i], "--quit")) {
            quit = true;                  // Bluetooth back to Windows, then exit
        } else if (!strcmp(__argv[i], "--exit")) {
            quit = exitOnly = true;       // exit, the adapter stays with LdacSource
        } else if (!strcmp(__argv[i], "--connect")) {
            remote = IDM_CONNECT_ONLY;
        } else if (!strcmp(__argv[i], "--disconnect")) {
            remote = IDM_DISCONNECT_ONLY;
        } else if (!strcmp(__argv[i], "--toggle")) {
            remote = IDM_TOGGLE;
        } else if (!strcmp(__argv[i], "--shortcut")) {
            shortcut = true;
        } else if (!strcmp(__argv[i], "--search")) {
            remote = IDM_SCAN;
        } else if (!strcmp(__argv[i], "--headset") && i + 1 < __argc && strlen(__argv[i + 1]) == 17) {
            headset = __argv[++i];
        } else {
            args[nargs++] = __argv[i];
        }
    }

    if (shortcut) {
        EngineOpenLog();
        CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        if (!StartMenuLinkExists()) {
            ToggleStartMenuLink();
        }
        CoUninitialize();
        LogClose();
        return StartMenuLinkExists() ? 0 : 1;
    }

    // One copy: a second start opens the first one's flyout.

    mutex = CreateMutexW(NULL, TRUE, APP_MUTEX);
    if (GetLastError() == ERROR_ALREADY_EXISTS || quit || remote || headset) {
        if (!relaunch) {
            // --quit: the running copy shuts down cleanly (scripts, before a switch).
            HWND h = FindWindowW(APP_CLASS, NULL);
            DWORD pid = 0;
            if (h && headset) {
                COPYDATASTRUCT cd = { COPYDATA_HEADSET, (DWORD)strlen(headset) + 1, (void *)headset };
                DWORD_PTR r;
                SendMessageTimeoutW(h, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &r);
            } else if (h) {
                GetWindowThreadProcessId(h, &pid);
                PostMessageW(h, quit ? WM_APP_QUIT : remote ? WM_APP_COMMAND : WM_APP_SHOW,
                             quit ? !exitOnly : remote, 0);
                if (quit && pid) {
                    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
                    if (p) {
                        WaitForSingleObject(p, exitOnly ? 10000 : 120000);
                        CloseHandle(p);
                    }
                }
            }
            return 0;
        }
        if (WaitForSingleObject(mutex, 20000) == WAIT_TIMEOUT) {
            return 1;
        }
    }

    EngineOpenLog();
    g_Elevated = IsElevated();
    LOG("LdacSourceTray starting%s", g_Elevated ? " (elevated)" : "");
    EngineSetDefaults();
    LoadIni();
    if (!EngineParseArgs(nargs, args, &list)) {
        LOG("tray: unknown command line options ignored");
        LoadIni();
    }
    snprintf(g_Ui.Device, sizeof(g_Ui.Device), "%s", g_Set.Device);
    g_Ui.Quality = g_Set.LdacQuality;
    g_Ui.Codec = g_Set.Codec;
    g_Ui.AacKbps = AacSnapKbps(g_Set.AacKbps);
    g_Ui.LdacRate = g_Set.LdacRate;
    g_Ui.LowLatency = g_Set.LowLatency;
    g_Ui.MuteSilences = g_Set.MuteSilences;
    g_Ui.Adaptive = g_Set.Adaptive;
    g_Ui.BufferMs = g_Set.LeadMs;
    g_WasOff = g_Set.StartOff;

    snprintf(g_Ui.HeadsetAddr, sizeof(g_Ui.HeadsetAddr), "%s", g_Set.RemoteAddr);
    Remember(g_Ui.HeadsetAddr, g_Ui.HeadsetName);



    SaveIni();

    g_UiReady = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_EngineDone = CreateEventW(NULL, TRUE, FALSE, NULL);
    ui = CreateThread(NULL, 0, UiThread, NULL, 0, NULL);
    WaitForSingleObject(g_UiReady, 10000);
    if (show) {
        PostMessageW(g_Wnd, WM_APP_SHOW, 0, 0);
    }

    // The adapter re-enumerates for a few seconds after a driver switch.
    // After it dropped off USB, let it settle first, longer each time.
    if (g_LostCount) {
        WaitForSingleObject(ui, 1000 * g_LostCount);
    }
    owner = AdapterOwner();
    for (i = 0; i < 16 && owner == ADAPTER_NONE && WaitForSingleObject(ui, 500) == WAIT_TIMEOUT; i++) {
        owner = AdapterOwner();
    }
    if (WaitForSingleObject(ui, 0) == WAIT_OBJECT_0) {
        // quit meanwhile
    } else if (owner == ADAPTER_WINUSB && ConsoleCopyRunning()) {
        LOG("tray: the console LdacSource.exe is running and has the adapter");
        SetState(LinkError, "The console LdacSource is running and has the adapter. Close it, then Restart.");
    } else if (owner == ADAPTER_WINUSB) {
        int rc;
        g_EngineAlive = true;
        g_EngineSince = GetTickCount64();
        rc = EngineMain();
        SetEvent(g_EngineDone);
        PostMessageW(g_Wnd, WM_APP_ENGINE_DONE, (WPARAM)rc, 0);
    } else if (owner == ADAPTER_WINDOWS && !AdapterSwitchable()) {
        ADAPTER a;
        char msg[200];
        AdapterFind(&a);
        LOG("tray: %s is on Windows' driver and not chosen yet", a.Name);
        snprintf(msg, sizeof(msg), "Windows has %s. It's untested with LdacSource; Use LdacSource tries it.", a.Name);
        SetState(LinkWindows, msg);
    } else if (owner == ADAPTER_WINDOWS) {
        LOG("tray: the adapter is on Windows' Bluetooth driver%s", g_Elevated ? ": taking it" : "");
        SetState(LinkWindows, NULL);
        if (g_Elevated) {
            // Started by the logon task (or Quit gave the adapter back last time):
            // take it, no prompt needed; this copy starts again once it's done.
            PostMessageW(g_Wnd, WM_APP_COMMAND, IDM_USELDAC, 0);
        }
    } else {
        LOG("tray: no USB Bluetooth adapter found");
        SetState(LinkError, "No USB Bluetooth adapter found. LdacSource starts again once there is one.");
        while (WaitForSingleObject(ui, 3000) == WAIT_TIMEOUT) {
            if (AdapterOwner() != ADAPTER_NONE) {
                LOG("tray: a Bluetooth adapter is there now");
                PostMessageW(g_Wnd, WM_APP_COMMAND, IDM_RESTART, 0);
                break;
            }
        }
    }

    WaitForSingleObject(ui, INFINITE);
    LOG("LdacSourceTray exiting");
    LogClose();
    ReleaseMutex(mutex);
    return 0;
}
