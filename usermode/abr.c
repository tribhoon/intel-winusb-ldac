// LdacSource: which LDAC bitrate the link can carry right now (Adaptive).
//
// Replaces Sony's ldac_ABR_Proc. That one knows only the send queue's length:
// walking away it went down one step at a time and reached 330k after the
// headset had run dry (4.2 s, 2026-12-19), it took any 30 ms blip next to the
// PC for trouble (some 350 times in three weeks, 6 s at 660k each), and climbing
// back from 330k took 15 to 60 s. This one:
//
// - lowers the ceiling as the signal fades (RSSI), before packets get stuck;
// - lets a blip the headset's buffer covers pass, and goes straight to what the
//   link carries when the backlog keeps growing;
// - comes back within a second or two, and waits longer only for a bitrate that
//   has just failed.
//
// No BTstack, no Windows: tests\abr_sim.c runs it against a simulated link.
#include <string.h>
#include "abr.h"

#define RSSI_STALE_MS       1500
#define RSSI_GOLDEN_SEEN    (-5)    // see AbrRssi
#define RSSI_WEAK           (-8)    // from here on a backlog is range, not a blip
#define RSSI_HYSTERESIS     4       // a ceiling lifts this many dB above where it came down

#define RSSI_VERY_WEAK      (-18)   // even 330k gets stuck now and then from here on ...
#define RSSI_NOT_VERY_WEAK  (-12)   // ... and this is clear of it

#define TROUBLE_MS          10      // backlog beyond the normal: something's stuck
#define CLEAR_MS            8       // ... and below this it's fine again
#define BLIP_MIN_MS         24      // backlog a strong link may reach without a step down:
#define BLIP_MAX_MS         45      // half the lead-in, within these
#define SUSTAINED_MS        200     // ... but not for this long
#define GROWING_MS          15      // after a step down: growing this much means it wasn't enough
#define HOLD_MS             600     // the old bitrate's backlog drains this long at most
#define UP_RANGE_MS         800     // the signal is back and the link clean this long: up
#define UP_PROBE_MS         1500    // no sign why it was bad: try the next step after this
#define UP_PROBE_MAX_MS     30000   // doubled each time that step fails
#define UP_FAILED_MS        5000    // a step down this soon after one up: that bitrate failed
#define UP_PROVEN_MS        10000   // held this long: it works

const int AbrKbps[ABR_LEVELS] = { 990, 660, 492, 396, 330 };

// The highest bitrate worth trying at a signal level. The controller's RSSI is
// relative to its golden receive range: 0 inside it, negative below. Measured
// (AX201, realme H1): 990k is clean down to about -10, the backlog reaches 50 ms
// at 492k from -15 on, and at -18 330k is all that gets through.
static const struct { int Rssi, Level; } g_Ceiling[] = {
    { -10, 1 }, { -14, 2 }, { -17, 4 },
};

void
AbrReset(ABR *A, int Level)
{
    // The signal's history stays: it's the link's, not the stream's.
    A->Level = Level;
    A->TroubleAt = A->CleanAt = A->DownAt = A->UpAt = 0;
    A->Score = 0;
    A->HoldLow = 0;
    A->Holding = false;
    A->FailLevel = -1;
    A->ProbeMs = UP_PROBE_MS;
    A->LastAt = 0;
}

void
AbrInit(ABR *A)
{
    memset(A, 0, sizeof(*A));
    AbrReset(A, 0);
}

static int
Median3(int a, int b, int c)
{
    return a > b ? (b > c ? b : a > c ? c : a) : (a > c ? a : b > c ? c : b);
}

// A new connection: the last one's signal says nothing about it.
void
AbrLinkLost(ABR *A)
{
    A->RssiCount = 0;
    A->Ceiling = 0;
    A->VeryWeak = false;
}

void
AbrRssi(ABR *A, uint64_t NowMs, int Rssi)
{
    int i, want = 0;

    if (Rssi < -100 || Rssi > 40) {
        return;             // no reading (the AX201 sometimes answers -128)
    }
    // Some controllers report plain dBm instead (-40 next to the PC). A reading
    // around 0 shows this one means the golden range; until then, don't use it.
    if (Rssi >= RSSI_GOLDEN_SEEN) {
        A->RssiRelative = true;
    }
    if (A->RssiCount && NowMs - A->RssiAt > RSSI_STALE_MS) {
        A->RssiCount = 0;
    }
    A->RssiAt = NowMs;
    A->RssiHist[A->RssiNext] = Rssi;
    A->RssiNext = (A->RssiNext + 1) % 3;
    if (A->RssiCount < 3) {
        A->RssiCount++;
    }
    if (A->RssiCount < 3 || !A->RssiRelative) {
        return;
    }
    // The median: one odd reading doesn't move the bitrate.
    A->Rssi = Median3(A->RssiHist[0], A->RssiHist[1], A->RssiHist[2]);
    A->VeryWeak = A->Rssi <= RSSI_VERY_WEAK || (A->VeryWeak && A->Rssi < RSSI_NOT_VERY_WEAK);
    for (i = 0; i < (int)(sizeof(g_Ceiling) / sizeof(g_Ceiling[0])); i++) {
        int lift = g_Ceiling[i].Level <= A->Ceiling ? RSSI_HYSTERESIS : 0;
        if (A->Rssi <= g_Ceiling[i].Rssi + lift - (lift ? 1 : 0)) {
            want = g_Ceiling[i].Level;
        }
    }
    if (want < A->Ceiling) {
        A->FailLevel = -1;  // closer again: what failed out there may work here
        A->ProbeMs = UP_PROBE_MS;
        A->RangeBack = true;
    }
    A->Ceiling = want;
}

static bool
RssiKnown(const ABR *A, uint64_t NowMs)
{
    return A->RssiRelative && A->RssiCount == 3 && NowMs - A->RssiAt <= RSSI_STALE_MS;
}

bool
AbrVeryWeak(const ABR *A)
{
    return A->VeryWeak;
}

int
AbrCeiling(const ABR *A, uint64_t NowMs)
{
    return RssiKnown(A, NowMs) ? A->Ceiling : 0;
}

static void
Down(ABR *A, uint64_t Now, int Level, uint32_t LagMs, const char *Why)
{
    if (A->UpAt && Now - A->UpAt < UP_FAILED_MS) {
        A->ProbeMs = A->FailLevel >= 0 && A->ProbeMs < UP_PROBE_MAX_MS / 2 ? A->ProbeMs * 2 :
                     A->FailLevel >= 0 ? UP_PROBE_MAX_MS : 2 * UP_PROBE_MS;
        A->FailLevel = A->Level;
    }
    A->Level = Level;
    A->Why = Why;
    A->DownAt = Now;
    A->UpAt = 0;
    A->Holding = true;
    A->HoldLow = LagMs;
    A->Score = 0;
    A->TroubleAt = 0;
    A->RangeBack = false;
}

// LagMs: the most audio waiting to be sent since the last call, NormalMs: what
// waits there on a perfect link (a capture period and the packet being filled).
// Returns true if A->Level changed.
bool
AbrUpdate(ABR *A, uint64_t Now, uint32_t LagMs, uint32_t NormalMs, uint32_t LeadMs)
{
    uint32_t over = LagMs > NormalMs ? LagMs - NormalMs : 0;
    uint32_t dt = A->LastAt ? (uint32_t)(Now - A->LastAt) : 0;
    uint32_t blip = LeadMs / 2 < BLIP_MIN_MS ? BLIP_MIN_MS : LeadMs / 2 > BLIP_MAX_MS ? BLIP_MAX_MS : LeadMs / 2;
    uint32_t sustained = SUSTAINED_MS, wait;
    bool weak = RssiKnown(A, Now) && A->Rssi <= RSSI_WEAK;
    int ceiling = AbrCeiling(A, Now), old = A->Level, next;

    A->LastAt = Now;
    dt = dt > 100 ? 100 : dt;

    if (over >= CLEAR_MS) {
        A->CleanAt = 0;
    } else if (!A->CleanAt) {
        A->CleanAt = Now;
    }

    // Fading: down before anything gets stuck.
    if (A->Level < ceiling) {
        Down(A, Now, ceiling, LagMs, "weak signal");
        return true;
    }

    // Just stepped down: the backlog is the old bitrate's. Shrinking or level is
    // fine; only one that grows says this bitrate is too much as well.
    if (A->Holding) {
        A->HoldLow = LagMs < A->HoldLow ? LagMs : A->HoldLow;
        if (over < CLEAR_MS || Now - A->DownAt >= HOLD_MS) {
            A->Holding = false;
        } else if (LagMs >= A->HoldLow + GROWING_MS && A->Level < ABR_LEVELS - 1) {
            Down(A, Now, weak || A->Level >= 2 ? ABR_LEVELS - 1 : 2, LagMs, weak ? "weak signal, backlog" : "backlog");
            return true;
        } else {
            return false;
        }
    }

    // A backlog and a low reading agree: no need to wait for the median.
    if (over >= TROUBLE_MS && RssiKnown(A, Now) && A->RssiHist[(A->RssiNext + 2) % 3] <= RSSI_WEAK) {
        weak = true;
    }
    if (weak) {             // no benefit of the doubt out there
        blip = BLIP_MIN_MS * 2 / 3;
        sustained /= 2;
    }
    if (over >= TROUBLE_MS) {
        if (!A->TroubleAt) {
            A->TroubleAt = Now - dt;
            A->TroubleLag = NormalMs;
        }
        A->Score += dt;
    } else {
        A->TroubleAt = 0;
        A->Score = A->Score > dt / 2 ? A->Score - dt / 2 : 0;
    }
    if (A->Level < ABR_LEVELS - 1 && (over >= blip || A->Score >= sustained)) {
        // How much of the bitrate got through while the backlog built up.
        uint32_t t = A->TroubleAt ? (uint32_t)(Now - A->TroubleAt) : 0;
        uint32_t grown = LagMs > A->TroubleLag ? LagMs - A->TroubleLag : 0;
        int carried = t > grown ? (int)((uint64_t)AbrKbps[A->Level] * (t - grown) / t) : 0;
        int limit = weak ? ABR_LEVELS - 1 : A->Level + 2;
        next = A->Level + 1;
        while (over >= blip && next < limit && next < ABR_LEVELS - 1 && AbrKbps[next] > carried) {
            next++;
        }
        Down(A, Now, next, LagMs, weak ? "weak signal, backlog" : "backlog");
        return true;
    }

    // Up again.
    if (A->UpAt && Now - A->UpAt >= UP_PROVEN_MS) {
        if (A->FailLevel >= A->Level) {
            A->FailLevel = -1;
            A->ProbeMs = UP_PROBE_MS;
        }
        A->UpAt = 0;
    }
    if (A->Level > ceiling && A->CleanAt) {
        next = A->Level - 1;
        wait = A->FailLevel >= next ? A->ProbeMs : UP_PROBE_MS;
        if (A->RangeBack) {
            // It was the distance, and that's over: straight back.
            next = ceiling;
            wait = UP_RANGE_MS;
        }
        if (Now - A->CleanAt >= wait && Now - A->DownAt >= wait && (!A->UpAt || Now - A->UpAt >= wait)) {
            A->Why = A->RangeBack ? "signal is back" : "link is clean";
            A->RangeBack = false;
            A->Level = next;
            A->UpAt = Now;
            A->Score = 0;
            A->TroubleAt = 0;
        }
    }
    return A->Level != old;
}
