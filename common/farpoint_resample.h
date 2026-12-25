// Windowed-sinc fractional interpolation, shared by the audio paths that correct a rate continuously
// (Farstation's speaker playback, the workstation's virtual microphone): kTaps taps centred on the
// read position, kPhases sub-sample phases, Blackman-Harris window. Its only state is the read
// position, so the rate may change every cycle without glitches. (speexdsp's resampler corrupts its
// state when its fractional rate changes continuously.)
#pragma once

#include <cmath>
#include <cstddef>
#include <vector>

namespace fp {

constexpr int kSincTaps = 16, kSincPhases = 512;

// (kSincPhases + 1) rows of kSincTaps coefficients; row ph is for the fraction ph / kSincPhases, tap k
// for the sample at floor(pos) - (kSincTaps / 2 - 1) + k. Each row sums to 1.
inline std::vector<float> sinc_table(double cutoff = 0.97) {   // of Nyquist: rates within +-0.2 %
    std::vector<float> t(size_t(kSincPhases + 1) * kSincTaps, 0.0f);
    for (int ph = 0; ph <= kSincPhases; ++ph) {
        double frac = double(ph) / kSincPhases, sum = 0;
        std::vector<double> row(kSincTaps);
        for (int k = 0; k < kSincTaps; ++k) {
            double x = double(k - (kSincTaps / 2 - 1)) - frac;   // taps at i-7 .. i+8 around pos = i + frac
            double w = 0.35875 + 0.48829 * std::cos(M_PI * x / (kSincTaps / 2)) +
                       0.14128 * std::cos(2 * M_PI * x / (kSincTaps / 2)) + 0.01168 * std::cos(3 * M_PI * x / (kSincTaps / 2));
            if (std::fabs(x) >= kSincTaps / 2) w = 0;
            double v = x == 0 ? cutoff : std::sin(M_PI * cutoff * x) / (M_PI * x);
            row[size_t(k)] = v * w;
            sum += v * w;
        }
        for (int k = 0; k < kSincTaps; ++k) t[size_t(ph) * kSincTaps + size_t(k)] = float(row[size_t(k)] / sum);
    }
    return t;
}

}  // namespace fp
