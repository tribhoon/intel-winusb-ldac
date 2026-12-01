// LdacSource: the status snapshot the tray UI shows. The engine (BTstack
// thread, main thread at startup) edits it under a lock; the UI thread copies
// it out when told something changed.
#include <windows.h>
#include <string.h>
#include "ldacsrc.h"

static SRWLOCK g_Lock = SRWLOCK_INIT;
static STATUS  g_Status = { LinkStarting, "", "", "", "", false, "", false, 0, 0, 0, 0, 0, 0, 127, -1, 0, 0, 0 };
static void  (*volatile g_Notify)(void);

STATUS *
StatusLock(void)
{
    AcquireSRWLockExclusive(&g_Lock);
    return &g_Status;
}

void
StatusUnlock(bool Notify)
{
    void (*cb)(void) = g_Notify;
    ReleaseSRWLockExclusive(&g_Lock);
    if (Notify && cb) {
        cb();
    }
}

void
StatusGet(STATUS *Out)
{
    AcquireSRWLockShared(&g_Lock);
    *Out = g_Status;
    ReleaseSRWLockShared(&g_Lock);
}

void
StatusSetNotify(void (*Cb)(void))
{
    g_Notify = Cb;
}
