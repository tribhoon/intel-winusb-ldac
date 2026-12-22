// LdacSource: the PC's USB Bluetooth adapter: which one, and whose driver is on it.
//
// Any adapter that says it's one (USB class E0/01/01) counts. BTstack opens
// the one on WinUSB. The tray moves it between WinUSB and Windows
// (winusb\install.ps1, revert.ps1): Intel's by itself, others once chosen.
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "ldacsrc.h"

#define OUR_PROVIDER L"Local BTstack test"      // the INFs' ProviderName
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

static volatile LONG g_Preferred;       // VID << 16 | PID, 0 = none chosen

void
AdapterPrefer(uint16_t Vid, uint16_t Pid)
{
    InterlockedExchange(&g_Preferred, (LONG)((uint32_t)Vid << 16 | Pid));
}

// The Bluetooth adapters present, the one to use first: one on WinUSB
// already, else the chosen one, else an Intel one, else any.
int
AdapterList(ADAPTER *List, int Max)
{
    HDEVINFO h = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    uint32_t preferred = (uint32_t)g_Preferred;
    SP_DEVINFO_DATA d;
    DWORD i;
    int n = 0, best = 0, first = 0;

    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    d.cbSize = sizeof(d);
    for (i = 0; n < Max && SetupDiEnumDeviceInfo(h, i, &d); i++) {
        WCHAR hw[256] = { 0 }, svc[64] = { 0 }, mfg[64] = { 0 }, *v, *p;
        unsigned vid, pid;
        int score;
        bool winusb, chosen;
        ADAPTER *a = &List[n];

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
        SetupDiGetDeviceRegistryPropertyW(h, &d, SPDRP_MFG, NULL, (BYTE *)mfg, sizeof(mfg) - 2, NULL);
        winusb = !_wcsicmp(svc, L"WinUSB");
        chosen = preferred == (vid << 16 | pid);
        memset(a, 0, sizeof(*a));
        a->Owner = winusb ? ADAPTER_WINUSB : ADAPTER_WINDOWS;
        a->Vid = (uint16_t)vid;
        a->Pid = (uint16_t)pid;
        a->Switchable = vid == USB_VID_INTEL || chosen || !wcscmp(mfg, OUR_PROVIDER);
        snprintf(a->Name, sizeof(a->Name), "%s (USB %04X:%04X)", AdapterModel(a->Vid, a->Pid), a->Vid, a->Pid);
        score = 1 + (winusb ? 4 : 0) + (chosen ? 2 : 0) + (vid == USB_VID_INTEL ? 1 : 0);
        if (score > best) {
            best = score;
            first = n;
        }
        n++;
    }
    SetupDiDestroyDeviceInfoList(h);
    if (first) {
        ADAPTER t = List[0];
        List[0] = List[first];
        List[first] = t;
    }
    return n;
}

// The adapter to use. False (and Owner ADAPTER_NONE) if there's none.
bool
AdapterFind(ADAPTER *A)
{
    ADAPTER list[MAX_ADAPTERS];
    int n = AdapterList(list, MAX_ADAPTERS);
    memset(A, 0, sizeof(*A));
    if (n) {
        *A = list[0];
    }
    return n != 0;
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
