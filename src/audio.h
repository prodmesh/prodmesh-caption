// Multi-channel capture on PortAudio.
//
// Qt Multimedia cannot express "discrete channel 7 of 64" — its ChannelConfig
// is a positional bitmask over a 22.2 speaker layout — so capture is PortAudio
// with a CoreAudio-specific path for per-channel names. See AGENTS.md.
//
// The device is opened with paNonInterleaved, so the callback receives one
// pointer per channel and there is no deinterleave step at all. The callback
// does nothing but copy into per-channel rings: no locks, no allocation, no
// resampling. Rate conversion and gating happen on the consumer thread.
//
// OPENING A DEVICE CAN HANG FOREVER. A virtual device whose host application
// is not running (Dante Virtual Soundcard with no Dante network, an L-ISA
// bridge with no processor) blocks inside the CoreAudio HAL in mach_msg, and
// that wedge is process-wide — it also blocks unrelated processes until the
// stuck one dies. So the open runs on a throwaway thread behind a watchdog and
// the UI is never the thing that waits.
#pragma once

#include <QCoreApplication>
#include <QMetaObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include <portaudio.h>

#ifdef Q_OS_MACOS
#include <CoreAudio/CoreAudio.h>
#endif

#include "ring.h"

struct AudioDeviceInfo {
    int index = -1;              // PortAudio device index
    QString name;
    int maxInputChannels = 0;
    double defaultSampleRate = 48000.0;
    double lowInputLatency = 0.0;
    bool isDefaultInput = false;
};

class AudioEngine {
public:
    // How long to wait for a device to bind before declaring it unresponsive.
    // Healthy devices bind in a few ms; a wedged one never returns at all.
    // Overridable via PMCAPTION_OPEN_TIMEOUT_MS both for field cases (a large
    // Dante device on a busy network) and to exercise the timeout path.
    static int openTimeoutMs() {
        static const int ms = [] {
            if (const char *e = std::getenv("PMCAPTION_OPEN_TIMEOUT_MS")) {
                const int v = std::atoi(e);
                if (v > 0)
                    return v;
            }
            return 4000;
        }();
        return ms;
    }
    // No callback at all within this window means the device is not clocking.
    static constexpr int kSilenceTimeoutMs = 2500;

    AudioEngine() : m_alive(std::make_shared<bool>(true)) { ensureInit(); }
    ~AudioEngine() {
        *m_alive = false;  // in-flight watchdog lambdas become no-ops
        close();
    }

    // --- enumeration (safe: queries properties, never binds) --------------

    // PortAudio snapshots the device list at Pa_Initialize(), so a refresh has
    // to tear the library down and back up. Only do that while stopped.
    static std::vector<AudioDeviceInfo> devices(bool refresh = false) {
        if (refresh && s_init) {
            Pa_Terminate();
            s_init = false;
        }
        ensureInit();
        std::vector<AudioDeviceInfo> out;
        const int n = Pa_GetDeviceCount();
        const int def = Pa_GetDefaultInputDevice();
        for (int i = 0; i < n; ++i) {
            const PaDeviceInfo *d = Pa_GetDeviceInfo(i);
            if (!d || d->maxInputChannels <= 0)
                continue;
            AudioDeviceInfo info;
            info.index = i;
            info.name = QString::fromUtf8(d->name);
            info.maxInputChannels = d->maxInputChannels;
            info.defaultSampleRate = d->defaultSampleRate;
            info.lowInputLatency = d->defaultLowInputLatency;
            info.isDefaultInput = (i == def);
            out.push_back(info);
        }
        return out;
    }

    // Per-channel names as the device reports them ("Dante Rx 7", "Input 3").
    // These are what makes aggregate-device drift detectable — an index alone
    // silently renames speakers when a sub-device leaves. Empty strings where
    // the device offers no name.
    static QStringList channelNames(const QString &deviceName, int channels) {
        QStringList names;
        for (int i = 0; i < channels; ++i)
            names << QString();
#ifdef Q_OS_MACOS
        const AudioObjectID dev = findCoreAudioDevice(deviceName);
        if (dev == kAudioObjectUnknown)
            return names;
        for (int i = 0; i < channels; ++i) {
            AudioObjectPropertyAddress a{kAudioObjectPropertyElementName,
                                         kAudioObjectPropertyScopeInput,
                                         AudioObjectPropertyElement(i + 1)};
            CFStringRef s = nullptr;
            UInt32 size = sizeof(s);
            if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &s) == noErr
                && s) {
                char buf[256] = {0};
                if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8))
                    names[i] = QString::fromUtf8(buf);
                CFRelease(s);
            }
        }
#else
        Q_UNUSED(deviceName);
#endif
        return names;
    }

    // --- lifecycle --------------------------------------------------------

    // Which device channels to capture. Must be set before open().
    void setChannels(const std::vector<int> &indices) {
        m_channels = indices;
        m_rings.clear();
        m_rings.reserve(m_channels.size());
        for (size_t i = 0; i < m_channels.size(); ++i)
            m_rings.push_back(std::make_unique<ChannelRing>(kRingFrames));
    }

    const std::vector<int> &channels() const { return m_channels; }

    // Asynchronous, watchdogged. Exactly one of onOpened/onFailed fires, on the
    // main thread. Safe to call only when not already open.
    void open(const AudioDeviceInfo &dev, int deviceChannelCount) {
        close();
        if (m_channels.empty()) {
            fail(QStringLiteral("no channels selected"));
            return;
        }
        for (int c : m_channels)
            if (c < 0 || c >= deviceChannelCount) {
                fail(QStringLiteral("channel %1 is outside the device's %2")
                         .arg(c + 1)
                         .arg(deviceChannelCount));
                return;
            }

        auto st = std::make_shared<OpenState>();
        st->deviceIndex = dev.index;
        st->deviceChannels = deviceChannelCount;
        st->sampleRate = dev.defaultSampleRate;
        st->owner = this;
        m_open = st;
        m_deviceName = dev.name;
        m_deviceChannels = deviceChannelCount;
        m_sampleRate = int(dev.defaultSampleRate);

        // Detached on purpose. If the HAL wedges, this thread never returns and
        // cannot be safely killed — leaking one thread is strictly better than
        // freezing the app, and `abandoned` makes the zombie clean up after
        // itself if it ever does come back.
        std::thread([st] {
            PaStreamParameters ip{};
            ip.device = st->deviceIndex;
            ip.channelCount = st->deviceChannels;
            ip.sampleFormat = paFloat32 | paNonInterleaved;
            ip.suggestedLatency =
                Pa_GetDeviceInfo(st->deviceIndex)
                    ? Pa_GetDeviceInfo(st->deviceIndex)->defaultLowInputLatency
                    : 0.02;
            ip.hostApiSpecificStreamInfo = nullptr;

            PaStream *stream = nullptr;
            // NOTE: Pa_IsFormatSupported is deliberately NOT called first — it
            // opens the device internally, so it would double the exposure to
            // the hang for no extra information.
            PaError e = Pa_OpenStream(&stream, &ip, nullptr, st->sampleRate,
                                      kBlockFrames, paNoFlag, paCallback,
                                      st.get());
            if (e == paNoError)
                e = Pa_StartStream(stream);

            if (st->abandoned.load()) {
                // The watchdog already gave up on us. Clean up quietly.
                if (stream) {
                    Pa_StopStream(stream);
                    Pa_CloseStream(stream);
                }
                return;
            }
            st->stream = stream;
            st->error = e;
            st->finished.store(true);
        }).detach();

        waitForOpen(st);
    }

    void close() {
        if (auto st = m_open) {
            st->abandoned.store(true);
            if (st->stream && st->finished.load()) {
                Pa_StopStream(st->stream);
                Pa_CloseStream(st->stream);
                st->stream = nullptr;
            }
            m_open.reset();
        }
        m_running = false;
    }

    bool isRunning() const { return m_running; }
    int sampleRate() const { return m_sampleRate; }
    int deviceChannels() const { return m_deviceChannels; }
    QString deviceName() const { return m_deviceName; }

    // --- consumer side ----------------------------------------------------

    // Ring for the i-th ENABLED channel (not the device channel index).
    ChannelRing *ring(size_t i) {
        return i < m_rings.size() ? m_rings[i].get() : nullptr;
    }
    size_t ringCount() const { return m_rings.size(); }

    quint64 framesDelivered() const {
        return m_open ? m_open->frames.load() : 0;
    }
    quint64 callbackCount() const {
        return m_open ? m_open->callbacks.load() : 0;
    }

    // Callbacks, all delivered on the main thread.
    std::function<void()> onOpened;
    std::function<void(QString)> onFailed;
    // Opened, clocking, but every sample has been zero for a while — an NDI
    // device with no source, or a Dante receiver with no subscription. This is
    // NOT a failure, and must not be reported as one: it looks identical to a
    // working, quiet show, so the operator has to be told explicitly.
    std::function<void(bool)> onSilent;

private:
    static constexpr int kBlockFrames = 512;
    // ~2.7 s at 48 kHz: room for pre-roll plus a stalled consumer.
    static constexpr int kRingFrames = 131072;

    struct OpenState {
        int deviceIndex = 0;
        int deviceChannels = 0;
        double sampleRate = 48000.0;
        PaStream *stream = nullptr;
        PaError error = paNoError;
        std::atomic<bool> finished{false};
        std::atomic<bool> abandoned{false};
        std::atomic<quint64> frames{0};
        std::atomic<quint64> callbacks{0};
        AudioEngine *owner = nullptr;
    };

    static void ensureInit() {
        if (!s_init && Pa_Initialize() == paNoError)
            s_init = true;
    }

    void fail(const QString &why) {
        auto cb = onFailed;
        QMetaObject::invokeMethod(
            qApp, [cb, why] { if (cb) cb(why); }, Qt::QueuedConnection);
    }

    // Watches the opener from a second thread so open() returns immediately.
    // Polling rather than joining is the point: a wedged HAL call must not be
    // able to take any thread we care about with it.
    void waitForOpen(std::shared_ptr<OpenState> st) {
        auto alive = m_alive;
        AudioEngine *self = this;
        const QString devName = m_deviceName;
        std::thread([st, alive, self, devName] {
            const auto deadline = std::chrono::steady_clock::now()
                                  + std::chrono::milliseconds(openTimeoutMs());
            while (!st->finished.load()
                   && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));

            const bool timedOut = !st->finished.load();
            if (timedOut)
                st->abandoned.store(true);
            const PaError err = st->error;

            // All engine state changes happen on the main thread, so the
            // consumer never races the watchdog.
            QMetaObject::invokeMethod(
                qApp,
                [st, alive, self, devName, timedOut, err] {
                    if (!*alive)
                        return;
                    if (timedOut) {
                        self->m_open.reset();
                        if (self->onFailed)
                            self->onFailed(QStringLiteral(
                                "\"%1\" did not respond within %2 ms. Its "
                                "driver is probably waiting on software that "
                                "is not running (Dante Virtual Soundcard with "
                                "no network, or an audio bridge whose host "
                                "application is closed). Start that software, "
                                "or pick another device.")
                                .arg(devName)
                                .arg(openTimeoutMs()));
                        return;
                    }
                    if (err != paNoError) {
                        self->m_open.reset();
                        if (self->onFailed)
                            self->onFailed(QString::fromUtf8(Pa_GetErrorText(err)));
                        return;
                    }
                    self->m_running = true;
                    if (self->onOpened)
                        self->onOpened();
                },
                Qt::QueuedConnection);
        }).detach();
    }

    // Audio thread. Copies only — never blocks, never allocates.
    static int paCallback(const void *input, void *, unsigned long frames,
                          const PaStreamCallbackTimeInfo *,
                          PaStreamCallbackFlags, void *user) {
        auto *st = static_cast<OpenState *>(user);
        if (st->abandoned.load())
            return paComplete;
        AudioEngine *self = st->owner;
        if (!input || !self)
            return paContinue;
        // paNonInterleaved: one pointer per device channel, already separated.
        const float *const *in = static_cast<const float *const *>(input);
        for (size_t i = 0; i < self->m_channels.size(); ++i) {
            const int c = self->m_channels[i];
            if (c >= 0 && c < st->deviceChannels && i < self->m_rings.size())
                self->m_rings[i]->write(in[c], int(frames));
        }
        st->frames.fetch_add(frames, std::memory_order_relaxed);
        st->callbacks.fetch_add(1, std::memory_order_relaxed);
        return paContinue;
    }

#ifdef Q_OS_MACOS
    static AudioObjectID findCoreAudioDevice(const QString &name) {
        AudioObjectPropertyAddress a{kAudioHardwarePropertyDevices,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0,
                                           nullptr, &size) != noErr)
            return kAudioObjectUnknown;
        std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr,
                                       &size, ids.data()) != noErr)
            return kAudioObjectUnknown;
        for (AudioObjectID id : ids) {
            AudioObjectPropertyAddress na{kAudioObjectPropertyName,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain};
            CFStringRef s = nullptr;
            UInt32 s2 = sizeof(s);
            if (AudioObjectGetPropertyData(id, &na, 0, nullptr, &s2, &s) != noErr
                || !s)
                continue;
            char buf[256] = {0};
            const bool ok =
                CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
            CFRelease(s);
            if (ok && name == QString::fromUtf8(buf))
                return id;
        }
        return kAudioObjectUnknown;
    }
#endif

    inline static bool s_init = false;

    std::shared_ptr<bool> m_alive;
    std::vector<int> m_channels;
    std::vector<std::unique_ptr<ChannelRing>> m_rings;
    std::shared_ptr<OpenState> m_open;
    QString m_deviceName;
    int m_deviceChannels = 0;
    int m_sampleRate = 48000;
    bool m_running = false;
};
