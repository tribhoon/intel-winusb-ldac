// LdacSource: the PC's USB Bluetooth adapter: which one, and whose driver is on it.
//
// Any adapter that says it's one (USB class E0/01/01) counts. BTstack opens
// the one on WinUSB. The tray can move Intel's between WinUSB and Windows by
// itself (winusb\ax201_winusb.inf lists them); others are put on WinUSB by
// hand, with Zadig for example, and stay there.
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "ldacsrc.h"

#define BT_CLASS_ID L"USB\\CLASS_E0&SUBCLASS_01&PROT_01"

static bool
HasId(HDEVINFO H, SP_DEVINFO_DATA *D, DWORD Property, const WCHAR *Id, WCHAR *First, size_t FirstLen)
{
    WCHAR ids[2048] = { 0 }, *p;
    if (!SetupDiGetDeviceRegistryPropertyW(H, D, Property, NULL, (BYTE *)ids, sizeof(ids) - 4, NULL)) {
        return false;
    }
    if (First) {
        wcsncpy(First, ids, FirstLen - 1);
    }
    for (p = ids; *p; p += wcslen(p) + 1) {
        CharUpperW(p);
        if (Id && wcsstr(p, Id)) {
            return true;
        }
    }
    return false;
}

// The adapter to use: one on WinUSB already, else an Intel one, else any.
// False (and Owner ADAPTER_NONE) if there's none.
bool
AdapterFind(ADAPTER *A)
{
    HDEVINFO h = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA d;
    DWORD i;
    int best = 0;

    memset(A, 0, sizeof(*A));
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    d.cbSize = sizeof(d);
    for (i = 0; SetupDiEnumDeviceInfo(h, i, &d); i++) {
        WCHAR hw[256] = { 0 }, svc[64] = { 0 }, *v, *p;
        unsigned vid, pid;
        int score;
        bool winusb;

        if (!HasId(h, &d, SPDRP_COMPATIBLEIDS, BT_CLASS_ID, NULL, 0)) {
            continue;
        }
        HasId(h, &d, SPDRP_HARDWAREID, NULL, hw, 256);
        CharUpperW(hw);
        v = wcsstr(hw, L"VID_");
        p = wcsstr(hw, L"PID_");
        // One function of a composite device: BTstack can't open those.
        if (!v || !p || wcsstr(hw, L"&MI_") || swscanf(v + 4, L"%4x", &vid) != 1 || swscanf(p + 4, L"%4x", &pid) != 1) {
            continue;
        }
        SetupDiGetDeviceRegistryPropertyW(h, &d, SPDRP_SERVICE, NULL, (BYTE *)svc, sizeof(svc) - 2, NULL);
        winusb = !_wcsicmp(svc, L"WinUSB");
        score = 1 + (winusb ? 2 : 0) + (vid == USB_VID_INTEL ? 1 : 0);
        if (score > best) {
            best = score;
            A->Owner = winusb ? ADAPTER_WINUSB : ADAPTER_WINDOWS;
            A->Vid = (uint16_t)vid;
            A->Pid = (uint16_t)pid;
            A->Switchable = vid == USB_VID_INTEL;
        }
    }
    SetupDiDestroyDeviceInfoList(h);
    if (best) {
        snprintf(A->Name, sizeof(A->Name), "%s (USB %04X:%04X)", AdapterModel(A->Vid, A->Pid), A->Vid, A->Pid);
    }
    return best != 0;
}

const char *
AdapterModel(uint16_t Vid, uint16_t Pid)
{
    if (Vid != USB_VID_INTEL) {
        return "Bluetooth adapter";
    }
    switch (Pid) {
    case 0x0025: return "Intel 9260";
    case 0x0026: return "Intel AX201";
    case 0x0029: return "Intel AX200";
    case 0x0032: return "Intel AX210";
    case 0x0033: return "Intel AX211";
    case 0x0036: return "Intel BE200";
    case 0x0A2A: return "Intel 7265";
    case 0x0A2B: return "Intel 8260/8265";
    case 0x0AA7: return "Intel 3168";
    case 0x0AAA: return "Intel 9560";
    default:     return "Intel Bluetooth adapter";
    }
}
