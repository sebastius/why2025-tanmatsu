#include "vis.h"
#include <math.h>
#include <string.h>
#include "player.h"

static float re[FFT_N], im[FFT_N], window[FFT_N];
static int   ready;

static void fft(void) {
    for (int i = 1, j = 0; i < FFT_N; i++) {  // bit reversal
        int bit = FFT_N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i];
            re[i]   = re[j];
            re[j]   = t;
            t       = im[i];
            im[i]   = im[j];
            im[j]   = t;
        }
    }
    for (int len = 2; len <= FFT_N; len <<= 1) {
        float ang = -2.0f * (float)M_PI / len;
        float wr = cosf(ang), wi = sinf(ang);
        for (int i = 0; i < FFT_N; i += len) {
            float cr = 1, ci = 0;
            for (int k = 0; k < len / 2; k++) {
                int   a = i + k, b = a + len / 2;
                float xr = re[b] * cr - im[b] * ci;
                float xi = re[b] * ci + im[b] * cr;
                re[b]    = re[a] - xr;
                im[b]    = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
                float t = cr * wr - ci * wi;
                ci      = cr * wi + ci * wr;
                cr      = t;
            }
        }
    }
}

void vis_spectrum(const int16_t* samples, float* bands, int nbands) {
    if (!ready) {
        for (int i = 0; i < FFT_N; i++) window[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (FFT_N - 1));
        ready = 1;
    }
    for (int i = 0; i < FFT_N; i++) {
        re[i] = samples[i] / 32768.0f * window[i];
        im[i] = 0;
    }
    fft();
    const float f_lo = 60, f_hi = 16000, bin_hz = (float)PLAYER_RATE / FFT_N;
    for (int b = 0; b < nbands; b++) {
        float lo = f_lo * powf(f_hi / f_lo, (float)b / nbands);
        float hi = f_lo * powf(f_hi / f_lo, (float)(b + 1) / nbands);
        int   i0 = (int)(lo / bin_hz), i1 = (int)(hi / bin_hz);
        if (i1 <= i0) i1 = i0 + 1;
        float m = 0;
        for (int i = i0; i < i1 && i < FFT_N / 2; i++) {
            float p = re[i] * re[i] + im[i] * im[i];
            if (p > m) m = p;
        }
        // to dB: -60 dB .. 0 dB onto 0..1, with a tilt so the highs are visible as well
        float db = 10.0f * log10f(m + 1e-12f) + 3.0f * b / nbands * 6.0f - 24.0f;
        float v  = (db + 60.0f) / 60.0f;
        bands[b] = v < 0 ? 0 : v > 1 ? 1 : v;
    }
}
