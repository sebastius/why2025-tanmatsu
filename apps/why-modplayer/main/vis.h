// Analysis for the visualisations
#pragma once
#include <stdint.h>

#define FFT_N 1024

// Spectrum of the last FFT_N samples in nbands logarithmic bands (60 Hz .. 16 kHz), each 0..1.
void vis_spectrum(const int16_t* samples, float* bands, int nbands);
