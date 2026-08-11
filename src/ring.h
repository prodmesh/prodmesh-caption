// Per-channel lock-free SPSC ring between the audio callback and the STT
// feeder thread.
//
// The producer is the PortAudio callback, which must never block or allocate.
// The consumer is one worker per channel. A single monotonic frame counter is
// the synchronisation point: the producer publishes it with a release store
// after the samples are in the buffer, the consumer acquires it before reading.
//
// The consumer keeps its own position rather than the ring owning a read
// cursor. That is what makes VAD pre-roll free: when the gate opens, the
// consumer simply rewinds its position by the pre-roll length and re-reads
// audio that is still resident, so word onsets are not clipped.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

class ChannelRing {
public:
    // `capacityFrames` is rounded up to a power of two so the wrap is a mask.
    // Size it for the longest pre-roll plus the worst expected consumer stall;
    // 2 s at 16 kHz is a comfortable default.
    explicit ChannelRing(int capacityFrames = 32768) { reset(capacityFrames); }

    void reset(int capacityFrames) {
        int cap = 1;
        while (cap < capacityFrames)
            cap <<= 1;
        m_buf.assign(size_t(cap), 0.0f);
        m_mask = uint64_t(cap) - 1;
        m_written.store(0, std::memory_order_relaxed);
        m_read = 0;
        m_overruns.store(0, std::memory_order_relaxed);
        m_peak.store(0.0f, std::memory_order_relaxed);
    }

    int capacity() const { return int(m_buf.size()); }

    // --- producer (audio callback) ---------------------------------------

    // Never blocks. Overwrites the oldest frames if the consumer has fallen
    // behind; the consumer detects that via `overruns()` and its own position.
    void write(const float *src, int n) {
        const uint64_t w = m_written.load(std::memory_order_relaxed);
        float peak = 0.0f;
        for (int i = 0; i < n; ++i) {
            m_buf[size_t((w + uint64_t(i)) & m_mask)] = src[i];
            const float a = std::fabs(src[i]);
            if (a > peak)
                peak = a;
        }
        // Publish only after the samples are visible.
        m_written.store(w + uint64_t(n), std::memory_order_release);

        // Peak-since-last-read, for meters. Monotonic max, cleared by takePeak.
        float prev = m_peak.load(std::memory_order_relaxed);
        while (peak > prev &&
               !m_peak.compare_exchange_weak(prev, peak,
                                             std::memory_order_relaxed))
            ;
    }

    // --- consumer ---------------------------------------------------------

    uint64_t written() const { return m_written.load(std::memory_order_acquire); }
    uint64_t position() const { return m_read; }
    uint64_t overruns() const { return m_overruns.load(std::memory_order_relaxed); }

    int available() const {
        const uint64_t w = written();
        return w > m_read ? int(std::min<uint64_t>(w - m_read, m_buf.size())) : 0;
    }

    // Reads up to `n` frames from the consumer position. Returns frames read.
    // If the producer has lapped us the oldest data is gone: we skip forward to
    // the oldest still-resident frame and count an overrun, rather than
    // returning samples that have already been overwritten.
    int read(float *dst, int n) {
        const uint64_t w = written();
        const uint64_t cap = uint64_t(m_buf.size());
        if (w > m_read + cap) {
            m_overruns.fetch_add(1, std::memory_order_relaxed);
            m_read = w - cap;
        }
        const int avail = w > m_read ? int(std::min<uint64_t>(w - m_read, cap)) : 0;
        const int take = std::min(n, avail);
        for (int i = 0; i < take; ++i)
            dst[i] = m_buf[size_t((m_read + uint64_t(i)) & m_mask)];
        m_read += uint64_t(take);
        return take;
    }

    // Rewinds the consumer position by up to `n` frames so the next read()
    // returns audio that was already consumed — this is the VAD pre-roll. Will
    // not rewind past the oldest resident frame. Returns frames actually
    // rewound.
    int rewind(int n) {
        const uint64_t w = written();
        const uint64_t cap = uint64_t(m_buf.size());
        const uint64_t oldest = w > cap ? w - cap : 0;
        uint64_t want = uint64_t(n);
        if (m_read < oldest + want)
            want = m_read > oldest ? m_read - oldest : 0;
        m_read -= want;
        return int(want);
    }

    // Drops everything currently buffered (used when a channel is disabled).
    void skipToLatest() { m_read = written(); }

    float takePeak() { return m_peak.exchange(0.0f, std::memory_order_relaxed); }

private:
    std::vector<float> m_buf;
    uint64_t m_mask = 0;
    std::atomic<uint64_t> m_written{0};
    uint64_t m_read = 0;  // consumer-owned, not shared
    std::atomic<uint64_t> m_overruns{0};
    std::atomic<float> m_peak{0.0f};
};
