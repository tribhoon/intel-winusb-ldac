// LdacSource: abr.c against a simulated link, next to Sony's ABR.
//   cmd /c usermode\build.bat test [-v]
// Each scenario gives the link's capacity (kbps) and RSSI over time. The model
// sends whole packets, the way source.c does, and counts the time the headset's
// buffer (the lead-in) is empty.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ldacBT.h"
#include "ldacBT_abr.h"
#include "../abr.h"

#define STEP_MS 5
typedef struct { double T; int Kbps, Rssi; } PT;
typedef struct {
    const char *Name; PT P[12]; bool Ramp; int PeriodMs, StallMs; double End;
    int MaxDryMs, MaxDrops; double BackBy;      // what the new one must manage; BackBy: 990k again by then
} SC;

static const SC g_Sc[] = {
    { "close, clean",                    { {0,2000,0} }, 0, 0, 0, 60, 0, 0, 0 },
    { "close, 30 ms blip every 5 s",     { {0,2000,0} }, 0, 5000, 30, 60, 0, 0, 0 },
    { "close, 45 ms blip every 20 s",    { {0,2000,0} }, 0, 20000, 45, 60, 0, 3, 0 },
    { "one odd RSSI reading",            { {0,2000,0},{10,2000,-20},{10.2,2000,0} }, 0, 0, 0, 30, 0, 0, 0 },
    { "walk away in 6 s and back",       { {0,2000,0},{10,2000,0},{13,1100,-10},{16,420,-20},{26,420,-20},{29,1100,-10},{32,2000,0} },
                                         1, 0, 0, 50, 0, 6, 34 },
    { "sudden wall, then back",          { {0,2000,0},{10,360,-19},{20,2000,0} }, 0, 0, 0, 40, 0, 4, 23 },
    { "2.4 GHz Wi-Fi load 20 s",         { {0,2000,0},{10,720,0},{30,2000,0} }, 0, 0, 0, 90, 0, 12, 60 },
    { "controller reporting dBm (-45)",  { {0,2000,-45} }, 0, 0, 0, 30, 0, 0, 0 },
};

static double
At(const SC *S, double T, bool Rssi)
{
    int i;
    for (i = 0; i < 11 && S->P[i + 1].T > 0 && S->P[i + 1].T <= T; i++) { }
    double a = Rssi ? S->P[i].Rssi : S->P[i].Kbps;
    if (S->Ramp && i < 11 && S->P[i + 1].T > 0) {
        double b = Rssi ? S->P[i + 1].Rssi : S->P[i + 1].Kbps;
        a += (b - a) * (T - S->P[i].T) / (S->P[i + 1].T - S->P[i].T);
    }
    return a;
}

static int
Run(const SC *S, bool Sony, bool Verbose)
{
    static const int rank[] = { 0, 1, 4, 2, 3 };
    const uint32_t lead = 60;
    HANDLE_LDAC_BT enc = ldacBT_get_handle();
    HANDLE_LDAC_ABR sony = ldac_ABR_get_handle();
    ABR a;
    double lag = 0, played = 0, sentAudio = lead, credit = 0, below = 0, backAt = 0;
    uint32_t lagMax = 0, holdMin = 0;
    uint64_t ms, hold = 0;
    int level = 0, drops = 0, dry = 0;

    ldacBT_init_handle_encode(enc, 679, LDACBT_EQMID_HQ, LDACBT_CHANNEL_MODE_STEREO, LDACBT_SMPL_FMT_S16, 48000);
    ldac_ABR_Init(sony, 20);
    AbrInit(&a);
    for (ms = STEP_MS; ms < S->End * 1000; ms += STEP_MS) {
        double t = ms / 1000.0, pkt = 5.33 * 990 / AbrLdac.Kbps[level], cap = At(S, t, false);
        bool stall = S->PeriodMs && ms > 3000 && ms % S->PeriodMs < (uint64_t)S->StallMs;
        int old = level;
        if (ms % 10 == 0) lag += 10;                      // a capture period comes in
        credit = stall ? credit : credit + cap * STEP_MS;  // bits
        while (lag >= pkt && credit >= pkt * AbrLdac.Kbps[level]) {
            lag -= pkt; credit -= pkt * AbrLdac.Kbps[level]; sentAudio += pkt;
        }
        if (lag < pkt && credit > 4000) credit = 4000;
        if (lag > 300) { lag = lead; }
        played += STEP_MS;
        if (played > sentAudio) { dry += STEP_MS; played = sentAudio; }
        if (sentAudio - played > lead) { played = sentAudio - lead; }   // (headset keeps its delay)
        lagMax = lag > lagMax ? (uint32_t)lag : lagMax;
        if (ms % 200 == 0) AbrRssi(&a, ms, (int)At(S, t, true));
        if (ms % 20) continue;
        if (Sony) {
            uint32_t p = (uint32_t)pkt, depth = lagMax > 10 + p ? (lagMax - 10 - p) / p : 0;
            bool ask = true;
            if (hold) {
                holdMin = lagMax < holdMin ? lagMax : holdMin;
                if (ms >= hold || lagMax > holdMin + p) hold = 0; else ask = false;
            }
            if (ask) {
                level = rank[ldac_ABR_Proc(enc, sony, depth, 1)];
                if (level > old) { hold = ms + 600; holdMin = lagMax; }
            }
        } else {
            AbrUpdate(&a, ms, lagMax, 10 + (uint32_t)pkt, lead);
            level = a.Level;
        }
        lagMax = 0;
        if (level > old) { drops++; backAt = 0; }
        if (!level && old) backAt = t;
        if (level) below += 0.02;
        if (Verbose && level != old) {
            printf("      %6.2f s  %d -> %d  (lag %.0f ms, link %.0f kbps, RSSI %.0f)%s%s\n", t, AbrLdac.Kbps[old],
                   AbrLdac.Kbps[level], lag, cap, At(S, t, true), Sony ? "" : "  ", Sony ? "" : a.Why);
        }
    }
    printf("   %-5s dry %5d ms, %2d steps down, %5.1f s below 990k, ends at %d%s", Sony ? "Sony" : "new", dry, drops,
           below, AbrLdac.Kbps[level], "");
    if (backAt) printf(", back at 990k at %.1f s", backAt);
    if (!Sony) {
        bool ok = dry <= S->MaxDryMs && drops <= S->MaxDrops && !level && (!S->BackBy || backAt <= S->BackBy);
        printf("   %s\n", ok ? "PASS" : "FAIL");
        ldac_ABR_free_handle(sony); ldacBT_free_handle(enc);
        return !ok;
    }
    printf("\n");
    ldac_ABR_free_handle(sony); ldacBT_free_handle(enc);
    return 0;
}

int
main(int argc, char **argv)
{
    int i, bad = 0;
    for (i = 0; i < (int)(sizeof(g_Sc) / sizeof(g_Sc[0])); i++) {
        printf("%s\n", g_Sc[i].Name);
        Run(&g_Sc[i], true, argc > 1);
        bad += Run(&g_Sc[i], false, argc > 1);
    }
    printf(bad ? "%d scenario(s) failed\n" : "all passed\n", bad);
    return bad;
}
