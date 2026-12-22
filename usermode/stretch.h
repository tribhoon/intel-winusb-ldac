// LdacSource: makes playing audio a little longer or shorter (stretch.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define STRETCH_CAP   16384         // frames
#define STRETCH_BLOCK 128           // frames per StretchTake (LDACBT_ENC_LSU)

typedef struct {
    uint32_t Rate;
    uint32_t Rd, Wr;                // unread: Buf[Rd..Wr); what's before Rd is kept to match against
    int16_t  Buf[STRETCH_CAP * 2];
} STRETCH;

void     StretchReset(STRETCH *S, uint32_t Rate);
uint32_t StretchPending(const STRETCH *S);
void     StretchPut(STRETCH *S, const int16_t *Pcm, uint32_t Frames);
bool     StretchTake(STRETCH *S, int16_t *Pcm);         // one block, false if there isn't one
// One splice where it fits, right at the next block. They return the frames
// added or removed, 0 if nothing matched well enough (Force: take the best).
uint32_t StretchGrow(STRETCH *S, bool Force);
uint32_t StretchShrink(STRETCH *S, bool Force);
