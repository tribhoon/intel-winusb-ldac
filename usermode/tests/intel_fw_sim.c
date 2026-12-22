// LdacSource: intel_fw.c against a pretend controller in its bootloader (part of
//   cmd /c usermode\build.bat test
// The AX201 case sends the real file from firmware\intel. The newer ones get a
// made-up file: this checks the sequence, not that a real card likes it.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "btstack.h"
#include "btstack_run_loop_windows.h"
#include "../ldacsrc.h"

static void (*g_Handler)(uint8_t, uint8_t *, uint16_t);
static uint8_t g_Q[8][300];
static int g_QLen[8], g_QHead, g_QTail, g_Kind, g_Image, g_Result, g_Blocks[4];
static uint32_t g_Boot, g_Bytes;
static uint64_t g_Hash;
enum { AX201, AX210, BE200 };

void LdacLog(const char *Fmt, ...) { va_list a; va_start(a, Fmt); printf("     "); vprintf(Fmt, a); printf("\n"); va_end(a); }
uint64_t NowTicks(void) { return GetTickCount64() * 10000; }

static void
Event(const void *E, int Len)
{
    memcpy(g_Q[g_QTail % 8], E, Len);
    g_QLen[g_QTail++ % 8] = Len;
}

static void
Complete(uint16_t Op, const uint8_t *Ret, int Len)
{
    uint8_t e[260] = { 0x0E, (uint8_t)(3 + Len), 1, (uint8_t)Op, (uint8_t)(Op >> 8) };
    memcpy(e + 5, Ret, Len);
    Event(e, 5 + Len);
}

static int
Send(uint8_t Type, uint8_t *P, int Size)
{
    uint16_t op = little_endian_read_16(P, 0);
    static const uint8_t ok[1] = { 0 }, loaded[] = { 0xFF, 5, 6, 0, 0, 0, 0 }, booted[] = { 0xFF, 7, 2, 0, 0, 0, 0, 0, 0 };
    int i;
    for (i = 0; i < Size; i++) g_Hash = (g_Hash ^ P[i]) * 1099511628211ull;
    if (op == 0x0C03) {
        uint8_t bad[1] = { 1 };
        Complete(op, bad, 1);
    } else if (op == 0xFC05 && g_Kind == AX201) {
        static const uint8_t v[10] = { 0, 0x37, 0x13, 0, 6, 4, 0, 0, 0, 0 };
        Complete(op, v, 10);
    } else if (op == 0xFC05) {
        uint8_t v[] = { 0, 0x10,4, 0x10,4,0,0,  0x11,4, 0x10,4,0,0,  0x12,4, 0,0x37,(uint8_t)(g_Kind == AX210 ? 0x17 : 0x1E),0,
                        0x1C,1,(uint8_t)g_Image, 0x2E,1,0, 0x2F,1,1, 0x50,4,'t','e','s','t' };
        Complete(op, v, sizeof(v));
    } else if (op == 0xFC0D) {
        uint8_t v[25] = { 0 };
        Complete(op, v, 25);
    } else if (op == 0xFC09) {
        if (Type != HCI_ACL_DATA_PACKET) printf("     Secure Send on the wrong endpoint\n");
        g_Blocks[P[3] & 3] += P[2] - 1;
        g_Bytes += P[2] - 1;
        Complete(op, ok, 1);
    } else if (op == 0xFC01) {
        g_Boot = little_endian_read_32(P, 7);
        g_Image = g_Kind == BE200 && g_Image == 1 ? 2 : 3;
        Event(booted, sizeof(booted));
    } else {
        Complete(op, ok, 1);
    }
    if (op == 0xFC09 && g_Bytes == (uint32_t)g_Result) Event(loaded, sizeof(loaded));
    return 0;
}

static void Handler(void (*H)(uint8_t, uint8_t *, uint16_t)) { g_Handler = H; }
static int  Open(void) { return 0; }
static int  CanSendNow(uint8_t T) { (void)T; return 1; }
static int  g_Done;
static void Done(int R) { g_Done = R ? -1 : 1; }

static int
Run(const char *Name, int Kind, const char *Dir, int FileBytes, uint32_t Boot, int Key, int Rounds)
{
    static hci_transport_t t;
    int sent = 0, round;
    t.register_packet_handler = Handler; t.open = Open; t.can_send_packet_now = CanSendNow; t.send_packet = Send;
    g_Kind = Kind; g_Image = 1; g_QHead = g_QTail = 0; g_Boot = 0; g_Bytes = 0; g_Done = 0;
    g_Hash = 14695981039346656037ull;
    memset(g_Blocks, 0, sizeof(g_Blocks));
    g_Result = FileBytes;
    printf("%s\n", Name);
    IntelFirmwareLoad(&t, Dir, Done);
    for (round = 0; !g_Done && round < 100000; round++) {
        uint8_t sentEv[2] = { HCI_EVENT_TRANSPORT_PACKET_SENT, 0 };
        if (g_QHead < g_QTail) {
            int i = g_QHead++ % 8;
            if (g_Q[i][0] == 0xFF && g_Q[i][2] == 2) { sent += g_Bytes; g_Bytes = 0; }
            g_Handler(HCI_EVENT_PACKET, g_Q[i], (uint16_t)g_QLen[i]);
        } else {
            g_Handler(HCI_EVENT_PACKET, sentEv, 2);
        }
    }
    {
        bool ok = g_Done == 1 && sent == FileBytes * Rounds && g_Boot == Boot && g_Blocks[3] == Key * Rounds;
        printf("   %s: %d bytes sent, key %d, boot address 0x%08X, stream %016llX\n", ok ? "PASS" : "FAIL", sent,
               g_Blocks[3], g_Boot, g_Hash);
        return !ok;
    }
}

static void
Fake(const char *Dir, const char *Name)
{
    char path[MAX_PATH];
    uint8_t f[644 + 320 + 32] = { 0 };
    FILE *o;
    f[0] = 6; f[10] = 1;                                                    // RSA header, version 0x00010000
    f[644] = 6; f[644 + 10] = 2;                                            // ECDSA header, version 0x00020000
    f[964] = 0x0E; f[965] = 0xFC; f[966] = 13; f[967] = 0x34; f[968] = 0x12; f[969] = 0x10;    // boot parameters
    f[980] = 0x00; f[981] = 0xFC; f[982] = 13;                              // a no-op, to 32 bytes
    snprintf(path, sizeof(path), "%s\\%s", Dir, Name);
    o = fopen(path, "wb"); fwrite(f, 1, sizeof(f), o); fclose(o);
}

int
main(int argc, char **argv)
{
    char tmp[MAX_PATH];
    int bad = 0;
    FILE *f;
    long len = 0;
    btstack_memory_init();
    btstack_run_loop_init(btstack_run_loop_windows_get_instance());
    snprintf(tmp, sizeof(tmp), "%s\\ibt-19-0-4.sfi", argv[1]);
    f = fopen(tmp, "rb");
    if (f) { fseek(f, 0, SEEK_END); len = ftell(f); fclose(f); }
    bad += Run("AX201 (legacy, RSA)", AX201, argv[1], len - 4, 0x00024800, 256, 1);     // all but the key's exponent
#ifndef OLD
    Fake(argv[2], "ibt-0041-0041.sfi"); Fake(argv[2], "ibt-0041-0041-iml.sfi"); Fake(argv[2], "ibt-0041-0041-test.sfi");
    bad += Run("AX210 (ECDSA)", AX210, argv[2], 128 + 96 + 96 + 32, 0x00101234, 96, 1);
    bad += Run("BE200 (loader, then firmware)", BE200, argv[2], 128 + 96 + 96 + 32, 0x00101234, 96, 2);
#endif
    printf(bad ? "%d firmware case(s) failed\n" : "all firmware cases passed\n", bad);
    return bad;
}
