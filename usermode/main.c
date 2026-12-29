// LdacSource: entry point. Options, HCI bring-up on the WinUSB controller
// (with BTstack's Intel firmware loader), logging, clean shutdown.
#include <windows.h>
#include <objbase.h>
#include <mmsystem.h>
#include <avrt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack.h"
#include "btstack_run_loop_windows.h"
#include "btstack_tlv_windows.h"
#include "ble/le_device_db_tlv.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci_dump.h"
#include "hci_dump_windows_fs.h"
#include "hci_transport.h"
#include "hci_transport_usb.h"
#include "ldacBT.h"
#include "ldacsrc.h"
#include "version.h"

#define VERSION          LDAC_VERSION

#define FIFO_FRAMES      96000                   // 1 s at up to 96 kHz
#define BRINGUP_TIMEOUT_MS 20000
#define POWEROFF_TIMEOUT_MS 2500

SETTINGS g_Set;
uint16_t g_AclHandle = 0xFFFF;
int      g_LastRssi = 127;
static ADAPTER g_Adapter;

static const hci_transport_t *g_Transport;
static btstack_packet_callback_registration_t g_HciReg;
static btstack_tlv_windows_t g_TlvCtx;
static const btstack_tlv_t *g_Tlv;
static bool g_TlvOpen;
static bool g_Working;
static bool g_ShuttingDown;
static int  g_ExitCode;
static HANDLE g_Wake;
static HANDLE g_Exited;
static volatile LONG g_CtrlCount;
static btstack_context_callback_registration_t g_ShutdownReg;
static btstack_timer_source_t g_BringupTimer, g_PoweroffTimer;
static PCM_FIFO g_Fifo;

static uint32_t g_TestSeconds;
static uint32_t g_RunSeconds;             // --for: exit cleanly after this long
static btstack_timer_source_t g_RunTimer;
static char     g_ExeDir[MAX_PATH];
static char     g_ErrorMsg[200];          // why the engine stopped, for the tray
static bool     g_SourceReady;            // SourceInit ran
static bool     g_AdapterLost;            // the USB handle died under us: EXIT_ADAPTER_LOST
static uint32_t g_FakeLostSeconds;        // --fake-lost: tests
static uint32_t g_ScanSeconds;            // --scan: search for headsets at start
static uint32_t g_LeScanSeconds;          // --lescan: log LE advertisements (diagnostics)

const char *
ExeDir(void)
{
    return g_ExeDir;
}

// The engine stopped for good: tell the tray why.
static void
SetError(const char *Msg)
{
    STATUS *st;
    snprintf(g_ErrorMsg, sizeof(g_ErrorMsg), "%s", Msg);
    st = StatusLock();
    st->State = LinkError;
    snprintf(st->Message, sizeof(st->Message), "%s", Msg);
    StatusUnlock(true);
}

// --test: the audio path without Bluetooth. Encodes everything captured with
// LDAC 990k (MTU 679, as a 2-DH5 link would) and times the encoder,
// so capture timing and encoder cost can be checked before the adapter swap.
// --test with --codec aac: the same for the AAC encoder, reporting frame
// sizes (a frame bigger than a packet has to be split over two).
static int
RunTestAac(uint32_t Seconds)
{
    AAC_ENC *aac = AacOpen(CaptureRate(), g_Set.AacKbps);
    static int16_t pcm[AAC_FRAME_SAMPLES * 2];
    static uint8_t au[AAC_MAX_FRAME];
    uint64_t end = NowTicks() + TICKS_PER_SEC * Seconds, nextReport = NowTicks() + TICKS_PER_SEC;
    uint64_t encTicks = 0, encMax = 0;
    uint32_t frames = 0, aus = 0, bytes = 0, maxAu = 0, over = 0, gen = 0, rate = 0;
    bool active = false, wasActive = false;

    static uint8_t latm[AAC_MAX_FRAME + 64];
    FILE *dump;

    if (!aac) {
        LOG("test: AAC encoder setup failed");
        return 1;
    }
    // What goes on air, as a LOAS stream (sync word + length + the same LATM
    // element), so a decoder can check it: ffmpeg -f loas -i aac-test.loas out.wav
    dump = fopen("aac-test.loas", "wb");
    if (dump) {
        LOG("test: writing the LATM stream to %s\\aac-test.loas", g_ExeDir);
    }
    LOG("test: %lu s, AAC (Media Foundation) at %lu Hz, %lu kbps. Play something.", Seconds, CaptureRate(),
        AacKbps(aac));
    while (NowTicks() < end) {
        WaitForSingleObject(g_Wake, 100);
        FifoState(&g_Fifo, &active, &gen, &rate);
        if (active != wasActive) {
            LOG("test: capture %s", active ? "running" : "stopped");
            wasActive = active;
        }
        while (FifoPop(&g_Fifo, pcm, AAC_FRAME_SAMPLES)) {
            uint64_t t0 = NowTicks(), dt;
            uint32_t n;
            if (!AacPut(aac, pcm, AAC_FRAME_SAMPLES)) {
                AacClose(aac);
                return 1;
            }
            dt = NowTicks() - t0;
            encTicks += dt;
            encMax = max(encMax, dt);
            frames += AAC_FRAME_SAMPLES;
            while ((n = AacGet(aac, au, sizeof(au))) != 0) {
                if (dump) {
                    uint32_t l = LatmBuild(latm, au, n, CaptureRate());
                    uint8_t h[3] = { 0x56, (uint8_t)(0xE0 | (l >> 8)), (uint8_t)l };   // 0x2B7 << 13 | length
                    fwrite(h, 1, 3, dump);
                    fwrite(latm, 1, l, dump);
                }
                aus++;
                bytes += n;
                maxAu = max(maxAu, n);
                // LATM adds about 8 bytes; RTP 12; the H1's media MTU is 679.
                over += n + 8 + 12 > 679;
            }
        }
        if (NowTicks() >= nextReport) {
            LOG("test: %lu frames/s in, %lu AAC frames/s, %lu kbps, largest frame %lu bytes, %lu over a 679 MTU, "
                "encode avg %.1f us / max %.1f us per 1024 frames, %lu dropped", frames, aus, bytes * 8 / 1000, maxAu,
                over, frames ? encTicks / 10.0 / (frames / AAC_FRAME_SAMPLES) : 0.0, encMax / 10.0,
                FifoOverflows(&g_Fifo));
            frames = aus = bytes = maxAu = over = 0;
            encTicks = encMax = 0;
            nextReport = NowTicks() + TICKS_PER_SEC;
        }
    }
    AacClose(aac);
    if (dump) {
        fclose(dump);
    }
    LOG("test: done");

    return 0;
}

static int
RunTest(uint32_t Seconds)
{
    if (g_Set.Codec == CODEC_PREF_AAC) {
        return RunTestAac(Seconds);
    }
    HANDLE_LDAC_BT ldac = ldacBT_get_handle();
    int16_t pcm[LDACBT_ENC_LSU * 2];
    uint8_t out[1024];
    uint64_t end = NowTicks() + TICKS_PER_SEC * Seconds, nextReport = NowTicks() + TICKS_PER_SEC;
    uint64_t encTicks = 0, encMax = 0;
    uint32_t frames = 0, packets = 0, bytes = 0, levelMax = 0, gen = 0, rate = 0;
    bool active = false, wasActive = false;

    if (!ldac || ldacBT_init_handle_encode(ldac, 679, LDACBT_EQMID_HQ, LDACBT_CHANNEL_MODE_STEREO,
                                                   LDACBT_SMPL_FMT_S16, (int)CaptureRate()) != 0) {
        LOG("test: LDAC init failed (error %d)", ldac ? ldacBT_get_error_code(ldac) : -1);
        return 1;
    }
    LOG("test: %lu s, LDAC v%06X at %lu Hz, %d kbps. Play something.", Seconds, ldacBT_get_version(),
        CaptureRate(), ldacBT_get_bitrate(ldac));
    while (NowTicks() < end) {
        uint32_t level;
        WaitForSingleObject(g_Wake, 100);
        FifoState(&g_Fifo, &active, &gen, &rate);
        if (active != wasActive) {
            LOG("test: capture %s", active ? "running" : "stopped");
            wasActive = active;
        }
        level = FifoLevel(&g_Fifo);
        levelMax = max(levelMax, level);
        while (FifoPop(&g_Fifo, pcm, LDACBT_ENC_LSU)) {
            int used = 0, size = 0, nf = 0;
            uint64_t t0 = NowTicks(), dt;
            if (ldacBT_encode(ldac, pcm, &used, out, &size, &nf) != 0) {
                LOG("test: ldacBT_encode failed, error %d", ldacBT_get_error_code(ldac));
                return 1;
            }
            dt = NowTicks() - t0;
            encTicks += dt;
            encMax = max(encMax, dt);
            frames += LDACBT_ENC_LSU;
            if (size > 0) {
                packets++;
                bytes += (uint32_t)size + 13;
            }
        }
        if (NowTicks() >= nextReport) {
            LOG("test: %lu frames/s in, %lu pkt/s, %lu kbps, encode avg %.1f us / max %.1f us per 128 frames, "
                "FIFO max %lu frames, %lu dropped", frames, packets, bytes * 8 / 1000,
                frames ? encTicks / 10.0 / (frames / LDACBT_ENC_LSU) : 0.0, encMax / 10.0, levelMax,
                FifoOverflows(&g_Fifo));
            frames = packets = bytes = levelMax = 0;
            encTicks = encMax = 0;
            nextReport = NowTicks() + TICKS_PER_SEC;
        }
    }
    ldacBT_close_handle(ldac);
    ldacBT_free_handle(ldac);
    LOG("test: done");
    return 0;
}

static void
PrintUsage(void)
{
    printf("LdacSource %s: LDAC A2DP source on BTstack (WinUSB Bluetooth controller)\n\n"
           "  --list               list the Windows outputs that can be mirrored\n"
           "  --device <n|name>    output to mirror (index from --list or part of its name);\n"
           "                       default: the default output. With --device, that output becomes\n"
           "                       the Windows default while the headset is connected\n"
           "  --no-default-switch  leave the Windows default output alone\n"
           "  --addr <bd_addr>     headset address (default: the tray's last choice; none: pick one there)\n"
           "  --codec <c>          ldac (default: LDAC, else AAC, else SBC), aac (AAC, else SBC) or sbc\n"
           "  --quality <q>        LDAC bitrate: auto (ABR, default), hq (990k), sq (660k), mq (330k)\n"
           "  --aac-bitrate <k>    AAC bitrate in kbps: 96, 128, 160 or 192 (default)\n"
           "  --ldac-rate <r>      LDAC sample rate: auto (the output's rate, default), 96 (88.2/96 kHz,\n"
           "                       Windows converts) or 48 (44.1/48 kHz)\n"
           "  --sbc                same as --codec sbc\n"
           "  --lead <ms>          fixed lead-in, 20-500 ms (default: auto, 60-120 ms)\n"
           "  --no-adaptive        never lower the bitrate for a bad link (LDAC auto is then 990k)\n"
           "  --low-latency        lead-in 40 ms and LDAC 660k, for games and video\n"
           "  --warm <s>           keep the stream started this long after audio stops (default 10)\n"
           "  --mute-passthrough   muting the output doesn't silence the headset (its own volume sets\n"
           "                       the level)\n"
           "  --no-avrcp           don't drive the headset volume from Windows' volume\n"
           "  --no-hfp             no HFP link (it's only there for the headset's battery level)\n"
           "  --no-fastpair        don't read the battery level over Fast Pair's message stream\n"
           "  --lescan <s>         log the LE advertisements in range for <s> seconds (diagnostics)\n"
           "  --pklg               write a BTstack HCI packet log (hci_dump.pklg; grows fast)\n"
           "  --btlog              BTstack info log lines into LdacSource.log (debugging)\n"
           "  --flush <ms>         flush undelivered packets after this long (default 500, max 1280; 0 = never)\n"
           "  --inflight <n>       media packets the controller may hold at once (default 0 = no limit; 2 is too few for 990k)\n"
           "  --fake-hang <s>      test: every <s> seconds, act as if the headset had stopped acknowledging\n"
           "  --fake-lost <s>      test: act as if the adapter had dropped off USB after <s> seconds\n"
           "  --fake-weak <s>      test: pretend the signal is very weak for the first <s> seconds, after 5\n"
           "  --for <s>            exit cleanly after <s> seconds (scripts, tests)\n"
           "  --scan <s>           search for headsets for <s> seconds at start (results in the log)\n"
           "  --test <s>           no Bluetooth: capture + LDAC 990k (or --codec aac) encode for <s> seconds,\n"
           "                       report timing\n\n"
           "Ctrl+C exits cleanly. The log is LdacSource.log next to the exe.\n", VERSION);
}

void
EngineSetDefaults(void)
{
    memset(&g_Set, 0, sizeof(g_Set));
    g_Set.LdacQuality = LDAC_QUALITY_AUTO;
    g_Set.Codec = CODEC_PREF_LDAC;
    g_Set.AacKbps = AAC_DEFAULT_KBPS;
    g_Set.WarmSeconds = 10;
    g_Set.Avrcp = true;
    g_Set.Hfp = true;
    g_Set.FastPair = true;
    g_Set.DefaultSwitch = true;
    g_Set.MuteSilences = true;
    g_Set.Adaptive = true;
    g_Set.FlushMs = 500;
    g_Set.MaxInFlight = 0;          // 2 caps 990k below its 188 pkt/s on the H1 (measured)
}

// Applies options on top of the current settings (EngineSetDefaults, or the
// tray's saved settings).
bool
EngineParseArgs(int argc, char **argv, bool *List)
{
    int i;

    *List = false;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--list")) {
            *List = true;
        } else if (!strcmp(a, "--device") && v) {
            strncpy(g_Set.Device, v, sizeof(g_Set.Device) - 1);
            i++;
        } else if (!strcmp(a, "--addr") && v) {
            strncpy(g_Set.RemoteAddr, v, sizeof(g_Set.RemoteAddr) - 1);
            i++;
        } else if (!strcmp(a, "--quality") && v) {
            g_Set.LdacQuality = !_stricmp(v, "hq") ? 0 : !_stricmp(v, "sq") ? 1 : !_stricmp(v, "mq") ? 2 :
                                !_stricmp(v, "auto") ? LDAC_QUALITY_AUTO : 99;
            if (g_Set.LdacQuality == 99) {
                return false;
            }
            i++;
        } else if (!strcmp(a, "--sbc")) {
            g_Set.Codec = CODEC_PREF_SBC;
        } else if (!strcmp(a, "--codec") && v) {
            g_Set.Codec = !_stricmp(v, "ldac") ? CODEC_PREF_LDAC : !_stricmp(v, "aac") ? CODEC_PREF_AAC :
                          !_stricmp(v, "sbc") ? CODEC_PREF_SBC : 99;
            if (g_Set.Codec == 99) {
                return false;
            }
            i++;
        } else if (!strcmp(a, "--ldac-rate") && v) {
            g_Set.LdacRate = !_stricmp(v, "auto") ? LDAC_RATE_AUTO : !strcmp(v, "96") || !strcmp(v, "88") ?
                             LDAC_RATE_96 : !strcmp(v, "48") || !strcmp(v, "44") ? LDAC_RATE_48 : 99;
            if (g_Set.LdacRate == 99) {
                return false;
            }
            i++;
        } else if (!strcmp(a, "--aac-bitrate") && v) {
            g_Set.AacKbps = (uint32_t)atoi(v);
            if (g_Set.AacKbps < 96 || g_Set.AacKbps > 320) {
                return false;
            }
            g_Set.AacKbps = AacSnapKbps(g_Set.AacKbps);
            i++;
        } else if (!strcmp(a, "--lead") && v) {
            g_Set.LeadMs = (uint32_t)atoi(v);
            if (g_Set.LeadMs < LEAD_FIXED_MIN_MS || g_Set.LeadMs > LEAD_FIXED_MAX_MS) {
                return false;
            }
            i++;
        } else if (!strcmp(a, "--warm") && v) {
            g_Set.WarmSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--no-default-switch")) {
            g_Set.DefaultSwitch = false;
        } else if (!strcmp(a, "--mute-passthrough")) {
            g_Set.MuteSilences = false;
        } else if (!strcmp(a, "--no-avrcp")) {
            g_Set.Avrcp = false;
        } else if (!strcmp(a, "--no-fastpair")) {
            g_Set.FastPair = false;
        } else if (!strcmp(a, "--no-hfp")) {
            g_Set.Hfp = false;
        } else if (!strcmp(a, "--no-adaptive")) {
            g_Set.Adaptive = false;
        } else if (!strcmp(a, "--low-latency")) {
            g_Set.LowLatency = true;
        } else if (!strcmp(a, "--btlog")) {
            g_Set.BtLog = true;
        } else if (!strcmp(a, "--pklg")) {
            g_Set.PacketLog = true;
        } else if (!strcmp(a, "--flush") && v) {
            g_Set.FlushMs = (uint32_t)atoi(v);
            if (g_Set.FlushMs > 1280) {
                return false;
            }
            i++;
        } else if (!strcmp(a, "--inflight") && v) {
            g_Set.MaxInFlight = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--fake-hang") && v) {
            g_Set.FakeHangSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--fake-lost") && v) {
            g_FakeLostSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--off")) {
            g_Set.StartOff = true;          // the tray, starting again while turned off
        } else if (!strcmp(a, "--fake-weak") && v) {
            g_Set.FakeWeakSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--lescan") && v) {
            g_LeScanSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--scan") && v) {
            g_ScanSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--for") && v) {
            g_RunSeconds = (uint32_t)atoi(v);
            i++;
        } else if (!strcmp(a, "--test") && v) {
            g_TestSeconds = (uint32_t)atoi(v);
            i++;
        } else {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// BTstack's own log messages (errors; info too with --pklg) into our log.

static void DumpReset(void) {}
static void DumpPacket(uint8_t t, uint8_t in, uint8_t *p, uint16_t l) { UNUSED(t); UNUSED(in); UNUSED(p); UNUSED(l); }
// While the controller comes up, the WinUSB transport logs an error for every
// USB device it tries before it finds the adapter: held back, and only
// written if bring-up fails.
static char g_HeldBack[4][160];
static int  g_HeldBackN;

static void ExitLoop(void);

// The adapter dropped off USB (a sleep, a reset, unplugged). Windows gives it
// a new device, but our handle stays dead for good, so stop; the tray starts
// again with a fresh one.
static void
AdapterLost(const char *Why)
{
    if (g_AdapterLost) {
        return;
    }
    g_AdapterLost = true;
    LOG("the Bluetooth adapter is gone (%s): stopping", Why);
    ExitLoop();
}

// The WinUSB transport's errors are all we hear of a dead handle. BTstack
// re-submits a failed ACL read at once, thousands of times a second, so those
// only count when they keep coming, and few of them are logged. The event read
// isn't retried, and a failed submit or command leaves the transport stuck.
// True: don't log this one.
#define ACL_ERRORS_LOST 50      // in a second
static bool
OnUsbError(const char *Msg)
{
    static uint64_t since;
    static uint32_t count;
    uint64_t now = NowTicks();
    bool fatal = strstr(Msg, "usb_process_event_in: error") || strstr(Msg, "winusb last error") ||
                 strstr(Msg, "winusb: last error");

    if (!fatal && !strstr(Msg, "usb_process_acl_in: error")) {
        return false;
    }
    if (now - since > TICKS_PER_SEC) {
        since = now;
        count = 0;
    }
    count++;
    if (g_Working && (fatal || count >= ACL_ERRORS_LOST)) {
        if (!g_AdapterLost && count <= 3) {
            LOG("btstack error: %s", Msg);
        }
        AdapterLost(fatal ? "a USB transfer failed" : "USB reads keep failing");
        return true;
    }
    return count > 3;
}

static void
DumpMessage(int Level, const char *Format, va_list Args)
{
    char buf[512];
    vsnprintf(buf, sizeof(buf), Format, Args);
    if (Level == HCI_DUMP_LOG_LEVEL_ERROR && OnUsbError(buf)) {
        return;
    }
    if (!g_Working && (strstr(buf, "usb_try_open_device: last error") || strstr(buf, "usb_open: Device open failed"))) {
        snprintf(g_HeldBack[g_HeldBackN % 4], sizeof(g_HeldBack[0]), "%s", buf);
        g_HeldBackN++;
        return;
    }
    // sm_init() asks for the LE device store before we can open it (its file
    // is named after the adapter's address, known once the controller is up).
    if (strstr(buf, "btstack_tlv not initialized")) {
        return;
    }
    LOG("btstack%s: %s", Level == HCI_DUMP_LOG_LEVEL_ERROR ? " error" : "", buf);
}

static void
LogHeldBack(void)
{
    for (int i = max(0, g_HeldBackN - 4); i < g_HeldBackN; i++) {
        LOG("btstack error: %s", g_HeldBack[i % 4]);
    }
    g_HeldBackN = 0;
}
static const hci_dump_t g_DumpToLog = { DumpReset, DumpPacket, DumpMessage };

// ---------------------------------------------------------------------------
// Shutdown

// The Windows run loop only notices the exit flag after its wait returns, and
// with no timers left that wait is endless: poke it through a data source.
static btstack_data_source_t g_ExitDs;

static void
ExitDsHandler(btstack_data_source_t *Ds, btstack_data_source_callback_type_t Type)
{
    UNUSED(Ds);
    UNUSED(Type);
}

static void
ExitLoop(void)
{
    btstack_run_loop_trigger_exit();
    SetEvent(g_ExitDs.source.handle);
}

static void
PowerOffTimeout(btstack_timer_source_t *T)
{
    UNUSED(T);
    LOG("controller didn't power off in time; exiting anyway");
    ExitLoop();
}

static void
AfterSourceShutdown(void)
{
    LOG("powering the controller off");
    btstack_run_loop_set_timer_handler(&g_PoweroffTimer, PowerOffTimeout);
    btstack_run_loop_set_timer(&g_PoweroffTimer, POWEROFF_TIMEOUT_MS);
    btstack_run_loop_add_timer(&g_PoweroffTimer);
    hci_power_control(HCI_POWER_OFF);
}

static void
StartShutdown(void *Ctx)
{
    UNUSED(Ctx);
    if (g_ShuttingDown) {
        return;
    }
    g_ShuttingDown = true;
    LOG("shutting down");
    {
        STATUS *st = StatusLock();
        st->State = LinkStopping;
        StatusUnlock(true);
    }
    CaptureSetAsDefault(false);     // give the default output back first
    CaptureStop();                  // no more audio
    btstack_run_loop_remove_timer(&g_BringupTimer);
    if (g_Working) {
        SourceShutdown(AfterSourceShutdown);
    } else {
        ExitLoop();
    }
}

static void
FakeLost(btstack_timer_source_t *T)
{
    int i;
    UNUSED(T);
    LOG("--fake-lost: failing USB reads");
    for (i = 0; i < 1000; i++) {
        log_error("usb_process_acl_in: error reading");
    }
}

// The PC woke up. The controller may have lost its firmware or hang without
// any USB error, so see that it still answers a command.
#define WAKE_TICK_MS 500
#define WAKE_TICKS   10
static btstack_timer_source_t g_WakeTimer;
static int  g_WakeLeft;         // ticks left to answer in, 0 = not checking
static bool g_WakeSent;

static void
WakeTick(btstack_timer_source_t *T)
{
    if (!g_WakeLeft || g_ShuttingDown) {
        return;
    }
    if (--g_WakeLeft == 0) {
        AdapterLost("the controller doesn't answer since the PC woke up");
        return;
    }
    if (!g_WakeSent && hci_can_send_command_packet_now()) {
        g_WakeSent = true;
        hci_send_cmd(&hci_read_bd_addr);
    }
    btstack_run_loop_set_timer_handler(T, WakeTick);
    btstack_run_loop_set_timer(T, WAKE_TICK_MS);
    btstack_run_loop_add_timer(T);
}

static void
WakeCheck(void)
{
    if (!g_Working || g_WakeLeft) {
        return;
    }
    g_WakeLeft = WAKE_TICKS + 1;
    g_WakeSent = false;
    WakeTick(&g_WakeTimer);
}

static void
WakeAnswer(const uint8_t *Packet, uint16_t Size)
{
    if (!g_WakeLeft || !g_WakeSent || Size < 6 || little_endian_read_16(Packet, 3) != hci_read_bd_addr.opcode) {
        return;
    }
    g_WakeLeft = 0;
    btstack_run_loop_remove_timer(&g_WakeTimer);
    if (Packet[5]) {
        AdapterLost("the controller lost its firmware while the PC slept");
    } else {
        LOG("the controller answers after the wake-up");
    }
}

static void
RunTimeout(btstack_timer_source_t *T)
{
    UNUSED(T);
    LOG("--for %lu s is up", g_RunSeconds);
    StartShutdown(NULL);
}

static BOOL WINAPI
CtrlHandler(DWORD Type)
{
    LONG n = InterlockedIncrement(&g_CtrlCount);

    if (n > 1 && (Type == CTRL_C_EVENT || Type == CTRL_BREAK_EVENT)) {
        printf("second Ctrl+C: exiting without a clean shutdown\n");
        ExitProcess(1);
    }
    if (n == 1) {
        g_ShutdownReg.callback = StartShutdown;
        g_ShutdownReg.context = NULL;
        btstack_run_loop_execute_on_main_thread(&g_ShutdownReg);
    }
    if (Type == CTRL_CLOSE_EVENT || Type == CTRL_LOGOFF_EVENT || Type == CTRL_SHUTDOWN_EVENT) {
        // Windows kills us when this returns: give the clean shutdown a moment.
        WaitForSingleObject(g_Exited, 4000);
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// HCI

// btstack_tlv_windows_deinit frees the entries but leaves the file open, and
// the tray's switch script must read it (sync-link-key.ps1) while we still run.
static void
CloseTlv(void)
{
    if (g_TlvOpen) {
        btstack_tlv_windows_deinit(&g_TlvCtx);
        if (g_TlvCtx.file && g_TlvCtx.file != INVALID_HANDLE_VALUE) {
            CloseHandle(g_TlvCtx.file);
        }
        g_TlvCtx.file = NULL;
        g_TlvOpen = false;
    }
}

static void
BringupTimeout(btstack_timer_source_t *T)
{
    UNUSED(T);
    if (!g_Working) {
        LogHeldBack();
        LOG("the Bluetooth controller didn't come up in %u s. Is the adapter bound to WinUSB "
            "(usermode\\winusb\\install.ps1, elevated, or the tray's Use LdacSource)?", BRINGUP_TIMEOUT_MS / 1000);

        SetError("The Bluetooth adapter didn't come up. Is it handed to LdacSource (WinUSB)?");
        g_ExitCode = 2;
        ExitLoop();
    }
}

static void
HciHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    bd_addr_t addr;
    char path[64];
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET) {
        return;
    }
    switch (hci_event_packet_get_type(Packet)) {
    case BTSTACK_EVENT_STATE:
        switch (btstack_event_state_get_state(Packet)) {
        case HCI_STATE_WORKING:
            gap_local_bd_addr(addr);
            g_Working = true;
            btstack_run_loop_remove_timer(&g_BringupTimer);
            LOG("controller up: %s (HCI %u, LMP subversion 0x%04X)", bd_addr_to_str(addr),
                hci_get_manufacturer(), 0);
            snprintf(path, sizeof(path), "btstack_%s.tlv", bd_addr_to_str_with_delimiter(addr, '-'));
            g_Tlv = btstack_tlv_windows_init_instance(&g_TlvCtx, path);
            g_TlvOpen = true;
            btstack_tlv_set_instance(g_Tlv, &g_TlvCtx);
            hci_set_link_key_db(btstack_link_key_db_tlv_get_instance(g_Tlv, &g_TlvCtx));
            le_device_db_tlv_configure(g_Tlv, &g_TlvCtx);
            DevicesPublish();
            SourceStartConnecting();
            if (g_ScanSeconds) {
                DevicesScan(g_ScanSeconds);     // after the connection attempt (inquiry and page don't mix)
            }
            if (g_LeScanSeconds) {
                DevicesLeScan(g_LeScanSeconds);
            }
            break;

        case HCI_STATE_OFF:
            CloseTlv();
            if (g_ShuttingDown) {
                ExitLoop();
            }
            break;
        default:
            break;
        }
        break;

    case HCI_EVENT_CONNECTION_COMPLETE:
        hci_event_connection_complete_get_bd_addr(Packet, addr);
        if (hci_event_connection_complete_get_status(Packet) == 0 && !bd_addr_cmp(addr, SourceRemote())) {
            STATUS *st;
            bool named;
            g_AclHandle = hci_event_connection_complete_get_connection_handle(Packet);
            st = StatusLock();
            named = st->HeadsetName[0] != 0;
            StatusUnlock(false);
            if (!named) {
                gap_remote_name_request(addr, 1, 0);    // the headset's name, for the tray
            }
        }
        break;

    case GAP_EVENT_INQUIRY_RESULT:
    case GAP_EVENT_INQUIRY_COMPLETE:
        DevicesOnHci(Packet, Size);
        break;

    case GAP_EVENT_ADVERTISING_REPORT:
        DevicesLeOnHci(Packet);
        break;

    case HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE:
        if (DevicesOnHci(Packet, Size)) {
            break;
        }
        hci_event_remote_name_request_complete_get_bd_addr(Packet, addr);
        if (Size >= 10 && Packet[2] == 0 && !bd_addr_cmp(addr, SourceRemote())) {
            STATUS *st = StatusLock();
            snprintf(st->HeadsetName, sizeof(st->HeadsetName), "%.*s", (int)min(Size - 9, 248),
                     (const char *)Packet + 9);
            LOG("headset name: %s", st->HeadsetName);
            StatusUnlock(true);
        }
        break;

    case HCI_EVENT_DISCONNECTION_COMPLETE:
        LOG("ACL link closed, reason 0x%02X", hci_event_disconnection_complete_get_reason(Packet));
        if (hci_event_disconnection_complete_get_connection_handle(Packet) == g_AclHandle) {
            g_AclHandle = 0xFFFF;
            g_LastRssi = 127;
        }
        break;

    case HCI_EVENT_COMMAND_COMPLETE:
        WakeAnswer(Packet, Size);
        break;

    case HCI_EVENT_NUMBER_OF_COMPLETED_PACKETS:
        SourceOnPacketsCompleted();
        break;

    // The controller dropped a packet it couldn't deliver within --flush ms.
    // That's the point of flushable packets, but BTstack's "link watchdog"
    // treats every flush as a dead link and queues a disconnect. It emits the
    // event to us before it sends anything, so put the connection back to
    // open, unless we're dropping the link ourselves.
    case HCI_EVENT_FLUSH_OCCURRED: {
        hci_connection_t *conn = hci_connection_for_handle(hci_event_flush_occurred_get_handle(Packet));
        if (conn && conn->state == SEND_DISCONNECT && !g_ShuttingDown && !SourceRelinking()) {
            conn->state = OPEN;
            LOG("controller dropped an audio packet it couldn't deliver in %u ms (link kept)", g_Set.FlushMs);
            StatusLock()->Flushes++;
            StatusUnlock(false);
        }
        break;
    }

    case GAP_EVENT_RSSI_MEASUREMENT:
        // -128: the AX201 had no reading. Keep the last one.
        if ((int8_t)gap_event_rssi_measurement_get_rssi(Packet) != -128) {
            g_LastRssi = (int8_t)gap_event_rssi_measurement_get_rssi(Packet);
            SourceOnRssi(g_LastRssi);
        }
        break;

    // Controller events that point at link or firmware trouble (diagnosing
    // the H1 stalls): log them all, with their bytes.
    case 0x10:   // Hardware Error
    case 0x1A:   // Data Buffer Overflow
    case 0x1B:   // Max Slots Change
    case 0x1D:   // Connection Packet Type Changed
    case 0x1E:   // QoS Violation
    case 0x21:   // Flow Specification Complete
    case 0x30:   // Encryption Key Refresh Complete
    case 0x38:   // Link Supervision Timeout Changed
    case 0xFF:   // vendor (Intel: firmware exceptions, debug)
        LOG("controller event 0x%02X (%u bytes)", hci_event_packet_get_type(Packet), Size);
        LogHex("  ", Packet, Size);
        break;

    case HCI_EVENT_ROLE_CHANGE:
        LOG("role change: we're %s (status 0x%02X)",
            hci_event_role_change_get_role(Packet) == 0 ? "central (master)" : "peripheral (slave)",
            hci_event_role_change_get_status(Packet));
        // BTstack sets the supervision timeout only on links it opened as
        // central; the headset's own reconnects become ours by role switch.
        if (hci_event_role_change_get_status(Packet) == 0 && hci_event_role_change_get_role(Packet) == 0) {
            hci_event_role_change_get_bd_addr(Packet, addr);
            hci_connection_t *conn = hci_connection_for_bd_addr_and_type(addr, BD_ADDR_TYPE_ACL);
            if (conn && hci_can_send_command_packet_now()) {
                hci_send_cmd(&hci_write_link_supervision_timeout, conn->con_handle, 8000);
            }
        }
        break;

    case HCI_EVENT_MODE_CHANGE:
        LOG("link mode change: %s, interval %u slots",
            hci_event_mode_change_get_mode(Packet) == 0 ? "active" :
            hci_event_mode_change_get_mode(Packet) == 2 ? "sniff" : "hold/park",
            hci_event_mode_change_get_interval(Packet));
        break;

    case HCI_EVENT_PIN_CODE_REQUEST:
        hci_event_pin_code_request_get_bd_addr(Packet, addr);
        LOG("legacy pairing with %s: PIN 0000", bd_addr_to_str(addr));
        gap_pin_code_response(addr, "0000");
        break;

    case HCI_EVENT_USER_CONFIRMATION_REQUEST:
        LOG("pairing with the headset (SSP, auto-accepted)");
        break;

    case GAP_EVENT_PAIRING_COMPLETE:
        LOG("pairing complete, status 0x%02X", gap_event_pairing_complete_get_status(Packet));
        DevicesPublish();
        break;

    default:
        break;
    }
}

static void
FirmwareDone(int Result)
{
    if (Result != 0) {
        LogHeldBack();
        LOG("Intel firmware setup failed (%d): see the lines above, and the .sfi/.ddc files next to the exe", Result);
        SetError("The Bluetooth adapter's firmware couldn't be loaded (see the log).");
        g_ExitCode = 3;
        ExitLoop();
        return;
    }
    LOG("controller ready to start");
    hci_init(g_Transport, NULL);

    g_HciReg.callback = &HciHandler;
    hci_add_event_handler(&g_HciReg);

    // Stay central (master) and active: no sniff while we stream (allowing it,
    // as Windows does, made no difference to the H1 stalls; 2026-11-29).
    hci_set_master_slave_policy(0);
    // Page for 5.12 s, not BTstack's 15.36 s (Linux uses 5.12 s too): the H1
    // answers in under 0.6 s when it's on, and with it off every reconnect
    // attempt kept the radio paging for half of each 30 s.
    gap_set_page_timeout(0x2000);
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH);
    gap_set_allow_role_switch(true);
    // 5 s like Android (the controller default is 20 s): a headset that stops
    // answering is dropped, and reconnected, that much sooner.
    gap_set_link_supervision_timeout(8000);  // 0.625 ms units
    // Flushable ACL packets plus an automatic flush timeout, like BlueZ and
    // Android send A2DP media. BTstack otherwise marks every packet
    // non-flushable (PB=00) on controllers that offer it, and the AX201 does;
    // the controller then retries a packet the H1 won't take for ever.
    if (g_Set.FlushMs) {
        gap_enable_link_watchdog((uint16_t)g_Set.FlushMs);
    }
    gap_set_class_of_device(0x20010C);       // Audio service; Computer, laptop
    gap_set_local_name("LdacSource 00:00:00:00:00:00");
    gap_discoverable_control(0);
    gap_connectable_control(1);              // the headset can reconnect to us
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_ssp_set_auto_accept(1);              // "just works": BTstack's default (0) never confirms

    l2cap_init();
    sdp_init();
#ifdef ENABLE_BLE
    sm_init();
#endif
    if (SourceInit(&g_Fifo, g_Wake) != 0) {
        SetError("The A2DP source couldn't be set up (see the log).");
        g_ExitCode = 4;
        ExitLoop();
        return;
    }
    g_SourceReady = true;
    AvrcpInit();
    HfpInit();
    FastPairInit();
    if (g_Set.StartOff) {
        gap_connectable_control(0);     // registering the services turned it on again
    }

    hci_power_control(HCI_POWER_ON);
}

// Not Intel's: go straight on, from the run loop.
static btstack_timer_source_t g_NoFirmwareTimer;

static void
NoFirmware(btstack_timer_source_t *T)
{
    UNUSED(T);
    FirmwareDone(0);
}

// ---------------------------------------------------------------------------
// Commands from the tray (UI thread), run on the BTstack thread.

#define CMD_QUEUE 16
typedef struct { ENGINE_CMD Cmd; int Arg; char Str[256]; } QUEUED_CMD;
static QUEUED_CMD g_Cmds[CMD_QUEUE];
static int     g_CmdCount;
static bool    g_CmdScheduled;
static SRWLOCK g_CmdLock = SRWLOCK_INIT;
static volatile LONG g_EngineRunning;
static btstack_context_callback_registration_t g_CmdReg;

bool
EngineRunning(void)
{
    return g_EngineRunning != 0;
}

static void
PublishDevice(void)
{
    STATUS *st = StatusLock();
    CaptureDeviceName(st->Device, sizeof(st->Device));
    StatusUnlock(true);
}

// Mirror another output: stop the capture, start it on the new endpoint (a
// different rate makes the stream reconnect, see PumpBegin).
static void
SwitchDevice(const char *Selector)
{
    char old[sizeof(g_Set.Device)];

    if (!strcmp(Selector, g_Set.Device)) {
        return;
    }
    LOG("mirroring \"%s\" now", Selector[0] ? Selector : "the default output");
    strcpy(old, g_Set.Device);
    CaptureSetAsDefault(false);
    CaptureStop();
    strncpy(g_Set.Device, Selector, sizeof(g_Set.Device) - 1);
    if (!CaptureStart(g_Set.Device, &g_Fifo, g_Wake)) {
        LOG("can't capture \"%s\": back to \"%s\"", g_Set.Device, old[0] ? old : "the default output");
        strcpy(g_Set.Device, old);
        CaptureStart(g_Set.Device, &g_Fifo, g_Wake);
    }
    if (SourceConnected() && g_Set.DefaultSwitch) {
        CaptureSetAsDefault(true);
    }
    PublishDevice();
}

static void
RunCommands(void *Ctx)
{
    static QUEUED_CMD cmds[CMD_QUEUE];
    int n, i;
    UNUSED(Ctx);

    AcquireSRWLockExclusive(&g_CmdLock);
    n = g_CmdCount;
    memcpy(cmds, g_Cmds, sizeof(cmds[0]) * n);
    g_CmdCount = 0;
    g_CmdScheduled = false;
    ReleaseSRWLockExclusive(&g_CmdLock);

    for (i = 0; i < n && !g_ShuttingDown; i++) {
        switch (cmds[i].Cmd) {
        case CmdQuit:
            StartShutdown(NULL);
            break;
        case CmdConnect:
        case CmdDisconnect:
            if (g_SourceReady) {
                SourceSetEnabled(cmds[i].Cmd == CmdConnect);
            }
            break;
        case CmdQuality:
            if (g_SourceReady) {
                SourceSetQuality((uint32_t)cmds[i].Arg);
            } else {
                g_Set.LdacQuality = (uint32_t)cmds[i].Arg;
            }
            break;
        case CmdCodec:
            if (g_SourceReady) {
                SourceSetCodec((uint32_t)cmds[i].Arg);
            } else {
                g_Set.Codec = (uint32_t)cmds[i].Arg;
            }
            break;
        case CmdLdacRate:
            if (g_SourceReady) {
                SourceSetLdacRate((uint32_t)cmds[i].Arg);
            } else {
                g_Set.LdacRate = (uint32_t)cmds[i].Arg;
            }
            break;
        case CmdAacKbps:

            if (g_SourceReady) {
                SourceSetAacKbps((uint32_t)cmds[i].Arg);
            } else {
                g_Set.AacKbps = AacSnapKbps((uint32_t)cmds[i].Arg);
            }
            break;

        case CmdDevice:
            SwitchDevice(cmds[i].Str);
            break;
        case CmdLowLatency:
            if (g_SourceReady) {
                SourceSetLowLatency(cmds[i].Arg != 0);
            } else {
                g_Set.LowLatency = cmds[i].Arg != 0;
            }
            break;
        case CmdAdaptive:
            if (g_SourceReady) {
                SourceSetAdaptive(cmds[i].Arg != 0);
            } else {
                g_Set.Adaptive = cmds[i].Arg != 0;
            }
            break;
        case CmdLead:
            if (g_SourceReady) {
                SourceSetLead((uint32_t)cmds[i].Arg);
            } else {
                g_Set.LeadMs = (uint32_t)cmds[i].Arg;
            }
            break;
        case CmdSleep:
            if (g_Working && g_SourceReady) {
                SourceSleep();
            } else {
                EngineSlept();
            }
            break;
        case CmdWoke:
            WakeCheck();
            if (g_Working && g_SourceReady) {
                SourceWake();
            }
            break;
        case CmdMuteSilences:
            g_Set.MuteSilences = cmds[i].Arg != 0;
            CaptureMuteModeChanged();
            break;
        case CmdScan:

            if (g_Working) {
                DevicesScan((uint32_t)cmds[i].Arg);
            }
            break;
        case CmdHeadset:
            if (g_SourceReady) {
                SourceSetHeadset(cmds[i].Str);
            } else {
                snprintf(g_Set.RemoteAddr, sizeof(g_Set.RemoteAddr), "%s", cmds[i].Str);
            }
            break;
        case CmdForget:
            if (g_Working) {
                DevicesForget(cmds[i].Str);
            }
            break;

        }
    }
}

void
EnginePost(ENGINE_CMD Cmd, int Arg, const char *Str)
{
    bool schedule;

    AcquireSRWLockExclusive(&g_CmdLock);
    if (!g_EngineRunning || g_CmdCount == CMD_QUEUE) {
        ReleaseSRWLockExclusive(&g_CmdLock);
        return;
    }
    g_Cmds[g_CmdCount].Cmd = Cmd;
    g_Cmds[g_CmdCount].Arg = Arg;
    snprintf(g_Cmds[g_CmdCount].Str, sizeof(g_Cmds[0].Str), "%s", Str ? Str : "");
    g_CmdCount++;
    schedule = !g_CmdScheduled;
    g_CmdScheduled = true;
    if (schedule) {
        // Under the lock, so the run loop can't exit between the check and this.
        g_CmdReg.callback = RunCommands;
        g_CmdReg.context = NULL;
        btstack_run_loop_execute_on_main_thread(&g_CmdReg);
    }
    ReleaseSRWLockExclusive(&g_CmdLock);
}

static HANDLE g_Slept;

void
EngineSlept(void)
{
    SetEvent(g_Slept);
}

void
EngineSleep(uint32_t TimeoutMs)
{
    if (!g_EngineRunning) {
        return;
    }
    ResetEvent(g_Slept);
    EnginePost(CmdSleep, 0, NULL);
    if (WaitForSingleObject(g_Slept, TimeoutMs) == WAIT_TIMEOUT) {
        LOG("the headset wasn't disconnected in %lu ms: sleeping anyway", TimeoutMs);
    }
}

// ---------------------------------------------------------------------------

// Runs from the exe's folder (link keys btstack_*.tlv, firmware, log) and
// opens LdacSource.log there.
void
EngineOpenLog(void)
{
    char logPath[MAX_PATH + 32], *slash;

    GetModuleFileNameA(NULL, g_ExeDir, sizeof(g_ExeDir));
    slash = strrchr(g_ExeDir, '\\');
    if (slash) {
        *slash = '\0';
    }
    SetCurrentDirectoryA(g_ExeDir);
    snprintf(logPath, sizeof(logPath), "%s\\LdacSource.log", g_ExeDir);
    LogOpen(logPath);
}

int
EngineMain(void)
{
    HANDLE task;
    DWORD taskIdx = 0;

    LOG("LdacSource %s starting (headset %s)", VERSION, g_Set.RemoteAddr[0] ? g_Set.RemoteAddr : "not chosen yet");
    {
        STATUS *st = StatusLock();
        st->State = LinkStarting;
        st->Message[0] = 0;
        snprintf(st->HeadsetAddr, sizeof(st->HeadsetAddr), "%s", g_Set.RemoteAddr);
        StatusUnlock(true);
    }

#ifdef LDAC_PROFILE
    ProfStart(g_ExeDir);
#endif
    // timeBeginPeriod(1) only while streaming: SourcePublish.
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    if (!task) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    g_Wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_Exited = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_Slept = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!FifoInit(&g_Fifo, FIFO_FRAMES)) {
        LOG("out of memory");
        SetError("Out of memory.");
        g_ExitCode = 1;
        goto done;
    }
    if (!CaptureStart(g_Set.Device, &g_Fifo, g_Wake)) {
        char msg[200];
        LOG("can't capture the output \"%s\" (try --list)", g_Set.Device[0] ? g_Set.Device : "default");
        snprintf(msg, sizeof(msg), "Can't capture the output \"%s\". Pick another one.",
                 g_Set.Device[0] ? g_Set.Device : "default");
        SetError(msg);
        g_ExitCode = 1;
        goto done;
    }
    PublishDevice();
    if (g_TestSeconds) {
        g_ExitCode = RunTest(g_TestSeconds);
        CaptureStop();
        goto done;
    }

    btstack_memory_init();
    btstack_run_loop_init(btstack_run_loop_windows_get_instance());
    if (g_Set.PacketLog) {
        hci_dump_windows_fs_open("hci_dump.pklg", HCI_DUMP_PACKETLOGGER);
        hci_dump_init(hci_dump_windows_fs_get_instance());
        LOG("HCI packet log: %s\\hci_dump.pklg", g_ExeDir);
    } else {
        hci_dump_init(&g_DumpToLog);
        hci_dump_enable_log_level(HCI_DUMP_LOG_LEVEL_INFO, g_Set.BtLog ? 1 : 0);
        hci_dump_enable_log_level(HCI_DUMP_LOG_LEVEL_DEBUG, 0);
    }
    g_ExitDs.source.handle = CreateEventW(NULL, FALSE, FALSE, NULL);
    btstack_run_loop_set_data_source_handler(&g_ExitDs, &ExitDsHandler);
    btstack_run_loop_enable_data_source_callbacks(&g_ExitDs, DATA_SOURCE_CALLBACK_READ);
    btstack_run_loop_add_data_source(&g_ExitDs);
#ifndef LDAC_TRAY
    SetConsoleCtrlHandler(CtrlHandler, TRUE);   // the tray quits through its own menu / WM_ENDSESSION
#endif

    btstack_run_loop_set_timer_handler(&g_BringupTimer, BringupTimeout);
    btstack_run_loop_set_timer(&g_BringupTimer, BRINGUP_TIMEOUT_MS);
    btstack_run_loop_add_timer(&g_BringupTimer);
    if (g_RunSeconds) {
        btstack_run_loop_set_timer_handler(&g_RunTimer, RunTimeout);
        btstack_run_loop_set_timer(&g_RunTimer, g_RunSeconds * 1000);
        btstack_run_loop_add_timer(&g_RunTimer);
    }
    if (g_FakeLostSeconds) {
        static btstack_timer_source_t t;
        btstack_run_loop_set_timer_handler(&t, FakeLost);
        btstack_run_loop_set_timer(&t, g_FakeLostSeconds * 1000);
        btstack_run_loop_add_timer(&t);
    }


    AdapterFind(&g_Adapter);
    LOG("opening the Bluetooth adapter on WinUSB: %s", g_Adapter.Owner == ADAPTER_WINUSB ? g_Adapter.Name : "none found");
    g_Transport = hci_transport_usb_instance();
    if (g_Adapter.Owner == ADAPTER_WINUSB && g_Adapter.Vid != USB_VID_INTEL) {
        LOG("not an Intel adapter: no firmware to load, so it has to work with the one it has");
        btstack_run_loop_set_timer_handler(&g_NoFirmwareTimer, NoFirmware);
        btstack_run_loop_set_timer(&g_NoFirmwareTimer, 0);
        btstack_run_loop_add_timer(&g_NoFirmwareTimer);
    } else {
        IntelFirmwareLoad(g_Transport, g_ExeDir, &FirmwareDone);
    }

    InterlockedExchange(&g_EngineRunning, 1);
    btstack_run_loop_execute();
    AcquireSRWLockExclusive(&g_CmdLock);
    InterlockedExchange(&g_EngineRunning, 0);
    ReleaseSRWLockExclusive(&g_CmdLock);

    CaptureSetAsDefault(false);     // also after a bring-up failure or timeout
    CaptureStop();
    CloseTlv();
    if (g_Set.PacketLog) {
        hci_dump_windows_fs_close();
    }
    if (g_AdapterLost && !g_ShuttingDown) {
        g_ExitCode = EXIT_ADAPTER_LOST;     // the tray says so if it can't start again
    } else if (g_ExitCode && !g_ErrorMsg[0]) {
        SetError("LdacSource stopped (see the log).");
    }

done:
    LOG("LdacSource exiting (code %d)", g_ExitCode);
    if (task) {
        AvRevertMmThreadCharacteristics(task);
    }
    timeEndPeriod(1);
    if (g_Exited) {
        SetEvent(g_Exited);
    }
    return g_ExitCode;
}

#ifndef LDAC_TRAY
int
main(int argc, char **argv)
{
    bool list;
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);
    EngineSetDefaults();
    if (!EngineParseArgs(argc, argv, &list)) {
        PrintUsage();
        return 1;
    }
    if (list) {
        CaptureListDevices();
        return 0;
    }
    EngineOpenLog();
    rc = EngineMain();
    LogClose();
    return rc;
}
#endif
