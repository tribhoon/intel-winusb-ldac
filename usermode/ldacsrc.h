// LdacSource: user-mode LDAC A2DP source for Windows, on BTstack over a
// USB Bluetooth controller bound to WinUSB (tested: the Intel AX201). Works with
// Secure Boot on: no kernel driver of ours is involved.
//
//   main.c       startup, options, BTstack/HCI bring-up, clean shutdown
//   capture.cpp  WASAPI loopback capture of a render endpoint -> PCM FIFO,
//                endpoint volume
//   source.c     A2DP source: LDAC/SBC endpoints, stream control, encode +
//                packetize, ABR, auto lead, keep-warm, reconnect
//                (ported from an earlier kernel-mode driver of this project)
//   aac.cpp      AAC-LC encoder (Windows' Media Foundation AAC MFT)
//   avrcp_vol.c  AVRCP: absolute volume <-> endpoint volume, headset buttons
//   fifo.c       PCM FIFO between the capture thread and the BTstack thread
//   log.c        timestamped log file + console
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Logging (log.c). Lines go to LdacSource.log next to the exe and to the console.
void LogOpen(const char *Path);
void LogClose(void);
void LdacLog(const char *Format, ...);
#define LOG(fmt, ...) LdacLog(fmt, __VA_ARGS__)
void LogHex(const char *Prefix, const uint8_t *Data, uint32_t Len);

// 100 ns ticks from QueryPerformanceCounter (like the driver's interrupt time).
uint64_t NowTicks(void);
#define TICKS_PER_MS  10000ULL
#define TICKS_PER_SEC 10000000ULL

// ---------------------------------------------------------------------------
// PCM FIFO (fifo.c): S16 stereo frames, capture thread -> BTstack thread.
typedef struct _PCM_FIFO {
    void     *Lock;          // SRWLOCK storage
    int16_t  *Buf;
    uint32_t  Cap;           // frames
    uint64_t  Head, Tail;    // frames popped / pushed
    bool      Active;        // the audio engine is delivering audio
    uint32_t  Generation;    // bumped at every (re)start
    uint32_t  Rate;
    uint32_t  Overflows;     // frames dropped because the sender fell behind
} PCM_FIFO;

bool     FifoInit(PCM_FIFO *F, uint32_t CapFrames);
void     FifoFree(PCM_FIFO *F);
uint32_t FifoLevel(PCM_FIFO *F);
void     FifoPush(PCM_FIFO *F, const int16_t *Pcm, uint32_t Frames);
bool     FifoPop(PCM_FIFO *F, int16_t *Pcm, uint32_t Frames);
void     FifoTrim(PCM_FIFO *F, uint32_t Keep);
void     FifoState(PCM_FIFO *F, bool *Active, uint32_t *Generation, uint32_t *Rate);
// Capture side: a new run starts (empties the FIFO) / the run ended.
void     FifoBegin(PCM_FIFO *F, uint32_t Rate);
void     FifoEnd(PCM_FIFO *F);
uint32_t FifoOverflows(PCM_FIFO *F);

// ---------------------------------------------------------------------------
// Settings (command line, see main.c Usage).
#define LDAC_QUALITY_AUTO  3
#define LEAD_AUTO_START_MS 100
#define LEAD_FIXED_MIN_MS  20
#define LEAD_FIXED_MAX_MS  500
#define LEAD_AUTO_MIN_MS   60
#define LEAD_AUTO_MAX_MS   120

// Codec preference (SETTINGS.Codec). LDAC: LDAC, else AAC, else SBC.
// AAC: AAC, else SBC. SBC: SBC only.
#define CODEC_PREF_LDAC    0
#define CODEC_PREF_AAC     1
#define CODEC_PREF_SBC     2
#define AAC_DEFAULT_KBPS   192

// LDAC sample rate (SETTINGS.LdacRate): auto = the output's rate (88.2/96 kHz
// if it mixes at that), 96 = 88.2/96 kHz always (Windows converts), 48 = 44.1/48.
#define LDAC_RATE_AUTO     0
#define LDAC_RATE_96       1
#define LDAC_RATE_48       2

typedef struct _SETTINGS {
    char     RemoteAddr[18];     // headset, "AA:BB:CC:DD:EE:FF"; "" = none chosen yet
    char     Device[256];        // render endpoint to mirror: "" = default, index or name part
    uint32_t LdacQuality;        // 0 HQ 990k, 1 SQ 660k, 2 MQ 330k, 3 = ABR (default)
    uint32_t LeadMs;             // 0 = auto (default), else 20-500 (LEAD_FIXED_*)
    bool     Adaptive;           // lower the bitrate when the link gets bad (default on); off: LDAC
                                 // "auto" is a fixed 990k, AAC and SBC stay at theirs
    uint32_t WarmSeconds;        // keep the stream started this long after a pause (10)
    uint32_t Codec;              // CODEC_PREF_*
    uint32_t AacKbps;            // AAC bitrate: 96, 128, 160 or 192 (Media Foundation's choices)
    uint32_t LdacRate;           // LDAC_RATE_*
    bool     Hfp;                // HFP service level connection for the battery level (default on)
    bool     FastPair;           // Fast Pair message stream for the battery level (default on)
    bool     LowLatency;         // lead-in 40 ms, LDAC 660k (games, video)
    bool     Avrcp;              // AVRCP absolute volume + buttons (default on)
    bool     PacketLog;          // BTstack HCI packet log (hci_dump.pklg)
    bool     BtLog;              // BTstack info log lines into our log
    bool     DefaultSwitch;      // with --device: make it the default output while connected
    bool     MuteSilences;       // muting the mirrored output silences the headset (default on)
    bool     StartOff;           // start turned off (the tray, starting again)
    uint32_t FakeHangSeconds;    // tests: release a pretended hang this often (HangRelease)
    uint32_t FakeWeakSeconds;    // tests: this long after the first reading, pretend the signal is at -24
    uint32_t MaxInFlight;        // media packets the controller may hold at once; 0 = no limit (default)
    uint32_t FlushMs;            // automatic flush timeout (flushable packets); 0 = BTstack default
} SETTINGS;

extern SETTINGS g_Set;

// ---------------------------------------------------------------------------
// Capture (capture.cpp). Runs its own thread; pushes into the FIFO and signals
// WakeEvent whenever it pushed or the run state changed.
void     CaptureListDevices(void);
// Opens the endpoint (to learn its rate) and starts the capture thread.
bool     CaptureStart(const char *Selector, PCM_FIFO *Fifo, void *WakeEvent);
void     CaptureStop(void);
// A headset is connected (or not): capture polls slowly without one.
void     CaptureSetLinked(bool Linked);
uint32_t CaptureRate(void);              // rate the FIFO gets (valid after CaptureStart)
uint32_t CaptureMixRate(void);           // the endpoint's own mix rate
uint32_t CaptureNativeRate(void);        // 44.1 or 48 kHz: the mix rate, or Windows converts to it
// Capture at Rate from now on (Windows converts; the run starts over). The
// native rate is the default. Any thread.
void     CaptureSetRate(uint32_t Rate);
bool     CaptureRatePending(void);       // CaptureSetRate not applied yet
bool     CaptureRateFailed(uint32_t Rate);   // Windows wouldn't convert to Rate
// Endpoint master volume, 0..1. CaptureSetVolume applies it asynchronously and
// doesn't call the change callback back. The callback runs on a COM thread.
void     CaptureSetVolumeCallback(void (*Cb)(float Level));
float    CaptureGetVolume(void);         // < 0 if unknown
void     CaptureSetVolume(float Level);
// Loopback of a software-volume endpoint is scaled by that volume (mute isn't
// heard; hardware volume isn't either). While the headset applies the volume
// (AVRCP absolute volume confirmed), the capture undoes the software scaling.
void     CaptureSetCompensation(bool On);
// With --device: make the mirrored endpoint Windows' default output (On), or
// put back what was default before, if the mirror is still the default (Off).
void     CaptureSetAsDefault(bool On);
void     CaptureMuteModeChanged(void);      // g_Set.MuteSilences changed
// Name of the endpoint being captured ("" before it opened). Any thread.
void     CaptureDeviceName(char *Out, int Cap);
// Active render endpoints, for a picker (any thread; does its own COM init).
// Returns the count; *Default is the index of the default output (-1 none).
int      CaptureEnumDevices(char (*Names)[128], int Max, int *Default);

// ---------------------------------------------------------------------------
// AAC encoder (aac.cpp), on the BTstack thread (COM initialized there).
#define AAC_FRAME_SAMPLES  1024
#define AAC_MAX_FRAME      2048     // bytes; 6144 bits per channel is AAC's hard limit
typedef struct AAC_ENC AAC_ENC;
AAC_ENC *AacOpen(uint32_t Rate, uint32_t Kbps);   // 44.1/48 kHz stereo; NULL on failure (logged)
void     AacClose(AAC_ENC *E);
bool     AacPut(AAC_ENC *E, const int16_t *Pcm, uint32_t Frames);
uint32_t AacGet(AAC_ENC *E, uint8_t *Out, uint32_t Cap);   // one raw frame, 0 = none ready
bool     AacHaveOutput(AAC_ENC *E);
uint32_t AacKbps(AAC_ENC *E);
void     AacSetKbps(AAC_ENC *E, uint32_t Kbps);    // while encoding, without a gap
uint32_t AacSnapKbps(uint32_t Kbps);
const char *CodecPrefName(uint32_t Codec);        // "ldac" / "aac" / "sbc"
// One AAC frame as a LATM AudioMuxElement with its StreamMuxConfig (source.c).
uint32_t LatmBuild(uint8_t *Out, const uint8_t *Au, uint32_t Len, uint32_t Rate);


// ---------------------------------------------------------------------------
// A2DP source (source.c). All on the BTstack thread.
int      SourceInit(PCM_FIFO *Fifo, void *WakeEvent);   // after l2cap_init/sdp_init
void     SourceStartConnecting(void);                    // HCI is up
void     SourceShutdown(void (*Done)(void));             // suspend/close, disconnect, then Done
bool     SourceConnected(void);
bool     SourceRelinking(void);                          // we're dropping the link on purpose
void     SourceOnPacketsCompleted(void);                 // HCI Number Of Completed Packets
uint16_t SourceA2dpCid(void);

// Link quality (main.c): ACL handle of the headset link (0xFFFF none) and the
// last RSSI the controller reported for it (dBm; 127 = unknown).
extern uint16_t g_AclHandle;
extern int      g_LastRssi;

// Called from the UI's command queue (main.c), on the BTstack thread.
void     SourceSetEnabled(bool On);                      // off: disconnect and stay disconnected
void     SourceSleep(void);                      // disconnect while the PC sleeps, then EngineSlept()
void     SourceWake(void);                       // and connect again
void     EngineSlept(void);
void     SourceSetQuality(uint32_t Quality);             // LdacQuality value; restarts the encoder
void     SourceSetCodec(uint32_t Codec);                 // CODEC_PREF_*; reconnects if that changes the codec
void     SourceSetAacKbps(uint32_t Kbps);                // restarts the AAC encoder
void     SourceSetLdacRate(uint32_t Rate);               // LDAC_RATE_*; reconnects if the rate changes
void     SourceSetAdaptive(bool On);                     // fresh encoder if it's playing
void     SourceSetLead(uint32_t Ms);                     // restarts the stream if it's playing
void     SourceSetLowLatency(bool On);                   // restarts the stream if it's playing
void     SourcePublish(void);                            // refresh the STATUS snapshot

// Finding headsets (devices.c). All on the BTstack thread.
void     DevicesScan(uint32_t Seconds);                  // inquiry: audio devices in range
bool     DevicesBusy(void);                              // scanning or asking names: hold off paging
bool     DevicesOnHci(uint8_t *Packet, uint16_t Size);   // true: a name answer it asked for
void     DevicesHousekeep(void);
void     DevicesLeScan(uint32_t Seconds);                // --lescan: log LE advertisements
void     DevicesLeOnHci(uint8_t *Packet);
void     DevicesForget(const char *Addr);                // drop the link key
void     DevicesPublish(void);                           // found + paired lists into STATUS
void     SourceSetHeadset(const char *Addr);             // connect to this headset instead (pairs if needed)
const uint8_t *SourceRemote(void);                       // the chosen headset's address
bool     SourcePaging(void);                             // an outgoing connection attempt is under way


// Sampling profiler (prof.c), only built with build.bat prof.
#ifdef LDAC_PROFILE
void     ProfStart(const char *Dir);
#endif

// The controller answered Read RSSI (dB off its golden range, 0 = in it).
void     SourceOnRssi(int Rssi);

// The USB Bluetooth adapter (adapter.c).
#define USB_VID_INTEL 0x8087
enum { ADAPTER_NONE, ADAPTER_WINUSB, ADAPTER_WINDOWS };
typedef struct {
    int      Owner;              // whose driver is on it
    uint16_t Vid, Pid;
    bool     Switchable;         // the tray moves it between WinUSB and Windows without asking:
                                 // Intel's, the chosen one, one our INF is on
    char     Name[64];           // "Intel AX201 (USB 8087:0026)"
} ADAPTER;
#define MAX_ADAPTERS 8
int         AdapterList(ADAPTER *List, int Max);         // the one to use first
bool        AdapterFind(ADAPTER *A);                     // that one
void        AdapterPrefer(uint16_t Vid, uint16_t Pid);   // the user's choice; 0, 0 = none
const char *AdapterModel(uint16_t Vid, uint16_t Pid);

// Intel firmware (intel_fw.c): opens the transport (a const hci_transport_t *)
// and, if the controller is in its bootloader, loads ibt-*.sfi/.ddc from Dir.
// Done(0) once the firmware runs; Done(1) if it can't be loaded.
void     IntelFirmwareLoad(const void *Transport, const char *Dir, void (*Done)(int Result));

// HFP (hfp_link.c): service level connection only, for the battery level.
void     HfpInit(void);                                  // after sdp_init
void     HfpOnA2dpConnected(const uint8_t *Addr);
void     HfpDisconnect(void);
int      HfpBattery(void);                               // 0..100, -1 unknown
void     FastPairInit(void);                             // after HfpInit
void     FastPairOnA2dpConnected(const uint8_t *Addr);
void     FastPairDisconnect(void);
int      FastPairBattery(void);                          // 0..100, -1 unknown

// AVRCP (avrcp_vol.c). All on the BTstack thread.
int      AvrcpHeadsetVolume(void);                       // 0..127, -1 unknown
void     AvrcpInit(void);
void     AvrcpOnA2dpConnected(const uint8_t *Addr);
void     AvrcpOnA2dpDisconnected(void);
void     AvrcpSetPlaying(bool Playing);
void     AvrcpDisconnect(void);

// ---------------------------------------------------------------------------
// Status snapshot (status.c) for the tray UI: the engine writes it under a
// lock, the UI copies it out. StatusUnlock(true) tells the UI to repaint.
typedef enum {
    LinkStarting = 0,   // opening the controller
    LinkConnecting,     // paging the headset / waiting for it
    LinkConnected,      // signaling up, not streaming (paused, warm or suspended)
    LinkStreaming,      // sending audio
    LinkOff,            // turned off from the tray
    LinkStopping,       // shutting down
    LinkError,          // engine stopped: Message says why
    LinkWindows,        // the adapter is on Windows' own Bluetooth driver
    LinkSwitching,      // handing the adapter over (elevated script running)
} LINK_STATE;

#define MAX_FOUND  12
#define MAX_PAIRED 16
typedef struct {
    char     Addr[18];
    char     Name[64];           // "" until known
    uint32_t Cod;                // Class of Device
    int      Rssi;
    bool     Paired;             // we hold a link key for it
    bool     NamePending;        // no name yet, but one is still to be asked for
} HEADSET_ENTRY;

typedef struct _STATUS {
    LINK_STATE State;
    char     Message[200];       // LinkError / LinkWindows / LinkSwitching detail
    char     HeadsetAddr[18];
    char     HeadsetName[64];    // from a remote name request, "" unknown
    char     Device[128];        // mirrored output
    char     Codec[8];           // codec of the configured stream: "LDAC", "AAC", "SBC" ("" none yet)
    char     Bitrate[8];         // "990k" ... (LDAC), "192k" (AAC) or "328k" (SBC)
    bool     Abr;
    uint32_t Rate;
    uint32_t StatsSeq;           // bumped once a second while streaming
    uint32_t AirKbps, PktPerSec, BacklogMs, LeadMs;
    int      Rssi;               // 127 unknown
    int      HeadsetVolume;      // 0..127, -1 unknown
    uint32_t Flushes;            // packets the controller dropped (link kept)
    uint32_t StallDrops;         // times stale audio was dropped after a radio stall (backlog cap)
    uint64_t StallDropAt;        // NowTicks of the last one, 0 none
    uint32_t Reconnects;         // links lost or dropped on purpose
    uint64_t StreamingSince;     // NowTicks, 0 when not streaming
    bool     HeadsetPaired;      // we hold a link key for the chosen headset
    int      Battery;            // headset battery 0..100 (HFP), -1 unknown
    bool     LowLatency;
    uint32_t AacMaxKbps;         // the headset's AAC maximum (its capabilities), 0 unknown
    uint32_t SbcMaxKbps;         // SBC at the most we send this headset (joint stereo, 48 kHz), 0 unknown
    bool     SbcHeadsetMax;      // ... and that's the headset's own bitpool limit, not ours

    bool     Scanning;           // headset search (or its name requests) under way
    bool     Naming;             // ... the search is over, names still coming
    int      FoundN;             // the last search's audio devices
    HEADSET_ENTRY Found[MAX_FOUND];
    int      PairedN;            // headsets we hold link keys for
    char     Paired[MAX_PAIRED][18];
} STATUS;

STATUS  *StatusLock(void);
void     StatusUnlock(bool Notify);
void     StatusGet(STATUS *Out);
void     StatusSetNotify(void (*Cb)(void));     // any thread; Cb must be cheap (PostMessage)

// ---------------------------------------------------------------------------
// Engine (main.c): the console app's main() and the tray both run it.
typedef enum {
    CmdQuit = 0,
    CmdConnect,          // SourceSetEnabled(true)
    CmdDisconnect,       // SourceSetEnabled(false)
    CmdQuality,          // Arg: LdacQuality value
    CmdCodec,            // Arg: CODEC_PREF_*
    CmdAacKbps,          // Arg: AAC bitrate in kbps
    CmdLdacRate,         // Arg: LDAC_RATE_*
    CmdLowLatency,       // Arg: 1 on, 0 off
    CmdAdaptive,         // Arg: 1 on, 0 off
    CmdLead,             // Arg: headset buffer in ms, 0 = automatic
    CmdSleep,            // the PC goes to sleep (EngineSleep)
    CmdWoke,             // the PC woke from sleep: check the controller
    CmdMuteSilences,     // Arg: 1 on, 0 off
    CmdScan,             // Arg: seconds

    CmdHeadset,          // Str: address of the headset to use
    CmdForget,           // Str: address whose link key to drop


    CmdDevice,           // Str: selector of the output to mirror ("" = default output)
} ENGINE_CMD;

bool     EngineParseArgs(int argc, char **argv, bool *List);
void     EngineSetDefaults(void);
void     EngineOpenLog(void);                   // LdacSource.log next to the exe; cd there
#define EXIT_ADAPTER_LOST 5     // EngineMain: the adapter dropped off USB
int      EngineMain(void);                      // runs until shutdown; returns the exit code
void     EnginePost(ENGINE_CMD Cmd, int Arg, const char *Str);   // any thread; dropped if not running
void     EngineSleep(uint32_t TimeoutMs);       // other thread: waits until the headset is let go
bool     EngineRunning(void);
const char *ExeDir(void);

#ifdef __cplusplus
}
#endif
