// LdacSource: makes playing audio a little longer or shorter without a gap, to
// grow and shrink the headset's buffer while it plays.
//
// Each splice repeats or skips a few milliseconds, picked so that the waveform
// after the jump matches the one before it, and crossfades over one block. The
// pitch doesn't change (what speech codecs do to hide network jitter).
#include <math.h>
#include <string.h>
#include "stretch.h"

#define GOOD_MATCH 0.80             // correlation (1 = identical) a splice should have

void
StretchReset(STRETCH *S, uint32_t Rate)
{
    S->Rate = Rate;
    S->Rd = S->Wr = 0;
}

uint32_t
StretchPending(const STRETCH *S)
{
    return S->Wr - S->Rd;
}

void
StretchPut(STRETCH *S, const int16_t *Pcm, uint32_t Frames)
{
    if (S->Wr + Frames > STRETCH_CAP) {
        // Keep 40 ms of history: a splice looks back 20 + 8 ms.
        uint32_t keep = S->Rate / 25, from = S->Rd > keep ? S->Rd - keep : 0;
        memmove(S->Buf, S->Buf + 2 * (size_t)from, (size_t)(S->Wr - from) * 4);
        S->Rd -= from;
        S->Wr -= from;
    }
    memcpy(S->Buf + 2 * (size_t)S->Wr, Pcm, (size_t)Frames * 4);
    S->Wr += Frames;
}

bool
StretchTake(STRETCH *S, int16_t *Pcm)
{
    if (S->Wr - S->Rd < STRETCH_BLOCK) {
        return false;
    }
    memcpy(Pcm, S->Buf + 2 * (size_t)S->Rd, STRETCH_BLOCK * 4);
    S->Rd += STRETCH_BLOCK;
    return true;
}

// How alike the audio around A and around B is: 8 ms before each to the end of
// the block after it.
static double
Match(const STRETCH *S, uint32_t A, uint32_t B, uint32_t Before)
{
    double ab = 0, aa = 1, bb = 1;
    uint32_t i;
    for (i = 0; i < Before + STRETCH_BLOCK; i += 2) {
        const int16_t *a = S->Buf + 2 * (size_t)(A - Before + i), *b = S->Buf + 2 * (size_t)(B - Before + i);
        ab += (double)a[0] * b[0] + (double)a[1] * b[1];
        aa += (double)a[0] * a[0] + (double)a[1] * a[1];
        bb += (double)b[0] * b[0] + (double)b[1] * b[1];
    }
    if (aa < 100.0 * Before && bb < 100.0 * Before) {
        return 1;                   // silence, near enough: any place will do
    }
    return ab / sqrt(aa * bb);
}

// Go on from To instead of Rd, crossfading over the next block.
static void
Jump(STRETCH *S, uint32_t To)
{
    int16_t mix[STRETCH_BLOCK * 2];
    int i, c;
    for (i = 0; i < STRETCH_BLOCK; i++) {
        double w = (i + 0.5) / STRETCH_BLOCK;
        for (c = 0; c < 2; c++) {
            mix[2 * i + c] = (int16_t)lrint(S->Buf[2 * (S->Rd + i) + c] * (1 - w) + S->Buf[2 * (To + i) + c] * w);
        }
    }
    memcpy(S->Buf + 2 * (size_t)To, mix, sizeof(mix));
    S->Rd = To;
}

static uint32_t
Splice(STRETCH *S, int Sign, uint32_t Min, uint32_t Max, bool Force)
{
    uint32_t before = S->Rate / 125, l, best = 0;
    double top = -2;
    for (l = Min; l <= Max; l += 2) {
        double m = Match(S, S->Rd, Sign < 0 ? S->Rd - l : S->Rd + l, before);
        if (m > top) {
            top = m;
            best = l;
        }
    }
    if (!best || (top < GOOD_MATCH && !Force)) {
        return 0;
    }
    Jump(S, Sign < 0 ? S->Rd - best : S->Rd + best);
    return best;
}

uint32_t
StretchGrow(STRETCH *S, bool Force)
{
    uint32_t before = S->Rate / 125, max = S->Rate / 50;
    if (StretchPending(S) < STRETCH_BLOCK || S->Rd < before + max) {
        return 0;
    }
    return Splice(S, -1, S->Rate / 200, max, Force);        // 5 to 20 ms
}

uint32_t
StretchShrink(STRETCH *S, bool Force)
{
    uint32_t before = S->Rate / 125, min = S->Rate / 400, max = S->Rate / 100, have = StretchPending(S);
    if (S->Rd < before || have < STRETCH_BLOCK + min) {
        return 0;
    }
    max = max < have - STRETCH_BLOCK ? max : have - STRETCH_BLOCK;
    return Splice(S, 1, min, max, Force);                   // 2.5 to 10 ms
}
