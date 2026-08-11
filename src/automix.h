// Cross-channel gate for open-mic rooms.
//
// With 5-8 live mics in one space, every mic hears every talker. Feeding all of
// them to STT produces the same sentence in three lanes at three qualities,
// which reads worse than a missing caption and costs 3x the compute. This is
// the automixer idea (Dugan-style gain sharing) reduced to a routing decision:
// a channel is transcribed only while it is within `threshold` dB of the
// loudest channel, and above an absolute floor.
//
// Hysteresis and a hold time are not polish — without them a channel sitting
// near the threshold flaps open/closed every block, which chops utterances into
// fragments and is far more visible than a little bleed.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

class Automixer {
public:
    void configure(int channels, double blockMs) {
        m_n = std::max(0, channels);
        m_blockMs = blockMs > 0 ? blockMs : 10.0;
        m_env.assign(size_t(m_n), -120.0);
        m_open.assign(size_t(m_n), 0);
        m_holdLeft.assign(size_t(m_n), 0.0);
    }

    // Within how many dB of the loudest channel a channel stays open.
    void setThresholdDb(double db) { m_thresholdDb = std::max(0.0, db); }
    // Extra depth required to close again, once open.
    void setHysteresisDb(double db) { m_hysteresisDb = std::max(0.0, db); }
    // How long a channel stays open after it stops qualifying.
    void setHoldMs(double ms) { m_holdMs = std::max(0.0, ms); }
    // Absolute gate: below this, never open regardless of what others do.
    void setFloorDb(double db) { m_floorDb = db; }
    // When disabled every channel is always open (transcribe everything).
    void setEnabled(bool on) { m_enabled = on; }
    bool enabled() const { return m_enabled; }

    double thresholdDb() const { return m_thresholdDb; }
    double holdMs() const { return m_holdMs; }
    double floorDb() const { return m_floorDb; }

    // `rms` holds one linear RMS value per channel for this block. Channels
    // that are disabled by the operator should pass 0.
    void process(const float *rms, int n) {
        if (n != m_n)
            configure(n, m_blockMs);
        if (m_n == 0)
            return;

        // With one channel there is nothing to compare against — that channel
        // is always the loudest — so the cross-channel gate collapses into a
        // bare noise gate at the floor, which chatters around the threshold on
        // an ordinary microphone and chops every sentence into fragments. A
        // gate whose whole purpose is suppressing bleed between mics has no job
        // when there is only one mic, so it stays open and lets the engine's
        // own endpointing do the work.
        if (m_n < 2) {
            m_open[0] = 1;
            m_env[0] = rms[0] > 1e-9 ? 20.0 * std::log10(double(rms[0])) : -300.0;
            return;
        }

        // Envelope: fast attack so a word onset qualifies immediately, slower
        // release so the tail of a word does not drop us under the threshold.
        const double aAtk = std::exp(-m_blockMs / 8.0);
        const double aRel = std::exp(-m_blockMs / 120.0);
        double loudest = -300.0;
        for (int c = 0; c < m_n; ++c) {
            const double db = rms[c] > 1e-9 ? 20.0 * std::log10(double(rms[c]))
                                            : -300.0;
            const double a = db > m_env[size_t(c)] ? aAtk : aRel;
            m_env[size_t(c)] = db + a * (m_env[size_t(c)] - db);
            loudest = std::max(loudest, m_env[size_t(c)]);
        }

        for (int c = 0; c < m_n; ++c) {
            const double e = m_env[size_t(c)];
            bool qualifies;
            if (!m_enabled) {
                qualifies = true;
            } else if (e < m_floorDb) {
                qualifies = false;
            } else if (m_open[size_t(c)]) {
                // Already open: needs to fall further to close (hysteresis).
                qualifies = e >= loudest - (m_thresholdDb + m_hysteresisDb);
            } else {
                qualifies = e >= loudest - m_thresholdDb;
            }

            if (qualifies) {
                m_open[size_t(c)] = 1;
                m_holdLeft[size_t(c)] = m_holdMs;
            } else if (m_holdLeft[size_t(c)] > 0.0) {
                m_holdLeft[size_t(c)] -= m_blockMs;  // stays open during hold
            } else {
                m_open[size_t(c)] = 0;
            }
        }
    }

    bool isOpen(int ch) const {
        return ch >= 0 && ch < m_n ? m_open[size_t(ch)] != 0 : false;
    }
    double levelDb(int ch) const {
        return ch >= 0 && ch < m_n ? m_env[size_t(ch)] : -300.0;
    }
    int channels() const { return m_n; }

private:
    int m_n = 0;
    double m_blockMs = 10.0;
    bool m_enabled = true;
    // 9 dB was the first guess and it is wrong: measured against eight
    // simultaneous talkers at differing levels it gated out legitimate quieter
    // speakers, dropping one channel's mean confidence from 0.61 to 0.21.
    // Real bleed from a neighbouring mic sits 15-25 dB below the direct
    // signal, so the threshold has to sit inside that gap, not below it.
    double m_thresholdDb = 15.0;
    double m_hysteresisDb = 3.0;
    // Long enough to ride through the gap between words in one sentence.
    double m_holdMs = 600.0;
    double m_floorDb = -50.0;
    std::vector<double> m_env;
    std::vector<char> m_open;
    std::vector<double> m_holdLeft;
};
