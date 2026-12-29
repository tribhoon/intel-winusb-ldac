// LdacSource: the A2DP source on BTstack. Ported from this project's earlier
// kernel-mode driver ("the driver" below): stream control, encode + send, ABR,
// auto lead, keep-warm, resume after reconnect, codec discovery, logging.
//
// Everything here runs on the BTstack thread. The capture thread fills the
// PCM FIFO and signals WakeEvent; a run-loop data source on that event calls
// SenderPass(), the counterpart of one pass of the driver's sender thread.
//
// Endpoints: we register LDAC (vendor 0x012D, codec 0xAA), AAC and SBC source
// endpoints. Once BTstack has read all of the headset's capabilities we pick
// the preferred codec it can do at the capture rate (LDAC, then AAC, then
// SBC; see CODEC_PREF_*); BTstack's own pick (SBC) stays otherwise. Media
// packet: RTP header (12) | media payload header (1: frame count) | LDAC or
// SBC frames; for AAC, RTP header | LATM AudioMuxElement (no payload header),
// split over several packets if a frame doesn't fit. Sent from
// CAN_SEND_MEDIA_PACKET_NOW.
//
// The driver's sends were synchronous; here a packet goes out per can-send-now
// event (controller ACL buffers free). Either way, PCM the radio can't take yet
// waits in the FIFO, so the FIFO level is the send backlog that ABR and the
// auto lead are fed, as in the driver.
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>
#include "btstack.h"
#include "classic/btstack_sbc.h"
#include "classic/btstack_sbc_bluedroid.h"
#include "ldacBT.h"
#include "abr.h"
#include "stretch.h"
#include "ldacsrc.h"

#define A2DP_CODEC_SBC     0x00
#define A2DP_CODEC_AAC     0x02
#define A2DP_CODEC_VENDOR  0xFF     // LDAC

#define VENDOR_SONY        0x0000012D
#define CODEC_LDAC         0x00AA
#define VENDOR_APT         0x0000004F
#define CODEC_APTX         0x0001
#define VENDOR_QUALCOMM    0x000000D7
#define CODEC_APTX_HD      0x0024
#define CODEC_APTX_ADAPT   0x00AD
#define VENDOR_SAVITECH    0x0000053A

#define RTP_HDR_LEN     12
#define MPL_LEN         1       // media payload header: frame count in low 4 bits
#define RTP_PT_DYNAMIC  0x60
#define LDAC_MIN_MTU    679     // libldac requires at least a 2-DH5 sized MTU
#define SBC_BITPOOL_MAX 53      // "high quality" joint stereo at 44.1/48 kHz
#define SBC_FRAME_SAMPLES 128   // 16 blocks x 8 subbands
#define MAX_MTU         1024

// Adaptive bitrate (abr.c; LDAC on Adaptive, AAC and SBC always, up to what's set): every ABR_INTERVAL_MS it gets the send
// backlog, i.e. the most PCM waiting in the FIFO since the last time, and what
// always waits there: a capture period (ABR_SLACK_MS) and the packet being
// gathered (5 ms at 990k, 16 ms at 330k). It also gets the signal strength.
#define ABR_INTERVAL_MS 20
#define ABR_SLACK_MS    10
#define ABR_RSSI_MS     200     // signal strength is read this often while it's on (Housekeep)
// Auto lead: measure the FIFO backlog after the start has settled; the next
// start's lead is LEAD_AUTO_FACTOR x the worst backlog + LEAD_AUTO_MARGIN_MS.
#define LEAD_SETTLE_MS       500
#define LEAD_AUTO_FACTOR     2
#define LEAD_AUTO_MARGIN_MS  30
// AAC sends one 21 ms frame per packet, so its packets come 20-32 ms apart, 44 ms
// when the capture is a period late: too close to a 60 ms lead for a radio hiccup too.
#define LEAD_AAC_MIN_MS      100
#define LEAD_AUTO_STEP_MS    10    // lowered at most this much per 30 s of clean playback

#define HOUSEKEEP_MS         100
#define STATS_VERBOSE_S      10     // stats in the log every second this long into a stream,
#define STATS_EVERY_S        60     // then this often, unless something looks off:
#define STATS_GAP_US         40000  // a packet gap this long, a backlog of half the lead-in, drops
#define OFF_ACL_GRACE_MS     1000   // turned off: let A2DP, AVRCP and HFP close, then drop the ACL
#define RECONNECT_FAST_MS    5000  // after a loss: retry this often ...
#define RECONNECT_FAST_FOR_S 120   // ... for this long, then
#define RECONNECT_SLOW_MS    30000 // this often,
#define RECONNECT_IDLE_AFTER_S 600 // and after this long
#define SLEEP_ACL_GRACE_MS   300   // going to sleep: close the ACL this long after its channels
#define SLEEP_GIVE_UP_MS     30000 // still awake this long after "going to sleep": carry on
#define RECONNECT_IDLE_MS    60000 // this often (the headset usually connects to us when it's turned on)
#define SHUTDOWN_WAIT_MS     1500
#define PCM_JUMP             8192
#define LDAC_EQMID_492K      3     // LDACBT_EQMID_Q0: ABR steps through it
#define LDAC_EQMID_396K      4     // LDACBT_EQMID_Q1
#define LDAC_EQMID_LAST      LDAC_EQMID_396K
#define DEFAULT_RESTORE_S    10    // headset gone this long: the default output goes back
#define STALL_RELINK_MS      4000  // no packet out this long: drop and reconnect (see Housekeep)
#define BACKLOG_CAP_MS       300   // unsent audio beyond this is dropped (see PumpCapBacklog)
#define FIXED_WARN_DROPS     3     // this many stall drops within FIXED_WARN_S at a fixed LDAC
#define FIXED_WARN_S         30    // bitrate: say once that Adaptive would step down
// At the edge of range (AbrVeryWeak) radio stalls get longer than the lead-in:
// while playing, the headset's buffer is grown to this by stretching the audio
// (stretch.c), and shrunk again once the signal has been back for a while.
#define WEAK_LEAD_MS         200
#define WEAK_GROW_EVERY_MS   50     // one splice (5-20 ms) at most this often
#define WEAK_SHRINK_EVERY_MS 100
#define WEAK_BACK_MS         3000
#define WEAK_FORCE_TRIES     8      // no good place to splice this many times: take the best there is
// Low-latency mode (games, video): a short fixed lead-in, LDAC at 660k (fewer
// packets to get out, so less backlog), stale audio dropped sooner.
#define LOW_LATENCY_LEAD_MS  40
#define LOW_LATENCY_CAP_MS   120

typedef enum {
    AvIdle = 0,         // no stream configured
    AvConfiguring,      // discovery / SET_CONFIGURATION / OPEN under way
    AvOpen,             // configured, media channel up, not started (or suspended)
    AvStarting,         // START sent
    AvStreaming,        // START accepted
    AvSuspending,       // SUSPEND sent
} AV_STATE;

// ---------------------------------------------------------------------------
// Connection + stream state (the driver's DEVICE_CONTEXT fields).

static struct {
    PCM_FIFO   *Fifo;
    bd_addr_t   Remote;
    uint16_t    A2dpCid;
    bool        SigConnected;
    bool        Connecting;             // outgoing a2dp_source_establish_stream pending
    bool        Shutdown;
    void      (*ShutdownDone)(void);
    uint64_t    LostAt, ReconnectAt;    // ticks
    uint8_t     Refused;                // REFUSED_*: codecs that failed on this link (until it drops)
    bool        Relinking;              // we dropped the link on purpose (Relink)
    bool        UserOff;                // turned off from the tray: stay disconnected
    bool        Asleep;                 // UserOff, but only while the PC sleeps
    uint32_t    AsleepTicks;            // Housekeep runs since
    uint64_t    DropAclAt;              // ticks: turned off, but the ACL is still up: close it then
    bool        Started;                // the controller is up (SourceStartConnecting)
    bool        NoHeadset;              // none chosen yet (first run): the tray's search picks one
    uint64_t    RestoreDefaultAt;       // ticks: give the default output back then, if still disconnected

    // Local endpoints.
    uint8_t     LdacSeid, AacSeid, SbcSeid;
    avdtp_stream_endpoint_t *SbcEp;

    // What the headset offered in this discovery.
    bool        SawLdac, SawAac, SawSbc;
    uint8_t     LdacRemoteSeid, LdacFreqMask, LdacChannelMask;
    uint8_t     AacRemoteSeid, AacObjects, AacChannels;
    uint16_t    AacFreqs;
    uint32_t    AacMaxBitrate;
    uint8_t     SbcMaxBitpool;          // highest bitpool any of its SBC endpoints takes, 0 unknown

    // Configured stream.
    AV_STATE    Av;
    uint8_t     AvSeid;                 // local SEID of the configured endpoint
    uint8_t     AvCodec;
    uint32_t    AvRate;
    uint16_t    Mtu;
    uint8_t     SbcBlocks, SbcSubbands, SbcBitpool;
    uint32_t    AacBitrate;             // configured (bits/s), informational
    btstack_sbc_allocation_method_t SbcAlloc;
    btstack_sbc_channel_mode_t SbcMode;
    uint16_t    Seq;                    // RTP, carried across pauses of this stream
    uint32_t    Timestamp;
    uint64_t    StoppedSendingAt;       // ticks: last packet of the previous session

    // Tuning (the driver's AutoLeadMs / LdacEqmid).
    uint32_t    AutoLeadMs;
    int         LdacEqmid;
    ABR         Abr;                    // Adaptive: outlives streams, so a new one knows the signal
    ABR_TABLE   AbrTable;               // AAC, SBC: this stream's bitrates
    uint8_t     SbcPools[ABR_LEVELS];   // SBC: ... as bitpools
    uint8_t     SbcMinBitpool;          // the lowest the headset takes
    uint64_t    RssiNext;               // ticks: read the signal strength for it then

    btstack_timer_source_t Housekeep;
    btstack_data_source_t  WakeDs;

    // Last once-a-second report, for the tray (SourcePublish).
    uint32_t    StatsSeq, StatPkts, StatAirKbps, StatBacklogMs;
    uint32_t    Reconnects;
    LINK_STATE  PublishedState;
    uint64_t    PublishedAt;
} S;

#define REFUSED_LDAC 0x01
#define REFUSED_AAC  0x02

// ---------------------------------------------------------------------------
// Encoder + packetizer (the driver's LDAC_TX).

typedef struct {
    uint8_t     Codec;
    HANDLE_LDAC_BT Ldac;
    btstack_sbc_encoder_bluedroid_t SbcCtx;
    const btstack_sbc_encoder_t *Sbc;
    uint32_t    SbcFrameLen, SbcFramesPerPkt, SbcFrames;
    uint8_t     SbcBitpool, SbcBitpoolNext;     // Next: from the next packet on
    uint16_t    Mtu;
    uint32_t    Rate;
    uint32_t    FrameSamples;           // samples per codec frame (RTP timestamp step)
    uint32_t    Packets, Bytes;
    uint32_t    RPackets, RBytes, MaxGapUs;   // since last report
    uint64_t    LastReport, LastSend;
    bool        Abr;                    // the bitrate adapts (S.Abr has the state)
    uint64_t    AbrNext;
    uint32_t    PktSamples;
    // AAC: PCM gathered into 1024-sample frames, the LATM element being sent
    // (in fragments when it's bigger than a packet).
    AAC_ENC    *Aac;
    uint32_t    AacFill;
    uint32_t    AacElemLen, AacElemOff;
    uint32_t    AacRMaxFrame, AacRSplit;      // since last report
    int16_t     AacPcm[AAC_FRAME_SAMPLES * 2];
    uint8_t     AacElem[AAC_MAX_FRAME + 64];
    uint8_t     Pkt[MAX_MTU];       // last: TxInit clears everything before it
} TX;

typedef struct {
    bool        Active;         // a capture run is going on
    bool        Bt;             // ... and being sent to the headset
    bool        StartPending;   // waiting for START to be accepted
    bool        RetryBt;        // playing but the headset wasn't ready: start once it is
    bool        CanSendRequested;
    bool        WaitCompletion;  // holding off until the controller completes a packet
    uint32_t    Generation;
    uint32_t    Rate;
    uint64_t    Start;
    uint32_t    Silence;        // lead-in silence frames still to send
    uint32_t    FifoMin, FifoMax;
    uint32_t    LeadMs;
    uint32_t    Extra;          // frames the headset's buffer holds beyond LeadMs (WEAK_LEAD_MS)
    uint64_t    SpliceNext, StrongAt;
    uint32_t    SpliceTries;
    bool        Growing;        // for the log
    STRETCH     Stretch;        // every frame goes through it on the way to the encoder
    bool        Measured, LagWarned;
    uint32_t    LagMax, AbrLag, RLagMax;
    uint64_t    WarmUntil;      // paused: the stream stays started until then
    uint32_t    CapDroppedFrames;
    uint64_t    CapLoggedAt;
    uint64_t    CapDropAt[FIXED_WARN_DROPS];    // the last few stall drops (ring): fixed-bitrate note
    uint32_t    CapDrops;
    bool        FixedWarned;    // said once this stream that a fixed LDAC bitrate can't step down
    TX          Tx;
    int16_t     Prev[2];
    uint32_t    Jumps;
    int32_t     MaxStep;
    uint64_t    StatsLogAt;     // next stats line in the log (between: only when something's off)
    uint32_t    StatsOverflows; // FIFO overflows at the last one
} PUMP;

static PUMP P;

static const char *
CodecName(void)
{
    return S.AvCodec == A2DP_CODEC_SBC ? "SBC" : S.AvCodec == A2DP_CODEC_AAC ? "AAC" : "LDAC";
}

const char *
CodecPrefName(uint32_t Codec)
{
    return Codec == CODEC_PREF_SBC ? "sbc" : Codec == CODEC_PREF_AAC ? "aac" : "ldac";
}

static const char *
EqmidName(int Eqmid)
{
    // ABR also uses libldac's extra EQMIDs 3 and 4 (LDACBT_EQMID_Q0/Q1 in ldacBT_ex.h).
    return Eqmid == LDACBT_EQMID_HQ ? "990k" : Eqmid == LDACBT_EQMID_SQ ? "660k" :
           Eqmid == LDACBT_EQMID_MQ ? "330k" : Eqmid == LDAC_EQMID_492K ? "492k" :
           Eqmid == LDAC_EQMID_396K ? "396k" : "?";
}

static uint8_t
LdacFreqBit(uint32_t Rate)
{
    switch (Rate) {
    case 44100: return 0x20;
    case 48000: return 0x10;
    case 88200: return 0x08;
    case 96000: return 0x04;
    default:    return 0;
    }
}

// Local endpoint capabilities and configuration storage.
// LDAC: [vendor 2D 01 00 00][codec AA 00][freq mask][channel mask]
static const uint8_t g_LdacCaps[8] = { 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00, 0x3C, 0x07 };
static uint8_t g_LdacCfgStore[8];
static uint8_t g_LdacCfg[8] = { 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00, 0x10, LDACBT_CHANNEL_MODE_STEREO };
// SBC: 44.1/48 kHz | joint stereo + stereo; 16 blocks | 8 subbands | loudness; bitpool 2..53
static const uint8_t g_SbcCaps[4] = { 0x30 | 0x03, 0x10 | 0x04 | 0x01, 2, SBC_BITPOOL_MAX };
static uint8_t g_SbcCfgStore[4];
// AAC: MPEG-2 + MPEG-4 LC | 44.1 kHz | 48 kHz, stereo | CBR, up to 192 kbps
// (Media Foundation's encoder tops out there).
static const uint8_t g_AacCaps[6] = { 0x80 | 0x40, 0x01, 0x80 | 0x04, 0x02, 0xEE, 0x00 };
static uint8_t g_AacCfgStore[6];

static void ScheduleReconnect(uint32_t DelayMs);

// ---------------------------------------------------------------------------
// TX

static void
TxClose(TX *Tx)
{
    Tx->Abr = false;
    if (Tx->Ldac) {
        ldacBT_close_handle(Tx->Ldac);
        ldacBT_free_handle(Tx->Ldac);
        Tx->Ldac = NULL;
    }
    Tx->Sbc = NULL;
    if (Tx->Aac) {
        AacClose(Tx->Aac);
        Tx->Aac = NULL;
    }
}

// The AAC bitrate for this link: the setting, but no more than the bitrate
// configured (the headset's maximum; the H1 says 131072).
static uint32_t
AacLinkKbps(void)
{
    uint32_t kbps = AacSnapKbps(g_Set.AacKbps);
    if (S.AacBitrate && S.AacBitrate / 1000 < kbps) {
        kbps = AacSnapKbps(S.AacBitrate / 1000);
    }
    return kbps;
}

// SBC's bitrate at a bitpool: joint stereo, 16 blocks, 8 subbands (what we
// configure), 128 samples a frame (A2DP spec 12.9).
static uint32_t
SbcJointKbps(uint32_t Bitpool, uint32_t Rate)
{
    uint32_t frame = 4 + (4 * 8 * 2) / 8 + (8 + 16 * Bitpool + 7) / 8;
    return frame * 8 * Rate / 128 / 1000;
}

// The LDAC quality in use: low-latency mode caps it at 660k (SQ), fixed.
static uint32_t
LdacQualityNow(void)
{
    uint32_t q = g_Set.LdacQuality;
    if (q == LDAC_QUALITY_AUTO && !g_Set.Adaptive) {
        q = LDACBT_EQMID_HQ;
    }
    return g_Set.LowLatency && (q == LDAC_QUALITY_AUTO || q == LDACBT_EQMID_HQ) ? LDACBT_EQMID_SQ : q;
}

// abr.c's levels as libldac's EQMIDs.
static const int g_LevelEqmid[ABR_LEVELS] = {
    LDACBT_EQMID_HQ, LDACBT_EQMID_SQ, LDAC_EQMID_492K, LDAC_EQMID_396K, LDACBT_EQMID_MQ
};

static int
LevelFromEqmid(int Eqmid)
{
    int i;
    for (i = 0; i < ABR_LEVELS; i++) {
        if (g_LevelEqmid[i] == Eqmid) {
            return i;
        }
    }
    return 0;
}

// Take the encoder to that level, mid-stream (libldac goes one step at a time).
// Returns the EQMID it's at.
static int
AbrApply(TX *Tx, int Level)
{
    int i, at = LevelFromEqmid(ldacBT_get_eqmid(Tx->Ldac));
    for (i = 0; i < ABR_LEVELS && at != Level; i++) {
        if (ldacBT_alter_eqmid_priority(Tx->Ldac, at < Level ? LDACBT_EQMID_INC_CONNECTION :
                                                               LDACBT_EQMID_INC_QUALITY) != 0) {
            break;
        }
        at = LevelFromEqmid(ldacBT_get_eqmid(Tx->Ldac));
    }
    return g_LevelEqmid[at];
}

// From the next packet on, SBC goes out at this bitpool. Every SBC frame says
// its own, so a decoder follows; the encoder's filters aren't touched.
static void
SbcUseBitpool(TX *Tx, uint8_t Bitpool)
{
    // A2DP spec 12.9 (the encoder only knows its length after the first frame).
    uint32_t ch = S.SbcMode == SBC_CHANNEL_MODE_MONO ? 1 : 2;
    uint32_t bits = (S.SbcMode == SBC_CHANNEL_MODE_MONO || S.SbcMode == SBC_CHANNEL_MODE_DUAL_CHANNEL) ?
                    S.SbcBlocks * ch * Bitpool :
                    (S.SbcMode == SBC_CHANNEL_MODE_JOINT_STEREO ? S.SbcSubbands : 0) + S.SbcBlocks * Bitpool;
    Tx->SbcCtx.params.s16BitPool = Bitpool;
    Tx->SbcBitpool = Tx->SbcBitpoolNext = Bitpool;
    Tx->SbcFrameLen = 4 + (4 * S.SbcSubbands * ch) / 8 + (bits + 7) / 8;
    Tx->SbcFramesPerPkt = min(15, (Tx->Mtu - RTP_HDR_LEN - MPL_LEN) / Tx->SbcFrameLen);
}

// SBC's steps down: two thirds and half of the headset's bitpool, and 19 if
// that's still well below. Fewer packets each time (H1: 54, 37, 29 a second).
static void
SbcTable(void)
{
    static const int rssi[ABR_LEVELS] = { 0, -16, -19, -21, -21 };
    uint8_t want[4], i, n = 1;
    want[0] = S.SbcBitpool;
    want[1] = (uint8_t)(S.SbcBitpool * 2 / 3);
    want[2] = S.SbcBitpool / 2;
    want[3] = 19;
    S.SbcPools[0] = want[0];
    S.AbrTable.Kbps[0] = (int)SbcJointKbps(want[0], 48000);
    for (i = 1; i < 4; i++) {
        uint8_t p = max(want[i], max(S.SbcMinBitpool, 16));
        if (p + 3 <= S.SbcPools[n - 1]) {
            S.SbcPools[n] = p;
            S.AbrTable.Kbps[n] = (int)SbcJointKbps(p, 48000);
            S.AbrTable.Rssi[n] = rssi[n];
            n++;
        }
    }
    S.AbrTable.Count = n;
}

// AAC's: what Windows' encoder offers below the chosen bitrate. A packet
// carries one frame whatever its size, so they get shorter, not fewer.
static void
AacTable(uint32_t Kbps)
{
    static const struct { int Kbps, Rssi; } step[] = { { 160, -15 }, { 128, -17 }, { 96, -20 } };
    int i, n = 1;
    S.AbrTable.Kbps[0] = (int)Kbps;
    for (i = 0; i < 3; i++) {
        if (step[i].Kbps < (int)Kbps) {
            S.AbrTable.Kbps[n] = step[i].Kbps;
            S.AbrTable.Rssi[n++] = step[i].Rssi;
        }
    }
    S.AbrTable.Count = n;
}

static void
TxAdaptive(TX *Tx, int Level)
{
    Tx->Abr = g_Set.Adaptive;
    S.Abr.Level = Level;
    Tx->AbrNext = Tx->LastReport + TICKS_PER_MS * ABR_INTERVAL_MS;
}

static bool
TxInit(TX *Tx, uint32_t Rate)
{
    bool autoQ = LdacQualityNow() == LDAC_QUALITY_AUTO;
    int eqmid = autoQ ? S.LdacEqmid : (int)LdacQualityNow(), level = 0;

    memset(Tx, 0, offsetof(TX, Pkt));
    Tx->Codec = S.AvCodec;
    Tx->Mtu = min(S.Mtu, MAX_MTU);
    Tx->Rate = Rate;
    Tx->LastReport = NowTicks();

    if (Tx->Codec == A2DP_CODEC_SBC) {
        Tx->FrameSamples = SBC_FRAME_SAMPLES;
        SbcTable();
        AbrReset(&S.Abr, &S.AbrTable, 0);
        level = g_Set.Adaptive ? AbrCeiling(&S.Abr, NowTicks() / TICKS_PER_MS) : 0;
        Tx->Sbc = btstack_sbc_encoder_bluedroid_init_instance(&Tx->SbcCtx);
        if (Tx->Sbc->configure(&Tx->SbcCtx, SBC_MODE_STANDARD, S.SbcBlocks, S.SbcSubbands, S.SbcAlloc,
                               (uint16_t)Rate, S.SbcBitpool, S.SbcMode) != ERROR_CODE_SUCCESS) {
            LOG("SBC encoder configure failed (%lu Hz, bitpool %u)", Rate, S.SbcBitpool);
            return false;
        }
        SbcUseBitpool(Tx, S.SbcPools[level]);
        if (Tx->Sbc->num_audio_frames(&Tx->SbcCtx) != SBC_FRAME_SAMPLES || !Tx->SbcFrameLen) {
            LOG("SBC encoder: unexpected frame shape (%u samples, %lu bytes)",
                Tx->Sbc->num_audio_frames(&Tx->SbcCtx), Tx->SbcFrameLen);
            return false;
        }
        if (!Tx->SbcFramesPerPkt) {
            LOG("SBC: MTU %u too small for a %lu-byte frame", Tx->Mtu, Tx->SbcFrameLen);
            return false;
        }
        LOG("SBC encoder ready: %lu Hz %s, bitpool %u, %lu-byte frames, %lu per packet (%lu kbps), MTU %u",
            Rate, S.SbcMode == SBC_CHANNEL_MODE_JOINT_STEREO ? "joint stereo" : "stereo", Tx->SbcBitpool,
            Tx->SbcFrameLen, Tx->SbcFramesPerPkt, Tx->SbcFrameLen * 8 * Rate / SBC_FRAME_SAMPLES / 1000, Tx->Mtu);
        TxAdaptive(Tx, level);
        return true;
    }

    if (Tx->Codec == A2DP_CODEC_AAC) {
        uint32_t kbps = AacLinkKbps();
        AacTable(kbps);
        AbrReset(&S.Abr, &S.AbrTable, 0);
        level = g_Set.Adaptive ? AbrCeiling(&S.Abr, NowTicks() / TICKS_PER_MS) : 0;
        Tx->FrameSamples = AAC_FRAME_SAMPLES;
        Tx->Aac = AacOpen(Rate, S.AbrTable.Kbps[level]);
        if (!Tx->Aac) {
            return false;
        }
        LOG("AAC encoder ready (Media Foundation): %lu Hz stereo, AAC-LC %lu kbps CBR%s, MTU %u",
            Rate, AacKbps(Tx->Aac), kbps < AacSnapKbps(g_Set.AacKbps) ? " (the headset's maximum)" : "", Tx->Mtu);
        TxAdaptive(Tx, level);
        return true;
    }

    Tx->FrameSamples = (Rate > 48000) ? 256 : 128;
    Tx->Ldac = ldacBT_get_handle();
    if (!Tx->Ldac) {
        LOG("ldacBT_get_handle failed");
        return false;
    }
    if (autoQ) {
        // Out of range already: don't start with a bitrate that can't get through.
        AbrReset(&S.Abr, &AbrLdac, 0);
        level = max(LevelFromEqmid(eqmid), AbrCeiling(&S.Abr, NowTicks() / TICKS_PER_MS));
        eqmid = g_LevelEqmid[level];
    }
    if (eqmid == LDAC_EQMID_492K || eqmid == LDAC_EQMID_396K) {
        eqmid = LDACBT_EQMID_MQ;     // init takes only HQ/SQ/MQ: AbrApply below goes on from there
    } else if (eqmid < LDACBT_EQMID_HQ || eqmid > LDACBT_EQMID_MQ) {
        eqmid = LDACBT_EQMID_HQ;
    }
    if (ldacBT_init_handle_encode(Tx->Ldac, Tx->Mtu, eqmid, LDACBT_CHANNEL_MODE_STEREO,
                                  LDACBT_SMPL_FMT_S16, (int)Rate) != 0) {
        LOG("ldacBT_init_handle_encode failed, error %d", ldacBT_get_error_code(Tx->Ldac));
        TxClose(Tx);
        return false;
    }
    if (autoQ) {
        eqmid = AbrApply(Tx, level);
        TxAdaptive(Tx, LevelFromEqmid(eqmid));
    }
    S.LdacEqmid = eqmid;
    LOG("LDAC encoder v%06X ready: %lu Hz, quality %d (%s%s), MTU %u",
        ldacBT_get_version(), Rate, eqmid, EqmidName(eqmid), Tx->Abr ? ", ABR" : "", Tx->Mtu);
    return true;
}

static int
TxBitrateKbps(TX *Tx)
{
    return Tx->Ldac ? ldacBT_get_bitrate(Tx->Ldac) : Tx->Aac ? (int)AacKbps(Tx->Aac) :
           (int)(Tx->SbcFrameLen * 8 * Tx->Rate / SBC_FRAME_SAMPLES / 1000);
}

// RTP header on Tx->Pkt and send. Samples: how far this packet moves the RTP
// clock (0 for all but the last fragment of an AAC frame). Marker: RFC 3016's
// "complete AudioMuxElement or its last fragment" (AAC only).
static bool
TxSend(TX *Tx, uint32_t Len, bool Marker, uint32_t Samples, bool *Sent)
{
    uint8_t *pkt = Tx->Pkt;
    uint64_t now;
    uint8_t status;

    if (Len > Tx->Mtu) {
        LOG("encoder produced %lu bytes > MTU %u", Len, Tx->Mtu);
        return false;
    }
    pkt[0]  = 0x80;                       // RTP v2, no padding/ext/CSRC
    pkt[1]  = (uint8_t)((Marker ? 0x80 : 0) | RTP_PT_DYNAMIC);
    pkt[2]  = (uint8_t)(S.Seq >> 8);
    pkt[3]  = (uint8_t)S.Seq;
    pkt[4]  = (uint8_t)(S.Timestamp >> 24);
    pkt[5]  = (uint8_t)(S.Timestamp >> 16);
    pkt[6]  = (uint8_t)(S.Timestamp >> 8);
    pkt[7]  = (uint8_t)S.Timestamp;
    pkt[8]  = 0; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;   // SSRC

    status = a2dp_source_stream_send_media_packet(S.A2dpCid, S.AvSeid, pkt, (uint16_t)Len);
    if (status != ERROR_CODE_SUCCESS) {
        LOG("media send failed, status 0x%02X after %lu packets", status, Tx->Packets);
        return false;
    }
    now = NowTicks();
    if (Tx->LastSend) {
        uint64_t gapUs = (now - Tx->LastSend) / 10;
        if (gapUs > Tx->MaxGapUs) {
            Tx->MaxGapUs = (uint32_t)gapUs;
        }
    }
    Tx->LastSend = now;
    S.Seq++;
    if (Samples) {
        S.Timestamp += Samples;
        Tx->PktSamples = Samples;
    }
    Tx->Packets++;  Tx->Bytes += Len;
    Tx->RPackets++; Tx->RBytes += Len;
    *Sent = true;
    return true;
}

// LATM (ISO 14496-3 1.7.3) AudioMuxElement(muxConfigPresent = 1) for one
// AAC-LC access unit, the StreamMuxConfig in every element, as Android and
// BlueZ send A2DP AAC.
typedef struct { uint8_t *P; uint32_t Bit; } BITW;

static void
PutBits(BITW *W, uint32_t V, int N)
{
    while (N--) {
        uint32_t byte = W->Bit >> 3, sh = 7 - (W->Bit & 7);
        if (sh == 7) {
            W->P[byte] = 0;
        }
        W->P[byte] |= (uint8_t)(((V >> N) & 1) << sh);
        W->Bit++;
    }
}

uint32_t
LatmBuild(uint8_t *Out, const uint8_t *Au, uint32_t Len, uint32_t Rate)
{
    BITW w = { Out, 0 };
    uint32_t n, i;

    PutBits(&w, 0, 1);          // useSameStreamMux: no, a StreamMuxConfig follows
    PutBits(&w, 0, 1);          // audioMuxVersion
    PutBits(&w, 1, 1);          // allStreamsSameTimeFraming
    PutBits(&w, 0, 6);          // numSubFrames - 1
    PutBits(&w, 0, 4);          // numProgram - 1
    PutBits(&w, 0, 3);          // numLayer - 1
    PutBits(&w, 2, 5);          // AudioSpecificConfig: AAC LC
    PutBits(&w, Rate == 48000 ? 3 : 4, 4);   //   samplingFrequencyIndex
    PutBits(&w, 2, 4);          //   channelConfiguration: stereo
    PutBits(&w, 0, 3);          //   GASpecificConfig: 1024 frame, no core coder, no extension
    PutBits(&w, 0, 3);          // frameLengthType: variable, byte lengths
    PutBits(&w, 0xFF, 8);       // latmBufferFullness: unspecified
    PutBits(&w, 0, 1);          // otherDataPresent
    PutBits(&w, 0, 1);          // crcCheckPresent
    for (n = Len; n >= 255; n -= 255) {   // PayloadLengthInfo
        PutBits(&w, 255, 8);
    }
    PutBits(&w, n, 8);
    for (i = 0; i < Len; i++) {           // PayloadMux
        PutBits(&w, Au[i], 8);
    }
    return (w.Bit + 7) / 8;
}

// AAC: an element (or the rest of one) or a newly encoded frame is waiting.
static bool
TxPending(TX *Tx)
{
    return Tx->Aac && (Tx->AacElemOff < Tx->AacElemLen || AacHaveOutput(Tx->Aac));
}

// AAC: send the next packet's worth, if any is ready.
static bool
TxAacSend(TX *Tx, bool *Sent)
{
    uint32_t room = Tx->Mtu - RTP_HDR_LEN, chunk;
    bool last;

    if (Tx->AacElemOff >= Tx->AacElemLen) {
        static uint8_t au[AAC_MAX_FRAME];
        uint32_t n = AacGet(Tx->Aac, au, sizeof(au));
        if (!n) {
            return true;
        }
        Tx->AacRMaxFrame = max(Tx->AacRMaxFrame, n);
        Tx->AacElemLen = LatmBuild(Tx->AacElem, au, n, Tx->Rate);
        Tx->AacElemOff = 0;
        if (Tx->AacElemLen > room) {
            Tx->AacRSplit++;
        }
    }
    chunk = min(room, Tx->AacElemLen - Tx->AacElemOff);
    last = Tx->AacElemOff + chunk == Tx->AacElemLen;
    memcpy(Tx->Pkt + RTP_HDR_LEN, Tx->AacElem + Tx->AacElemOff, chunk);
    Tx->AacElemOff += chunk;
    return TxSend(Tx, RTP_HDR_LEN + chunk, last, last ? AAC_FRAME_SAMPLES : 0, Sent);
}

// Encodes LDACBT_ENC_LSU (= one SBC frame) stereo frames. *Sent: a media
// packet was ready and went out (only call this from CAN_SEND_MEDIA_PACKET_NOW).
static bool
TxPush(TX *Tx, const int16_t *Pcm, bool *Sent)
{
    int used = 0, size = 0, frames = 0, rc;

    *Sent = false;
    if (Tx->Codec == A2DP_CODEC_AAC) {
        memcpy(Tx->AacPcm + Tx->AacFill * 2, Pcm, LDACBT_ENC_LSU * 4);
        Tx->AacFill += LDACBT_ENC_LSU;
        if (Tx->AacFill == AAC_FRAME_SAMPLES) {
            Tx->AacFill = 0;
            if (!AacPut(Tx->Aac, Tx->AacPcm, AAC_FRAME_SAMPLES)) {
                return false;
            }
        }
        return TxAacSend(Tx, Sent);
    }
    if (Tx->Codec == A2DP_CODEC_SBC) {
        uint8_t *dst;
        if (!Tx->SbcFrames && Tx->SbcBitpoolNext != Tx->SbcBitpool) {
            SbcUseBitpool(Tx, Tx->SbcBitpoolNext);
        }
        dst = Tx->Pkt + RTP_HDR_LEN + MPL_LEN + Tx->SbcFrames * Tx->SbcFrameLen;
        if (Tx->Sbc->encode_signed_16(&Tx->SbcCtx, Pcm, dst) != ERROR_CODE_SUCCESS) {
            LOG("SBC encode failed");
            return false;
        }
        if (Tx->Sbc->sbc_buffer_length(&Tx->SbcCtx) != Tx->SbcFrameLen) {
            uint32_t real = Tx->Sbc->sbc_buffer_length(&Tx->SbcCtx);
            LOG("SBC frame is %lu bytes, expected %lu: using the encoder's length", real, Tx->SbcFrameLen);
            if (!real || Tx->SbcFrames) {
                return false;
            }
            Tx->SbcFrameLen = real;
            Tx->SbcFramesPerPkt = min(15, (Tx->Mtu - RTP_HDR_LEN - MPL_LEN) / real);
            if (!Tx->SbcFramesPerPkt) {
                return false;
            }
        }
        if (++Tx->SbcFrames < Tx->SbcFramesPerPkt) {
            return true;
        }
        frames = (int)Tx->SbcFrames;
        size = (int)(Tx->SbcFrames * Tx->SbcFrameLen);
        Tx->SbcFrames = 0;
    } else {
        rc = ldacBT_encode(Tx->Ldac, (void *)Pcm, &used, Tx->Pkt + RTP_HDR_LEN + MPL_LEN, &size, &frames);
        if (rc != 0 || used == 0) {
            int err = ldacBT_get_error_code(Tx->Ldac);
            LOG("ldacBT_encode failed (rc %d, used %d), error %d%s", rc, used, err,
                LDACBT_FATAL(err) ? " [fatal]" : "");
            if (LDACBT_FATAL(err) || used == 0) {
                return false;
            }
        }
    }

    if (size > 0) {
        Tx->Pkt[RTP_HDR_LEN] = (uint8_t)(frames & 0x0F);
        return TxSend(Tx, RTP_HDR_LEN + MPL_LEN + (uint32_t)size, false, (uint32_t)frames * Tx->FrameSamples, Sent);
    }
    return true;
}

static bool
TxReport(TX *Tx, uint64_t Start, uint32_t Jumps, int32_t MaxStep, bool Log)
{
    uint64_t now = NowTicks(), ms;

    if (now - Tx->LastReport < TICKS_PER_SEC) {
        return false;
    }
    ms = (now - Tx->LastReport) / TICKS_PER_MS;
    if (Log) LOG("%s t=%llus: %lu pkt/s, %llu kbps on air, max packet gap %lu us, encoder %d kbps, "
        "pcm jumps %lu (max step %ld)",
        CodecName(), (now - Start) / TICKS_PER_SEC, Tx->RPackets,
        (uint64_t)Tx->RBytes * 8 / (ms ? ms : 1), Tx->MaxGapUs, TxBitrateKbps(Tx), Jumps, MaxStep);
    if (Tx->Aac && Log) {
        LOG("     AAC: largest frame %lu bytes, %lu frames split over two or more packets",
            Tx->AacRMaxFrame, Tx->AacRSplit);
    }
    Tx->AacRMaxFrame = Tx->AacRSplit = 0;
    S.StatPkts = Tx->RPackets;
    S.StatAirKbps = (uint32_t)((uint64_t)Tx->RBytes * 8 / (ms ? ms : 1));
    Tx->LastReport = now;
    Tx->RPackets = Tx->RBytes = Tx->MaxGapUs = 0;
    return true;
}

// ---------------------------------------------------------------------------
// Stream control

static bool
StreamUsable(void)
{
    return S.SigConnected && (S.Av == AvOpen || S.Av == AvStarting || S.Av == AvStreaming || S.Av == AvSuspending);
}

static void
RequestCanSend(void)
{
    if (!P.CanSendRequested && !P.WaitCompletion && S.Av == AvStreaming) {
        P.CanSendRequested = true;
        a2dp_source_stream_endpoint_request_can_send_now(S.A2dpCid, S.AvSeid);
    }
}

static void
SuspendStream(void)
{
    if (S.Av == AvStreaming || S.Av == AvStarting) {
        uint8_t st = a2dp_source_pause_stream(S.A2dpCid, S.AvSeid);
        if (st == ERROR_CODE_SUCCESS) {
            S.Av = AvSuspending;
        } else {
            LOG("SUSPEND couldn't be sent (status 0x%02X)", st);
        }
    }
}

// Drops the link and connects again (stream errors, rate change): BTstack
// won't configure an endpoint again on a live signaling channel.
static void
Relink(const char *Why)
{
    LOG("%s: reconnecting the headset", Why);
    S.Relinking = true;
    if (S.SigConnected && S.A2dpCid) {
        a2dp_source_disconnect(S.A2dpCid);     // SIGNALING_CONNECTION_RELEASED schedules the reconnect
    } else {
        ScheduleReconnect(0);
    }
}

static void
PumpStopBt(bool Suspend)
{
    P.StartPending = false;
    if (P.Bt) {
        LOG("%s streaming stopped: %lu packets, %lu bytes, %lu frames dropped (FIFO overflow)",
            CodecName(), P.Tx.Packets, P.Tx.Bytes, FifoOverflows(S.Fifo));
        TxClose(&P.Tx);
        P.Bt = false;
        S.StoppedSendingAt = NowTicks();
    }
    P.CanSendRequested = false;
    P.WaitCompletion = false;
    if (Suspend) {
        SuspendStream();
    }
}

// Auto lead: at the end of a session, pick the next session's lead from the
// worst backlog it saw. Goes up at once; comes down slowly, and only after
// clean playback, because the headset running dry isn't something we can see.
static void
LeadAdapt(void)
{
    uint32_t old = S.AutoLeadMs, lagMs, need, secs, steps;

    if (!P.Measured || !P.Rate) {
        return;
    }
    P.Measured = false;
    lagMs = (uint32_t)((uint64_t)P.LagMax * 1000 / P.Rate);
    need  = LEAD_AUTO_FACTOR * lagMs + LEAD_AUTO_MARGIN_MS;
    need  = max(need, LEAD_AUTO_MIN_MS);
    need  = min(need, LEAD_AUTO_MAX_MS);
    secs  = (uint32_t)((NowTicks() - P.Start) / TICKS_PER_SEC);
    if (need > old) {
        S.AutoLeadMs = need;
    } else {
        steps = min(secs / 30, 4);
        if (steps) {
            S.AutoLeadMs = max(need, old > steps * LEAD_AUTO_STEP_MS ? old - steps * LEAD_AUTO_STEP_MS : 0);
        }
    }
    if (S.AutoLeadMs != old) {
        LOG("auto lead: %lu -> %lu ms (worst backlog %lu ms in %lu s of playback)%s", old, S.AutoLeadMs,
            lagMs, secs, g_Set.LeadMs ? "; not in use, the buffer is fixed" : "");
    }
}

// What the headset's buffer holds: the lead-in and what was added since.
static uint32_t
LeadNow(void)
{
    return P.LeadMs + (P.Rate ? P.Extra * 1000 / P.Rate : 0);
}

static const char *
LevelName(int Level, char *Buf, size_t Len)
{
    snprintf(Buf, Len, "%dk", S.Abr.T.Kbps[Level]);
    return Buf;
}

// Adaptive: one look at the backlog per ABR_INTERVAL_MS (abr.c decides).
static void
AbrStep(uint64_t Now)
{
    uint32_t pkt = P.Tx.PktSamples ? P.Tx.PktSamples : 256;
    uint32_t lagMs = (uint32_t)((uint64_t)P.AbrLag * 1000 / P.Rate);
    int before = S.Abr.Level;
    char from[16], to[16];

    if (Now < P.Tx.AbrNext) {
        return;
    }
    P.Tx.AbrNext = Now + TICKS_PER_MS * ABR_INTERVAL_MS;
    P.AbrLag = 0;
    if (S.AvCodec != A2DP_CODEC_VENDOR) {
        pkt = min(pkt, P.Rate / 50);        // AAC and SBC gather theirs in the encoder, not the FIFO
    }
    if (!AbrUpdate(&S.Abr, Now / TICKS_PER_MS, lagMs, ABR_SLACK_MS + pkt * 1000 / P.Rate, LeadNow())) {
        return;
    }
    if (S.AvCodec == A2DP_CODEC_AAC) {
        AacSetKbps(P.Tx.Aac, (uint32_t)S.Abr.T.Kbps[S.Abr.Level]);
    } else if (S.AvCodec == A2DP_CODEC_SBC) {
        P.Tx.SbcBitpoolNext = S.SbcPools[S.Abr.Level];
    } else {
        S.LdacEqmid = AbrApply(&P.Tx, S.Abr.Level);
        S.Abr.Level = LevelFromEqmid(S.LdacEqmid);
    }
    LOG("%s ABR: %s -> %s (%s; send backlog %lu ms, RSSI %d)", CodecName(), LevelName(before, from, sizeof(from)),
        LevelName(S.Abr.Level, to, sizeof(to)), S.Abr.Why, lagMs, g_LastRssi);
}

// main.c: the controller answered a Read RSSI.
void
SourceOnRssi(int Rssi)
{
    uint64_t now = NowTicks();
    if (g_Set.FakeWeakSeconds && P.Bt) {
        if (now - P.Start > TICKS_PER_SEC * 5 && now - P.Start < TICKS_PER_SEC * (5 + g_Set.FakeWeakSeconds)) {
            Rssi = -24;
        }
    }
    AbrRssi(&S.Abr, now / TICKS_PER_MS, Rssi);
}

// The stream is started and a capture run is on: set up the encoder, keep
// at most LeadMs of the audio queued meanwhile and top up with silence so we
// always start LeadMs ahead.
static void
PumpBegin(void)
{
    uint32_t lead = P.Rate * P.LeadMs / 1000 + P.Extra, level;
    uint64_t now = NowTicks();

    P.StartPending = false;
    if (S.AvRate != P.Rate && (CaptureRatePending() || CaptureRate() == S.AvRate)) {
        // The capture is starting over at the stream's rate (FollowRate): its
        // new run starts the encoder (PumpStart).
        LOG("waiting for the capture to switch from %lu to %lu Hz", P.Rate, S.AvRate);
        return;
    }
    if (S.AvRate != P.Rate) {
        LOG("capture runs at %lu Hz but the stream is set up for %lu Hz", P.Rate, S.AvRate);
        P.RetryBt = true;
        Relink("sample rate changed");
        return;
    }
    if (!TxInit(&P.Tx, P.Rate)) {
        // Not a link problem: reconnecting would only fail the same way.
        LOG("couldn't set up the encoder: discarding audio until the next start");
        return;
    }
    if (S.StoppedSendingAt) {
        // The RTP clock carries on across the gap.
        S.Timestamp += (uint32_t)((now - S.StoppedSendingAt) * P.Rate / TICKS_PER_SEC);
        S.StoppedSendingAt = 0;
    }
    P.Bt = true;
    if (S.AvCodec == A2DP_CODEC_SBC) {
        LOG("SBC streaming started: %lu Hz, bitpool %u", P.Rate, S.SbcBitpool);
    } else if (S.AvCodec == A2DP_CODEC_AAC) {
        LOG("AAC streaming started: %lu Hz, %lu kbps", P.Rate, AacKbps(P.Tx.Aac));
    } else {
        LOG("LDAC streaming started: %lu Hz, %s%s", P.Rate, EqmidName(S.LdacEqmid), P.Tx.Abr ? " (ABR)" : "");
    }

    FifoTrim(S.Fifo, lead);
    level = FifoLevel(S.Fifo);
    P.Silence = (level < lead) ? lead - level : 0;
    P.Silence -= P.Silence % LDACBT_ENC_LSU;
    StretchReset(&P.Stretch, P.Rate);
    P.SpliceNext = P.StrongAt = 0;
    P.SpliceTries = 0;
    P.Growing = P.Extra != 0;
    P.Jumps = 0;
    P.MaxStep = 0;
    P.FifoMin = MAXDWORD;
    P.FifoMax = 0;
    P.Start = now;
    P.StatsLogAt = 0;
    P.StatsOverflows = FifoOverflows(S.Fifo);
    P.CapDrops = 0;
    P.FixedWarned = false;
    LOG("lead-in %lu ms%s", LeadNow(), g_Set.LeadMs ? " (fixed)" : g_Set.LowLatency ? " (low latency)" : " (auto)");
    RequestCanSend();
}

static bool
WeakLeadAllowed(void)
{
    return !g_Set.LeadMs && !g_Set.LowLatency && P.LeadMs < WEAK_LEAD_MS;
}

static void
PumpStart(uint32_t Generation, uint32_t Rate)
{
    LeadAdapt();
    P.LeadMs = g_Set.LeadMs ? g_Set.LeadMs : g_Set.LowLatency ? LOW_LATENCY_LEAD_MS :
               S.AvCodec == A2DP_CODEC_AAC ? max(S.AutoLeadMs, LEAD_AAC_MIN_MS) : S.AutoLeadMs;
    // Very weak signal already: start with the bigger buffer.
    P.Extra = WeakLeadAllowed() && AbrVeryWeak(&S.Abr) ? Rate * (WEAK_LEAD_MS - P.LeadMs) / 1000 : 0;
    P.LagMax = P.AbrLag = P.RLagMax = 0;
    P.LagWarned = false;
    P.Active = true;
    P.Generation = Generation;
    P.Rate = Rate;
    P.Start = NowTicks();
    P.RetryBt = false;
    P.WarmUntil = 0;

    if (P.Bt) {
        PumpStopBt(false);      // a new run while sending: fresh encoder, same stream
    }
    if (!StreamUsable()) {
        LOG("audio started, but the headset isn't connected: discarding it until it is");
        P.RetryBt = true;
        return;
    }
    if (S.Av == AvStreaming) {
        LOG("%s streaming resumed (stream kept started)", CodecName());
        PumpBegin();
        return;
    }
    if (LdacQualityNow() == LDAC_QUALITY_AUTO) {
        S.LdacEqmid = LDACBT_EQMID_HQ;      // fresh start: ABR starts from the top
    }
    P.StartPending = true;
    if (S.Av == AvOpen) {
        uint8_t st = a2dp_source_start_stream(S.A2dpCid, S.AvSeid);
        if (st != ERROR_CODE_SUCCESS) {
            LOG("START couldn't be sent (status 0x%02X): discarding audio", st);
            P.StartPending = false;
            P.RetryBt = true;
            return;
        }
        S.Av = AvStarting;
    }
    // AvStarting / AvSuspending: STREAM_STARTED / STREAM_SUSPENDED carry on.
}

static void
PcmCheck(const int16_t *Pcm)
{
    uint32_t i, c;
    for (i = 0; i < LDACBT_ENC_LSU; i++) {
        for (c = 0; c < 2; c++) {
            int32_t step = (int32_t)Pcm[2 * i + c] - (int32_t)P.Prev[c];
            if (step < 0) step = -step;
            if (step > P.MaxStep) P.MaxStep = step;
            if (step > PCM_JUMP) P.Jumps++;
            P.Prev[c] = Pcm[2 * i + c];
        }
    }
}

// Send backlog (PCM still waiting in the FIFO), once the lead-in burst is out
// and the start has settled; feeds the auto lead and ABR.
static void
PumpMeasure(uint32_t Level)
{
    uint64_t now;

    if (!P.Bt || P.Silence || !P.Rate) {
        return;
    }
    now = NowTicks();
    if (now - P.Start >= TICKS_PER_MS * LEAD_SETTLE_MS) {
        uint32_t ms = (uint32_t)((uint64_t)Level * 1000 / P.Rate);
        P.Measured = true;
        // A stall ABR is already answering by lowering the bitrate doesn't
        // raise the next lead: only backlog at the top bitrate (or without ABR) counts.
        if (!P.Tx.Abr || S.Abr.Level == 0) {
            P.LagMax = max(P.LagMax, Level);
        }
        P.AbrLag  = max(P.AbrLag, Level);
        P.RLagMax = max(P.RLagMax, Level);
        if (!P.LagWarned && ms + 10 >= LeadNow()) {
            P.LagWarned = true;
            LOG("send backlog %lu ms reached the %lu ms lead-in: the headset may have run dry", ms, LeadNow());
        }
    }
    if (P.Tx.Abr) {
        AbrStep(now);
    }
}

static void
PumpReport(void)
{
    uint64_t now = NowTicks();
    uint32_t over = FifoOverflows(S.Fifo);
    uint32_t lagMs = (uint32_t)((uint64_t)P.RLagMax * 1000 / (P.Rate ? P.Rate : 1));
    bool verbose = now - P.Start < TICKS_PER_SEC * STATS_VERBOSE_S;
    bool log = verbose || now >= P.StatsLogAt || P.Tx.MaxGapUs >= STATS_GAP_US || lagMs * 2 >= LeadNow() ||
               over != P.StatsOverflows;

    if (P.Bt && TxReport(&P.Tx, P.Start, P.Jumps, P.MaxStep, log)) {
        char rssi[16] = "?";
        if (g_LastRssi != 127) {
            snprintf(rssi, sizeof(rssi), "%d", g_LastRssi);
        }
        if (log) LOG("     FIFO %lu-%lu frames queued, %lu dropped, backlog max %lu ms, lead-in %lu ms, RSSI %s",
            P.FifoMin == MAXDWORD ? 0 : P.FifoMin, P.FifoMax, FifoOverflows(S.Fifo),
            (uint32_t)((uint64_t)P.RLagMax * 1000 / (P.Rate ? P.Rate : 1)), LeadNow(), rssi);
        if (log) {
            if (!verbose && !P.StatsLogAt) {
                LOG("     (stats every %u s from now on, and whenever a gap, backlog or drop stands out)",
                    STATS_EVERY_S);
            }
            P.StatsLogAt = verbose ? 0 : now + TICKS_PER_SEC * STATS_EVERY_S;
            P.StatsOverflows = over;
        }
        S.StatBacklogMs = lagMs;
        S.StatsSeq++;
        SourcePublish();
        if (g_AclHandle != 0xFFFF) {
            gap_read_rssi(g_AclHandle);     // shown in the next report
        }
        P.RLagMax = 0;
        P.Jumps = 0;
        P.MaxStep = 0;
        P.FifoMin = MAXDWORD;
        P.FifoMax = 0;
    }
}

static bool
HaveFrame(void)
{
    // Exactly when NextPcm has a block, or OnCanSend would ask for its turn for ever.
    return P.Silence || StretchPending(&P.Stretch) >= LDACBT_ENC_LSU || FifoLevel(S.Fifo) >= LDACBT_ENC_LSU;
}

// Latency cap (the driver's sends blocked, so it never needed one). Past
// BACKLOG_CAP_MS of unsent audio the headset has surely run dry: sending the
// stale audio after the stall would only leave that much extra delay in the
// headset for good. Drop the oldest, keep the lead-in's worth, so playback
// comes back on time.
static void
PumpCapBacklog(uint32_t Level)
{
    uint32_t capMs = g_Set.LowLatency ? LOW_LATENCY_CAP_MS : BACKLOG_CAP_MS;
    uint32_t cap = P.Rate * max(capMs, P.LeadMs + 100) / 1000 + P.Extra, keep = P.Rate * P.LeadMs / 1000 + P.Extra;
    uint64_t now;

    if (!P.Bt || !P.Rate || Level <= cap) {
        return;
    }
    FifoTrim(S.Fifo, keep);
    P.CapDroppedFrames += Level - keep;
    now = NowTicks();
    if (now - P.CapLoggedAt >= TICKS_PER_SEC) {
        LOG("send backlog over %u ms (radio stall): dropped %lu ms of stale audio to stay on time",
            cap * 1000 / P.Rate, (uint32_t)((uint64_t)P.CapDroppedFrames * 1000 / P.Rate));
        P.CapDroppedFrames = 0;
        P.CapLoggedAt = now;
    }
    {
        STATUS *st = StatusLock();
        st->StallDrops++;
        st->StallDropAt = now;
        StatusUnlock(false);
    }
    // A fixed LDAC bitrate is the user's choice and stays put, but say why it
    // keeps dropping: the radio isn't getting that much through right now.
    P.CapDropAt[P.CapDrops++ % FIXED_WARN_DROPS] = now;
    if (S.AvCodec == A2DP_CODEC_VENDOR && !P.Tx.Abr && !P.FixedWarned && P.CapDrops >= FIXED_WARN_DROPS &&
        now - P.CapDropAt[P.CapDrops % FIXED_WARN_DROPS] <= TICKS_PER_SEC * FIXED_WARN_S) {
        P.FixedWarned = true;
        LOG("LDAC is fixed at %s (%s), so it can't step down: %u radio stalls in %u s. "
            "The radio isn't getting %s through right now (2.4 GHz Wi-Fi?); Adaptive would lower the bitrate "
            "until it does", EqmidName(S.LdacEqmid), g_Set.LowLatency ? "low latency" : "the Bitrate setting",
            (uint32_t)FIXED_WARN_DROPS,
            (uint32_t)((now - P.CapDropAt[P.CapDrops % FIXED_WARN_DROPS]) / TICKS_PER_SEC) + 1,
            EqmidName(S.LdacEqmid));
    }
}

// Packets of ours the controller holds (sent, not yet completed). The AX201
// has 4 ACL buffers; BTstack would fill them all, and after any hiccup the
// headset then gets a back-to-back burst. The driver's sends were synchronous
// (about one in flight) and the H1 never stalled like this under it.
static int g_AclTotal;     // most free slots ever seen = the controller's buffer count

static int
InFlight(void)
{
    int free;
    if (g_AclHandle == 0xFFFF) {
        return 0;
    }
    free = hci_number_free_acl_slots_for_handle(g_AclHandle);
    if (free > g_AclTotal) {
        g_AclTotal = free;
    }
    return g_AclTotal - free;
}

// The H1 now and then stops acknowledging, with a strong signal. Mostly for
// about 160 ms, and then all is well by itself. Sometimes it goes on until the
// controller gives the stuck packet up: --flush, 500 ms, a hole the headset's
// buffer can't cover. So once nothing at all has got through for longer than the
// short kind, have the controller drop what it holds (some 20 ms of audio), once.
// A shorter flush timeout instead isn't an option: when the radio is just slow,
// it throws away packets that would have arrived, and it never recovers.
#define HANG_MS       190
#define HANG_EVERY_MS 2000
static uint64_t g_LastDone;         // the controller last reported a packet delivered
static uint64_t g_LastRelease;

static void
HangRelease(void)
{
    uint64_t now = NowTicks(), since = max(g_LastDone, P.Start);
    bool fake = g_Set.FakeHangSeconds && now - max(g_LastRelease, P.Start) > TICKS_PER_SEC * g_Set.FakeHangSeconds;
    int held = InFlight();
    if (!held) {
        g_LastDone = now;           // nothing to wait for
        return;
    }
    if (!P.Bt || g_AclHandle == 0xFFFF || !g_Set.FlushMs || now - g_LastRelease < TICKS_PER_MS * HANG_EVERY_MS ||
        (now - since < TICKS_PER_MS * HANG_MS && !fake) || AbrVeryWeak(&S.Abr) ||
        !hci_can_send_command_packet_now()) {
        return;
    }
    g_LastRelease = now;
    LOG("nothing delivered for %llu ms (RSSI %d): dropping the %d packets the controller is stuck on%s",
        (now - since) / TICKS_PER_MS, g_LastRssi, held, fake ? " (--fake-hang)" : "");
    hci_send_cmd(&hci_flush, g_AclHandle);
}

// main.c: HCI Number Of Completed Packets.
void
SourceOnPacketsCompleted(void)
{
    g_LastDone = NowTicks();
    if (P.WaitCompletion) {
        P.WaitCompletion = false;
        RequestCanSend();
    }
}

static bool
Feed(uint32_t Frames)
{
    int16_t pcm[LDACBT_ENC_LSU * 2];
    if (Frames > LDACBT_ENC_LSU || !FifoPop(S.Fifo, pcm, Frames)) {
        return false;
    }
    StretchPut(&P.Stretch, pcm, Frames);
    return true;
}

// The next block to encode. At the edge of range this is where the headset's
// buffer grows: every so often a few milliseconds are repeated, so more goes out
// than the capture brings in. Once the signal is back they're skipped again.
static bool
NextPcm(int16_t *Pcm, uint32_t Level)
{
    uint32_t have = StretchPending(&P.Stretch), n;
    uint64_t now;

    if (have < LDACBT_ENC_LSU) {
        uint64_t due;
        bool weak = WeakLeadAllowed() && AbrVeryWeak(&S.Abr), grow, shrink;
        uint32_t target = P.LeadMs < WEAK_LEAD_MS ? P.Rate * (WEAK_LEAD_MS - P.LeadMs) / 1000 : 0;

        if (!Feed(LDACBT_ENC_LSU)) {
            return false;
        }
        now = NowTicks();
        if (weak) {
            P.StrongAt = 0;
        } else if (!P.StrongAt) {
            P.StrongAt = now;
        }
        due = P.SpliceNext;
        // Growing needs room on the air: not while a backlog is waiting.
        grow = weak && P.Extra < target && now >= due && Level < P.Rate / 25;
        shrink = !weak && P.Extra && now >= due && now - P.StrongAt >= TICKS_PER_MS * WEAK_BACK_MS &&
                 Level >= P.Rate / 125 && Level < P.Rate / 25;
        if (grow) {
            n = StretchGrow(&P.Stretch, ++P.SpliceTries >= WEAK_FORCE_TRIES);
            if (n) {
                if (!P.Growing) {
                    LOG("very weak signal (RSSI %d): growing the headset's buffer from %lu to %u ms", g_LastRssi,
                        LeadNow(), WEAK_LEAD_MS);
                }
                P.Growing = true;
                P.Extra += n;
                P.SpliceTries = 0;
                P.SpliceNext = now + TICKS_PER_MS * WEAK_GROW_EVERY_MS;
                if (P.Extra >= target) {
                    LOG("headset's buffer grown to %lu ms", LeadNow());
                }
            }
        } else if (shrink) {
            // Skipping needs to see ahead: take what this capture period brought.
            while (StretchPending(&P.Stretch) < P.Rate / 80 && Feed(LDACBT_ENC_LSU)) { }
            n = StretchShrink(&P.Stretch, ++P.SpliceTries >= WEAK_FORCE_TRIES);
            if (n) {
                if (P.Growing) {
                    LOG("signal is back (RSSI %d): shrinking the headset's buffer from %lu ms", g_LastRssi, LeadNow());
                }
                P.Growing = false;
                P.Extra -= min(n, P.Extra);
                P.SpliceTries = 0;
                P.SpliceNext = now + TICKS_PER_MS * WEAK_SHRINK_EVERY_MS;
                if (!P.Extra) {
                    LOG("headset's buffer back to %lu ms", P.LeadMs);
                }
            }
        }
    }
    return StretchTake(&P.Stretch, Pcm);
}

// CAN_SEND_MEDIA_PACKET_NOW: encode until one media packet went out.
static void
OnCanSend(void)
{
    int16_t pcm[LDACBT_ENC_LSU * 2];
    bool sent = false;

    P.CanSendRequested = false;
    if (!P.Bt || S.Av != AvStreaming) {
        return;
    }
    if (g_Set.MaxInFlight && InFlight() >= (int)g_Set.MaxInFlight) {
        P.WaitCompletion = true;        // SourceOnPacketsCompleted asks again
        return;
    }
    if (TxPending(&P.Tx) && !TxAacSend(&P.Tx, &sent)) {
        LOG("%s send path failed: discarding audio until the next start", CodecName());
        PumpStopBt(false);
        P.RetryBt = P.Active;
        Relink("send path failed");
        return;
    }
    while (!sent) {
        uint32_t level = FifoLevel(S.Fifo);
        PumpMeasure(level);
        PumpCapBacklog(level);
        if (P.Silence) {
            memset(pcm, 0, sizeof(pcm));
            P.Silence -= LDACBT_ENC_LSU;
        } else if (NextPcm(pcm, level)) {
            PcmCheck(pcm);
        } else {
            break;
        }
        if (!TxPush(&P.Tx, pcm, &sent)) {
            LOG("%s send path failed: discarding audio until the next start", CodecName());
            PumpStopBt(false);
            P.RetryBt = P.Active;
            Relink("send path failed");
            return;
        }
    }
    PumpReport();
    if (P.Bt && (HaveFrame() || TxPending(&P.Tx))) {
        RequestCanSend();
    }
}

// One pass of the driver's sender loop: follow the capture run state, keep
// the send request going, discard audio when there's no link.
static void
SenderPass(void)
{
    bool active;
    uint32_t gen, rate, level;

    if (S.Shutdown) {
        FifoTrim(S.Fifo, 0);
        return;
    }
    FifoState(S.Fifo, &active, &gen, &rate);
    if (active && (!P.Active || P.Generation != gen)) {
        PumpStart(gen, rate);
    } else if (active && P.Active && !P.Bt && !P.StartPending && P.RetryBt && StreamUsable()) {
        LOG("headset connected during playback: starting the stream");
        PumpStart(gen, rate);
    }

    if (P.Active) {
        if (P.Bt) {
            HangRelease();
            level = FifoLevel(S.Fifo);
            P.FifoMin = min(P.FifoMin, level);
            P.FifoMax = max(P.FifoMax, level);
            // Measure here too, not only per sent packet: in a radio stall no
            // packet goes out, and ABR must still see the backlog grow.
            PumpMeasure(level);
            PumpCapBacklog(level);
            if (HaveFrame() || TxPending(&P.Tx)) {
                RequestCanSend();
            }
            PumpReport();
        } else if (P.StartPending) {
            FifoTrim(S.Fifo, P.Rate * P.LeadMs / 1000);   // keep the newest lead's worth
        } else {
            FifoTrim(S.Fifo, 0);                          // no link: the audio goes nowhere
        }
    }

    if (P.Active && !active) {
        // Paused: keep the headset's stream started for WarmSeconds (sending
        // nothing), then SUSPEND it (housekeeping timer).
        LeadAdapt();
        P.Active = false;
        P.RetryBt = false;
        if (P.Bt) {
            // Send what's left first? It's at most a capture period: drop it.
            PumpStopBt(false);
        }
        P.StartPending = false;
        if (g_Set.WarmSeconds && (S.Av == AvStreaming || S.Av == AvStarting)) {
            P.WarmUntil = NowTicks() + TICKS_PER_SEC * g_Set.WarmSeconds;
        } else {
            SuspendStream();
        }
    }
}

static void
WakeHandler(btstack_data_source_t *Ds, btstack_data_source_callback_type_t Type)
{
    UNUSED(Ds);
    UNUSED(Type);
    SenderPass();
}

// ---------------------------------------------------------------------------
// Connection management

static void
ConnectNow(void)
{
    uint8_t st;
    uint16_t cid = 0;

    if (S.Shutdown || S.UserOff || S.SigConnected || S.Connecting || S.NoHeadset) {
        return;
    }
    S.SawLdac = S.SawAac = S.SawSbc = false;
    st = a2dp_source_establish_stream(S.Remote, &cid);
    if (st == ERROR_CODE_SUCCESS) {
        S.Connecting = true;
        S.A2dpCid = cid;
        LOG("connecting to %s ...", bd_addr_to_str(S.Remote));
    } else {
        LOG("connect to %s couldn't start (status 0x%02X)", bd_addr_to_str(S.Remote), st);
        ScheduleReconnect(RECONNECT_FAST_MS);
    }
}

static void
ScheduleReconnect(uint32_t DelayMs)
{
    uint64_t now = NowTicks();
    if (!DelayMs) {
        DelayMs = 200;
    }
    S.ReconnectAt = now + TICKS_PER_MS * DelayMs;
}

static uint32_t
NextRetryDelay(void)
{
    uint64_t gone = NowTicks() - S.LostAt;
    return gone < TICKS_PER_SEC * RECONNECT_FAST_FOR_S ? RECONNECT_FAST_MS :
           gone < TICKS_PER_SEC * RECONNECT_IDLE_AFTER_S ? RECONNECT_SLOW_MS : RECONNECT_IDLE_MS;
}

// The link dropped (headset off / out of range): release everything and connect again.
static void
HandleLinkLost(void)
{
    bool relink = S.Relinking;

    if (S.UserOff) {
        LOG("headset disconnected (%s)", S.Asleep ? "the PC goes to sleep" : "turned off in the tray");
    } else if (!relink) {
        LOG("headset link lost; reconnecting");
    }
    S.Reconnects += !S.UserOff;
    S.Relinking = false;
    P.RetryBt = P.Active;       // still playing: pick the stream up again after the reconnect
    if (P.Bt) {
        TxClose(&P.Tx);
        P.Bt = false;
    }
    P.StartPending = false;
    P.CanSendRequested = false;
    P.WaitCompletion = false;
    P.WarmUntil = 0;
    S.Av = AvIdle;
    S.SigConnected = false;
    S.Connecting = false;
    S.A2dpCid = 0;
    if (!relink) {
        S.Refused = 0;
    }
    S.LostAt = NowTicks();
    AbrLinkLost(&S.Abr);
    if (!relink && g_Set.DefaultSwitch && !S.UserOff) {
        // A quick reconnect shouldn't bounce the apps to the speakers and back.
        S.RestoreDefaultAt = S.LostAt + TICKS_PER_SEC * DEFAULT_RESTORE_S;
    }
    AvrcpOnA2dpDisconnected();
    if (!S.UserOff) {
        ScheduleReconnect(relink ? 300 : 1000);
    }
    SourcePublish();
}

static void
Housekeep(btstack_timer_source_t *T)
{
    uint64_t now = NowTicks();

    if (S.Shutdown) {
        return;
    }
    if (!P.Active && P.WarmUntil && now >= P.WarmUntil) {
        P.WarmUntil = 0;
        if (S.Av == AvStreaming) {
            LOG("stream idle for %lu s: suspending it", g_Set.WarmSeconds);
            SuspendStream();
        }
    }
    if (S.RestoreDefaultAt && now >= S.RestoreDefaultAt) {
        S.RestoreDefaultAt = 0;
        if (!S.SigConnected) {
            LOG("headset gone for %u s", DEFAULT_RESTORE_S);
            CaptureSetAsDefault(false);
        }
    }
    DevicesHousekeep();
    // Turned off: closing A2DP, AVRCP and HFP leaves the ACL up (BTstack checks
    // for an idle ACL only once, 10 s after it opens, and RFCOMM keeps its
    // L2CAP channel a minute), so the headset would stay tied to us. Close it.
    if (S.UserOff && g_AclHandle != 0xFFFF) {
        if (!S.DropAclAt) {
            S.DropAclAt = now + TICKS_PER_MS * (S.Asleep ? SLEEP_ACL_GRACE_MS : OFF_ACL_GRACE_MS);
        } else if (now >= S.DropAclAt) {
            LOG("%s: closing the link to the headset", S.Asleep ? "going to sleep" : "turned off");
            gap_disconnect(g_AclHandle);
            S.DropAclAt = now + TICKS_PER_SEC * 3;     // again, should it still be up then
        }
    } else {
        S.DropAclAt = 0;
    }
    if (S.Asleep) {
        if (!S.SigConnected && g_AclHandle == 0xFFFF) {
            EngineSlept();
        }
        // Still running: the sleep was called off and nobody said so.
        if (++S.AsleepTicks > SLEEP_GIVE_UP_MS / HOUSEKEEP_MS) {
            SourceWake();
        }
    }
    // Paging the headset waits while a headset search has the radio.
    if (!S.SigConnected && !S.Connecting && S.ReconnectAt && now >= S.ReconnectAt && !DevicesBusy()) {
        S.ReconnectAt = 0;
        ConnectNow();
    }
    // A can-send-now request that never came back (shouldn't happen): ask again.
    if (P.Bt && (P.CanSendRequested || P.WaitCompletion) && S.Av == AvStreaming && P.Tx.LastSend &&
        now - P.Tx.LastSend > 500 * TICKS_PER_MS && HaveFrame()) {
        uint64_t stallMs = (now - P.Tx.LastSend) / TICKS_PER_MS;
        // Once at 0.5 s, then every 2 s: free controller ACL slots tells a radio
        // stall (0 free: the controller can't deliver what it has) from a host one.
        if (stallMs < 600 || (stallMs / HOUSEKEEP_MS) % 20 == 0) {
            LOG("no packet out for %llu ms with audio queued: controller ACL slots free %d, "
                "host buffer %s, RSSI %d", stallMs,
                g_AclHandle != 0xFFFF ? hci_number_free_acl_slots_for_handle(g_AclHandle) : -1,
                hci_is_packet_buffer_reserved() ? "busy" : "free", g_LastRssi);
        }
        P.CanSendRequested = false;
        RequestCanSend();
        // Stall watchdog. The H1 sometimes stops taking packets for 10-20 s
        // with a strong signal (seen 2026-11-29), and once the link finally
        // times out it reconnects within half a second. Dropping the link
        // ourselves cuts that silence short.
        if (stallMs >= STALL_RELINK_MS && !S.Relinking && g_AclHandle != 0xFFFF) {
            LOG("no packet out for %llu ms: dropping the link to reconnect (the headset normally answers at once)",
                stallMs);
            S.Relinking = true;
            P.RetryBt = P.Active;
            gap_disconnect(g_AclHandle);
        }
    }
    // Signal strength for the tray while connected but idle (PumpReport reads
    // it while streaming).
    if (!P.Bt && S.SigConnected && g_AclHandle != 0xFFFF && (now / TICKS_PER_MS / HOUSEKEEP_MS) % 20 == 0) {
        gap_read_rssi(g_AclHandle);
    }
    // Range needs it sooner (AbrRssi, AbrVeryWeak). From here, never from OnCanSend: a command sent
    // between BTstack's go-ahead and our packet can cost the packet its slot
    // (send status 0x57, and the stream had to reconnect).
    if (P.Bt && g_AclHandle != 0xFFFF && now >= S.RssiNext) {
        S.RssiNext = now + TICKS_PER_MS * (ABR_RSSI_MS - HOUSEKEEP_MS / 2);
        gap_read_rssi(g_AclHandle);         // SourceOnRssi gets the answer
    }
    // Catch anything a missed wake would leave hanging.
    SenderPass();
    SourcePublish();
    btstack_run_loop_set_timer(T, HOUSEKEEP_MS);
    btstack_run_loop_add_timer(T);
}

// ---------------------------------------------------------------------------
// Codec discovery logging + LDAC selection

static void
DescribeSbc(uint8_t Seid, const uint8_t *Packet)
{
    uint8_t f = a2dp_subevent_signaling_media_codec_sbc_capability_get_sampling_frequency_bitmap(Packet);
    LOG("  SEID %u codec:", Seid);
    LOG("    SBC  freq:%s%s%s%s  bitpool %u-%u", (f & 0x8) ? " 16k" : "", (f & 0x4) ? " 32k" : "",
        (f & 0x2) ? " 44.1k" : "", (f & 0x1) ? " 48k" : "",
        a2dp_subevent_signaling_media_codec_sbc_capability_get_min_bitpool_value(Packet),
        a2dp_subevent_signaling_media_codec_sbc_capability_get_max_bitpool_value(Packet));
}

static void
OnOtherCapability(const uint8_t *Packet)
{
    uint8_t seid = a2dp_subevent_signaling_media_codec_other_capability_get_remote_seid(Packet);
    uint16_t len = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information_len(Packet);
    const uint8_t *p = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information(Packet);
    uint32_t vendor;
    uint16_t codec;

    LOG("  SEID %u codec:", seid);
    if (len < 6) {
        LOG("    vendor codec (short capability)");
        return;
    }
    vendor = little_endian_read_32(p, 0);
    codec = little_endian_read_16(p, 4);
    if (vendor == VENDOR_SONY && codec == CODEC_LDAC) {
        uint8_t fm = len >= 7 ? p[6] : 0, cm = len >= 8 ? p[7] : 0;
        LOG("    LDAC freq:%s%s%s%s%s%s  channels:%s%s%s",
            (fm & 0x20) ? " 44.1k" : "", (fm & 0x10) ? " 48k" : "", (fm & 0x08) ? " 88.2k" : "",
            (fm & 0x04) ? " 96k" : "", (fm & 0x02) ? " 176.4k" : "", (fm & 0x01) ? " 192k" : "",
            (cm & 0x04) ? " mono" : "", (cm & 0x02) ? " dual" : "", (cm & 0x01) ? " stereo" : "");
        S.SawLdac = true;
        S.LdacRemoteSeid = seid;
        S.LdacFreqMask = fm;
        S.LdacChannelMask = cm;
    } else if (vendor == VENDOR_APT && codec == CODEC_APTX) {
        LOG("    aptX");
    } else if (vendor == VENDOR_QUALCOMM && codec == CODEC_APTX_HD) {
        LOG("    aptX HD");
    } else if (vendor == VENDOR_QUALCOMM && codec == CODEC_APTX_ADAPT) {
        LOG("    aptX Adaptive");
    } else if (vendor == VENDOR_SAVITECH) {
        LOG("    LHDC family (codec id 0x%04X)", codec);
    } else {
        LOG("    unknown vendor codec: vendor 0x%08lX codec 0x%04X", vendor, codec);
    }
    LogHex("    raw: ", p, len);
}

static void
OnAacCapability(const uint8_t *Packet)
{
    uint8_t seid = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_remote_seid(Packet);
    uint8_t ob = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_object_type_bitmap(Packet);
    uint16_t fm = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_sampling_frequency_bitmap(Packet);
    uint8_t cm = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_channels_bitmap(Packet);
    uint32_t br = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_bit_rate(Packet);
    uint8_t vbr = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_vbr(Packet);

    // Object types (BTstack shifts them down one bit): 0x40 MPEG-2 LC, 0x20
    // MPEG-4 LC, 0x10 LTP, 0x08 scalable, 0x04 HE, 0x02 HE v2, 0x01 ELD v2.
    // Rates: bit 4 = 44.1 kHz, bit 3 = 48 kHz (BTstack's AAC table).
    LOG("  SEID %u codec:", seid);
    LOG("    AAC  objects:%s%s%s%s  freq:%s%s%s%s  channels:%s%s  bitrate %lu%s",
        (ob & 0x40) ? " MPEG-2 LC" : "", (ob & 0x20) ? " MPEG-4 LC" : "", (ob & 0x04) ? " HE" : "",
        (ob & 0x02) ? " HEv2" : "", (fm & 0x10) ? " 44.1k" : "", (fm & 0x08) ? " 48k" : "",
        (fm & 0x02) ? " 88.2k" : "", (fm & 0x01) ? " 96k" : "", (cm & 0x08) ? " mono" : "",
        (cm & 0x04) ? " stereo" : "", br, vbr ? ", VBR" : "");
    S.SawAac = true;
    S.AacRemoteSeid = seid;
    S.AacObjects = ob;
    S.AacFreqs = fm;
    S.AacChannels = cm;
    S.AacMaxBitrate = br;
}

// LDAC's sample rate (--ldac-rate): auto follows the output (88.2/96 kHz when
// it mixes at that), 96 asks Windows to convert to 96 kHz (88.2 for a 44.1
// kHz family output), 48 stays at 44.1/48. Every other codec gets the native
// 44.1/48 kHz.
static uint32_t
LdacWantRate(void)
{
    uint32_t mix = CaptureMixRate(), native = CaptureNativeRate(), hi = mix % 11025 == 0 ? 88200 : 96000, r;
    r = g_Set.LdacRate == LDAC_RATE_96 ? hi : g_Set.LdacRate == LDAC_RATE_48 ? native : mix >= 88200 ? hi : native;
    return r != native && CaptureRateFailed(r) ? native : r;
}

// ... and for this headset: the native rate if it doesn't take the high one.
static uint32_t
LdacRateFor(void)
{
    uint32_t r = LdacWantRate();
    return S.LdacFreqMask & LdacFreqBit(r) ? r : CaptureNativeRate();
}

// The stream is configured: the capture follows its rate (Windows converts).
static void
FollowRate(void)
{
    if (S.AvRate && S.AvRate != CaptureRate()) {
        LOG("capture: %lu Hz for the stream (now %lu Hz)", S.AvRate, CaptureRate());
    }
    if (S.AvRate) {
        CaptureSetRate(S.AvRate);
    }
}

// Why LDAC / AAC can't be used on this link (NULL: it can).
static const char *
LdacUnusable(uint32_t Rate)
{
    uint8_t bit = LdacFreqBit(Rate);
    if (!S.SawLdac) return "the headset doesn't offer it";
    if (g_Set.Codec != CODEC_PREF_LDAC) return "not the chosen codec";
    if (S.Refused & REFUSED_LDAC) return "the headset refused it on this link";
    if (!bit || !(S.LdacFreqMask & bit)) return "the headset can't do it at the capture rate";
    if (!(S.LdacChannelMask & LDACBT_CHANNEL_MODE_STEREO)) return "no stereo";
    return NULL;
}

static const char *
AacUnusable(uint32_t Rate)
{
    uint16_t bit = Rate == 44100 ? 0x10 : Rate == 48000 ? 0x08 : 0;
    if (!S.SawAac) return "the headset doesn't offer it";
    if (g_Set.Codec == CODEC_PREF_SBC) return "SBC is the chosen codec";
    if (S.Refused & REFUSED_AAC) return "the headset refused it on this link";
    if (!bit) return "the encoder only does 44.1 and 48 kHz";
    if (!(S.AacFreqs & bit)) return "the headset can't do it at the capture rate";
    if (!(S.AacChannels & 0x04)) return "no stereo";
    if (!(S.AacObjects & 0x60)) return "no AAC-LC";
    return NULL;
}

// All capabilities are in: configure the best codec we and the headset have
// (BTstack sends SET_CONFIGURATION right after this event).
static void
ChooseCodec(uint16_t Cid)
{
    uint32_t rate = CaptureNativeRate(), ldacRate = LdacRateFor();
    const char *noLdac = LdacUnusable(ldacRate), *noAac = AacUnusable(rate);
    uint8_t st;

    if (!noLdac) {
        rate = ldacRate;
        g_LdacCfg[6] = LdacFreqBit(rate);
        g_LdacCfg[7] = LDACBT_CHANNEL_MODE_STEREO;
        st = a2dp_source_set_config_other(Cid, S.LdacSeid, S.LdacRemoteSeid, g_LdacCfg, sizeof(g_LdacCfg));
        if (st == ERROR_CODE_SUCCESS) {
            LOG("choosing LDAC at %lu Hz", rate);
            return;
        }
        LOG("couldn't select LDAC (status 0x%02X)", st);
    } else if (S.SawLdac) {
        LOG("not using LDAC: %s (%lu Hz)", noLdac, ldacRate);
    }
    if (!noAac) {
        avdtp_configuration_mpeg_aac_t c;
        uint32_t want = AacSnapKbps(g_Set.AacKbps) * 1000;
        memset(&c, 0, sizeof(c));
        // MPEG-2 AAC LC is what every AAC sink must take; the bitstream is the same.
        c.object_type = (S.AacObjects & 0x40) ? AVDTP_AAC_MPEG2_LC : AVDTP_AAC_MPEG4_LC;
        c.sampling_frequency = rate;
        c.channels = 2;
        c.bit_rate = S.AacMaxBitrate && S.AacMaxBitrate < want ? S.AacMaxBitrate : want;
        c.vbr = 0;
        st = a2dp_source_set_config_mpeg_aac(Cid, S.AacSeid, S.AacRemoteSeid, &c);
        if (st == ERROR_CODE_SUCCESS) {
            LOG("choosing AAC (%s LC) at %lu Hz", c.object_type == AVDTP_AAC_MPEG2_LC ? "MPEG-2" : "MPEG-4", rate);
            return;
        }
        LOG("couldn't select AAC (status 0x%02X)", st);
    } else if (S.SawAac) {
        LOG("not using AAC: %s (%lu Hz)", noAac, rate);
    }
    if (S.SawSbc) {
        LOG("choosing SBC");
    }
}

// The codec a new link would end up with (SourceSetCodec).
static uint8_t
WouldChoose(void)
{
    return !LdacUnusable(LdacRateFor()) ? A2DP_CODEC_VENDOR : !AacUnusable(CaptureNativeRate()) ? A2DP_CODEC_AAC :
           A2DP_CODEC_SBC;
}

// ---------------------------------------------------------------------------
// A2DP events

static void
A2dpHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    bd_addr_t addr;
    uint8_t status, seid;
    uint16_t cid;
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET || hci_event_packet_get_type(Packet) != HCI_EVENT_A2DP_META) {
        return;
    }
    switch (hci_event_a2dp_meta_get_subevent_code(Packet)) {
    case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED:
        a2dp_subevent_signaling_connection_established_get_bd_addr(Packet, addr);
        cid = a2dp_subevent_signaling_connection_established_get_a2dp_cid(Packet);
        status = a2dp_subevent_signaling_connection_established_get_status(Packet);
        S.Connecting = false;
        if (status != ERROR_CODE_SUCCESS) {
            uint32_t d = NextRetryDelay();
            LOG("connect to %s failed (status 0x%02X%s); retrying in %lu s", bd_addr_to_str(addr), status,
                status == ERROR_CODE_PAGE_TIMEOUT ? ": headset off or out of range" : "", d / 1000);
            S.A2dpCid = 0;
            if (status == L2CAP_CONNECTION_RESPONSE_RESULT_REFUSED_SECURITY ||
                status == ERROR_CODE_AUTHENTICATION_FAILURE || status == ERROR_CODE_PIN_OR_KEY_MISSING) {
                // The headset no longer knows our link key (it was paired with
                // Windows since, same adapter address): forget it, so the next
                // attempt pairs afresh. That needs the headset in pairing mode.
                LOG("the headset refused our stored pairing (it has paired with Windows since): forgetting it. "
                    "Put the headset in pairing mode; the next attempt pairs again");
                gap_drop_link_key_for_bd_addr(addr);
                DevicesPublish();
            }
            ScheduleReconnect(d);
            break;
        }
        S.A2dpCid = cid;
        S.SigConnected = true;
        S.Av = AvConfiguring;
        if (bd_addr_cmp(addr, S.Remote)) {
            // Another headset (one we used before, reconnecting by itself, or
            // the one we just switched away from).
            LOG("%s connected, but the chosen headset is %s: disconnecting it", bd_addr_to_str(addr),
                bd_addr_to_str(S.Remote));
            S.Relinking = true;
            a2dp_source_disconnect(cid);
            break;
        }
        S.RestoreDefaultAt = 0;
        if (S.UserOff) {
            LOG("headset connected while turned off%s: disconnecting", S.Asleep ? " for the sleep" : " in the tray");
            a2dp_source_disconnect(cid);
            break;
        }
        if (g_Set.DefaultSwitch) {
            CaptureSetAsDefault(true);
        }
        LOG("AVDTP signaling connected to %s (a2dp cid 0x%02X)", bd_addr_to_str(addr), cid);
        LOG("codecs supported by the headset:");
        avdtp_set_preferred_sampling_frequency(S.SbcEp, CaptureNativeRate());   // BTstack's SBC pick
        AvrcpOnA2dpConnected(addr);
        HfpOnA2dpConnected(addr);
        FastPairOnA2dpConnected(addr);
        break;

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CAPABILITY: {
        uint8_t bp = a2dp_subevent_signaling_media_codec_sbc_capability_get_max_bitpool_value(Packet);
        if (!S.SawSbc) {
            S.SbcMaxBitpool = 0;        // fresh discovery
        }
        S.SawSbc = true;
        S.SbcMaxBitpool = max(S.SbcMaxBitpool, bp);
        DescribeSbc(a2dp_subevent_signaling_media_codec_sbc_capability_get_remote_seid(Packet), Packet);
        break;
    }

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CAPABILITY:
        OnOtherCapability(Packet);
        break;

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AAC_CAPABILITY:
        OnAacCapability(Packet);
        break;

    case A2DP_SUBEVENT_SIGNALING_DELAY_REPORTING_CAPABILITY:
        LOG("    (delay reporting supported)");
        break;

    case A2DP_SUBEVENT_SIGNALING_CAPABILITIES_COMPLETE:
        if (!S.SawLdac && !S.SawAac && !S.SawSbc) {
            LOG("headset has no LDAC, AAC or SBC endpoint");
        }
        ChooseCodec(a2dp_subevent_signaling_capabilities_complete_get_a2dp_cid(Packet));
        break;

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION: {
        uint8_t alloc = a2dp_subevent_signaling_media_codec_sbc_configuration_get_allocation_method(Packet);
        avdtp_channel_mode_t mode = (avdtp_channel_mode_t)
            a2dp_subevent_signaling_media_codec_sbc_configuration_get_channel_mode(Packet);
        S.AvCodec = A2DP_CODEC_SBC;
        S.AvSeid = a2dp_subevent_signaling_media_codec_sbc_configuration_get_local_seid(Packet);
        S.AvRate = a2dp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(Packet);
        S.SbcBlocks = a2dp_subevent_signaling_media_codec_sbc_configuration_get_block_length(Packet);
        S.SbcSubbands = a2dp_subevent_signaling_media_codec_sbc_configuration_get_subbands(Packet);
        S.SbcBitpool = a2dp_subevent_signaling_media_codec_sbc_configuration_get_max_bitpool_value(Packet);
        S.SbcMinBitpool = a2dp_subevent_signaling_media_codec_sbc_configuration_get_min_bitpool_value(Packet);
        if (!S.SbcMaxBitpool) {
            S.SbcMaxBitpool = S.SbcBitpool;     // it configured us without a discovery
        }
        S.SbcAlloc = (btstack_sbc_allocation_method_t)(alloc - 1);
        S.SbcMode = mode == AVDTP_CHANNEL_MODE_JOINT_STEREO ? SBC_CHANNEL_MODE_JOINT_STEREO :
                    mode == AVDTP_CHANNEL_MODE_STEREO ? SBC_CHANNEL_MODE_STEREO :
                    mode == AVDTP_CHANNEL_MODE_DUAL_CHANNEL ? SBC_CHANNEL_MODE_DUAL_CHANNEL : SBC_CHANNEL_MODE_MONO;
        LOG("SBC configured: %lu Hz, %s, %u blocks, %u subbands, bitpool %u-%u%s", S.AvRate,
            S.SbcMode == SBC_CHANNEL_MODE_JOINT_STEREO ? "joint stereo" : S.SbcMode == SBC_CHANNEL_MODE_STEREO ?
            "stereo" : "dual/mono", S.SbcBlocks, S.SbcSubbands,
            a2dp_subevent_signaling_media_codec_sbc_configuration_get_min_bitpool_value(Packet), S.SbcBitpool,
            (S.SawLdac || S.SawAac) && g_Set.Codec != CODEC_PREF_SBC ? " (LDAC/AAC weren't usable)" : "");
        FollowRate();
        break;
    }

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AAC_CONFIGURATION:
        S.AvCodec = A2DP_CODEC_AAC;
        S.AvSeid = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_local_seid(Packet);
        S.AvRate = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_sampling_frequency(Packet);
        S.AacBitrate = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_bit_rate(Packet);
        LOG("AAC configured: %lu Hz, %u channels, object type %u, bitrate %lu%s", S.AvRate,
            a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_num_channels(Packet),
            a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_object_type(Packet), S.AacBitrate,
            a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_vbr(Packet) ? ", VBR" : "");
        FollowRate();
        break;

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CONFIGURATION: {
        uint16_t len = a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information_len(Packet);
        const uint8_t *p = a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information(Packet);
        S.AvSeid = a2dp_subevent_signaling_media_codec_other_configuration_get_local_seid(Packet);
        S.AvCodec = A2DP_CODEC_VENDOR;
        S.AvRate = 0;
        if (len >= 8 && little_endian_read_32(p, 0) == VENDOR_SONY && little_endian_read_16(p, 4) == CODEC_LDAC) {
            S.AvRate = p[6] & 0x20 ? 44100 : p[6] & 0x10 ? 48000 : p[6] & 0x08 ? 88200 : p[6] & 0x04 ? 96000 : 0;
            LOG("LDAC configured: %lu Hz, channel mode 0x%02X", S.AvRate, p[7]);
            FollowRate();
        } else {
            LOG("unexpected vendor codec configuration");
            LogHex("  ", p, len);
        }
        break;
    }

    case A2DP_SUBEVENT_STREAM_ESTABLISHED:
        status = a2dp_subevent_stream_established_get_status(Packet);
        seid = a2dp_subevent_stream_established_get_local_seid(Packet);
        if (status != ERROR_CODE_SUCCESS && !S.SigConnected) {
            break;      // the signaling connect itself failed: its retry is already scheduled
        }
        if (status != ERROR_CODE_SUCCESS) {
            LOG("stream setup failed (status 0x%02X)", status);
            if (S.AvCodec != A2DP_CODEC_SBC && S.SawSbc) {
                S.Refused |= S.AvCodec == A2DP_CODEC_AAC ? REFUSED_AAC : REFUSED_LDAC;
                LOG("not using %s again on this link", CodecName());
            }
            S.Av = AvIdle;
            Relink("no usable stream");
            break;
        }
        S.AvSeid = seid;
        S.A2dpCid = a2dp_subevent_stream_established_get_a2dp_cid(Packet);
        S.Mtu = (uint16_t)(a2dp_max_media_payload_size(S.A2dpCid, seid) + RTP_HDR_LEN);
        S.Seq = 0;
        S.Timestamp = 0;
        S.StoppedSendingAt = 0;
        LOG("stream open: %s, local SEID %u, remote SEID %u, media MTU %u", CodecName(), seid,
            a2dp_subevent_stream_established_get_remote_seid(Packet), S.Mtu);
        if (S.AvCodec == A2DP_CODEC_VENDOR && (S.Mtu < LDAC_MIN_MTU || !S.AvRate)) {
            LOG("media channel MTU %u is below the %u LDAC needs (or bad config): falling back to SBC",
                S.Mtu, LDAC_MIN_MTU);
            S.Refused |= REFUSED_LDAC;
            S.Av = AvIdle;
            Relink("LDAC unusable");
            break;
        }
        S.Av = AvOpen;
        if (P.Active) {
            P.RetryBt = false;
            PumpStart(P.Generation, P.Rate);
        }
        break;

    case A2DP_SUBEVENT_STREAM_STARTED:
        LOG("START accepted");
        S.Av = AvStreaming;
        AvrcpSetPlaying(true);
        if (P.Active && P.StartPending) {
            PumpBegin();
        } else if (!P.Active) {
            // Paused while START was under way: stay started for WarmSeconds.
            P.WarmUntil = NowTicks() + TICKS_PER_SEC * g_Set.WarmSeconds;
            if (!g_Set.WarmSeconds) {
                SuspendStream();
            }
        }
        break;

    case A2DP_SUBEVENT_STREAM_SUSPENDED:
        LOG("SUSPEND accepted%s", a2dp_subevent_stream_suspended_get_local_seid(Packet) != S.AvSeid ? " (other SEID)" : "");
        S.Av = AvOpen;
        AvrcpSetPlaying(false);
        if (P.Bt) {
            // The headset suspended us (e.g. it took a call): stop sending,
            // start again with the next run or right away if still playing.
            PumpStopBt(false);
            P.RetryBt = P.Active;
        } else if (P.Active && P.StartPending) {
            // Our own SUSPEND crossed a new run: start again.
            uint8_t st = a2dp_source_start_stream(S.A2dpCid, S.AvSeid);
            if (st == ERROR_CODE_SUCCESS) {
                S.Av = AvStarting;
            } else {
                P.StartPending = false;
                P.RetryBt = true;
            }
        }
        break;

    case A2DP_SUBEVENT_STREAM_RELEASED:
        LOG("stream released by the headset");
        if (P.Bt) {
            TxClose(&P.Tx);
            P.Bt = false;
        }
        P.StartPending = false;
        P.CanSendRequested = false;
    P.WaitCompletion = false;
        P.RetryBt = P.Active;
        S.Av = AvIdle;
        AvrcpSetPlaying(false);
        if (!S.Shutdown && !S.UserOff && S.SigConnected) {
            Relink("stream closed");
        }
        break;

    case A2DP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW:
        OnCanSend();
        break;

    case A2DP_SUBEVENT_SIGNALING_DELAY_REPORT:
        LOG("headset delay report: %u.%u ms",
            a2dp_subevent_signaling_delay_report_get_delay_100us(Packet) / 10,
            a2dp_subevent_signaling_delay_report_get_delay_100us(Packet) % 10);
        break;

    case A2DP_SUBEVENT_COMMAND_REJECTED:
        LOG("headset rejected AVDTP signal 0x%02X", a2dp_subevent_command_rejected_get_signal_identifier(Packet));
        if (S.Av == AvStarting) {
            S.Av = AvOpen;
            P.StartPending = false;
            P.RetryBt = P.Active;
            Relink("START rejected");
        } else if (S.Av == AvSuspending) {
            S.Av = AvStreaming;
        }
        break;

    case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED:
        LOG("AVDTP signaling released");
        if (S.Shutdown) {
            S.SigConnected = false;
            S.Av = AvIdle;
            if (S.ShutdownDone) {
                void (*done)(void) = S.ShutdownDone;
                S.ShutdownDone = NULL;
                done();
            }
            break;
        }
        HandleLinkLost();
        break;

    default:
        break;
    }
}

// ---------------------------------------------------------------------------

static void
ShutdownTimeout(btstack_timer_source_t *T)
{
    UNUSED(T);
    if (S.ShutdownDone) {
        void (*done)(void) = S.ShutdownDone;
        LOG("headset didn't confirm the disconnect in time; powering off anyway");
        S.ShutdownDone = NULL;
        done();
    }
}

void
SourceShutdown(void (*Done)(void))
{
    static btstack_timer_source_t t;

    S.Shutdown = true;
    if (P.Bt) {
        PumpStopBt(false);
    }
    P.Active = false;
    btstack_run_loop_remove_timer(&S.Housekeep);
    if (!S.SigConnected || !S.A2dpCid) {
        Done();
        return;
    }
    S.ShutdownDone = Done;
    SuspendStream();
    HfpDisconnect();
    FastPairDisconnect();
    AvrcpDisconnect();
    a2dp_source_disconnect(S.A2dpCid);
    btstack_run_loop_set_timer_handler(&t, ShutdownTimeout);
    btstack_run_loop_set_timer(&t, SHUTDOWN_WAIT_MS);
    btstack_run_loop_add_timer(&t);
}

bool
SourceConnected(void)
{
    return S.SigConnected;
}

// Also true while turned off: a disconnect we asked for must go through.
bool
SourceRelinking(void)
{
    return S.Relinking || S.UserOff;
}

// ---------------------------------------------------------------------------
// Tray commands and status

void
SourcePublish(void)
{
    STATUS *st;
    LINK_STATE state = S.Shutdown ? LinkStopping : !S.Started ? LinkStarting : ((S.UserOff && !S.Asleep) || S.NoHeadset) && !S.SigConnected ? LinkOff :
                       !S.SigConnected || S.Av == AvIdle || S.Av == AvConfiguring ? LinkConnecting :
                       P.Bt ? LinkStreaming : LinkConnected;
    uint64_t now = NowTicks();
    bool notify;

    {
        // Idle power: capture polls slowly without a headset, and the 1 ms
        // system timer resolution is only held while streaming.
        static int linked = -1, fine = 0;
        int l = state == LinkStreaming || state == LinkConnected, f = state == LinkStreaming;
        if (l != linked) {
            CaptureSetLinked(l != 0);
            linked = l;
        }
        if (f != fine) {
            if (f) {
                timeBeginPeriod(1);
            } else {
                timeEndPeriod(1);
            }
            fine = f;
        }
    }
    st = StatusLock();
    notify = state != st->State || st->StatsSeq != S.StatsSeq || now - S.PublishedAt >= TICKS_PER_SEC;
    if (!notify) {
        // The tray only reads the status when told to: the rest of this (10x a
        // second from Housekeep) would be formatting nobody looks at.
        StatusUnlock(false);
        return;
    }
    if (state != LinkStreaming) {
        st->StreamingSince = 0;
    } else if (!st->StreamingSince) {
        st->StreamingSince = P.Start ? P.Start : now;
    }
    st->State = state;
    snprintf(st->Codec, sizeof(st->Codec), "%s", S.SigConnected && S.Av != AvIdle ? CodecName() : "");
    st->Abr = P.Bt && P.Tx.Abr;
    st->Rate = S.AvRate;
    if (S.AvCodec == A2DP_CODEC_VENDOR) {
        snprintf(st->Bitrate, sizeof(st->Bitrate), "%s", EqmidName(S.LdacEqmid));
    } else if (S.AvCodec == A2DP_CODEC_AAC) {
        snprintf(st->Bitrate, sizeof(st->Bitrate), "%luk", P.Bt ? AacKbps(P.Tx.Aac) : AacLinkKbps());
    } else if (P.Bt) {
        snprintf(st->Bitrate, sizeof(st->Bitrate), "%dk", TxBitrateKbps(&P.Tx));
    } else {
        st->Bitrate[0] = 0;
    }
    st->StatsSeq = S.StatsSeq;
    st->PktPerSec = state == LinkStreaming ? S.StatPkts : 0;
    st->AirKbps = state == LinkStreaming ? S.StatAirKbps : 0;
    st->BacklogMs = S.StatBacklogMs;
    st->LeadMs = LeadNow();
    st->Rssi = g_LastRssi;
    st->HeadsetVolume = S.SigConnected ? AvrcpHeadsetVolume() : -1;
    st->Reconnects = S.Reconnects;
    // Fast Pair first: it's what Android shows (the H1's HFP report says 0).
    st->Battery = FastPairBattery() >= 0 ? FastPairBattery() : HfpBattery();
    st->LowLatency = g_Set.LowLatency;
    st->AacMaxKbps = S.AacMaxBitrate / 1000;
    st->SbcMaxKbps = S.SbcMaxBitpool ? SbcJointKbps(min(S.SbcMaxBitpool, SBC_BITPOOL_MAX), 48000) : 0;
    st->SbcHeadsetMax = S.SbcMaxBitpool && S.SbcMaxBitpool <= SBC_BITPOOL_MAX;

    {
        link_key_t key;
        link_key_type_t type;
        st->HeadsetPaired = gap_get_link_key_for_bd_addr(S.Remote, key, &type);
    }
    snprintf(st->HeadsetAddr, sizeof(st->HeadsetAddr), "%s", bd_addr_to_str(S.Remote));
    if (state != LinkError) {
        st->Message[0] = 0;
    }
    StatusUnlock(notify);
    if (notify) {
        S.PublishedAt = now;
    }
}

void
SourceSetEnabled(bool On)
{
    if (S.Shutdown || On == !S.UserOff) {
        return;
    }
    S.UserOff = !On;
    if (On) {
        LOG("turned on in the tray: connecting");
        gap_connectable_control(1);
        S.LostAt = NowTicks();
    AbrLinkLost(&S.Abr);
        ScheduleReconnect(0);
    } else {
        LOG("turned off in the tray: disconnecting the headset");
        gap_connectable_control(0);
        S.ReconnectAt = 0;
        S.RestoreDefaultAt = 0;
        CaptureSetAsDefault(false);
        HfpDisconnect();
        FastPairDisconnect();
        if (S.SigConnected && S.A2dpCid) {
            PumpStopBt(true);
            AvrcpDisconnect();
            a2dp_source_disconnect(S.A2dpCid);
        }
    }
    SourcePublish();
}

// The PC goes to sleep. The adapter keeps its power and would hold the link:
// the headset stays awake for nothing, and tied to us. The default output
// stays as it is, for the reconnect. EngineSlept() once the link is closed.
void
SourceSleep(void)
{
    if (S.Shutdown || S.UserOff) {
        EngineSlept();
        return;
    }
    S.Asleep = S.UserOff = true;
    S.AsleepTicks = 0;
    gap_connectable_control(0);
    S.ReconnectAt = 0;
    HfpDisconnect();
    FastPairDisconnect();
    if (S.SigConnected && S.A2dpCid) {
        LOG("disconnecting the headset for the sleep");
        PumpStopBt(true);
        AvrcpDisconnect();
        a2dp_source_disconnect(S.A2dpCid);
    } else if (g_AclHandle == 0xFFFF) {
        EngineSlept();
    }
}

// Awake again: look for the headset often, however long it has been gone.
void
SourceWake(void)
{
    if (S.Shutdown || (S.UserOff && !S.Asleep)) {
        return;
    }
    if (S.Asleep) {
        S.Asleep = S.UserOff = false;
        gap_connectable_control(1);
        if (g_Set.DefaultSwitch) {
            S.RestoreDefaultAt = NowTicks() + TICKS_PER_SEC * DEFAULT_RESTORE_S;
        }
    }
    if (S.SigConnected) {
        S.RestoreDefaultAt = 0;
        return;
    }
    S.LostAt = NowTicks();
    AbrLinkLost(&S.Abr);
    if (!S.Connecting) {
        ScheduleReconnect(0);
    }
    SourcePublish();
}

void
SourceSetQuality(uint32_t Quality)
{
    if (Quality > LDAC_QUALITY_AUTO || Quality == g_Set.LdacQuality) {
        return;
    }
    g_Set.LdacQuality = Quality;
    LOG("LDAC quality set to %s", Quality == LDAC_QUALITY_AUTO ? "auto (ABR)" : EqmidName((int)Quality));
    S.LdacEqmid = Quality == LDAC_QUALITY_AUTO ? LDACBT_EQMID_HQ : (int)Quality;
    if (P.Bt && P.Active && S.AvCodec == A2DP_CODEC_VENDOR && S.Av == AvStreaming) {
        PumpStart(P.Generation, P.Rate);    // fresh encoder at the new bitrate, same stream
    }
    SourcePublish();
}

void
SourceSetCodec(uint32_t Codec)
{
    bool known = S.SawLdac || S.SawAac || S.SawSbc;    // we read the headset's capabilities on this link

    if (Codec > CODEC_PREF_SBC || Codec == g_Set.Codec) {
        return;
    }
    g_Set.Codec = Codec;
    S.Refused = 0;
    LOG("codec set to %s", Codec == CODEC_PREF_SBC ? "SBC only" : Codec == CODEC_PREF_AAC ?
        "AAC when the headset offers it" : "LDAC when the headset offers it, else AAC");
    // The headset connected to us (no capabilities read): reconnect unless
    // the codec it chose is still allowed.
    if (S.SigConnected && !S.UserOff && (known ? WouldChoose() != S.AvCodec :
        (Codec == CODEC_PREF_SBC ? S.AvCodec != A2DP_CODEC_SBC : S.AvCodec != A2DP_CODEC_VENDOR))) {
        P.RetryBt = P.Active;
        Relink("codec changed");
    }
}

void
SourceSetLdacRate(uint32_t Rate)
{
    if (Rate > LDAC_RATE_48 || Rate == g_Set.LdacRate) {
        return;
    }
    g_Set.LdacRate = Rate;
    LOG("LDAC sample rate set to %s (now %lu Hz)", Rate == LDAC_RATE_96 ? "88.2/96 kHz" : Rate == LDAC_RATE_48 ?
        "44.1/48 kHz" : "auto (the output's rate)", LdacWantRate());
    if (S.SigConnected && !S.UserOff && S.AvCodec == A2DP_CODEC_VENDOR && S.SawLdac && LdacRateFor() != S.AvRate) {
        P.RetryBt = P.Active;
        Relink("LDAC sample rate changed");
    }
}

// Low-latency mode on/off. While streaming, the stream is suspended and
// started again: a fresh START also empties the headset's own buffer, so the
// new lead-in is what the headset holds.
// The stream starts over (SUSPEND, START), and with it the headset's buffer.
static void
RestartStream(void)
{
    if (P.Bt && P.Active && S.Av == AvStreaming) {
        PumpStopBt(true);
        P.RetryBt = true;       // SenderPass starts it again once SUSPEND is through
    }
    SourcePublish();
}

void
SourceSetAdaptive(bool On)
{
    if (On == g_Set.Adaptive) {
        return;
    }
    g_Set.Adaptive = On;
    LOG("adaptive bitrate %s", On ? "on" : "off");
    if (On) {
        S.LdacEqmid = LDACBT_EQMID_HQ;      // from the top
    }
    if (P.Bt && P.Active && S.Av == AvStreaming) {
        PumpStart(P.Generation, P.Rate);    // fresh encoder, same stream
    }
    SourcePublish();
}

void
SourceSetLead(uint32_t Ms)
{
    if (Ms) {
        Ms = min(max(Ms, LEAD_FIXED_MIN_MS), LEAD_FIXED_MAX_MS);
    }
    if (Ms == g_Set.LeadMs) {
        return;
    }
    g_Set.LeadMs = Ms;
    if (Ms) {
        LOG("headset's buffer set to %lu ms", Ms);
    } else {
        LOG("headset's buffer set to automatic");
    }
    RestartStream();
}

void
SourceSetLowLatency(bool On)
{
    if (On == g_Set.LowLatency) {
        return;
    }
    g_Set.LowLatency = On;
    LOG("low-latency mode %s%s", On ? "on: lead-in 40 ms, LDAC 660k" : "off",
        On && g_Set.LeadMs ? " (but the fixed buffer wins)" : "");
    RestartStream();
}

void
SourceSetAacKbps(uint32_t Kbps)

{
    Kbps = AacSnapKbps(Kbps);
    if (Kbps == g_Set.AacKbps) {
        return;
    }
    g_Set.AacKbps = Kbps;
    LOG("AAC bitrate set to %lu kbps%s", Kbps, AacLinkKbps() < Kbps ? " (more than this headset takes)" : "");

    if (P.Bt && P.Active && S.AvCodec == A2DP_CODEC_AAC && S.Av == AvStreaming) {
        PumpStart(P.Generation, P.Rate);    // fresh encoder at the new bitrate, same stream
    }
    SourcePublish();
}

// The tray picked another headset: drop this one, connect to that (which
// pairs, if we hold no link key for it).
void
SourceSetHeadset(const char *Addr)
{
    bd_addr_t a;
    STATUS *st;

    if (!sscanf_bd_addr(Addr, a) || S.Shutdown) {
        return;
    }
    if (!bd_addr_cmp(a, S.Remote)) {
        SourceSetEnabled(true);
        return;
    }
    LOG("headset: %s -> %s", S.NoHeadset ? "none" : bd_addr_to_str(S.Remote), Addr);
    S.NoHeadset = false;
    bd_addr_copy(S.Remote, a);
    snprintf(g_Set.RemoteAddr, sizeof(g_Set.RemoteAddr), "%s", bd_addr_to_str(a));
    st = StatusLock();
    st->HeadsetName[0] = 0;
    snprintf(st->HeadsetAddr, sizeof(st->HeadsetAddr), "%s", g_Set.RemoteAddr);
    StatusUnlock(true);
    S.Refused = 0;
    S.AacMaxBitrate = 0;        // the new headset's limits come with its discovery
    S.SbcMaxBitpool = 0;
    S.LostAt = NowTicks();
    AbrLinkLost(&S.Abr);
    HfpDisconnect();
    FastPairDisconnect();
    if (S.UserOff) {
        SourceSetEnabled(true);
    } else if (S.SigConnected && S.A2dpCid) {
        P.RetryBt = P.Active;
        PumpStopBt(false);
        AvrcpDisconnect();
        Relink("switching headsets");
    } else if (!S.Connecting) {
        ScheduleReconnect(0);
    }
    // Connecting to the old one: its result reconnects to the new one.
    SourcePublish();
}

const uint8_t *
SourceRemote(void)
{
    return S.Remote;
}

bool
SourcePaging(void)
{
    return S.Connecting && !S.SigConnected;
}


uint16_t
SourceA2dpCid(void)

{
    return S.A2dpCid;
}

void
SourceStartConnecting(void)
{
    S.Started = true;
    S.LostAt = NowTicks();
    AbrLinkLost(&S.Abr);
    ConnectNow();
    SourcePublish();
}

int
SourceInit(PCM_FIFO *Fifo, void *WakeEvent)
{
    avdtp_stream_endpoint_t *ep;
    static uint8_t sdp_a2dp[150];

    memset(&S, 0, sizeof(S));
    memset(&P, 0, sizeof(P));
    S.Fifo = Fifo;
    S.UserOff = g_Set.StartOff;
    S.AutoLeadMs = LEAD_AUTO_START_MS;
    S.LdacEqmid = LDACBT_EQMID_HQ;
    AbrInit(&S.Abr);
    if (!g_Set.RemoteAddr[0]) {
        S.NoHeadset = true;
        LOG("no headset chosen yet: pick one in the tray (Headset, then search), or use --addr");
    } else if (!sscanf_bd_addr(g_Set.RemoteAddr, S.Remote)) {
        LOG("bad headset address \"%s\"", g_Set.RemoteAddr);
        return 1;
    }

    a2dp_source_init();
    a2dp_source_register_packet_handler(&A2dpHandler);

    // LDAC first (so it has the lowest SEID), then AAC, then SBC.
    ep = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP, g_LdacCaps, sizeof(g_LdacCaps),
                                            g_LdacCfgStore, sizeof(g_LdacCfgStore));
    if (!ep) {
        LOG("can't create the LDAC stream endpoint");
        return 1;
    }
    S.LdacSeid = avdtp_local_seid(ep);
    ep = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_MPEG_2_4_AAC, g_AacCaps, sizeof(g_AacCaps),
                                            g_AacCfgStore, sizeof(g_AacCfgStore));
    if (!ep) {
        LOG("can't create the AAC stream endpoint");
        return 1;
    }
    S.AacSeid = avdtp_local_seid(ep);
    ep = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_SBC, g_SbcCaps, sizeof(g_SbcCaps),
                                            g_SbcCfgStore, sizeof(g_SbcCfgStore));
    if (!ep) {
        LOG("can't create the SBC stream endpoint");
        return 1;
    }
    S.SbcSeid = avdtp_local_seid(ep);
    S.SbcEp = ep;
    avdtp_set_preferred_sampling_frequency(ep, CaptureNativeRate());

    avdtp_set_preferred_channel_mode(ep, AVDTP_SBC_JOINT_STEREO);

    memset(sdp_a2dp, 0, sizeof(sdp_a2dp));
    a2dp_source_create_sdp_record(sdp_a2dp, sdp_create_service_record_handle(), AVDTP_SOURCE_FEATURE_MASK_PLAYER,
                                  "LdacSource", NULL);
    sdp_register_service(sdp_a2dp);

    S.WakeDs.source.handle = WakeEvent;
    btstack_run_loop_set_data_source_handler(&S.WakeDs, &WakeHandler);
    btstack_run_loop_enable_data_source_callbacks(&S.WakeDs, DATA_SOURCE_CALLBACK_READ);
    btstack_run_loop_add_data_source(&S.WakeDs);

    btstack_run_loop_set_timer_handler(&S.Housekeep, Housekeep);
    btstack_run_loop_set_timer(&S.Housekeep, HOUSEKEEP_MS);
    btstack_run_loop_add_timer(&S.Housekeep);
    LOG("A2DP source ready: LDAC SEID %u, AAC SEID %u, SBC SEID %u, headset %s, codec %s, LDAC quality %s, "
        "AAC %lu kbps, lead %s, warm %lu s",
        S.LdacSeid, S.AacSeid, S.SbcSeid, S.NoHeadset ? "none" : bd_addr_to_str(S.Remote), CodecPrefName(g_Set.Codec),
        g_Set.LdacQuality == LDAC_QUALITY_AUTO ? "auto (ABR)" : EqmidName((int)g_Set.LdacQuality),
        AacSnapKbps(g_Set.AacKbps), g_Set.LeadMs ? "fixed" : "auto", g_Set.WarmSeconds);

    return 0;
}
