// LdacSource: Intel firmware loader for legacy-format controllers (the AX201).
//
// After a cold boot the AX201 comes up in its bootloader, and only the Intel
// driver loads its firmware, which it doesn't do once the adapter is on WinUSB.
// This replaces BTstack's chipset/intel/btstack_chipset_intel_firmware.c, which
// misreads the bootloader's Read Version reply (it checks the event length
// instead of hw_platform), takes every controller for the newer TLV format and
// gives up. It also never waited for each fragment's Command Complete and had
// no timeout. The sequence below follows Linux's btintel.c (legacy bootloader
// setup): Read Version -> Secure Boot Params -> .sfi (CSS header, public key,
// signature, then the 4-byte-aligned command groups) -> Intel Reset into the
// boot address the .sfi names -> wait for "booted" -> .ddc -> event mask.
//
// Derived from BTstack's loader: Copyright (C) 2018 BlueKitchen GmbH, under
// BTstack's license (redistribution for personal, non-commercial use, keeping
// this notice; see BTstack's LICENSE file).
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "btstack.h"
#include "hci_dump.h"
#include "ldacsrc.h"

#define STEP_TIMEOUT_MS     5000    // no answer to a step: give up (Linux waits 5 s for the boot)
#define FRAGMENT_MAX        252     // Intel Secure Send fragment (Linux's btintel_secure_send)
#define RSA_HEADER_LEN      644     // CSS 128 + public key 256 + exponent 4 + signature 256
#define DEFAULT_BOOT_ADDR   0x00040800

#define OP_RESET            0x0C03
#define OP_INTEL_RESET      0xFC01
#define OP_READ_VERSION     0xFC05
#define OP_SECURE_SEND      0xFC09
#define OP_BOOT_PARAMS      0xFC0D
#define OP_WRITE_BOOT_PARAMS 0xFC0E
#define OP_EVENT_MASK       0xFC52
#define OP_DDC              0xFC8B

typedef enum {
    ST_RESET,           // HCI Reset: works only if the firmware is already running
    ST_VERSION,
    ST_BOOT_PARAMS,
    ST_FIRMWARE,        // Secure Send blocks
    ST_WAIT_LOADED,     // vendor event 0x06
    ST_WAIT_BOOTED,     // vendor event 0x02
    ST_DDC,
    ST_EVENT_MASK,
    ST_WAIT_MASK,
    ST_DONE,
} STATE;

static struct {
    const hci_transport_t *Transport;
    void      (*Done)(int Result);
    STATE       State;
    uint16_t    Awaiting;           // opcode whose Command Complete we wait for, 0 none
    uint8_t     Status;             // ... and its status
    const uint8_t *Reply;           // ... and its return parameters (status first)
    uint8_t     ReplyLen;
    char        Dir[MAX_PATH];
    char        Name[64];           // ibt-<variant>-<revision>-<fw revision>
    // the bootloader's version
    uint8_t     HwVariant, HwRevision, FwRevision;
    // the .sfi in memory, and where we are in it
    uint8_t    *Fw;
    size_t      FwLen;
    int         Block;              // 0 CSS, 1 key, 2 signature, 3+ payload groups
    size_t      Pos;                // next payload group
    const uint8_t *Frag;            // the current block, still to send
    size_t      FragLeft;
    uint8_t     FragType;
    uint32_t    BootAddr;
    bool        Loaded;             // vendor event 0x06 came
    uint8_t     LoadResult;
    bool        Booted;             // vendor event 0x02 came
    // the .ddc
    uint8_t    *Ddc;
    size_t      DdcLen;
    size_t      DdcPos;
    uint64_t    Start;
    btstack_timer_source_t Timer;
    uint8_t     Out[300];           // the transport sends from here: one packet at a time
} F;

static void Step(void);

static void
Finish(int Result)
{
    void (*done)(int) = F.Done;
    btstack_run_loop_remove_timer(&F.Timer);
    free(F.Fw);
    free(F.Ddc);
    F.Fw = F.Ddc = NULL;
    F.State = ST_DONE;
    F.Done = NULL;
    if (done) {
        done(Result);
    }
}

static void
Fail(const char *Why)
{
    LOG("Intel firmware: %s", Why);
    Finish(1);
}

static void
Timeout(btstack_timer_source_t *T)
{
    char why[96];
    UNUSED(T);
    snprintf(why, sizeof(why), "no answer from the controller (step %d, opcode 0x%04X)", F.State, F.Awaiting);
    Fail(why);
}

// Something happened: give the next step its own STEP_TIMEOUT_MS.
static void
Rearm(void)
{
    btstack_run_loop_remove_timer(&F.Timer);
    btstack_run_loop_set_timer_handler(&F.Timer, Timeout);
    btstack_run_loop_set_timer(&F.Timer, STEP_TIMEOUT_MS);
    btstack_run_loop_add_timer(&F.Timer);
}

static bool
CanSend(uint8_t Type)
{
    return !F.Transport->can_send_packet_now || F.Transport->can_send_packet_now(Type);
}

static void
SendPacket(uint8_t Type, uint16_t Size)
{
    hci_dump_packet(Type, 0, F.Out, Size);
    F.Transport->send_packet(Type, F.Out, Size);
}

// A command; Wait: its Command Complete gates the next step.
static void
SendCmd(uint16_t Opcode, const void *Params, uint8_t Len, bool Wait)
{
    little_endian_store_16(F.Out, 0, Opcode);
    F.Out[2] = Len;
    if (Len) {
        memcpy(&F.Out[3], Params, Len);
    }
    F.Awaiting = Wait ? Opcode : 0;
    SendPacket(HCI_COMMAND_DATA_PACKET, (uint16_t)(3 + Len));
}

// In its bootloader the controller takes Secure Send (0xFC09) on the bulk
// endpoint, i.e. as an "ACL" packet (Linux's btusb does the same), and answers
// with a Command Complete.
static void
SendFragment(void)
{
    uint8_t len = (uint8_t)min(F.FragLeft, FRAGMENT_MAX);
    little_endian_store_16(F.Out, 0, OP_SECURE_SEND);
    F.Out[2] = (uint8_t)(1 + len);
    F.Out[3] = F.FragType;
    memcpy(&F.Out[4], F.Frag, len);
    F.Frag += len;
    F.FragLeft -= len;
    F.Awaiting = OP_SECURE_SEND;
    SendPacket(HCI_ACL_DATA_PACKET, (uint16_t)(4 + len));
}

static bool
LoadFile(const char *Ext, uint8_t **Data, size_t *Len, bool Quiet)
{
    char path[MAX_PATH + 80];
    FILE *f;
    long n;

    snprintf(path, sizeof(path), "%s\\%s.%s", F.Dir, F.Name, Ext);
    f = fopen(path, "rb");
    if (!f) {
        if (!Quiet) {
            LOG("Intel firmware: can't open %s", path);
        }
        return false;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *Data = n > 0 ? (uint8_t *)malloc((size_t)n) : NULL;
    *Len = *Data ? fread(*Data, 1, (size_t)n, f) : 0;
    fclose(f);
    if (*Len != (size_t)n || n <= 0) {
        LOG("Intel firmware: can't read %s", path);
        free(*Data);
        *Data = NULL;
        return false;
    }
    return true;
}

// The next Secure Send block of the .sfi: false when all are sent.
static bool
NextBlock(void)
{
    size_t len = 0;

    switch (F.Block++) {
    case 0: F.FragType = 0x00; F.Frag = F.Fw;       F.FragLeft = 128; return true;  // CSS header
    case 1: F.FragType = 0x03; F.Frag = F.Fw + 128; F.FragLeft = 256; return true;  // public key
    case 2: F.FragType = 0x02; F.Frag = F.Fw + 388; F.FragLeft = 256;               // signature (after the exponent)
        F.Pos = RSA_HEADER_LEN;
        return true;
    default:
        break;
    }
    // Payload: HCI commands, sent in groups whose length is a multiple of 4
    // (the file pads with Intel NOPs so that works out). The boot address is
    // in the Write Boot Params command among them.
    while (F.Pos + len + 3 <= F.FwLen) {
        const uint8_t *cmd = F.Fw + F.Pos + len;
        if (little_endian_read_16(cmd, 0) == OP_WRITE_BOOT_PARAMS && F.Pos + len + 7 <= F.FwLen) {
            F.BootAddr = little_endian_read_32(cmd, 3);
        }
        len += 3 + cmd[2];
        if (F.Pos + len > F.FwLen) {
            break;
        }
        if (!(len % 4)) {
            F.FragType = 0x01;
            F.Frag = F.Fw + F.Pos;
            F.FragLeft = len;
            F.Pos += len;
            return true;
        }
    }
    if (F.Pos != F.FwLen) {
        LOG("Intel firmware: %zu bytes left over at the end of %s.sfi", F.FwLen - F.Pos, F.Name);
    }
    return false;
}

static void
Step(void)
{
    uint8_t p[8];

    if (F.State == ST_DONE || F.Awaiting) {
        return;
    }
    switch (F.State) {
    case ST_VERSION:
        if (!CanSend(HCI_COMMAND_DATA_PACKET)) return;
        p[0] = 0xFF;    // ask for the new format: legacy controllers answer in theirs anyway
        SendCmd(OP_READ_VERSION, p, 1, true);
        break;

    case ST_BOOT_PARAMS:
        if (!CanSend(HCI_COMMAND_DATA_PACKET)) return;
        SendCmd(OP_BOOT_PARAMS, NULL, 0, true);
        break;

    case ST_FIRMWARE:
        if (!CanSend(HCI_ACL_DATA_PACKET)) return;
        if (!F.FragLeft && !NextBlock()) {
            LOG("Intel firmware: sent in %u ms, boot address 0x%08X", (unsigned)((NowTicks() - F.Start) / TICKS_PER_MS),
                F.BootAddr);
            F.State = ST_WAIT_LOADED;
            Step();
            return;
        }
        SendFragment();
        break;

    case ST_WAIT_LOADED:
        if (!F.Loaded) return;
        if (F.LoadResult) {
            LOG("Intel firmware: the controller rejected %s.sfi (result 0x%02X)", F.Name, F.LoadResult);
            Finish(1);
            return;
        }
        if (!CanSend(HCI_COMMAND_DATA_PACKET)) return;
        // Intel Reset: soft, patch enable, no DDC reload, boot from the address.
        p[0] = 0x00; p[1] = 0x01; p[2] = 0x00; p[3] = 0x01;
        little_endian_store_32(p, 4, F.BootAddr);
        F.State = ST_WAIT_BOOTED;
        SendCmd(OP_INTEL_RESET, p, 8, false);     // no Command Complete: it answers by booting
        break;

    case ST_WAIT_BOOTED:
        if (!F.Booted) return;
        LOG("Intel firmware: running (%u ms after start)", (unsigned)((NowTicks() - F.Start) / TICKS_PER_MS));
        if (!LoadFile("ddc", &F.Ddc, &F.DdcLen, false)) {
            LOG("Intel firmware: going on without the .ddc (default device configuration)");
        }
        F.DdcPos = 0;
        F.State = ST_DDC;
        Step();
        break;

    case ST_DDC:
        if (!CanSend(HCI_COMMAND_DATA_PACKET)) return;
        if (F.Ddc && F.DdcPos < F.DdcLen) {
            uint8_t len = (uint8_t)(F.Ddc[F.DdcPos] + 1);     // length byte, then id + data
            if (F.DdcPos + len > F.DdcLen) {
                LOG("Intel firmware: %s.ddc is cut short; ignoring its end", F.Name);
                F.DdcPos = F.DdcLen;
            } else {
                SendCmd(OP_DDC, F.Ddc + F.DdcPos, len, true);
                F.DdcPos += len;
                break;
            }
        }
        F.State = ST_EVENT_MASK;
        Step();
        break;

    case ST_EVENT_MASK:
        if (!CanSend(HCI_COMMAND_DATA_PACKET)) return;
        memset(p, 0, sizeof(p));
        p[0] = 0x87; p[1] = 0x0C;                   // Linux's btintel_set_event_mask (no debug events)
        F.State = ST_WAIT_MASK;                     // done at its Command Complete
        SendCmd(OP_EVENT_MASK, p, 8, true);
        break;

    default:
        break;
    }
}

static void
OnVersion(void)
{
    // Legacy: status, hw_platform (0x37), hw_variant, hw_revision, fw_variant,
    // fw_revision, build num/week/year, patch: 10 bytes.
    const uint8_t *r = F.Reply;
    if (F.Status) {
        Fail("Read Version failed");
        return;
    }
    if (F.ReplyLen != 10 || r[1] != 0x37) {
        Fail("this controller answers in Intel's new (TLV) format, i.e. it's newer than the AX201: not supported");
        return;
    }
    F.HwVariant = r[2];
    F.HwRevision = r[3];
    F.FwRevision = r[5];
    if (r[4] == 0x23) {
        LOG("Intel firmware: already running (variant 0x%02X)", r[2]);
        Finish(0);
        return;
    }
    if (r[4] != 0x06) {
        char why[64];
        snprintf(why, sizeof(why), "unknown firmware variant 0x%02X", r[4]);
        Fail(why);
        return;
    }
    switch (F.HwVariant) {
    case 0x11: case 0x12: case 0x13: case 0x14:     // JfP, ThP, HrP, CcP
        snprintf(F.Name, sizeof(F.Name), "ibt-%u-%u-%u", F.HwVariant, F.HwRevision, F.FwRevision);
        break;
    default: {
        char why[64];
        snprintf(why, sizeof(why), "hardware variant 0x%02X isn't one we have firmware for", F.HwVariant);
        Fail(why);
        return;
    }
    }
    F.State = ST_BOOT_PARAMS;
}

static void
OnBootParams(void)
{
    // status, otp format/content/patch, dev revid (2), secure boot, key from
    // hdr, key type, otp/api/debug lock, otp bdaddr (6), min fw build (3),
    // limited cce, unlocked state.
    if (F.Status || F.ReplyLen < 23) {
        Fail("Read Secure Boot Params failed");
        return;
    }
    if (F.Reply[21] != 0) {
        Fail("this bootloader wants a firmware loading method we don't do (limited CCE)");
        return;
    }
    if (!LoadFile("sfi", &F.Fw, &F.FwLen, false)) {
        Finish(1);
        return;
    }
    if (F.FwLen < RSA_HEADER_LEN) {
        Fail("the .sfi is too short");
        return;
    }
    LOG("Intel firmware: the controller is in its bootloader: loading %s.sfi (%zu bytes)", F.Name, F.FwLen);
    F.BootAddr = DEFAULT_BOOT_ADDR;
    F.Block = 0;
    F.FragLeft = 0;
    F.Loaded = F.Booted = false;
    F.State = ST_FIRMWARE;
}

static void
PacketHandler(uint8_t PacketType, uint8_t *Packet, uint16_t Size)
{
    uint16_t opcode;
    UNUSED(PacketType);     // in its bootloader it sends events on the bulk ("ACL") endpoint

    hci_dump_packet(HCI_EVENT_PACKET, 1, Packet, Size);
    if (F.State == ST_DONE || Size < 2) {
        return;
    }
    switch (Packet[0]) {
    case HCI_EVENT_COMMAND_COMPLETE:
        if (Size < 6) return;
        opcode = little_endian_read_16(Packet, 3);
        if (F.State == ST_RESET && opcode == OP_RESET) {
            if (Packet[5] == 0) {
                Finish(0);          // the firmware is running already
                return;
            }
            F.State = ST_VERSION;
            Rearm();
            break;
        }
        if (!F.Awaiting || opcode != F.Awaiting) {
            return;
        }
        F.Awaiting = 0;
        F.Status = Packet[5];
        F.Reply = &Packet[5];
        F.ReplyLen = (uint8_t)min(Size - 5, Packet[1] - 3);
        Rearm();
        if (opcode == OP_READ_VERSION) {
            OnVersion();
        } else if (opcode == OP_BOOT_PARAMS) {
            OnBootParams();
        } else if (opcode == OP_SECURE_SEND && F.Status) {
            char why[64];
            snprintf(why, sizeof(why), "Secure Send failed (status 0x%02X)", F.Status);
            Fail(why);
        } else if (opcode == OP_EVENT_MASK) {
            Finish(0);
        }
        if (F.State == ST_DONE) return;
        break;

    case HCI_EVENT_COMMAND_STATUS:
        // The bootloader may refuse HCI Reset with a Command Status.
        if (Size >= 6 && F.State == ST_RESET && little_endian_read_16(Packet, 4) == OP_RESET) {
            F.State = ST_VERSION;
            Rearm();
            break;
        }
        return;

    case HCI_EVENT_VENDOR_SPECIFIC:
        if (Size < 3) return;
        if (Packet[2] == 0x06) {                    // Secure Send result: result, opcode, status
            F.Loaded = true;
            F.LoadResult = Size >= 4 ? Packet[3] : 0xFF;
            Rearm();
        } else if (Packet[2] == 0x02) {             // booted into the operational firmware
            F.Booted = true;
            Rearm();
        } else if (F.State == ST_RESET) {
            F.State = ST_VERSION;                   // whatever it says: Reset didn't work
            Rearm();
        }
        break;

    case HCI_EVENT_TRANSPORT_PACKET_SENT:
        break;                                      // F.Out is free again: Step() may send

    default:
        return;
    }
    Step();
}

void
IntelFirmwareLoad(const void *Transport, const char *Dir, void (*Done)(int Result))
{
    memset(&F, 0, sizeof(F));
    F.Transport = (const hci_transport_t *)Transport;
    F.Done = Done;
    F.Start = NowTicks();
    strncpy(F.Dir, Dir, sizeof(F.Dir) - 1);
    F.Transport->register_packet_handler(&PacketHandler);
    F.Transport->open();
    F.State = ST_RESET;
    Rearm();
    SendCmd(OP_RESET, NULL, 0, false);
}
