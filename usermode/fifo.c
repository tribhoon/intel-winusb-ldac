// LdacSource: the PCM FIFO between the capture thread and the BTstack thread
// (the driver's reader -> sender FIFO, with an SRW lock instead of a spin lock).
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "ldacsrc.h"

#define LOCK(F)   AcquireSRWLockExclusive((PSRWLOCK)(F)->Lock)
#define UNLOCK(F) ReleaseSRWLockExclusive((PSRWLOCK)(F)->Lock)

bool
FifoInit(PCM_FIFO *F, uint32_t CapFrames)
{
    memset(F, 0, sizeof(*F));
    F->Lock = calloc(1, sizeof(SRWLOCK));
    F->Buf = (int16_t *)calloc(CapFrames, 4);
    if (!F->Lock || !F->Buf) {
        FifoFree(F);
        return false;
    }
    InitializeSRWLock((PSRWLOCK)F->Lock);
    F->Cap = CapFrames;
    return true;
}

void
FifoFree(PCM_FIFO *F)
{
    free(F->Buf);
    free(F->Lock);
    F->Buf = NULL;
    F->Lock = NULL;
}

uint32_t
FifoLevel(PCM_FIFO *F)
{
    uint32_t n;
    LOCK(F);
    n = (uint32_t)(F->Tail - F->Head);
    UNLOCK(F);
    return n;
}

void
FifoPush(PCM_FIFO *F, const int16_t *Pcm, uint32_t Frames)
{
    uint32_t i;

    LOCK(F);
    if (F->Tail - F->Head + Frames > F->Cap) {
        uint32_t drop = (uint32_t)(F->Tail - F->Head + Frames - F->Cap);
        F->Head += drop;
        F->Overflows += drop;
    }
    for (i = 0; i < Frames; ) {
        uint32_t pos = (uint32_t)(F->Tail % F->Cap);
        uint32_t n = min(Frames - i, F->Cap - pos);
        memcpy(F->Buf + 2 * (size_t)pos, Pcm + 2 * (size_t)i, (size_t)n * 4);
        F->Tail += n;
        i += n;
    }
    UNLOCK(F);
}

// Pops exactly Frames frames if that many are queued.
bool
FifoPop(PCM_FIFO *F, int16_t *Pcm, uint32_t Frames)
{
    uint32_t i;

    LOCK(F);
    if (F->Tail - F->Head < Frames) {
        UNLOCK(F);
        return false;
    }
    for (i = 0; i < Frames; ) {
        uint32_t pos = (uint32_t)(F->Head % F->Cap);
        uint32_t n = min(Frames - i, F->Cap - pos);
        memcpy(Pcm + 2 * (size_t)i, F->Buf + 2 * (size_t)pos, (size_t)n * 4);
        F->Head += n;
        i += n;
    }
    UNLOCK(F);
    return true;
}

// Drops all but the newest Keep frames.
void
FifoTrim(PCM_FIFO *F, uint32_t Keep)
{
    LOCK(F);
    if (F->Tail - F->Head > Keep) {
        F->Head = F->Tail - Keep;
    }
    UNLOCK(F);
}

void
FifoState(PCM_FIFO *F, bool *Active, uint32_t *Generation, uint32_t *Rate)
{
    LOCK(F);
    *Active = F->Active;
    *Generation = F->Generation;
    *Rate = F->Rate;
    UNLOCK(F);
}

void
FifoBegin(PCM_FIFO *F, uint32_t Rate)
{
    LOCK(F);
    F->Head = F->Tail = 0;
    F->Overflows = 0;
    F->Rate = Rate;
    F->Generation++;
    F->Active = true;
    UNLOCK(F);
}

void
FifoEnd(PCM_FIFO *F)
{
    LOCK(F);
    F->Active = false;
    UNLOCK(F);
}

uint32_t
FifoOverflows(PCM_FIFO *F)
{
    uint32_t n;
    LOCK(F);
    n = F->Overflows;
    UNLOCK(F);
    return n;
}
