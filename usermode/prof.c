// LdacSource: in-process sampling profiler, only in a profiling build
// (build.bat prof). The tray runs elevated, so an outside profiler from a
// normal shell can't attach; this one runs inside the process.
//
// Every millisecond it suspends each of our other threads, and if the thread
// used CPU since the last look (its cycle count moved), it records the
// instruction pointer and, by unwinding, the innermost frame in our own exe
// (so time spent in ntdll/ucrt/WASAPI counts against the caller of ours).
// Every PROF_REPORT_S it writes out\profile.txt: CPU per thread, the
// hottest leaf functions, and the hottest functions of ours.
//
// Nothing is allocated, and no lock is taken, while a thread is suspended.
#ifdef LDAC_PROFILE
#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ldacsrc.h"

#define UNUSED(x) (void)(x)

#define PROF_PERIOD_MS  1
#define PROF_REPORT_S   60
#define PROF_THREADS    32
#define PROF_SLOTS      8192        // hash table of addresses (power of two)
#define PROF_TOP        30

typedef struct {
    DWORD64 Addr;
    uint32_t Hits;
} SLOT;

typedef struct {
    DWORD   Id;
    HANDLE  H;
    FILETIME LastUser, LastKernel;
    uint64_t User100ns, Kernel100ns;
    uint32_t Samples;
    DWORD64 Start;                  // thread start address
} THREAD;

static struct {
    HANDLE  Thread;
    DWORD   SelfId;
    char    Path[MAX_PATH + 32];
    DWORD64 ExeBase, ExeEnd;
    THREAD  T[PROF_THREADS];
    int     NT;
    SLOT    Leaf[PROF_SLOTS];
    SLOT    Own[PROF_SLOTS];
    uint32_t Total;                 // samples
    uint32_t Ticks;                 // sampler wakeups
    uint64_t Wall;                  // report start (NowTicks)
    FILETIME ProcUser, ProcKernel;
    bool    Sampling;               // this period: sampling (else thread times only, untouched)
    uint32_t Idle;                  // samples that landed in a wait (not counted)
    DWORD64 Waits[12];              // syscall stubs that mean "waiting"
    int     NWaits;
} P;

static bool
InWait(DWORD64 Rip)
{
    for (int i = 0; i < P.NWaits; i++) {
        if (Rip - P.Waits[i] < 0x20) {
            return true;
        }
    }
    return false;
}

static void
FindWaits(void)
{
    static const char *nt[] = { "NtWaitForSingleObject", "NtWaitForMultipleObjects", "NtRemoveIoCompletion",
                                "NtRemoveIoCompletionEx", "NtDelayExecution", "NtWaitForAlertByThreadId",
                                "NtWaitForWorkViaWorkerFactory" };
    static const char *wu[] = { "NtUserGetMessage", "NtUserMsgWaitForMultipleObjectsEx", "NtUserWaitMessage" };
    HMODULE n = GetModuleHandleW(L"ntdll.dll"), w = LoadLibraryW(L"win32u.dll");
    for (int i = 0; i < ARRAYSIZE(nt); i++) {
        FARPROC f = GetProcAddress(n, nt[i]);
        if (f) P.Waits[P.NWaits++] = (DWORD64)f;
    }
    for (int i = 0; w && i < ARRAYSIZE(wu); i++) {
        FARPROC f = GetProcAddress(w, wu[i]);
        if (f) P.Waits[P.NWaits++] = (DWORD64)f;
    }
}

static void
Count(SLOT *Table, DWORD64 Addr)
{
    uint32_t i = (uint32_t)((Addr >> 4) * 2654435761u) & (PROF_SLOTS - 1);
    for (uint32_t n = 0; n < PROF_SLOTS; n++, i = (i + 1) & (PROF_SLOTS - 1)) {
        if (Table[i].Addr == Addr) {
            Table[i].Hits++;
            return;
        }
        if (!Table[i].Addr) {
            Table[i].Addr = Addr;
            Table[i].Hits = 1;
            return;
        }
    }
}

static uint64_t
Ft(FILETIME F)
{
    return ((uint64_t)F.dwHighDateTime << 32) | F.dwLowDateTime;
}

static void
RefreshThreads(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te;
    DWORD pid = GetCurrentProcessId();

    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        int i;
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == P.SelfId) {
            continue;
        }
        for (i = 0; i < P.NT && P.T[i].Id != te.th32ThreadID; i++) {
        }
        if (i < P.NT || P.NT == PROF_THREADS) {
            continue;
        }
        P.T[i].Id = te.th32ThreadID;
        P.T[i].H = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                              te.th32ThreadID);
        if (!P.T[i].H) {
            continue;
        }
        {
            FILETIME c, e;
            GetThreadTimes(P.T[i].H, &c, &e, &P.T[i].LastKernel, &P.T[i].LastUser);
        }
        {
            typedef LONG (NTAPI *NTQIT)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static NTQIT q;
            if (!q) {
                q = (NTQIT)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
            }
            if (q) {
                q(P.T[i].H, 9 /* ThreadQuerySetWin32StartAddress */, &P.T[i].Start, sizeof(P.T[i].Start), NULL);
            }
        }
        P.NT++;
    }
    CloseHandle(snap);
}

static void
Sample(THREAD *T)
{
    CONTEXT ctx;
    DWORD64 own = 0;

    if (SuspendThread(T->H) == (DWORD)-1) {
        return;
    }
    ctx.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(T->H, &ctx)) {
        DWORD64 leaf = ctx.Rip;
        if (InWait(leaf)) {
            ResumeThread(T->H);
            P.Idle++;
            return;
        }
        // Walk up to the first frame in our exe.
        for (int depth = 0; depth < 24; depth++) {
            DWORD64 base = 0;
            PRUNTIME_FUNCTION fn;
            void *handlerData;
            DWORD64 establisher;
            if (ctx.Rip >= P.ExeBase && ctx.Rip < P.ExeEnd) {
                own = ctx.Rip;
                break;
            }
            fn = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
            if (!fn) {
                // leaf function without unwind data: return address on top of the stack
                if (!ctx.Rsp) break;
                ctx.Rip = *(DWORD64 *)ctx.Rsp;
                ctx.Rsp += 8;
            } else {
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &handlerData, &establisher, NULL);
            }
            if (!ctx.Rip) break;
        }
        ResumeThread(T->H);
        Count(P.Leaf, leaf);
        if (own) {
            Count(P.Own, own);
        }
        T->Samples++;
        P.Total++;
        return;
    }
    ResumeThread(T->H);
}

static int
CmpHits(const void *A, const void *B)
{
    return (int)((const SLOT *)B)->Hits - (int)((const SLOT *)A)->Hits;
}

static void
Name(DWORD64 Addr, char *Out, size_t Len)
{
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;
    IMAGEHLP_MODULE64 mod;

    memset(buf, 0, sizeof(buf));
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    mod.SizeOfStruct = sizeof(mod);
    if (!SymGetModuleInfo64(GetCurrentProcess(), Addr, &mod)) {
        strcpy(mod.ModuleName, "?");
    }
    if (SymFromAddr(GetCurrentProcess(), Addr, &disp, si)) {
        snprintf(Out, Len, "%s!%s", mod.ModuleName, si->Name);
    } else {
        snprintf(Out, Len, "%s!0x%llx", mod.ModuleName, (unsigned long long)Addr);
    }
}

// Merge a table by function (several addresses -> one symbol) and print it.
static void
PrintTop(FILE *F, const char *Title, SLOT *Table, uint32_t Total)
{
    static SLOT merged[PROF_SLOTS];
    static char names[PROF_SLOTS][96];
    int n = 0;

    for (int i = 0; i < PROF_SLOTS; i++) {
        char name[96];
        int j;
        if (!Table[i].Addr) continue;
        Name(Table[i].Addr, name, sizeof(name));
        for (j = 0; j < n && strcmp(names[j], name); j++) {
        }
        if (j == n) {
            if (n == PROF_SLOTS) continue;
            strcpy(names[n], name);
            merged[n].Addr = (DWORD64)j;
            merged[n].Hits = 0;
            n++;
        }
        merged[j].Hits += Table[i].Hits;
    }
    // sort indices by hits
    for (int i = 0; i < n; i++) merged[i].Addr = (DWORD64)i;
    qsort(merged, n, sizeof(SLOT), CmpHits);
    fprintf(F, "\n%s (%% of all CPU samples)\n", Title);
    for (int i = 0; i < n && i < PROF_TOP; i++) {
        fprintf(F, "  %5.1f%%  %6u  %s\n", Total ? 100.0 * merged[i].Hits / Total : 0.0, merged[i].Hits,
                names[merged[i].Addr]);
    }
}

static void
Report(void)
{
    FILE *f = fopen(P.Path, "w");
    double wallS = (double)(NowTicks() - P.Wall) / TICKS_PER_SEC;
    FILETIME c, e, k, u;
    double procMs;
    STATUS *st;
    const char *state;

    if (!f) return;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    procMs = ((Ft(k) - Ft(P.ProcKernel)) + (Ft(u) - Ft(P.ProcUser))) / 10000.0;
    P.ProcKernel = k;
    P.ProcUser = u;
    st = StatusLock();
    state = st->State == LinkStreaming ? "streaming" : (st->State == LinkConnected ? "connected, not streaming" : "not connected");
    fprintf(f, "LdacSource profile: %.0f s, %s, codec %s; %s\n", wallS, state, st->Codec,
            P.Sampling ? "SAMPLING period (the CPU figures include the profiler's own cost)"
                       : "clean period (thread times only, nothing suspended)");
    StatusUnlock(false);
    fprintf(f, "process CPU %.2f%% of one core (%.0f ms); %u busy samples, %u in waits, at %u ms\n",
            100.0 * procMs / (wallS * 1000.0), procMs, P.Total, P.Idle, PROF_PERIOD_MS);
    fprintf(f, "\nthreads (CPU %% of one core: user + kernel; samples)\n");
    for (int i = 0; i < P.NT; i++) {
        THREAD *t = &P.T[i];
        FILETIME tc, te2, tk, tu;
        char name[96];
        uint64_t du = 0, dk = 0;
        if (GetThreadTimes(t->H, &tc, &te2, &tk, &tu)) {
            du = Ft(tu) - Ft(t->LastUser);
            dk = Ft(tk) - Ft(t->LastKernel);
            t->LastUser = tu;
            t->LastKernel = tk;
        }
        if (!du && !dk && !t->Samples) continue;
        Name(t->Start, name, sizeof(name));
        fprintf(f, "  %6lu  %5.2f%% (%5.2f + %5.2f)  %6u  %s\n", t->Id, 100.0 * (du + dk) / 1e4 / (wallS * 1000.0),
                100.0 * du / 1e4 / (wallS * 1000.0), 100.0 * dk / 1e4 / (wallS * 1000.0), t->Samples, name);
        t->Samples = 0;
    }
    if (P.Sampling) {
        PrintTop(f, "hottest functions of ours (inclusive: what they call counts too)", P.Own, P.Total);
        PrintTop(f, "hottest leaf functions (where the instruction pointer was)", P.Leaf, P.Total);
    }
    fclose(f);
    {
        // keep the last report of each kind
        char other[MAX_PATH + 40];
        snprintf(other, sizeof(other), "%.*s-%s.txt", (int)(strlen(P.Path) - 4), P.Path,
                 P.Sampling ? "sampled" : "clean");
        CopyFileA(P.Path, other, FALSE);
    }
    P.Sampling = !P.Sampling;
    P.Idle = 0;
    memset(P.Leaf, 0, sizeof(P.Leaf));
    memset(P.Own, 0, sizeof(P.Own));
    P.Total = 0;
    P.Ticks = 0;
    P.Wall = NowTicks();
}

static DWORD WINAPI
ProfThread(LPVOID Arg)
{
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    uint64_t next;
    UNUSED(Arg);

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    due.QuadPart = -10000LL * PROF_PERIOD_MS;
    SetWaitableTimer(timer, &due, PROF_PERIOD_MS, NULL, NULL, FALSE);
    P.Wall = NowTicks();
    {
        FILETIME c, e;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &P.ProcKernel, &P.ProcUser);
    }
    next = NowTicks() + TICKS_PER_SEC;
    for (;;) {
        uint64_t now;
        if (P.Sampling) {
            WaitForSingleObject(timer, 100);
        } else {
            Sleep(250);                     // clean period: barely here
        }
        P.Ticks++;
        now = NowTicks();
        if (now >= next) {
            RefreshThreads();
            next = now + TICKS_PER_SEC;
        }
        for (int i = 0; P.Sampling && i < P.NT; i++) {
            if (P.T[i].H) {
                Sample(&P.T[i]);
            }
        }
        if (now - P.Wall >= PROF_REPORT_S * TICKS_PER_SEC) {
            Report();
        }
    }
}

void
ProfStart(const char *Dir)
{
    HMODULE exe = GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((BYTE *)exe + ((IMAGE_DOS_HEADER *)exe)->e_lfanew);

    snprintf(P.Path, sizeof(P.Path), "%s\\profile.txt", Dir);
    P.ExeBase = (DWORD64)exe;
    P.ExeEnd = P.ExeBase + nt->OptionalHeader.SizeOfImage;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), Dir, TRUE);
    FindWaits();
    P.Thread = CreateThread(NULL, 0, ProfThread, NULL, 0, &P.SelfId);
    LOG("profiling: writing %s every %u s", P.Path, PROF_REPORT_S);
}
#endif
