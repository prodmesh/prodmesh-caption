// Consumer side: rings -> resample -> automix gate -> STT backend.
//
// Driven by a timer on the main thread rather than its own thread. At a 50 ms
// tick, 8 channels of 16 kHz resampling is a few hundred microseconds of work,
// and staying single-threaded means TranscriptStore, the API and the UI all
// need no locking whatsoever. If that ever stops being true, the fix is to move
// the whole tick onto one worker, not to sprinkle mutexes.
#pragma once

#include <QString>

#include <deque>
#include <map>
#include <memory>
#include <vector>

#include "audio.h"
#include "automix.h"
#include "channels.h"
#include "resample.h"
#include "stt.h"

class CapturePipeline {
public:
    // Audio kept before the gate opens, so a word onset is not clipped. The
    // gate can only react after enough signal exists to decide, which is by
    // definition after the word has started.
    static constexpr int kPreRollMs = 300;
    static constexpr int kSttRate = 16000;

    // A speaker who never pauses never produces a final, because the engine
    // endpoints on silence. Measured: a channel fed continuous looping speech
    // emitted 105 partials and zero finals in 22 s while its neighbours
    // finalised normally. For live captioning that is the worst case — the most
    // talkative speaker is the one whose captions never commit — so an
    // utterance is force-committed after this long regardless of silence.
    static constexpr double kMaxUtteranceMs = 7000.0;

    void setBackend(SttBackendPtr b) {
        m_backend = std::move(b);
        if (!m_backend)
            return;
        // The pipeline intercepts results so it can track per-channel
        // finalisation timing, then forwards them on unchanged.
        m_backend->onSegment = [this](const SttSegment &s) {
            if (s.isFinal) {
                const int i = indexOf(s.channel);
                if (i >= 0)
                    m_sinceFinalMs[size_t(i)] = 0.0;
            }
            if (onSegment)
                onSegment(s);
        };
        m_backend->onState = [this](int ch, SttState st, const QString &d) {
            if (onState)
                onState(ch, st, d);
        };
    }

    std::function<void(const SttSegment &)> onSegment;
    std::function<void(int, SttState, QString)> onState;
    SttBackend *backend() { return m_backend.get(); }
    Automixer &automix() { return m_automix; }
    AudioEngine &audio() { return m_audio; }

    // `set` supplies names/colors; only enabled channels are captured.
    bool start(const AudioDeviceInfo &dev, const ChannelSet &set,
               const SttOptions &opts, QString *error) {
        stop();
        const auto enabled = set.enabled();
        if (enabled.empty()) {
            if (error)
                *error = QStringLiteral("no channels are enabled");
            return false;
        }

        m_channels.clear();
        for (const auto &c : enabled)
            m_channels.push_back(c.index);

        m_rate = int(dev.defaultSampleRate);
        m_resamplers.clear();
        m_resamplers.resize(m_channels.size());
        for (auto &r : m_resamplers)
            r.configure(dev.defaultSampleRate, kSttRate);

        m_preroll.assign(m_channels.size(), {});
        m_wasOpen.assign(m_channels.size(), 0);
        m_levelDb.assign(m_channels.size(), -120.0);
        m_sinceFinalMs.assign(m_channels.size(), 0.0);
        m_automix.configure(int(m_channels.size()), kTickMs);

        if (m_backend && !m_backend->start(m_channels, opts, error))
            return false;

        m_audio.setChannels(m_channels);
        m_audio.open(dev, dev.maxInputChannels);
        return true;
    }

    void stop() {
        m_audio.close();
        if (m_backend)
            m_backend->stop();
        m_channels.clear();
        m_resamplers.clear();
        m_preroll.clear();
        m_wasOpen.clear();
        m_levelDb.clear();
    }

    // Call from a timer every kTickMs.
    void tick() {
        if (m_channels.empty())
            return;
        const size_t n = m_channels.size();
        m_rms.assign(n, 0.0f);
        m_blocks.resize(n);

        for (size_t i = 0; i < n; ++i) {
            ChannelRing *ring = m_audio.ring(i);
            m_blocks[i].clear();
            if (!ring)
                continue;
            const int avail = ring->available();
            if (avail <= 0)
                continue;
            m_scratch.resize(size_t(avail));
            const int got = ring->read(m_scratch.data(), avail);
            m_resamplers[i].process(m_scratch.data(), got, m_blocks[i]);

            double sum = 0.0;
            for (float v : m_blocks[i])
                sum += double(v) * double(v);
            const size_t bn = m_blocks[i].size();
            m_rms[i] = bn ? float(std::sqrt(sum / double(bn))) : 0.0f;
            m_levelDb[i] = m_rms[i] > 1e-9 ? 20.0 * std::log10(double(m_rms[i]))
                                           : -120.0;
        }

        m_automix.process(m_rms.data(), int(n));

        for (size_t i = 0; i < n; ++i) {
            const bool open = m_automix.isOpen(int(i));
            const int ch = m_channels[i];

            if (!open) {
                // Keep the tail as pre-roll rather than discarding it.
                appendPreroll(i, m_blocks[i]);
                if (m_wasOpen[i]) {
                    // Closing edge: tell the engine the utterance ended now,
                    // instead of letting it wait out its own silence timeout.
                    if (m_backend)
                        m_backend->flush(ch);
                    m_wasOpen[i] = 0;
                }
                continue;
            }

            if (!m_wasOpen[i]) {
                // Opening edge: replay the pre-roll so the first word survives.
                if (m_backend && !m_preroll[i].empty()) {
                    std::vector<float> pre(m_preroll[i].begin(),
                                           m_preroll[i].end());
                    m_backend->push(ch, pre.data(), int(pre.size()));
                }
                m_preroll[i].clear();
                m_wasOpen[i] = 1;
            }
            if (m_backend && !m_blocks[i].empty())
                m_backend->push(ch, m_blocks[i].data(), int(m_blocks[i].size()));

            // Force a commit on a talker who never pauses.
            m_sinceFinalMs[i] += kTickMs;
            if (m_sinceFinalMs[i] >= kMaxUtteranceMs) {
                if (m_backend)
                    m_backend->flush(ch);
                m_sinceFinalMs[i] = 0.0;
            }
        }
    }

    static constexpr double kTickMs = 50.0;

    const std::vector<int> &channels() const { return m_channels; }
    double levelDb(size_t i) const {
        return i < m_levelDb.size() ? m_levelDb[i] : -120.0;
    }
    bool isOpen(size_t i) const { return m_automix.isOpen(int(i)); }

private:
    int indexOf(int channel) const {
        for (size_t i = 0; i < m_channels.size(); ++i)
            if (m_channels[i] == channel)
                return int(i);
        return -1;
    }

    void appendPreroll(size_t i, const std::vector<float> &block) {
        auto &q = m_preroll[i];
        for (float v : block)
            q.push_back(v);
        const size_t maxN = size_t(kSttRate * kPreRollMs / 1000);
        while (q.size() > maxN)
            q.pop_front();
    }

    AudioEngine m_audio;
    Automixer m_automix;
    SttBackendPtr m_backend;
    std::vector<int> m_channels;
    std::vector<Resampler> m_resamplers;
    std::vector<std::deque<float>> m_preroll;
    std::vector<char> m_wasOpen;
    std::vector<double> m_levelDb;
    std::vector<double> m_sinceFinalMs;
    std::vector<float> m_rms;
    std::vector<std::vector<float>> m_blocks;
    std::vector<float> m_scratch;
    int m_rate = 48000;
};
