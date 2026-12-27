// Super Mario Galaxy 2 v1.4.0, enhanced audio. Build a short reference
// from the player's own non-looping Power Star waves (66/67) at boot.
// Only the guest producer touches the matching state during playback.
#pragma once
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "tap32_core.h"
#include "fir_stereo.h"
// FNV-1a over the entire bank, including alignment padding.
#define STAR_HASH 2740238275u
/* Independent scalar decoder for the observed 9-byte/16-sample AFC records.
   Use 64-bit intermediates for the predictor and saturate each decoded sample. */
static const int16_t star_predictors[16][2] = {{0, 0},        {2048, 0},     {0, 2048},     {1024, 1024},
                                               {4096, -2048}, {3584, -1536}, {3072, -1024}, {4608, -2560},
                                               {4200, -2248}, {4800, -2300}, {5120, -3072}, {2048, -2048},
                                               {1024, -1024}, {-1024, 1024}, {-1024, 0},    {-2048, 0}};
static void star_decode(const uint8_t *in, uint32_t blocks, int16_t *out) {
    int y = 0, z = 0;

    while (blocks--) {
        const int16_t *p = star_predictors[*in & 15];
        int scale = 1 << (*in++ >> 4);
        for (unsigned j = 0; j < 16; j++) {
            int nibble = (in[j >> 1] >> ((1 - (j & 1)) * 4)) & 15;
            int x = (nibble >= 8 ? nibble - 16 : nibble) * scale + (int)(((int64_t)y * p[0] + (int64_t)z * p[1]) >> 11);
            if (x < -32768 || x > 32767) {
                x = x < 0 ? -32768 : 32767;
            }
            z = y;
            y = x;
            *out++ = (int16_t)y;
        }
        in += 8;
    }
}
// All positions are relative to the jingle onset in 2.5 ms ticks.
// Keep only 5.9 s through the end, including the output FIR drain.
enum { StarFirst = 2360, StarEnd = 2804, StarFrames = 223904 };
typedef struct {
    float x[120][2];
    double energy[2];
} StarRef;
static StarRef star_reference[StarEnd - StarFirst];
static struct {
    int ready, next, matched, fading;
    double gain[2];
} star_state;

static int star_load(const char *file, const float table[19][512][32]) {
    memset(&star_state, 0, sizeof star_state);
    FILE *f = fopen(file, "rb");
    if (!f)
        return 0;
    uint8_t *raw = malloc(251904);
    short (*wave)[StarFrames + 512] = calloc(2, sizeof *wave);
    int ok = raw && wave && fread(raw, 1, 251904, f) == 251904 && fgetc(f) == EOF;
    fclose(f);
    if (!ok) {
        free(raw);
        free(wave);
        return 0;
    }
    uint32_t hash = 2166136261u;
    for (int k = 0; k < 251904; k++)
        hash = (hash ^ raw[k]) * 16777619u;
    if (hash != STAR_HASH) {
        free(raw);
        free(wave);
        return 0;
    }
    for (int c = 0; c < 2; c++)
        star_decode(raw + c * 125952, StarFrames / 16, wave[c] + 4);
    free(raw);
    V32History h[2] = {0};
    FirStereo fir = {0};
    // Two warm-up ticks cover voice history and the output FIR.
    // 4092 is the Q12 playback step of this specific stereo pair.
    for (int k = StarFirst - 2; k < StarEnd; k++) {
        unsigned pos = k * 80u * 4092u, phase = pos & 4095u, len = (phase + 80 * 4092) >> 12;
        short bus[160], tmp[80];
        float block[120][2];
        for (int c = 0; c < 2; c++) {
            if (!v32_render_using(h + c, k, 4092, phase, len, k == StarFirst - 2, wave[c] + (pos >> 12), tmp, table)) {
                free(wave);
                return 0;
            }
            for (int i = 0; i < 80; i++)
                bus[2 * i + c] = tmp[i];
        }
        tick_stereo(&fir, bus, block);
        if (k < StarFirst)
            continue;
        StarRef *r = &star_reference[k - StarFirst];
        memcpy(r->x, block, sizeof block);
        for (int c = 0; c < 2; c++) {
            double e = 0;
            for (int i = 0; i < 120; i++) {
                double x = block[i][c];
                e += x * x;
            }
            r->energy[c] = e;
        }
    }
    free(wave);
    star_state.ready = 1;
    return 1;
}

// Use two independent channel fits. An isolated sample, a shared chord or
// the end of another sound must never start playback.
static int star_fit(float b[120][4], int tick, double gain[2]) {
    const StarRef *r = &star_reference[tick - StarFirst];
    for (int c = 0; c < 2; c++) {
        double xy = 0, yy = 0;
        for (int i = 0; i < 120; i++) {
            double x = r->x[i][c], y = b[i][c];
            xy += x * y;
            yy += y * y;
        }
        double xx = r->energy[c];
        if (xx < 1 || xy <= 0 || xy * xy < 0.98 * xx * yy)
            return 0;
        gain[c] = xy / xx;
        if (gain[c] < 0.05 || gain[c] > 1.5)
            return 0;
    }
    return 1;
}

static void star_tail(float b[120][4]) {
    if (!star_state.ready)
        return;
    double g[2];
    if (!star_state.next) {
        for (int a = StarFirst; a <= 2600; a += 80) {
            if (!star_fit(b, a, g))
                continue;
            star_state.next = a + 1;
            star_state.matched = 1;
            star_state.fading = 0;
            memcpy(star_state.gain, g, sizeof g);
            break;
        }
        return;
    }
    int k = star_state.next++;
    if (star_state.matched < 16) {
        if (!star_fit(b, k, g) || fabs(g[0] / star_state.gain[0] - 1) > .05 ||
            fabs(g[1] / star_state.gain[1] - 1) > .05) {
            star_state.next = 0;
            return;
        }
        ++star_state.matched;
    }
    // Follow the measured gain up to 6.70 s. The guest normally cuts
    // both channels around 6.74 s, just before returning to Starship Mario.
    if (!star_state.fading && k < 2680) {
        if (star_fit(b, k, g))
            for (int c = 0; c < 2; c++)
                star_state.gain[c] += .05 * (g[c] - star_state.gain[c]);
        return;
    }
    const StarRef *r = &star_reference[k - StarFirst];
    if (!star_state.fading) {
        // Only intervene on an early collapse of the matched stereo pair.
        // Leave an already complete rendering alone.
        if (k >= 2780) {
            star_state.next = 0;
            return;
        }
        for (int c = 0; c < 2; c++) {
            double xy = 0, yy = 0;
            for (int i = 0; i < 120; i++) {
                double x = r->x[i][c], y = b[i][c];
                xy += x * y;
                yy += y * y;
            }
            if (r->energy[c] < 12000 || xy > .88 * r->energy[c] * star_state.gain[c] ||
                yy > r->energy[c] * star_state.gain[c] * star_state.gain[c] * .95)
                return;
        }
        star_state.fading = 1;
    }
    // Estimate the residual from the original release ramp in short windows.
    // Once gone, add only the original tail to the continuing game mix.
    for (int i = 0; i < 120; i += 24) {
        double xx = 0, xy = 0, yy = 0;
        if (star_state.fading <= 8) {
            for (int j = i; j < i + 24; j++)
                for (int c = 0; c < 2; c++) {
                    double x = r->x[j][c] * star_state.gain[c], y = b[j][c];
                    xx += x * x;
                    xy += x * y;
                    yy += y * y;
                }
        }
        double residual = xx > 1 && xy > 0 && xy * xy > .55 * xx * yy ? fmin(1, xy / xx) : 0;
        for (int j = i; j < i + 24; j++)
            for (int c = 0; c < 2; c++)
                b[j][c] += (float)((1 - residual) * star_state.gain[c] * r->x[j][c]);
    }
    star_state.fading++;
    if (star_state.next == StarEnd) {
        star_state.next = 0;
    }
}
