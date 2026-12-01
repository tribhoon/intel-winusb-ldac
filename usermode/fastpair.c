// LdacSource: the headset's battery level over Google Fast Pair's Message
// Stream.
//
// Fast Pair headsets (most recent Android-oriented ones, the H1 included)
// offer an RFCOMM service, UUID df21fe2c-2515-4fdb-8886-f12c4d67927c. Once a
// phone opens it, the headset sends "device information" messages over it,
// the battery level among them: that's where Android's battery level comes
// from for headsets that don't report it over HFP. Each message is
// group (1 byte), code (1), length (2, big-endian), data. Battery updated is
// group 0x03, code 0x03: one byte per battery (single, or left/right/case),
// bit 7 = charging, bits 0-6 = level 0-100, 0x7F = unknown.
//
// Public spec: developers.google.com/nearby/fast-pair/specifications/extensions/messagestream
// All on the BTstack thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "btstack.h"
#include "ldacsrc.h"

#define FP_CONNECT_DELAY_MS 4000    // after A2DP: let AVRCP and HFP settle first

#define FP_GROUP_BLUETOOTH  0x01
#define FP_GROUP_DEVICE     0x03
#define FP_GROUP_ACK        0xFF
#define FP_DEV_MODEL_ID     0x01
#define FP_DEV_BLE_ADDRESS  0x02
#define FP_DEV_BATTERY      0x03
#define FP_DEV_REMAINING    0x04
#define FP_DEV_PLATFORM     0x08

static const uint8_t g_FpUuid[16] = {
    0xdf, 0x21, 0xfe, 0x2c, 0x25, 0x15, 0x4f, 0xdb, 0x88, 0x86, 0xf1, 0x2c, 0x4d, 0x67, 0x92, 0x7c
};

static struct {
    bool        Wanted;
    bd_addr_t   Addr;
    uint8_t     Channel;            // from SDP, 0 = none found
    uint16_t    Cid;                // open RFCOMM channel, 0 = none
    bool        Querying;
    bool        Tried;              // once per A2DP connection
    int         Battery;            // 0..100, -1 unknown
    bool        Charging;
    uint8_t     Buf[256];           // a message split across RFCOMM packets
    uint16_t    BufLen;
    uint8_t     SendStep;           // messages sent after opening
    bool        ZeroLogged;
    btstack_timer_source_t Timer;
    btstack_context_callback_registration_t SdpReg;
} F;

int
FastPairBattery(void)
{
    return F.Battery;
}

static void
SetBattery(int Pct, bool Charging)
{
    if (Pct != F.Battery || Charging != F.Charging) {
        if (Pct >= 0) {
            LOG("headset battery %d%%%s (Fast Pair)", Pct, Charging ? ", charging" : "");
        }
        F.Battery = Pct;
        F.Charging = Charging;
        SourcePublish();
    }
}

static void
OnMessage(uint8_t Group, uint8_t Code, const uint8_t *Data, uint16_t Len)
{
    char hex[3 * 32 + 1];
    int i, best = -1;
    bool charging = false;

    for (i = 0; i < Len && i < 32; i++) {
        snprintf(hex + 3 * i, 4, " %02X", Data[i]);
    }
    hex[3 * min(Len, 32)] = 0;
    LOG("Fast Pair: message %02X/%02X, %u bytes:%s", Group, Code, Len, hex);

    if (Group == FP_GROUP_DEVICE && Code == FP_DEV_BATTERY) {
        // One battery, or left/right/case: show the lowest bud (the case is
        // only charging them).
        for (i = 0; i < Len && i < 2; i++) {
            int level = Data[i] & 0x7F;
            if (level <= 100 && (best < 0 || level < best)) {
                best = level;
                charging = (Data[i] & 0x80) != 0;
            }
        }
        if (best == 0 && !charging) {
            // A headset that's on isn't at 0%: the H1 sends zeros here
            // (and "no active components"), so it's no level at all.
            if (!F.ZeroLogged) {
                LOG("Fast Pair: the headset reports 0%%, i.e. no real battery level");
                F.ZeroLogged = true;
            }
            best = -1;
        }
        SetBattery(best, charging);
    }
}

static void
OnData(const uint8_t *Data, uint16_t Len)
{
    if (F.BufLen + Len > sizeof(F.Buf)) {
        F.BufLen = 0;               // lost sync: start over with this packet
        if (Len > sizeof(F.Buf)) {
            return;
        }
    }
    memcpy(F.Buf + F.BufLen, Data, Len);
    F.BufLen += Len;
    while (F.BufLen >= 4) {
        uint16_t n = big_endian_read_16(F.Buf, 2);
        if (4 + n > sizeof(F.Buf)) {
            F.BufLen = 0;
            return;
        }
        if (F.BufLen < 4 + n) {
            return;
        }
        OnMessage(F.Buf[0], F.Buf[1], F.Buf + 4, n);
        memmove(F.Buf, F.Buf + 4 + n, F.BufLen - 4 - n);
        F.BufLen -= 4 + n;
    }
}

static void
RfcommHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    UNUSED(Channel);

    if (PacketType == RFCOMM_DATA_PACKET) {
        OnData(Packet, Size);
        return;
    }
    if (PacketType != HCI_EVENT_PACKET) {
        return;
    }
    switch (hci_event_packet_get_type(Packet)) {
    case RFCOMM_EVENT_CHANNEL_OPENED:
        if (rfcomm_event_channel_opened_get_status(Packet)) {
            LOG("Fast Pair: message stream didn't open (status 0x%02X)", rfcomm_event_channel_opened_get_status(Packet));
            F.Cid = 0;
            break;
        }
        F.Cid = rfcomm_event_channel_opened_get_rfcomm_cid(Packet);
        F.BufLen = 0;
        F.SendStep = 0;
        LOG("Fast Pair: message stream open (RFCOMM channel %u)", F.Channel);
        rfcomm_request_can_send_now_event(F.Cid);
        break;
    case RFCOMM_EVENT_CAN_SEND_NOW: {
        // What a phone says first: its platform (Android, API 34), its
        // capabilities, and a request for the active components.
        static const uint8_t msgs[][6] = {
            { FP_GROUP_DEVICE, FP_DEV_PLATFORM, 0x00, 0x02, 0x01, 0x22 },
            { FP_GROUP_DEVICE, 0x07, 0x00, 0x01, 0x00, 0 },
            { FP_GROUP_DEVICE, 0x05, 0x00, 0x00, 0, 0 },
        };
        static const uint8_t lens[] = { 6, 5, 4 };
        if (F.Cid && F.SendStep < ARRAYSIZE(lens)) {
            rfcomm_send(F.Cid, (uint8_t *)msgs[F.SendStep], lens[F.SendStep]);
            F.SendStep++;
            if (F.SendStep < ARRAYSIZE(lens)) {
                rfcomm_request_can_send_now_event(F.Cid);
            }
        }
        break;
    }
    case RFCOMM_EVENT_CHANNEL_CLOSED:
        if (F.Cid) {
            LOG("Fast Pair: message stream closed");
        }
        F.Cid = 0;
        SetBattery(-1, false);
        break;
    default:
        break;
    }
}

static void
SdpHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    uint8_t st;
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET) {
        return;
    }
    switch (hci_event_packet_get_type(Packet)) {
    case SDP_EVENT_QUERY_RFCOMM_SERVICE:
        F.Channel = sdp_event_query_rfcomm_service_get_rfcomm_channel(Packet);
        break;
    case SDP_EVENT_QUERY_COMPLETE:
        F.Querying = false;
        if (!F.Wanted) {
            break;
        }
        if (!F.Channel) {
            LOG("Fast Pair: the headset has no message stream (not a Fast Pair headset)");
            break;
        }
        st = rfcomm_create_channel(&RfcommHandler, F.Addr, F.Channel, &F.Cid);
        if (st != ERROR_CODE_SUCCESS) {
            LOG("Fast Pair: can't open the message stream (status 0x%02X)", st);
            F.Cid = 0;
        }
        break;
    default:
        break;
    }
}

static void
StartQuery(void *Ctx)
{
    UNUSED(Ctx);
    if (!F.Wanted || F.Cid) {
        F.Querying = false;
        return;
    }
    F.Channel = 0;
    if (sdp_client_query_rfcomm_channel_and_name_for_uuid128(&SdpHandler, F.Addr, g_FpUuid) != ERROR_CODE_SUCCESS) {
        F.Querying = false;
        LOG("Fast Pair: SDP query couldn't start");
    }
}

static void
ConnectTimer(btstack_timer_source_t *T)
{
    UNUSED(T);
    if (!F.Wanted || F.Cid || F.Querying) {
        return;
    }
    F.Querying = true;
    F.SdpReg.callback = &StartQuery;
    F.SdpReg.context = NULL;
    sdp_client_register_query_callback(&F.SdpReg);      // runs when SDP is free
}

void
FastPairOnA2dpConnected(const uint8_t *Addr)
{
    if (!g_Set.FastPair) {
        return;
    }
    F.Wanted = true;
    bd_addr_copy(F.Addr, (uint8_t *)Addr);
    btstack_run_loop_remove_timer(&F.Timer);
    btstack_run_loop_set_timer_handler(&F.Timer, ConnectTimer);
    btstack_run_loop_set_timer(&F.Timer, FP_CONNECT_DELAY_MS);
    btstack_run_loop_add_timer(&F.Timer);
}

void
FastPairDisconnect(void)
{
    F.Wanted = false;
    btstack_run_loop_remove_timer(&F.Timer);
    if (F.Cid) {
        rfcomm_disconnect(F.Cid);
    }
}

void
FastPairInit(void)
{
    memset(&F, 0, sizeof(F));
    F.Battery = -1;
    if (g_Set.FastPair && !g_Set.Hfp) {
        rfcomm_init();              // else HfpInit did
    }
}
