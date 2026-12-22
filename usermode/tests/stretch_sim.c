// LdacSource: stretch.c on made-up music (part of build.bat test): grows it by
// 100 ms and shrinks it again, and looks for clicks: a step between samples
// bigger than the audio itself has.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../stretch.h"

static int
Run(const char *Name, uint32_t Rate, int Kind)
{
    static STRETCH s;
    int16_t in[256], out[256];
    uint32_t t = 0, i, period = Rate / 100, fifo = 0, taken = 0, block, grown = 0, cut = 0, target = Rate / 10, tries = 0;
    uint32_t nextG = Rate / 5, nextS = Rate * 5, doneG = 0, doneS = 0;
    int stepIn = 0, stepOut = 0, lastIn = 0, lastOut = 0, d;
    double noise = 0;

    StretchReset(&s, Rate);
    srand(1);
    for (block = 0; block < Rate * 15 / 128; block++) {
        for (i = 0; i < 128; i++, t++) {
            double x = (double)t / Rate, v;
            noise = noise * 0.9 + (rand() / (double)RAND_MAX - 0.5) * 0.3;
            v = Kind == 0 ? sin(6.2832 * 440 * x) * 9000 :
                Kind == 1 ? (sin(6.2832 * 55 * x) * 0.5 + sin(6.2832 * 220 * x) * 0.2 + sin(6.2832 * 331 * x) * 0.2 +
                             noise * 0.3) * 12000 * (0.6 + 0.4 * cos(6.2832 * 2 * x)) : noise * 20000;
            in[2 * i] = in[2 * i + 1] = (int16_t)v;
            d = abs(in[2 * i] - lastIn); lastIn = in[2 * i];
            if (t > 1 && d > stepIn) stepIn = d;
        }
        StretchPut(&s, in, 128);
        fifo = StretchPending(&s);
        if (t > nextG && grown < target) {
            uint32_t n = StretchGrow(&s, ++tries >= 4);
            if (n) { grown += n; tries = 0; nextG = t + Rate / 20; doneG = t; }
        } else if (t > nextS && cut < grown && fifo >= period - 128) {
            uint32_t n = StretchShrink(&s, ++tries >= 4);
            if (n) { cut += n; tries = 0; nextS = t + Rate / 10; doneS = t; }
        }
        // Like the capture: comes in 10 ms at a time, so let it gather when shrinking.
        if (t > nextS && cut < grown && StretchPending(&s) < period - 128) continue;
        while (StretchTake(&s, out)) {
            taken += 128;
            for (i = 0; i < 128; i++) {
                d = abs(out[2 * i] - lastOut); lastOut = out[2 * i];
                if (taken > 128 && d > stepOut) stepOut = d;
            }
        }
    }
    {
        bool ok = grown >= target && cut >= grown && stepOut <= stepIn * 5 / 4 + 50 &&
                  taken + StretchPending(&s) == t + grown - cut;
        printf("   %-26s %u Hz: +%u ms in %.1f s, -%u ms in %.1f s, largest step %d (audio's own %d)  %s\n", Name, Rate,
               grown * 1000 / Rate, (doneG - Rate / 5) / (double)Rate, cut * 1000 / Rate, (doneS - Rate * 5) / (double)Rate,
               stepOut, stepIn, ok ? "PASS" : "FAIL");
        return !ok;
    }
}

int
main(void)
{
    int bad = 0;
    printf("buffer stretching\n");
    bad += Run("tone", 48000, 0) + Run("bass, chord, noise", 48000, 1) + Run("noise", 48000, 2);
    bad += Run("bass, chord, noise", 96000, 1) + Run("bass, chord, noise", 44100, 1);
    printf(bad ? "%d failed\n" : "all passed\n", bad);
    return bad;
}
