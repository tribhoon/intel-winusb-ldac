// LdacSource: finding headsets. An inquiry scan lists audio devices in range
// (Class of Device major class Audio/Video) for the tray's headset menu; names
// come from the inquiry's extended response or, failing that, from remote name
// requests once the scan is over. Also publishes which headsets we hold a
// link key for (paired). All on the BTstack thread.
//
// Choosing a headset (SourceSetHeadset) needs nothing from here: connecting
// to one without a link key pairs ("just works" SSP, or PIN 0000), which only
// needs the headset in pairing mode.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "btstack.h"
#include "ldacsrc.h"

#define COD_MAJOR_AUDIO 0x04        // Class of Device bits 12..8: Audio/Video

typedef struct {
    bd_addr_t Addr;
    uint8_t   PageScanRep;
    uint16_t  ClockOffset;
} FOUND_EXTRA;

static struct {
    uint8_t     PendingUnits;       // asked for, waiting for the page under way to finish
    uint8_t     Units;
    uint64_t    StartedAt;
    bool        Scanning;
    bool        Naming;             // remote name requests after the scan
    int         NameIdx;
    uint64_t    NameSentAt;
    int         N;
    HEADSET_ENTRY Found[MAX_FOUND];
    FOUND_EXTRA Extra[MAX_FOUND];
} D;

// The tray's snapshot: found devices, scan state, paired headsets.
static void
Publish(void)
{
    STATUS *st = StatusLock();
    btstack_link_key_iterator_t it;
    bd_addr_t addr;
    link_key_t key;
    link_key_type_t type;
    int i;

    st->Scanning = D.Scanning || D.Naming;
    st->Naming = D.Naming;
    st->FoundN = D.N;
    for (i = 0; i < D.N; i++) {
        D.Found[i].Paired = gap_get_link_key_for_bd_addr(D.Extra[i].Addr, key, &type);
        // Names are asked for in order once the inquiry is over.
        D.Found[i].NamePending = !D.Found[i].Name[0] && (D.Scanning || (D.Naming && i >= D.NameIdx));
        st->Found[i] = D.Found[i];
    }
    st->PairedN = 0;
    if (gap_link_key_iterator_init(&it)) {
        while (st->PairedN < MAX_PAIRED && gap_link_key_iterator_get_next(&it, addr, key, &type)) {
            snprintf(st->Paired[st->PairedN++], 18, "%s", bd_addr_to_str(addr));
        }
        gap_link_key_iterator_done(&it);
    }
    StatusUnlock(true);
}

void
DevicesPublish(void)
{
    Publish();
}

bool
DevicesBusy(void)
{
    return D.Scanning || D.Naming || D.PendingUnits;
}

static void
NextName(void)
{
    while (D.NameIdx < D.N && D.Found[D.NameIdx].Name[0]) {
        D.NameIdx++;
    }
    if (D.NameIdx >= D.N) {
        D.Naming = false;
        LOG("headset search done: %d found", D.N);
        Publish();
        return;
    }
    D.Naming = true;
    D.NameSentAt = NowTicks();
    if (gap_remote_name_request(D.Extra[D.NameIdx].Addr, D.Extra[D.NameIdx].PageScanRep,
                                D.Extra[D.NameIdx].ClockOffset | 0x8000) != 0) {
        D.NameIdx++;            // couldn't send it: skip that one
        NextName();
        return;
    }
    Publish();                  // each name (or give-up) shows in the tray as it comes
}

// The controller refuses an inquiry while it pages (connects to) a headset,
// and BTstack then drops it without an event: start once no page is under way.
static void
StartInquiry(void)
{
    int err;

    D.Units = D.PendingUnits;
    D.PendingUnits = 0;
    err = gap_inquiry_start(D.Units);
    if (err) {
        LOG("headset search couldn't start (error %d)", err);
        Publish();
        return;
    }
    D.Scanning = true;
    D.StartedAt = NowTicks();
    LOG("searching for headsets for %lu s", (uint32_t)D.Units * 1280 / 1000);
    Publish();
}

void
DevicesScan(uint32_t Seconds)
{
    uint32_t units = (Seconds * 1000 + 1279) / 1280;

    if (D.Scanning || D.Naming || D.PendingUnits) {
        return;
    }
    D.N = 0;
    D.PendingUnits = (uint8_t)(units < 1 ? 1 : units > 30 ? 30 : units);
    if (SourcePaging()) {
        LOG("headset search: starting once the connection attempt under way is over");
        Publish();
    } else {
        StartInquiry();
    }
}

// Housekeeping (source.c, every 100 ms): a deferred search, an inquiry the
// controller dropped, a name request that never answers.
void
DevicesHousekeep(void)
{
    if (D.PendingUnits && !SourcePaging()) {
        StartInquiry();
    }
    if (D.Scanning && NowTicks() - D.StartedAt > (uint64_t)D.Units * 1280 * TICKS_PER_MS + 5 * TICKS_PER_SEC) {
        LOG("headset search: the controller didn't finish the inquiry; using what it found");
        gap_inquiry_stop();
        D.Scanning = false;
        D.NameIdx = 0;
        NextName();
    }

    if (D.Naming && NowTicks() - D.NameSentAt > 12 * TICKS_PER_SEC) {
        LOG("no name from %s", D.Found[D.NameIdx].Addr);
        D.NameIdx++;
        NextName();
    }
}

// HCI events (main.c). Returns true if it was a name answer for a found device.
bool
DevicesOnHci(uint8_t *Packet, uint16_t Size)
{
    bd_addr_t addr;
    int i;

    switch (hci_event_packet_get_type(Packet)) {
    case GAP_EVENT_INQUIRY_RESULT: {
        uint32_t cod = gap_event_inquiry_result_get_class_of_device(Packet);
        if (!D.Scanning) {
            break;
        }
        gap_event_inquiry_result_get_bd_addr(Packet, addr);
        if (((cod >> 8) & 0x1F) != COD_MAJOR_AUDIO) {
            LOG("  (%s isn't an audio device: class 0x%06lX)", bd_addr_to_str(addr), cod);
            break;
        }

        for (i = 0; i < D.N && bd_addr_cmp(addr, D.Extra[i].Addr); i++) {
        }
        if (i == D.N) {
            if (D.N == MAX_FOUND) {
                break;
            }
            memset(&D.Found[i], 0, sizeof(D.Found[i]));
            bd_addr_copy(D.Extra[i].Addr, addr);
            snprintf(D.Found[i].Addr, sizeof(D.Found[i].Addr), "%s", bd_addr_to_str(addr));
            D.N++;
        }
        D.Found[i].Cod = cod;
        D.Extra[i].PageScanRep = gap_event_inquiry_result_get_page_scan_repetition_mode(Packet);
        D.Extra[i].ClockOffset = gap_event_inquiry_result_get_clock_offset(Packet);
        if (gap_event_inquiry_result_get_rssi_available(Packet)) {
            D.Found[i].Rssi = gap_event_inquiry_result_get_rssi(Packet);
        }
        if (gap_event_inquiry_result_get_name_available(Packet) && !D.Found[i].Name[0]) {
            snprintf(D.Found[i].Name, sizeof(D.Found[i].Name), "%.*s",
                     (int)gap_event_inquiry_result_get_name_len(Packet),
                     (const char *)gap_event_inquiry_result_get_name(Packet));
        }
        LOG("  found %s (class 0x%06lX)%s%s", D.Found[i].Addr, cod, D.Found[i].Name[0] ? ": " : "", D.Found[i].Name);
        Publish();
        break;
    }

    case GAP_EVENT_INQUIRY_COMPLETE:
        if (D.Scanning) {
            D.Scanning = false;
            D.NameIdx = 0;
            NextName();
        }
        break;

    case HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE:
        if (!D.Naming || D.NameIdx >= D.N) {
            break;
        }
        hci_event_remote_name_request_complete_get_bd_addr(Packet, addr);
        if (bd_addr_cmp(addr, D.Extra[D.NameIdx].Addr)) {
            break;
        }
        if (Packet[2] == 0 && Size >= 10) {
            snprintf(D.Found[D.NameIdx].Name, sizeof(D.Found[D.NameIdx].Name), "%.*s",
                     (int)min(Size - 9, 248), (const char *)Packet + 9);
            LOG("  %s is \"%s\"", D.Found[D.NameIdx].Addr, D.Found[D.NameIdx].Name);
        }
        D.NameIdx++;
        NextName();
        return true;

    default:
        break;
    }
    return false;
}

// ---------------------------------------------------------------------------
// --lescan <s> (diagnostics): log the LE advertisements in range, once per
// device and content: name, 16-bit service data (Fast Pair is 0xFE2C),
// manufacturer data.

#define LE_SEEN_MAX 64
static struct {
    uint64_t Until;
    int      N;
    struct { bd_addr_t Addr; uint32_t Hash; } Seen[LE_SEEN_MAX];
} LE;

void
DevicesLeScan(uint32_t Seconds)
{
    LE.Until = NowTicks() + (uint64_t)Seconds * TICKS_PER_SEC;
    LE.N = 0;
    gap_set_scan_params(0, 0x60, 0x30, 0);      // passive, 60 ms interval, 30 ms window
    gap_start_scan();
    LOG("LE scan: %lu s", Seconds);
}

static void
LeReport(const uint8_t *Packet)
{
    bd_addr_t addr;
    const uint8_t *data = gap_event_advertising_report_get_data(Packet);
    uint8_t len = gap_event_advertising_report_get_data_length(Packet);
    uint32_t hash = 2166136261u;
    char line[600], *o = line, *end = line + sizeof(line) - 8;
    ad_context_t it;
    int i;

    gap_event_advertising_report_get_address(Packet, addr);
    for (i = 0; i < len; i++) {
        hash = (hash ^ data[i]) * 16777619u;
    }
    for (i = 0; i < LE.N && (bd_addr_cmp(LE.Seen[i].Addr, addr) || LE.Seen[i].Hash != hash); i++) {
    }
    if (i < LE.N || LE.N == LE_SEEN_MAX) {
        return;
    }
    bd_addr_copy(LE.Seen[LE.N].Addr, addr);
    LE.Seen[LE.N++].Hash = hash;

    o += snprintf(o, end - o, "LE %s (type %u, event %u, RSSI %d):", bd_addr_to_str(addr),
                  gap_event_advertising_report_get_address_type(Packet),
                  gap_event_advertising_report_get_advertising_event_type(Packet),
                  (int8_t)gap_event_advertising_report_get_rssi(Packet));
    for (ad_iterator_init(&it, len, data); ad_iterator_has_more(&it) && o < end; ad_iterator_next(&it)) {
        uint8_t type = ad_iterator_get_data_type(&it), n = ad_iterator_get_data_len(&it);
        const uint8_t *d = ad_iterator_get_data(&it);
        if (type == BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME || type == BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME) {
            o += snprintf(o, end - o, " name \"%.*s\"", n, (const char *)d);
            continue;
        }
        o += snprintf(o, end - o, " [%02X]", type);
        for (int k = 0; k < n && o < end; k++) {
            o += snprintf(o, end - o, "%02X", d[k]);
        }
    }
    LOG("%s", line);
}

// --lescan's events and its end (housekeeping and HCI, BTstack thread).
void
DevicesLeOnHci(uint8_t *Packet)
{
    if (LE.Until && hci_event_packet_get_type(Packet) == GAP_EVENT_ADVERTISING_REPORT) {
        LeReport(Packet);
    }
    if (LE.Until && NowTicks() > LE.Until) {
        LE.Until = 0;
        gap_stop_scan();
        LOG("LE scan: done, %d reports", LE.N);
    }
}

// The tray's "Forget": drop the link key.
void
DevicesForget(const char *Addr)
{
    bd_addr_t a;
    if (sscanf_bd_addr(Addr, a)) {
        LOG("forgetting %s (link key dropped)", Addr);
        gap_drop_link_key_for_bd_addr(a);
        Publish();
    }
}
