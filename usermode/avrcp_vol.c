// LdacSource: AVRCP.
//
// Absolute volume (AVRCP 1.4, category 2): we're the controller. The mirrored
// endpoint's master volume (0..100 %) maps to the headset's absolute volume
// (0..127): Windows' slider drives the headset's amplifier, and the headset's
// own buttons (VOLUME_CHANGED notifications) move Windows' slider. The PCM
// itself is sent at full scale, as with Windows' own A2DP stack.
//
// Headset buttons (category 1): we're also a target; play/pause/next/previous
// become the Windows media keys.
#include <windows.h>
#include <string.h>
#include "btstack.h"
#include "ldacsrc.h"

#define CONNECT_DELAY_MS 1500      // give the headset the chance to connect AVRCP itself
#define ECHO_GUARD_MS    600       // ignore headset volume reports this soon after we set it
#define RETRY_MS         300

static struct {
    uint16_t Cid;
    bd_addr_t Addr;
    bool     Connecting;
    bool     InFlight;
    bool     AbsVolOk;             // the headset accepted absolute volume
    int      Sent;                 // last absolute volume sent, -1 none
    int      HeadsetVol;           // last one the headset reported, -1 none
    uint64_t SentAt;
    bool     Playing;
    btstack_timer_source_t ConnectTimer, RetryTimer;
} A;

static volatile LONG g_WantVol = -1;            // from the endpoint, 0..127
static volatile LONG g_PostPending;
static btstack_context_callback_registration_t g_Post;

static uint8_t g_SdpTarget[200];
static uint8_t g_SdpController[200];

static void SendVolume(void);

int
AvrcpHeadsetVolume(void)
{
    return A.HeadsetVol >= 0 ? A.HeadsetVol : A.Sent;
}

// The headset applies the volume: from now on Windows' software volume (if
// the mirrored endpoint has one) is taken back out of the PCM, so it isn't
// applied twice.
static void
SetAbsVolOk(bool On)
{
    if (On && !g_Set.Avrcp) {
        return;
    }
    if (A.AbsVolOk != On) {
        A.AbsVolOk = On;
        if (On) {
            LOG("headset does absolute volume: Windows' volume now sets the headset's");
        }
        CaptureSetCompensation(On);
    }
}

static int
ToAbs(float Level)
{
    int v = (int)(Level * 127.0f + 0.5f);
    return v < 0 ? 0 : v > 127 ? 127 : v;
}

static void
RetryTimer(btstack_timer_source_t *T)
{
    UNUSED(T);
    A.InFlight = false;
    SendVolume();
}

static void
SendVolume(void)
{
    int want = (int)g_WantVol;
    uint8_t st;

    if (!g_Set.Avrcp || !A.Cid || want < 0 || A.InFlight || want == A.Sent) {
        return;
    }
    st = avrcp_controller_set_absolute_volume(A.Cid, (uint8_t)want);
    if (st == ERROR_CODE_SUCCESS) {
        A.InFlight = true;
        A.Sent = want;
        A.SentAt = NowTicks();
    }
    // Busy or not: look again shortly (the response normally comes first).
    btstack_run_loop_remove_timer(&A.RetryTimer);
    btstack_run_loop_set_timer_handler(&A.RetryTimer, RetryTimer);
    btstack_run_loop_set_timer(&A.RetryTimer, RETRY_MS);
    btstack_run_loop_add_timer(&A.RetryTimer);
}

static void
PostedVolume(void *Ctx)
{
    UNUSED(Ctx);
    InterlockedExchange(&g_PostPending, 0);
    SendVolume();
}

// Capture's endpoint-volume callback (COM thread).
static void
OnEndpointVolume(float Level)
{
    InterlockedExchange(&g_WantVol, ToAbs(Level));
    if (InterlockedExchange(&g_PostPending, 1) == 0) {
        g_Post.callback = PostedVolume;
        g_Post.context = NULL;
        btstack_run_loop_execute_on_main_thread(&g_Post);
    }
}

static void
ConnectTimer(btstack_timer_source_t *T)
{
    uint16_t cid = 0;
    uint8_t st;
    UNUSED(T);
    if (A.Cid || A.Connecting || !SourceConnected()) {
        return;
    }
    st = avrcp_connect(A.Addr, &cid);
    if (st == ERROR_CODE_SUCCESS) {
        A.Connecting = true;
    } else {
        LOG("AVRCP connect couldn't start (status 0x%02X)", st);
    }
}

static void
SendMediaKey(WORD Vk)
{
    INPUT in[2];
    memset(in, 0, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = Vk;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

static void
AvrcpHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    bd_addr_t addr;
    uint8_t status;
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET || hci_event_packet_get_type(Packet) != HCI_EVENT_AVRCP_META) {
        return;
    }
    switch (hci_event_avrcp_meta_get_subevent_code(Packet)) {
    case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED:
        status = avrcp_subevent_connection_established_get_status(Packet);
        avrcp_subevent_connection_established_get_bd_addr(Packet, addr);
        A.Connecting = false;
        if (status != ERROR_CODE_SUCCESS) {
            LOG("AVRCP connection failed (status 0x%02X)", status);
            break;
        }
        A.Cid = avrcp_subevent_connection_established_get_avrcp_cid(Packet);
        A.Sent = -1;
        A.InFlight = false;
        LOG("AVRCP connected (cid 0x%02X)%s", A.Cid, g_Set.Avrcp ? "" : ", absolute volume off (--no-avrcp)");
        avrcp_target_support_event(A.Cid, AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED);
        avrcp_target_set_playback_status(A.Cid, A.Playing ? AVRCP_PLAYBACK_STATUS_PLAYING : AVRCP_PLAYBACK_STATUS_PAUSED);
        if (g_Set.Avrcp) {
            float v = CaptureGetVolume();
            if (v >= 0) {
                InterlockedExchange(&g_WantVol, ToAbs(v));
            }
            SendVolume();
            avrcp_controller_enable_notification(A.Cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
        }
        break;

    case AVRCP_SUBEVENT_CONNECTION_RELEASED:
        LOG("AVRCP disconnected");
        SetAbsVolOk(false);
        A.Cid = 0;
        A.Connecting = false;
        A.InFlight = false;
        btstack_run_loop_remove_timer(&A.RetryTimer);
        break;

    default:
        break;
    }
}

static void
ControllerHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET || hci_event_packet_get_type(Packet) != HCI_EVENT_AVRCP_META || !A.Cid) {
        return;
    }
    switch (hci_event_avrcp_meta_get_subevent_code(Packet)) {
    case AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED: {
        int v = avrcp_subevent_notification_volume_changed_get_absolute_volume(Packet) & 0x7F;
        bool echo = NowTicks() - A.SentAt < TICKS_PER_MS * ECHO_GUARD_MS;
        if (v != A.HeadsetVol) {
            LOG("headset volume %d/127 (%d%%)%s", v, v * 100 / 127, echo ? "" : ": setting the endpoint");
        }
        A.HeadsetVol = v;
        SetAbsVolOk(true);
        if (!echo && g_Set.Avrcp && v != A.Sent) {
            A.Sent = v;
            InterlockedExchange(&g_WantVol, v);
            CaptureSetVolume(v / 127.0f);
        }
        break;
    }
    case AVRCP_SUBEVENT_SET_ABSOLUTE_VOLUME_RESPONSE: {
        uint8_t ct = avrcp_subevent_set_absolute_volume_response_get_command_type(Packet);
        if (ct == AVRCP_CTYPE_RESPONSE_ACCEPTED) {
            SetAbsVolOk(true);
        } else if (!A.AbsVolOk) {
            LOG("headset refused absolute volume (response %u): Windows' volume stays digital", ct);
        }
        A.InFlight = false;
        btstack_run_loop_remove_timer(&A.RetryTimer);
        SendVolume();            // the slider may have moved on meanwhile
        break;
    }
    default:
        break;
    }
}

static void
TargetHandler(uint8_t PacketType, uint16_t Channel, uint8_t *Packet, uint16_t Size)
{
    UNUSED(Channel);
    UNUSED(Size);

    if (PacketType != HCI_EVENT_PACKET || hci_event_packet_get_type(Packet) != HCI_EVENT_AVRCP_META || !A.Cid) {
        return;
    }
    switch (hci_event_avrcp_meta_get_subevent_code(Packet)) {
    case AVRCP_SUBEVENT_PLAY_STATUS_QUERY:
        avrcp_target_play_status(A.Cid, 0xFFFFFFFF, 0xFFFFFFFF,
                                 A.Playing ? AVRCP_PLAYBACK_STATUS_PLAYING : AVRCP_PLAYBACK_STATUS_PAUSED);
        break;
    case AVRCP_SUBEVENT_OPERATION: {
        avrcp_operation_id_t op = (avrcp_operation_id_t)avrcp_subevent_operation_get_operation_id(Packet);
        if (!avrcp_subevent_operation_get_button_pressed(Packet)) {
            break;
        }
        LOG("headset button: %s", avrcp_operation2str(op));
        switch (op) {
        case AVRCP_OPERATION_ID_PLAY:
        case AVRCP_OPERATION_ID_PAUSE:  SendMediaKey(VK_MEDIA_PLAY_PAUSE); break;
        case AVRCP_OPERATION_ID_STOP:   SendMediaKey(VK_MEDIA_STOP); break;
        case AVRCP_OPERATION_ID_FORWARD:  SendMediaKey(VK_MEDIA_NEXT_TRACK); break;
        case AVRCP_OPERATION_ID_BACKWARD: SendMediaKey(VK_MEDIA_PREV_TRACK); break;
        default: break;
        }
        break;
    }
    default:
        break;
    }
}

void
AvrcpInit(void)
{
    memset(&A, 0, sizeof(A));
    A.Sent = A.HeadsetVol = -1;

    avrcp_init();
    avrcp_register_packet_handler(&AvrcpHandler);
    avrcp_controller_init();
    avrcp_controller_register_packet_handler(&ControllerHandler);
    avrcp_target_init();
    avrcp_target_register_packet_handler(&TargetHandler);

    memset(g_SdpTarget, 0, sizeof(g_SdpTarget));
    avrcp_target_create_sdp_record(g_SdpTarget, sdp_create_service_record_handle(),
                                   AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER, NULL, NULL);
    sdp_register_service(g_SdpTarget);
    memset(g_SdpController, 0, sizeof(g_SdpController));
    avrcp_controller_create_sdp_record(g_SdpController, sdp_create_service_record_handle(),
                                       AVRCP_FEATURE_MASK_CATEGORY_MONITOR_OR_AMPLIFIER, NULL, NULL);
    sdp_register_service(g_SdpController);

    CaptureSetVolumeCallback(OnEndpointVolume);
}

void
AvrcpOnA2dpConnected(const uint8_t *Addr)
{
    memcpy(A.Addr, Addr, sizeof(bd_addr_t));
    if (A.Cid || A.Connecting) {
        return;
    }
    btstack_run_loop_remove_timer(&A.ConnectTimer);
    btstack_run_loop_set_timer_handler(&A.ConnectTimer, ConnectTimer);
    btstack_run_loop_set_timer(&A.ConnectTimer, CONNECT_DELAY_MS);
    btstack_run_loop_add_timer(&A.ConnectTimer);
}

void
AvrcpOnA2dpDisconnected(void)
{
    btstack_run_loop_remove_timer(&A.ConnectTimer);
}

void
AvrcpSetPlaying(bool Playing)
{
    A.Playing = Playing;
    if (A.Cid) {
        avrcp_target_set_playback_status(A.Cid, Playing ? AVRCP_PLAYBACK_STATUS_PLAYING : AVRCP_PLAYBACK_STATUS_PAUSED);
    }
}

void
AvrcpDisconnect(void)
{
    btstack_run_loop_remove_timer(&A.ConnectTimer);
    btstack_run_loop_remove_timer(&A.RetryTimer);
    if (A.Cid) {
        avrcp_disconnect(A.Cid);
    }
}
