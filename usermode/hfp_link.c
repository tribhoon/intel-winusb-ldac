// LdacSource: HFP service level connection, for the headset's battery level.
//
// We're the audio gateway (the phone's role), on BTstack's HFP AG. No call,
// no audio: the service level connection (RFCOMM + AT commands) is all a
// headset needs to report its battery, either as HFP 1.7 HF indicator 2
// (AT+BIEV=2,<0..100>) or as Apple's AT+IPHONEACCEV (0..9). Once A2DP is up
// we connect it, unless the headset did. All on the BTstack thread.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "btstack.h"
#include "ldacsrc.h"

#define HFP_RFCOMM_CHANNEL  1
#define HFP_CONNECT_DELAY_MS 1500   // after A2DP: the headset often opens HFP itself

static struct {
    bool        Enabled;
    hci_con_handle_t Acl;           // SLC up: its ACL; HCI_CON_HANDLE_INVALID otherwise
    bool        Connecting;
    bool        Wanted;             // A2DP is up with the chosen headset: have an SLC
    bd_addr_t   Addr;
    int         Battery;            // 0..100, -1 unknown
    btstack_timer_source_t Timer;
    btstack_packet_callback_registration_t Reg;
} H;

static uint8_t g_HfpSdp[200];

// Phone-side indicators the HF expects (AT+CIND): no network service, no call.
static hfp_ag_indicator_t g_AgIndicators[] = {
    // index, name, min, max, status, mandatory, enabled, changed
    { 1, "service",   0, 1, 0, 0, 1, 0 },
    { 2, "call",      0, 1, 0, 1, 1, 0 },
    { 3, "callsetup", 0, 3, 0, 1, 1, 0 },
    { 4, "battchg",   0, 5, 5, 0, 0, 0 },
    { 5, "signal",    0, 5, 0, 0, 1, 0 },
    { 6, "roam",      0, 1, 0, 0, 1, 0 },
    { 7, "callheld",  0, 2, 0, 1, 1, 0 },
};
static const char *g_CallHold[] = { "0", "1", "2" };
// HF indicators: 1 = enhanced safety (off), 2 = battery level (on). Both
// listed, in this order, because BTstack takes AT+BIEV's first number (the
// indicator's assigned number) for a position in this list: with battery
// alone, "AT+BIEV=2,100" (Galaxy Buds) fell past its end and got ERROR.
static hfp_generic_status_indicator_t g_HfIndicators[] = { { 1, 0 }, { 2, 1 } };
static uint8_t g_Codecs[] = { HFP_CODEC_CVSD };

static void
SetBattery(int Pct, const char *How)
{
    if (Pct != H.Battery) {
        if (Pct >= 0) {
            LOG("headset battery %d%% (%s)", Pct, How);
        }
        H.Battery = Pct;
        SourcePublish();
    }
}

int
HfpBattery(void)
{
    return H.Battery;
}

static void
ConnectTimer(btstack_timer_source_t *T)
{
    uint8_t st;
    UNUSED(T);
    if (!H.Wanted || H.Acl != HCI_CON_HANDLE_INVALID || H.Connecting) {
        return;
    }
    st = hfp_ag_establish_service_level_connection(H.Addr);
    if (st == ERROR_CODE_SUCCESS) {
        H.Connecting = true;
        LOG("HFP: connecting (for the battery level)");
    } else {
        LOG("HFP: can't connect (status 0x%02X)", st);
    }
}

static void
HfpHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    bd_addr_t addr;
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET || hci_event_packet_get_type(Packet) != HCI_EVENT_HFP_META) {
        return;
    }
    switch (hci_event_hfp_meta_get_subevent_code(Packet)) {
    case HFP_SUBEVENT_SERVICE_LEVEL_CONNECTION_ESTABLISHED:
        H.Connecting = false;
        if (hfp_subevent_service_level_connection_established_get_status(Packet) != ERROR_CODE_SUCCESS) {
            LOG("HFP: connection failed (status 0x%02X); no battery level",
                hfp_subevent_service_level_connection_established_get_status(Packet));
            break;
        }
        hfp_subevent_service_level_connection_established_get_bd_addr(Packet, addr);
        if (bd_addr_cmp(addr, SourceRemote())) {
            LOG("HFP: %s connected, but it isn't the headset in use: disconnecting", bd_addr_to_str(addr));
            hfp_ag_release_service_level_connection(
                hfp_subevent_service_level_connection_established_get_acl_handle(Packet));
            break;
        }
        // The headset may have opened it before A2DP was up.
        H.Wanted = true;
        bd_addr_copy(H.Addr, addr);
        H.Acl = hfp_subevent_service_level_connection_established_get_acl_handle(Packet);
        LOG("HFP: service level connection up (no audio): waiting for the battery level");
        break;

    case HFP_SUBEVENT_SERVICE_LEVEL_CONNECTION_RELEASED:
        if (H.Acl != HCI_CON_HANDLE_INVALID) {
            LOG("HFP: disconnected");
        }
        H.Acl = HCI_CON_HANDLE_INVALID;
        H.Connecting = false;
        SetBattery(-1, "");
        break;

    case HFP_SUBEVENT_HF_INDICATOR:
        if (hfp_subevent_hf_indicator_get_uuid(Packet) == 2) {
            SetBattery(min(100, (int)hfp_subevent_hf_indicator_get_value(Packet)), "HF indicator");
        }
        break;

    case HFP_SUBEVENT_APPLE_BATTERY_LEVEL: {
        // 0..9 = 10%..100%. BTstack's AG sends this event without the ACL
        // handle (4 bytes, level in byte 3), but its getter reads byte 5:
        // past the end, so it said 10% for the H1's 40%.
        int level = Size >= 6 ? hfp_subevent_apple_battery_level_get_battery_level(Packet) : Packet[3];
        SetBattery((min(level, 9) + 1) * 10, "IPHONEACCEV");
        break;
    }

    case HFP_SUBEVENT_APPLE_ACCESSORY_INFORMATION:
        LOG("HFP: headset says it does Apple's accessory extensions (features 0x%02X)",
            hfp_subevent_apple_accessory_information_get_features(Packet));
        break;

    default:
        break;
    }
}

// A2DP is up with the chosen headset (or went down).
void
HfpOnA2dpConnected(const uint8_t *Addr)
{
    if (!H.Enabled) {
        return;
    }
    H.Wanted = true;
    bd_addr_copy(H.Addr, (uint8_t *)Addr);
    btstack_run_loop_remove_timer(&H.Timer);
    btstack_run_loop_set_timer_handler(&H.Timer, ConnectTimer);
    btstack_run_loop_set_timer(&H.Timer, HFP_CONNECT_DELAY_MS);
    btstack_run_loop_add_timer(&H.Timer);
}

void
HfpDisconnect(void)
{
    H.Wanted = false;
    btstack_run_loop_remove_timer(&H.Timer);
    if (H.Acl != HCI_CON_HANDLE_INVALID) {
        hfp_ag_release_service_level_connection(H.Acl);
    }
}

void
HfpInit(void)
{
    // Three-way calling, though there are no calls: the H1 asks AT+CHLD=?
    // whatever we advertise, and without it BTstack never answers, so the H1
    // stops there and never gets to AT+XAPL and its battery level.
    uint32_t features = (1 << HFP_AGSF_HF_INDICATORS) | (1 << HFP_AGSF_EXTENDED_ERROR_RESULT_CODES) |
                        (1 << HFP_AGSF_ENHANCED_CALL_STATUS) | (1 << HFP_AGSF_THREE_WAY_CALLING);

    memset(&H, 0, sizeof(H));
    H.Acl = HCI_CON_HANDLE_INVALID;
    H.Battery = -1;
    if (!g_Set.Hfp) {
        LOG("HFP off (--no-hfp): no battery level");
        return;
    }
    H.Enabled = true;
    rfcomm_init();
    hfp_ag_init(HFP_RFCOMM_CHANNEL);
    hfp_ag_init_supported_features(features);
    hfp_ag_init_codecs(sizeof(g_Codecs), g_Codecs);
    hfp_ag_init_ag_indicators(ARRAYSIZE(g_AgIndicators), g_AgIndicators);
    hfp_ag_init_hf_indicators(ARRAYSIZE(g_HfIndicators), g_HfIndicators);
    hfp_ag_init_call_hold_services(ARRAYSIZE(g_CallHold), g_CallHold);
    hfp_ag_init_apple_identification("LdacSource", 0x02);      // +XAPL: we take battery reports
    hfp_ag_register_packet_handler(&HfpHandler);
    memset(g_HfpSdp, 0, sizeof(g_HfpSdp));
    hfp_ag_create_sdp_record_with_codecs(g_HfpSdp, sdp_create_service_record_handle(), HFP_RFCOMM_CHANNEL,
                                         "LdacSource", 0, features, sizeof(g_Codecs), g_Codecs);
    sdp_register_service(g_HfpSdp);
}
