// Apple SpeechAnalyzer backend, via the Swift shim in swift/SpeechShim.swift.
//
// One analyzer per channel, all in this process. Measured on macOS 26.3 / M3
// Max: 48 concurrent analyzers with no error, ~0.022 RTF each, and 8 realtime
// channels cost about a third of one core — spent inside Apple's
// localspeechrecognition XPC service, not here. See AGENTS.md.
//
// The Swift callback arrives on an arbitrary Swift concurrency thread with a
// BORROWED string. The trampoline copies everything out and hops to the main
// thread, and dispatch is by handle so a callback in flight during teardown
// simply finds nothing and returns — which removes the lifetime hazard rather
// than trying to synchronise against it.
#pragma once

#if defined(PMC_HAVE_APPLE_STT)

#include <QCoreApplication>
#include <QMetaObject>
#include <QString>

#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "stt.h"

#include <pmcaption_speech.h>

class AppleBackend : public SttBackend {
public:
    AppleBackend() : m_alive(std::make_shared<bool>(true)) {}
    ~AppleBackend() override {
        // A result callback already queued to the main thread still holds a
        // raw pointer to this backend. Clearing the flag turns those queued
        // lambdas into no-ops; without it, changing device or channels while a
        // channel is mid-utterance is a use-after-free.
        *m_alive = false;
        stop();
    }

    QString id() const override { return QStringLiteral("apple"); }
    QString displayName() const override {
        return QStringLiteral("Apple Speech (on-device)");
    }

    bool available(QString *why = nullptr) const override {
        if (pmc_available())
            return true;
        if (why)
            *why = QStringLiteral(
                "Apple on-device speech is unavailable on this Mac "
                "(requires macOS 26 or later)");
        return false;
    }

    bool start(const std::vector<int> &channels, const SttOptions &opts,
               QString *error = nullptr) override {
        stop();
        if (!available(error))
            return false;

        m_locale = opts.locale;
        const QByteArray loc = m_locale.toUtf8();
        // Reserving and installing once up front, rather than per channel:
        // AssetInventory.maximumReservedLocales is only 5, and the shim
        // refcounts so N channels on one locale cost one reservation.
        const int rc = pmc_locale_acquire(loc.constData(), 60000);
        if (rc != 0) {
            char buf[512] = {0};
            pmc_last_error(buf, sizeof(buf));
            if (error)
                *error = rc == -4
                    ? QStringLiteral("Downloading the %1 speech model is taking "
                                     "a while. It will keep downloading in the "
                                     "background — try again shortly.").arg(m_locale)
                    : QStringLiteral("Could not prepare %1: %2")
                          .arg(m_locale, QString::fromUtf8(buf));
            return false;
        }
        m_localeHeld = true;

        uint32_t options = PMC_OPT_RETAIN | PMC_OPT_TIMERANGE;
        if (opts.partials)
            options |= PMC_OPT_VOLATILE | PMC_OPT_FAST;
        if (opts.confidence)
            options |= PMC_OPT_CONFIDENCE;

        // ~4 s of 16 kHz audio in flight before the shim starts dropping. Past
        // that a channel is not "behind", it is broken, and dropping is the
        // right answer: stale captions are worse than missing ones.
        const int queueFrames = opts.sampleRate * 4;

        for (int ch : channels) {
            const pmc_handle h =
                pmc_open(loc.constData(), double(opts.sampleRate), options,
                         queueFrames, &AppleBackend::trampoline, this);
            if (h == 0) {
                char buf[512] = {0};
                pmc_last_error(buf, sizeof(buf));
                if (error)
                    *error = QStringLiteral("Channel %1: %2")
                                 .arg(ch + 1)
                                 .arg(QString::fromUtf8(buf));
                stop();
                return false;
            }
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                m_byHandle[h] = ch;
            }
            m_byChannel[ch] = h;
            SttHealth hh;
            hh.state = SttState::Running;
            m_health[ch] = hh;
            if (onState)
                onState(ch, SttState::Running, QString());
        }
        return true;
    }

    void stop() override {
        for (auto &kv : m_byChannel)
            pmc_cancel(kv.second);
        m_byChannel.clear();
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_byHandle.clear();
        }
        for (auto &kv : m_health) {
            kv.second.state = SttState::Idle;
            if (onState)
                onState(kv.first, SttState::Idle, QString());
        }
        m_health.clear();
        if (m_localeHeld) {
            pmc_locale_release(m_locale.toUtf8().constData());
            m_localeHeld = false;
        }
    }

    int push(int channel, const float *frames, int n) override {
        const auto it = m_byChannel.find(channel);
        if (it == m_byChannel.end())
            return -1;
        const int got = pmc_push(it->second, frames, n);
        SttHealth &h = m_health[channel];
        if (got < 0) {
            if (h.state != SttState::Failed) {
                h.state = SttState::Failed;
                h.detail = QStringLiteral("analyzer stopped");
                if (onState)
                    onState(channel, h.state, h.detail);
            }
        } else if (got < n) {
            h.droppedFrames += quint64(n - got);
            if (h.state != SttState::Degraded) {
                h.state = SttState::Degraded;
                h.detail = QStringLiteral("transcription is behind; "
                                          "dropping audio");
                if (onState)
                    onState(channel, h.state, h.detail);
            }
        } else if (h.state == SttState::Degraded) {
            h.state = SttState::Running;
            h.detail.clear();
            if (onState)
                onState(channel, h.state, h.detail);
        }
        return got;
    }

    void flush(int channel) override {
        const auto it = m_byChannel.find(channel);
        if (it != m_byChannel.end())
            pmc_flush(it->second);
    }

    SttHealth health(int channel) const override {
        const auto it = m_health.find(channel);
        return it == m_health.end() ? SttHealth{} : it->second;
    }

private:
    // Any thread. Copies out of the borrowed buffer, then queues to the main
    // thread. Must not block and must not re-enter pmc_*.
    static void trampoline(const pmc_event *ev, void *user) {
        auto *self = static_cast<AppleBackend *>(user);
        if (!self || !ev)
            return;
        const pmc_handle handle = ev->session;
        const uint32_t kind = ev->kind;
        auto alive = self->m_alive;
        SttSegment seg;
        seg.utt = ev->utt;
        seg.rev = ev->rev;
        seg.text = ev->text_utf8
                       ? QString::fromUtf8(ev->text_utf8, ev->text_len)
                       : QString();
        seg.startS = ev->start_s;
        seg.endS = ev->end_s;
        seg.confidence = ev->confidence;
        seg.isFinal = (kind == PMC_EVT_FINAL);

        QMetaObject::invokeMethod(
            qApp,
            [self, alive, handle, kind, seg = std::move(seg)]() mutable {
                if (!*alive)
                    return;  // backend destroyed while this was in flight
                self->deliver(handle, kind, std::move(seg));
            },
            Qt::QueuedConnection);
    }

    // Main thread.
    void deliver(pmc_handle handle, uint32_t kind, SttSegment seg) {
        int channel = -1;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            const auto it = m_byHandle.find(handle);
            if (it == m_byHandle.end())
                return;  // cancelled while this event was in flight
            channel = it->second;
        }
        seg.channel = channel;

        switch (kind) {
        case PMC_EVT_PARTIAL:
        case PMC_EVT_FINAL:
            if (!seg.text.isEmpty() && onSegment)
                onSegment(seg);
            break;
        case PMC_EVT_ERROR: {
            SttHealth &h = m_health[channel];
            h.state = SttState::Failed;
            h.detail = seg.text;
            if (onState)
                onState(channel, h.state, h.detail);
            break;
        }
        case PMC_EVT_ENDED: {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_byHandle.erase(handle);
            break;
        }
        default:
            break;
        }
    }

    QString m_locale = QStringLiteral("en-US");
    bool m_localeHeld = false;
    std::map<int, pmc_handle> m_byChannel;   // main thread only
    std::map<int, SttHealth> m_health;       // main thread only
    std::map<pmc_handle, int> m_byHandle;    // shared with the callback thread
    mutable std::mutex m_mutex;
    std::shared_ptr<bool> m_alive;
};

#endif  // PMC_HAVE_APPLE_STT
