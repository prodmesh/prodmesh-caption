// No-op backend. Two jobs: it is what runs when no engine is available (so the
// app still captures, meters and serves an API instead of refusing to start),
// and it is the selftest fixture — emit() lets the tests drive the transcript
// and API paths deterministically with no model and no microphone.
#pragma once

#include "stt.h"

#include <map>
#include <vector>

class NullBackend : public SttBackend {
public:
    QString id() const override { return QStringLiteral("null"); }
    QString displayName() const override { return QStringLiteral("None (capture only)"); }
    bool available(QString * = nullptr) const override { return true; }

    bool start(const std::vector<int> &channels, const SttOptions &,
               QString * = nullptr) override {
        m_health.clear();
        for (int c : channels) {
            SttHealth h;
            h.state = SttState::Degraded;
            h.detail = QStringLiteral("capture only — no transcription engine available");
            m_health[c] = h;
            if (onState)
                onState(c, SttState::Degraded, h.detail);
        }
        m_running = true;
        return true;
    }

    void stop() override {
        for (auto &kv : m_health) {
            kv.second.state = SttState::Idle;
            if (onState)
                onState(kv.first, SttState::Idle, QString());
        }
        m_running = false;
    }

    int push(int, const float *, int n) override { return n; }
    void flush(int) override {}

    SttHealth health(int channel) const override {
        const auto it = m_health.find(channel);
        return it == m_health.end() ? SttHealth{} : it->second;
    }

    // --- test hook --------------------------------------------------------

    // Emits a segment as if the engine had produced it. Utterance ids and revs
    // are managed here so tests exercise the same supersede logic as a real
    // backend.
    void emitSegment(int channel, const QString &text, bool isFinal,
                     double startS = 0.0, double endS = 0.0) {
        SttSegment s;
        s.channel = channel;
        s.utt = m_utt[channel];
        s.rev = m_rev[channel]++;
        s.text = text;
        s.startS = startS;
        s.endS = endS;
        s.isFinal = isFinal;
        if (isFinal) {
            ++m_utt[channel];
            m_rev[channel] = 0;
        }
        if (onSegment)
            onSegment(s);
    }

    bool running() const { return m_running; }

private:
    bool m_running = false;
    std::map<int, SttHealth> m_health;
    std::map<int, quint64> m_utt;
    std::map<int, quint64> m_rev;
};
