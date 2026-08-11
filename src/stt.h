// The pluggable speech-to-text backend seam.
//
// Two implementations are planned: Apple SpeechAnalyzer (macOS default, no
// bundled model, decode happens in a system XPC service) and sherpa-onnx
// (cross-platform, bundled model). Keeping the interface narrow is the point —
// it exists so a backend swap is not a rewrite, not to abstract every engine
// feature.
//
// Contract for implementers:
//   * push() is called from a worker thread and must NEVER block or allocate
//     unboundedly. Returning short means "I am behind, drop the rest" — the
//     caller drops and reports, so one lagging channel degrades alone.
//   * onSegment/onState are invoked on the MAIN thread. Backends marshal.
#pragma once

#include <QString>

#include <functional>
#include <memory>
#include <vector>

enum class SttState {
    Idle,       // channel configured but not running
    Loading,    // model/asset warming up
    Running,
    Degraded,   // keeping up poorly; audio being dropped
    Failed,     // dead; detail carries the reason
};

inline const char *sttStateName(SttState s) {
    switch (s) {
    case SttState::Idle: return "idle";
    case SttState::Loading: return "loading";
    case SttState::Running: return "running";
    case SttState::Degraded: return "degraded";
    case SttState::Failed: return "failed";
    }
    return "unknown";
}

struct SttSegment {
    int channel = -1;
    quint64 utt = 0;       // utterance id; partials share their final's id
    quint64 rev = 0;       // monotonic within an utterance
    QString text;
    double startS = 0.0;   // channel audio timeline, seconds
    double endS = 0.0;
    double confidence = -1.0;  // -1 when the engine does not report it
    bool isFinal = false;
};

struct SttHealth {
    SttState state = SttState::Idle;
    int queuedFrames = 0;
    quint64 droppedFrames = 0;
    double lagMs = 0.0;
    QString detail;
};

struct SttOptions {
    QString locale = QStringLiteral("en-US");
    int sampleRate = 16000;   // what the caller will push
    bool partials = true;
    bool confidence = true;
};

class SttBackend {
public:
    virtual ~SttBackend() = default;

    virtual QString id() const = 0;           // "apple" | "sherpa" | "null"
    virtual QString displayName() const = 0;
    virtual bool available(QString *why = nullptr) const = 0;

    // `channels` are the 0-based device channel indices to transcribe.
    virtual bool start(const std::vector<int> &channels,
                       const SttOptions &opts, QString *error = nullptr) = 0;
    virtual void stop() = 0;

    // Mono float32 at opts.sampleRate. Returns frames accepted; a short return
    // means the caller must drop the remainder rather than block.
    virtual int push(int channel, const float *frames, int n) = 0;

    // Force an utterance boundary (channel gated closed, or operator action).
    virtual void flush(int channel) = 0;

    virtual SttHealth health(int channel) const = 0;

    std::function<void(const SttSegment &)> onSegment;
    std::function<void(int, SttState, QString)> onState;
};

using SttBackendPtr = std::unique_ptr<SttBackend>;
