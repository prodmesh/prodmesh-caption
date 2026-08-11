// Arbitrary-ratio downsampler, device rate -> 16 kHz mono for the STT engines.
//
// 48 kHz is an exact 3:1 decimation but 44.1 kHz is not, so this is a general
// polyphase windowed-sinc resampler rather than an integer decimator. The
// kernel is evaluated only at output positions, so cost scales with the OUTPUT
// rate: 16 kHz x 32 taps x 8 channels is ~4 M MAC/s, which is noise.
//
// Anti-aliasing is the point, not just rate change: a 10 kHz component in a
// 48 kHz stream would fold to 6 kHz at 16 kHz and sit right in the speech band.
#pragma once

#include <cmath>
#include <vector>

class Resampler {
public:
    static constexpr int kTaps = 32;    // must be even
    static constexpr int kPhases = 256;
    // kTaps/2 is used as an exact half-span throughout; the integer division is
    // deliberate, not a rounding accident.
    static_assert(kTaps % 2 == 0, "kTaps must be even");

    Resampler() { configure(48000.0, 16000.0); }

    void configure(double inRate, double outRate) {
        m_step = inRate / outRate;
        // Cutoff just under the output Nyquist, expressed in cycles per INPUT
        // sample. The 0.90 leaves transition band inside the stopband instead
        // of letting the shoulder alias back down.
        const double fc = 0.90 * 0.5 * std::min(1.0, outRate / inRate);
        m_table.assign(size_t(kPhases + 1) * kTaps, 0.0f);
        for (int p = 0; p <= kPhases; ++p) {
            const double frac = double(p) / kPhases;
            double sum = 0.0;
            for (int k = 0; k < kTaps; ++k) {
                // Tap k covers input offset (k - kTaps/2 + 1) - frac.
                const double t = double(k - kTaps / 2 + 1) - frac;
                const double x = 2.0 * fc * t;
                double s = (std::fabs(x) < 1e-9)
                               ? 1.0
                               : std::sin(M_PI * x) / (M_PI * x);
                // Blackman window over the tap span.
                const double w = 0.42
                    - 0.5 * std::cos(2.0 * M_PI * (k + 0.5) / kTaps)
                    + 0.08 * std::cos(4.0 * M_PI * (k + 0.5) / kTaps);
                s *= w;
                m_table[size_t(p) * kTaps + k] = float(s);
                sum += s;
            }
            // Normalise each phase to unity DC gain, or the output ripples at
            // the phase rate — an audible buzz on tone-like content.
            if (sum > 1e-12)
                for (int k = 0; k < kTaps; ++k)
                    m_table[size_t(p) * kTaps + k] /= float(sum);
        }
        reset();
    }

    void reset() {
        m_hist.assign(kTaps, 0.0f);
        m_t = double(kTaps / 2 - 1);
    }

    // Upper bound on output frames for `n` input frames, for sizing buffers.
    int maxOut(int n) const { return int(double(n) / m_step) + 2; }

    // Appends resampled frames to `out`. Carries filter state across calls, so
    // block boundaries are seamless.
    void process(const float *in, int n, std::vector<float> &out) {
        m_work.assign(m_hist.begin(), m_hist.end());
        m_work.insert(m_work.end(), in, in + n);

        const double limit = double(m_work.size()) - double(kTaps / 2) - 1.0;
        while (m_t < limit) {
            const int n0 = int(m_t);
            const double frac = m_t - double(n0);
            const int p = int(frac * kPhases);
            const double a = frac * kPhases - double(p);
            const float *h0 = &m_table[size_t(p) * kTaps];
            const float *h1 = &m_table[size_t(p + 1) * kTaps];
            const float *x = &m_work[size_t(n0 - kTaps / 2 + 1)];
            double acc = 0.0;
            for (int k = 0; k < kTaps; ++k) {
                // Interpolate between adjacent phases; 256 phases plus this
                // makes the phase quantisation error inaudible.
                const double h = double(h0[k]) + a * (double(h1[k]) - double(h0[k]));
                acc += double(x[k]) * h;
            }
            out.push_back(float(acc));
            m_t += m_step;
        }

        // Retain the tail the next block's first taps will reach back into.
        const int keep = kTaps;
        const int drop = int(m_work.size()) - keep;
        if (drop > 0) {
            m_hist.assign(m_work.end() - keep, m_work.end());
            m_t -= double(drop);
        } else {
            m_hist = m_work;
        }
    }

private:
    double m_step = 3.0;
    double m_t = 0.0;
    std::vector<float> m_table;
    std::vector<float> m_hist;
    std::vector<float> m_work;
};
