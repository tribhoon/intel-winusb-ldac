// LdacSource: Adaptive LDAC bitrate (abr.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ABR_LEVELS 5                    // 990, 660, 492, 396, 330 kbps
extern const int AbrKbps[ABR_LEVELS];

typedef struct {
    int         Level;                  // index into AbrKbps
    const char *Why;                    // the last change's reason, for the log
    // Signal.
    int         RssiHist[3], RssiNext, RssiCount;
    int         Rssi;                   // their median
    uint64_t    RssiAt;                 // ms: the last reading
    bool        RssiRelative;           // it means "dB off the golden range" (see AbrRssi)
    int         Ceiling;                // the highest level worth trying at this signal
    bool        VeryWeak;               // the edge of range (AbrVeryWeak)
    bool        RangeBack;              // the ceiling lifted since the last step down
    // Backlog.
    uint64_t    LastAt, TroubleAt, CleanAt;
    uint32_t    TroubleLag, Score;
    // After a step down.
    bool        Holding;
    uint32_t    HoldLow;
    uint64_t    DownAt;
    // After a step up.
    uint64_t    UpAt;
    int         FailLevel;              // the level that failed when tried, -1 none
    uint32_t    ProbeMs;                // wait before trying it again
} ABR;

void AbrInit(ABR *A);
void AbrReset(ABR *A, int Level);       // a new stream: keeps the signal's history
void AbrLinkLost(ABR *A);
void AbrRssi(ABR *A, uint64_t NowMs, int Rssi);
bool AbrVeryWeak(const ABR *A);         // time for a bigger buffer, whatever the codec
int  AbrCeiling(const ABR *A, uint64_t NowMs);
bool AbrUpdate(ABR *A, uint64_t NowMs, uint32_t LagMs, uint32_t NormalMs, uint32_t LeadMs);

#ifdef __cplusplus
}
#endif
