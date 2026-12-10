// ProdMesh Caption — multi-channel live captioning.
//
// `--selftest` is checked before any Q*Application is constructed so the tests
// run headlessly in CI with no display and no audio device.
#include <QApplication>
#include <QGuiApplication>
#include <QLabel>
#include <QMainWindow>
#include <QSettings>
#include <QVBoxLayout>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <QDateTime>
#include <QTime>
#include <QTimer>

#include "audio.h"
#include "automix.h"
#include "channels.h"
#include "resample.h"
#include "pipeline.h"
#include "ring.h"
#include "stt_apple.h"
#include "stt_null.h"
#include "api.h"
#include "mainwindow.h"
#include "transcript.h"

// ---------------------------------------------------------------------------
// Selftest
// ---------------------------------------------------------------------------

static int g_fail = 0;

static void check(bool ok, const char *what, double got, double want) {
    std::printf("  %-46s got %10.4f  want %10.4f  %s\n", what, got, want,
                ok ? "ok" : "FAIL");
    if (!ok)
        ++g_fail;
}

static void checkb(bool ok, const char *what) {
    std::printf("  %-46s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok)
        ++g_fail;
}

static bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// 1-based channel spec: "1,3,5-8" or "all". Declared here so the selftest can
// reach it; used by the --meter CLI below.
static std::vector<int> parseChannels(const QString &spec, int max);

static int ringSelftest() {
    std::printf("ChannelRing\n");
    ChannelRing r(1024);  // power of two
    checkb(r.capacity() == 1024, "capacity rounds to power of two");

    std::vector<float> in(300), out(300);
    for (int i = 0; i < 300; ++i)
        in[size_t(i)] = float(i);
    r.write(in.data(), 300);
    checkb(r.available() == 300, "available after write");
    checkb(r.read(out.data(), 300) == 300, "read returns all frames");
    checkb(out[0] == 0.0f && out[299] == 299.0f, "read preserves values/order");
    checkb(r.available() == 0, "drained");

    // Pre-roll: rewind and re-read audio already consumed. This is what keeps
    // a VAD gate from clipping word onsets.
    const int back = r.rewind(100);
    checkb(back == 100, "rewind 100 frames");
    checkb(r.read(out.data(), 100) == 100, "re-read after rewind");
    checkb(out[0] == 200.0f, "rewound data is the right 100 frames");

    // Wraparound: write more than capacity in several blocks.
    ChannelRing r2(256);
    std::vector<float> blk(100);
    for (int b = 0; b < 5; ++b) {
        for (int i = 0; i < 100; ++i)
            blk[size_t(i)] = float(b * 100 + i);
        r2.write(blk.data(), 100);
    }
    // 500 written into a 256 ring with no reads: the oldest 244 are gone.
    std::vector<float> o2(256);
    const int got = r2.read(o2.data(), 256);
    checkb(got == 256, "overrun read returns capacity");
    checkb(r2.overruns() == 1, "overrun counted");
    checkb(o2[0] == 244.0f, "overrun skips to oldest resident frame");

    // Rewind must not walk past the oldest resident frame.
    ChannelRing r3(256);
    r3.write(blk.data(), 100);
    std::vector<float> o3(100);
    r3.read(o3.data(), 100);
    checkb(r3.rewind(9999) == 100, "rewind clamps to resident history");
    return 0;
}

static int resampleSelftest() {
    std::printf("Resampler 48k -> 16k\n");
    Resampler rs;
    rs.configure(48000.0, 16000.0);

    // 1 kHz at amplitude 0.5 must survive: RMS 0.3536, frequency unchanged.
    const int n = 48000;
    std::vector<float> in(static_cast<size_t>(n), 0.0f);
    for (int i = 0; i < n; ++i)
        in[size_t(i)] = 0.5f * float(std::sin(2.0 * M_PI * 1000.0 * i / 48000.0));
    std::vector<float> out;
    out.reserve(size_t(rs.maxOut(n)));
    rs.process(in.data(), n, out);

    check(near(double(out.size()), 16000.0, 40.0), "output length ~= 1 s at 16k",
          double(out.size()), 16000.0);

    // Skip the filter warm-up before measuring.
    double sum = 0.0;
    int zc = 0;
    const int start = 200, stop = int(out.size()) - 200;
    for (int i = start; i < stop; ++i) {
        sum += double(out[size_t(i)]) * double(out[size_t(i)]);
        if (i > start && ((out[size_t(i - 1)] < 0.0f) != (out[size_t(i)] < 0.0f)))
            ++zc;
    }
    const int nm = stop - start;
    const double rms = std::sqrt(sum / nm);
    check(near(rms, 0.35355, 0.02), "1 kHz passband RMS preserved", rms, 0.35355);
    const double freq = double(zc) * 16000.0 / (2.0 * nm);
    check(near(freq, 1000.0, 5.0), "1 kHz frequency preserved", freq, 1000.0);

    // 10 kHz is above the 8 kHz output Nyquist. Without anti-aliasing it would
    // fold to 6 kHz and land in the middle of the speech band.
    Resampler rs2;
    rs2.configure(48000.0, 16000.0);
    for (int i = 0; i < n; ++i)
        in[size_t(i)] = 0.5f * float(std::sin(2.0 * M_PI * 10000.0 * i / 48000.0));
    std::vector<float> out2;
    rs2.process(in.data(), n, out2);
    double s2 = 0.0;
    for (int i = 200; i < int(out2.size()) - 200; ++i)
        s2 += double(out2[size_t(i)]) * double(out2[size_t(i)]);
    const double rms2 = std::sqrt(s2 / std::max(1, int(out2.size()) - 400));
    const double attenDb = 20.0 * std::log10(0.35355 / std::max(rms2, 1e-12));
    check(attenDb > 25.0, "10 kHz alias rejected (dB down)", attenDb, 25.0);

    // Block-boundary continuity: same signal in small blocks must match.
    Resampler a, b;
    a.configure(48000.0, 16000.0);
    b.configure(48000.0, 16000.0);
    for (int i = 0; i < n; ++i)
        in[size_t(i)] = 0.5f * float(std::sin(2.0 * M_PI * 1000.0 * i / 48000.0));
    std::vector<float> whole, pieces;
    a.process(in.data(), n, whole);
    for (int off = 0; off < n; off += 137)  // deliberately not a nice divisor
        b.process(in.data() + off, std::min(137, n - off), pieces);
    double maxDiff = 0.0;
    const int cmp = std::min(whole.size(), pieces.size());
    for (int i = 0; i < cmp; ++i)
        maxDiff = std::max(maxDiff, std::fabs(double(whole[size_t(i)])
                                              - double(pieces[size_t(i)])));
    check(maxDiff < 1e-5, "block-split output matches single block", maxDiff, 0.0);

    // 44.1 kHz is the non-integer ratio that a naive decimator gets wrong.
    Resampler rs3;
    rs3.configure(44100.0, 16000.0);
    std::vector<float> in3(44100);
    for (int i = 0; i < 44100; ++i)
        in3[size_t(i)] = 0.5f * float(std::sin(2.0 * M_PI * 1000.0 * i / 44100.0));
    std::vector<float> out3;
    rs3.process(in3.data(), 44100, out3);
    check(near(double(out3.size()), 16000.0, 40.0), "44.1k -> 16k length",
          double(out3.size()), 16000.0);
    double s3 = 0.0;
    for (int i = 200; i < int(out3.size()) - 200; ++i)
        s3 += double(out3[size_t(i)]) * double(out3[size_t(i)]);
    const double rms3 = std::sqrt(s3 / std::max(1, int(out3.size()) - 400));
    check(near(rms3, 0.35355, 0.02), "44.1k -> 16k RMS preserved", rms3, 0.35355);
    return 0;
}

static int automixSelftest() {
    std::printf("Automixer\n");
    Automixer am;
    am.configure(4, 10.0);
    am.setThresholdDb(15.0);
    am.setHoldMs(100.0);

    // ch0 at -10 dBFS, the rest are -20 dB of bleed from it.
    float rms[4] = {0.316f, 0.0316f, 0.0316f, 0.0316f};
    for (int i = 0; i < 100; ++i)
        am.process(rms, 4);
    checkb(am.isOpen(0), "loud channel opens");
    checkb(!am.isOpen(1) && !am.isOpen(2) && !am.isOpen(3),
           "bleed channels stay closed");
    check(near(am.levelDb(0), -10.0, 0.5), "envelope tracks level dB",
          am.levelDb(0), -10.0);

    // Two genuine talkers at similar level must both open.
    float two[4] = {0.316f, 0.251f, 0.0316f, 0.0316f};  // -10 and -12 dBFS
    for (int i = 0; i < 100; ++i)
        am.process(two, 4);
    checkb(am.isOpen(0) && am.isOpen(1), "two close talkers both open");
    checkb(!am.isOpen(2) && !am.isOpen(3), "quiet channels still closed");

    // Everything below the absolute floor: nothing opens, even though one
    // channel is still the "loudest".
    Automixer am2;
    am2.configure(4, 10.0);
    float quiet[4] = {0.0005f, 0.0002f, 0.0002f, 0.0002f};  // ~-66 dBFS
    for (int i = 0; i < 100; ++i)
        am2.process(quiet, 4);
    checkb(!am2.isOpen(0), "absolute floor blocks a silent room");

    // Chatter: oscillate ch1 right around the threshold. Hysteresis plus hold
    // must keep transitions rare, or utterances get chopped into fragments.
    Automixer am3;
    am3.configure(2, 10.0);
    am3.setThresholdDb(15.0);
    am3.setHysteresisDb(3.0);
    am3.setHoldMs(200.0);
    int transitions = 0;
    bool prev = false;
    for (int i = 0; i < 400; ++i) {
        // ch1 alternates between 14 dB and 16 dB below ch0, straddling the
        // threshold — the case that chatters without hysteresis and hold.
        const float lvl = (i % 2 == 0) ? 0.0631f : 0.0501f;
        float v[2] = {0.316f, lvl};
        am3.process(v, 2);
        if (i > 20) {
            if (am3.isOpen(1) != prev)
                ++transitions;
            prev = am3.isOpen(1);
        } else {
            prev = am3.isOpen(1);
        }
    }
    check(transitions <= 2, "no chatter when straddling the threshold",
          double(transitions), 0.0);

    // Disabled means transcribe everything.
    Automixer am4;
    am4.configure(4, 10.0);
    am4.setEnabled(false);
    for (int i = 0; i < 20; ++i)
        am4.process(rms, 4);
    checkb(am4.isOpen(0) && am4.isOpen(3), "disabled gate opens all channels");
    return 0;
}

static int transcriptSelftest() {
    std::printf("TranscriptStore\n");
    TranscriptStore ts;
    ts.setLimits(100, 100);
    ts.setChannelEpoch(3, 1765400000000LL);

    NullBackend nb;
    std::vector<Utterance> seen;
    nb.onSegment = [&](const SttSegment &s) { seen.push_back(ts.add(s)); };

    nb.emitSegment(3, "and so we", false);
    nb.emitSegment(3, "and so we come", false);
    checkb(ts.lines().empty(), "partials do not enter the scrollback");
    checkb(ts.inflight().count(3) == 1, "partial held in flight");
    nb.emitSegment(3, "And so we come to the reading.", true);
    checkb(ts.lines().size() == 1, "final appended to scrollback");
    checkb(ts.inflight().count(3) == 0, "final clears the in-flight partial");

    bool monotonic = true;
    for (size_t i = 1; i < seen.size(); ++i)
        if (seen[i].seq <= seen[i - 1].seq)
            monotonic = false;
    checkb(monotonic, "seq strictly increases");
    checkb(seen[0].utt == seen[2].utt, "partials share the final's utt id");
    checkb(seen[2].wallMs == 1765400000000LL, "wall time from channel epoch");

    // An older rev arriving late must not clobber a newer partial.
    SttSegment old;
    old.channel = 3;
    old.utt = 1;
    old.rev = 0;
    old.text = "stale";
    SttSegment fresh = old;
    fresh.rev = 5;
    fresh.text = "fresh";
    ts.add(fresh);
    ts.add(old);
    checkb(ts.inflight().at(3).text == QStringLiteral("fresh"),
           "late older rev does not overwrite newer partial");

    // A forced utterance boundary with almost no audio behind it produces a
    // punctuation-only result. It must retire the in-flight partial without
    // becoming a transcript line, or the log fills with rows reading ".".
    TranscriptStore pt;
    pt.setLimits(64, 64);
    SttSegment p1;
    p1.channel = 9;
    p1.utt = 1;
    p1.text = QStringLiteral("hello the");
    pt.add(p1);
    checkb(pt.inflight().count(9) == 1, "partial in flight before the boundary");
    SttSegment pf = p1;
    pf.isFinal = true;
    pf.text = QStringLiteral(" . ");
    pt.add(pf);
    checkb(pt.lines().empty(), "punctuation-only final is not a line");
    checkb(pt.inflight().count(9) == 0,
           "punctuation-only final still retires the partial");

    checkb(CapturePipeline::tidy(QStringLiteral(",.. and we know that"))
               == QStringLiteral("and we know that"),
           "leading boundary punctuation is stripped");
    checkb(CapturePipeline::tidy(QStringLiteral("Good morning."))
               == QStringLiteral("Good morning."),
           "ordinary text is left alone");
    checkb(CapturePipeline::tidy(QStringLiteral("  . ")).isEmpty(),
           "all-punctuation tidies to empty");
    checkb(!CapturePipeline::hasSpeech(QStringLiteral(" ,. ")),
           "punctuation is not speech");
    checkb(CapturePipeline::hasSpeech(QStringLiteral("chapter 8")),
           "digits count as speech");

    // Replay.
    const quint64 mark = ts.seq();
    nb.emitSegment(4, "hello", true);
    nb.emitSegment(5, "world", true);
    bool trunc = false;
    const auto rep = ts.replaySince(mark, &trunc);
    checkb(rep.size() == 2, "replaySince returns only newer records");
    checkb(!trunc, "replay not truncated when in range");

    // Ring eviction: ask for a seq older than the ring still holds.
    TranscriptStore small;
    small.setLimits(16, 16);
    NullBackend nb2;
    nb2.onSegment = [&](const SttSegment &s) { small.add(s); };
    for (int i = 0; i < 60; ++i)
        nb2.emitSegment(1, QStringLiteral("line %1").arg(i), true);
    bool trunc2 = false;
    small.replaySince(1, &trunc2);
    checkb(trunc2, "replay reports truncation when history evicted");
    checkb(int(small.lines().size()) == 16, "scrollback trimmed to limit");
    return 0;
}

static int channelsSelftest() {
    std::printf("ChannelSet\n");
    ChannelSet cs;
    cs.resize(8);
    checkb(cs.size() == 8, "resize creates 8 channels");
    checkb(cs.all()[5].index == 5, "indices assigned on grow");

    cs.all()[2].enabled = true;
    cs.all()[2].name = QStringLiteral("Pastor Dave");
    cs.all()[2].color = QColor("#e0603a");
    cs.all()[2].deviceChannel = QStringLiteral("Input 3");
    cs.all()[6].enabled = true;
    cs.all()[6].name = QStringLiteral("Lectern");
    cs.all()[6].color = cs.nextColor();
    checkb(cs.enabledCount() == 2, "enabled count");
    checkb(cs.all()[6].color != cs.all()[2].color, "nextColor avoids collision");

    QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("CaptionSelftest"));
    st.clear();
    cs.save(st, QStringLiteral("Pro Tools Audio Bridge 16"));
    ChannelSet back;
    back.load(st, QStringLiteral("Pro Tools Audio Bridge 16"));
    checkb(back.size() == 8, "round-trip preserves channel count");
    checkb(back.all()[2].name == QStringLiteral("Pastor Dave"),
           "round-trip preserves name");
    checkb(back.all()[2].color == QColor("#e0603a"),
           "round-trip preserves color");
    checkb(back.all()[2].enabled && !back.all()[3].enabled,
           "round-trip preserves enabled flags");

    // A different device must not inherit the first device's assignment.
    ChannelSet other;
    other.load(st, QStringLiteral("MacBook Pro Microphone"));
    checkb(other.size() == 0, "config is per-device, not global");

    // Aggregate-device drift: the channel our speaker sat on now reports a
    // different name, which silently renames speakers if we do not catch it.
    QStringList now;
    for (int i = 0; i < 8; ++i)
        now << QStringLiteral("Input %1").arg(i + 1);
    checkb(back.driftWarnings(now).isEmpty(), "no drift when names match");
    now[2] = QStringLiteral("Dante Rx 7");
    checkb(back.driftWarnings(now).size() == 1, "drift detected and reported");

    st.clear();
    return 0;
}

static int audioSelftest() {
    std::printf("Audio\n");
    // Channel specs are typed by an operator under time pressure; the parser
    // is the difference between "ch 5-8" and silently capturing nothing.
    const auto a = parseChannels(QStringLiteral("1,3,5-8"), 16);
    checkb(a.size() == 6, "parse '1,3,5-8' yields 6 channels");
    checkb(a[0] == 0 && a[1] == 2, "1-based spec converts to 0-based");
    checkb(a[2] == 4 && a[5] == 7, "inclusive range endpoints");
    const auto b = parseChannels(QStringLiteral("all"), 4);
    checkb(b.size() == 4 && b[3] == 3, "'all' expands to the device width");
    const auto c = parseChannels(QStringLiteral("ALL"), 3);
    checkb(c.size() == 3, "'all' is case-insensitive");
    checkb(parseChannels(QStringLiteral(""), 8).empty(), "empty spec is empty");

    // Enumeration must be safe with no device present and must never bind —
    // binding is what can wedge the CoreAudio HAL.
    const auto devs = AudioEngine::devices(true);
    std::printf("  %-46s %d input device(s)\n", "enumeration completed",
                int(devs.size()));
    bool sane = true;
    for (const auto &d : devs)
        if (d.maxInputChannels <= 0 || d.name.isEmpty())
            sane = false;
    checkb(sane, "every enumerated device has a name and inputs");
    return 0;
}

static int apiSelftest() {
    std::printf("CaptionApi\n");

    // Delivery rule. These are the cases a caption client actually hits.
    const std::set<QString> ef{QStringLiteral("final")};
    const std::set<QString> epf{QStringLiteral("partial"),
                                QStringLiteral("final")};
    checkb(CaptionApi::wants(true, {}, ef, QStringLiteral("final"), 3),
           "all-channels subscriber gets a final");
    checkb(!CaptionApi::wants(true, {}, ef, QStringLiteral("partial"), 3),
           "event filter excludes partials");
    checkb(CaptionApi::wants(false, {3, 7}, epf, QStringLiteral("partial"), 7),
           "explicit channel subscriber gets its channel");
    checkb(!CaptionApi::wants(false, {3, 7}, epf, QStringLiteral("final"), 4),
           "explicit subscriber does not get other channels");
    // Roster and heartbeat are not channel-specific and must reach everyone,
    // including a client narrowed to one speaker — otherwise a client that
    // subscribed to ch3 never learns the device changed.
    checkb(CaptionApi::wants(false, {3}, {QStringLiteral("state")},
                             QStringLiteral("state"), -1),
           "non-channel messages reach narrowed subscribers");
    checkb(!CaptionApi::wants(true, {}, ef, QStringLiteral("speech"), 1),
           "speech is opt-in");

    checkb(CaptionApi::wants(false, {3}, ef, QStringLiteral("state"), -1),
           "finals-only readers still receive heartbeat and roster");
    // Message shapes. A client parses these by key, so the keys are contract.
    ChannelSet cs;
    cs.resize(4);
    cs.all()[1].enabled = true;
    cs.all()[1].name = QStringLiteral("Pastor");
    cs.all()[1].color = QColor("#e0603a");
    TranscriptStore ts;
    ts.setLimits(64, 64);
    CaptionApi api;
    api.setSources(&ts, &cs);
    api.setInfo(QStringLiteral("Dante Virtual Soundcard"),
                QStringLiteral("apple"), 48000);

    SttSegment seg;
    seg.channel = 1;
    seg.utt = 12;
    seg.rev = 3;
    seg.text = QStringLiteral("and so we come to the reading");
    seg.startS = 4.5;
    seg.endS = 6.25;
    seg.confidence = 0.87;
    seg.isFinal = true;
    const QJsonObject fin = api.segmentJson(ts.add(seg));
    checkb(fin.value(QStringLiteral("type")).toString() == QLatin1String("final"),
           "final carries type=final");
    checkb(fin.value(QStringLiteral("ch")).toInt() == 1, "final carries ch");
    checkb(quint64(fin.value(QStringLiteral("utt")).toDouble()) == 12,
           "final carries utt");
    checkb(fin.contains(QStringLiteral("seq"))
               && fin.contains(QStringLiteral("wall_ms"))
               && fin.contains(QStringLiteral("t0")),
           "final carries seq, wall_ms and t0");
    checkb(qFuzzyCompare(fin.value(QStringLiteral("conf")).toDouble(), 0.87),
           "confidence round-trips");

    SttSegment part = seg;
    part.isFinal = false;
    part.confidence = -1.0;
    const QJsonObject par = api.segmentJson(ts.add(part));
    checkb(par.value(QStringLiteral("type")).toString() == QLatin1String("partial"),
           "partial carries type=partial");
    checkb(!par.contains(QStringLiteral("conf")),
           "unknown confidence is omitted, not sent as -1");

    const QJsonObject ch = api.channelsJson();
    checkb(ch.value(QStringLiteral("channels")).toArray().size() == 1,
           "roster contains only enabled channels");
    const QJsonObject c0 =
        ch.value(QStringLiteral("channels")).toArray().at(0).toObject();
    checkb(c0.value(QStringLiteral("id")).toInt() == 1
               && c0.value(QStringLiteral("name")).toString()
                      == QLatin1String("Pastor"),
           "roster entry carries id and name");
    checkb(c0.value(QStringLiteral("color")).toString() == QLatin1String("#e0603a"),
           "roster entry carries color");

    const QJsonObject stj = api.statusJson();
    checkb(stj.value(QStringLiteral("proto")).toInt() == kProtoVersion,
           "status carries the protocol version");
    checkb(stj.value(QStringLiteral("device")).toString()
               == QLatin1String("Dante Virtual Soundcard"),
           "status carries the device name");
    return 0;
}

static int selftest() {
    std::printf("ProdMesh Caption %s selftest\n\n", APP_VERSION);
    ringSelftest();
    resampleSelftest();
    automixSelftest();
    transcriptSelftest();
    channelsSelftest();
    audioSelftest();
    apiSelftest();
    std::printf("\n%s\n", g_fail == 0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// CLI diagnostics. These exist because the failure modes in this domain are
// environmental, not logical: a device that enumerates but will not bind, or
// binds but never clocks, or clocks but delivers silence. Being able to ask
// the shipping binary "what do you see?" is worth far more here than a log.
// ---------------------------------------------------------------------------

static int listDevices() {
    const auto devs = AudioEngine::devices(true);
    std::printf("%-4s %-44s %5s %9s %8s\n", "idx", "name", "in", "rate", "lat_ms");
    for (const auto &d : devs)
        std::printf("%-4d %-44.44s %5d %9.0f %8.1f%s\n", d.index,
                    d.name.toUtf8().constData(), d.maxInputChannels,
                    d.defaultSampleRate, d.lowInputLatency * 1000.0,
                    d.isDefaultInput ? "  (default)" : "");
    std::printf("\n%d input device(s)\n", int(devs.size()));
    return 0;
}

static std::vector<int> parseChannels(const QString &spec, int max) {
    std::vector<int> out;
    if (spec.compare(QStringLiteral("all"), Qt::CaseInsensitive) == 0) {
        for (int i = 0; i < max; ++i)
            out.push_back(i);
        return out;
    }
    for (const QString &part : spec.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const int dash = part.indexOf(QLatin1Char('-'));
        if (dash > 0) {
            const int a = part.left(dash).toInt(), b = part.mid(dash + 1).toInt();
            for (int i = a; i <= b; ++i)
                out.push_back(i - 1);
        } else {
            out.push_back(part.toInt() - 1);
        }
    }
    return out;
}

static int meterMode(int argc, char **argv, int devIndex, const QString &chSpec,
                     int seconds) {
    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("ProdMesh Caption"));

    const auto devs = AudioEngine::devices(true);
    const AudioDeviceInfo *dev = nullptr;
    for (const auto &d : devs)
        if (d.index == devIndex)
            dev = &d;
    if (!dev) {
        std::printf("no input device with index %d (try --devices)\n", devIndex);
        return 1;
    }
    const std::vector<int> chans = parseChannels(chSpec, dev->maxInputChannels);
    if (chans.empty()) {
        std::printf("no channels selected\n");
        return 1;
    }

    std::printf("device : %s (%d input channels @ %.0f Hz)\n",
                dev->name.toUtf8().constData(), dev->maxInputChannels,
                dev->defaultSampleRate);
    const QStringList names =
        AudioEngine::channelNames(dev->name, dev->maxInputChannels);
    std::printf("channels: ");
    for (int c : chans) {
        const QString n = c < names.size() ? names[c] : QString();
        std::printf("%d%s ", c + 1,
                    n.isEmpty() ? "" : (" (" + n + ")").toUtf8().constData());
    }
    std::printf("\n\n");

    static AudioEngine eng;
    eng.setChannels(chans);

    int rc = 0;
    eng.onFailed = [&rc](const QString &why) {
        std::printf("OPEN FAILED: %s\n", why.toUtf8().constData());
        rc = 2;
        QCoreApplication::quit();
    };
    eng.onOpened = [&] { std::printf("opened, metering %d s ...\n", seconds); };

    // Meter off the rings exactly the way the STT feeder will, so this proves
    // the consumer path too, not just that the callback fires.
    auto *timer = new QTimer(&app);
    static std::vector<float> scratch;
    static std::vector<double> peakHold;
    static int ticks = 0;
    static bool sawAudio = false;
    peakHold.assign(chans.size(), -120.0);
    QObject::connect(timer, &QTimer::timeout, [&] {
        ++ticks;
        QString line;
        for (size_t i = 0; i < eng.ringCount(); ++i) {
            ChannelRing *r = eng.ring(i);
            const int avail = r->available();
            scratch.resize(size_t(std::max(avail, 1)));
            const int got = r->read(scratch.data(), avail);
            double sum = 0.0;
            for (int k = 0; k < got; ++k)
                sum += double(scratch[size_t(k)]) * double(scratch[size_t(k)]);
            const double rms = got ? std::sqrt(sum / got) : 0.0;
            const double db = rms > 1e-9 ? 20.0 * std::log10(rms) : -120.0;
            if (db > peakHold[i])
                peakHold[i] = db;
            if (db > -90.0)
                sawAudio = true;
            const int bars = int(std::max(0.0, (db + 60.0) / 60.0 * 20.0));
            line += QStringLiteral("%1:%2%3 ")
                        .arg(chans[i] + 1, 2)
                        .arg(QString(bars, QLatin1Char('#')),
                             -20, QLatin1Char('.'))
                        .arg(db > -100 ? QStringLiteral("%1").arg(db, 6, 'f', 1)
                                       : QStringLiteral("  --  "));
        }
        std::printf("%s\n", line.toUtf8().constData());

        if (ticks * 200 >= seconds * 1000) {
            std::printf("\nframes: %llu over %llu callbacks\n",
                        (unsigned long long)eng.framesDelivered(),
                        (unsigned long long)eng.callbackCount());
            if (eng.callbackCount() == 0)
                std::printf("DEVICE NEVER CLOCKED — opened but no callbacks\n");
            else if (!sawAudio)
                std::printf("OPENED BUT SILENT — device is clocking, every "
                            "sample is zero. No source is feeding it.\n");
            else
                std::printf("peak per channel:\n");
            if (sawAudio)
                for (size_t i = 0; i < chans.size(); ++i)
                    std::printf("  ch %-3d %7.1f dBFS\n", chans[i] + 1,
                                peakHold[i]);
            QCoreApplication::quit();
        }
    });

    eng.open(*dev, dev->maxInputChannels);
    timer->start(200);
    app.exec();
    eng.close();
    return rc;
}

// Captures and transcribes for `seconds`, printing a dense log line per final
// utterance and a live in-flight line per speaking channel — the same shape the
// GUI will render, so this proves the whole pipeline before any UI exists.
static int transcribeMode(int argc, char **argv, int devIndex,
                          const QString &chSpec, int seconds) {
    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("ProdMesh Caption"));

    const auto devs = AudioEngine::devices(true);
    const AudioDeviceInfo *dev = nullptr;
    for (const auto &d : devs)
        if (d.index == devIndex)
            dev = &d;
    if (!dev) {
        std::printf("no input device with index %d (try --devices)\n", devIndex);
        return 1;
    }

    ChannelSet set;
    set.resize(dev->maxInputChannels);
    const QStringList devNames =
        AudioEngine::channelNames(dev->name, dev->maxInputChannels);
    for (int c : parseChannels(chSpec, dev->maxInputChannels)) {
        if (c < 0 || c >= set.size())
            continue;
        set.all()[size_t(c)].enabled = true;
        set.all()[size_t(c)].name = QStringLiteral("Ch %1").arg(c + 1);
        set.all()[size_t(c)].color = set.nextColor();
        if (c < devNames.size())
            set.all()[size_t(c)].deviceChannel = devNames[c];
    }
    if (set.enabledCount() == 0) {
        std::printf("no channels selected\n");
        return 1;
    }

    static CapturePipeline pipe;
    static TranscriptStore store;
    store.setLimits(2000, 2000);

#if defined(PMC_HAVE_APPLE_STT)
    auto backend = std::make_unique<AppleBackend>();
#else
    auto backend = std::make_unique<NullBackend>();
#endif
    QString why;
    if (!backend->available(&why)) {
        std::printf("backend unavailable: %s\n", why.toUtf8().constData());
        return 1;
    }
    std::printf("backend: %s\n", backend->displayName().toUtf8().constData());
    pipe.setBackend(std::move(backend));

    static std::map<int, int> partialCount;
    pipe.onSegment = [&](const SttSegment &s) {
        const Utterance u = store.add(s);
        if (!s.isFinal) {
            ++partialCount[s.channel];
            return;
        }
        const ChannelConfig *cc = set.byIndex(s.channel);
        const QString who = cc ? cc->displayName() : QStringLiteral("?");
        const QTime t = QDateTime::fromMSecsSinceEpoch(u.wallMs).time();
        std::printf("%s  %-10s  %s%s\n",
                    t.toString(QStringLiteral("HH:mm:ss")).toUtf8().constData(),
                    who.toUtf8().constData(), s.text.toUtf8().constData(),
                    s.confidence >= 0.0
                        ? QStringLiteral("   [%1]")
                              .arg(s.confidence, 0, 'f', 2).toUtf8().constData()
                        : "");
    };
    pipe.onState = [&](int ch, SttState st, const QString &detail) {
        if (st == SttState::Degraded || st == SttState::Failed)
            std::printf("!! ch %d %s: %s\n", ch + 1, sttStateName(st),
                        detail.toUtf8().constData());
    };

    // PMCAPTION_GATE=off disables the cross-channel gate, so its effect on
    // transcript quality can be measured rather than assumed.
    if (const char *g = std::getenv("PMCAPTION_GATE"))
        if (std::strcmp(g, "off") == 0) {
            pipe.automix().setEnabled(false);
            std::printf("cross-channel gate: DISABLED\n");
        }
    if (const char *t = std::getenv("PMCAPTION_GATE_DB"))
        pipe.automix().setThresholdDb(std::atof(t));

    SttOptions opts;
    opts.sampleRate = CapturePipeline::kSttRate;
    QString err;
    std::printf("preparing model (first run may download) ...\n");
    if (!pipe.start(*dev, set, opts, &err)) {
        std::printf("START FAILED: %s\n", err.toUtf8().constData());
        return 2;
    }
    std::printf("listening on %d channel(s) for %d s\n\n",
                set.enabledCount(), seconds);

    auto *tick = new QTimer(&app);
    QObject::connect(tick, &QTimer::timeout, [] { pipe.tick(); });
    tick->start(int(CapturePipeline::kTickMs));

    QTimer::singleShot(seconds * 1000, &app, [&] {
        std::printf("\n--- summary ---\n");
        std::printf("  %-5s %9s %8s %8s %7s %s\n", "ch", "partials", "finals",
                    "meanConf", "level", "gate");
        for (size_t i = 0; i < pipe.channels().size(); ++i) {
            const int ch = pipe.channels()[i];
            int n = 0;
            double conf = 0.0;
            int confN = 0;
            for (const auto &u : store.lines())
                if (u.channel == ch) {
                    ++n;
                    if (u.confidence >= 0.0) {
                        conf += u.confidence;
                        ++confN;
                    }
                }
            std::printf("  %-5d %9d %8d %8s %7.1f %s\n", ch + 1,
                        partialCount[ch], n,
                        confN ? QStringLiteral("%1").arg(conf / confN, 0, 'f', 2)
                                    .toUtf8().constData()
                              : "  --  ",
                        pipe.levelDb(i), pipe.isOpen(i) ? "open" : "closed");
        }
        std::printf("  %d final line(s) total\n", int(store.lines().size()));
        pipe.stop();
        QCoreApplication::quit();
    });

    app.exec();
    return 0;
}

// Writes the device and channel assignment into settings and exits, so a rack
// machine can be provisioned without a display, and so a known configuration
// can be set up before launching the window.
static int configureMode(int argc, char **argv, int devIndex,
                         const QString &chSpec) {
    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("ProdMesh Caption"));
    QGuiApplication::setOrganizationName(QStringLiteral("ProdMesh"));

    const auto devs = AudioEngine::devices(true);
    const AudioDeviceInfo *dev = nullptr;
    for (const auto &d : devs)
        if (d.index == devIndex)
            dev = &d;
    if (!dev) {
        std::printf("no input device with index %d (try --devices)\n", devIndex);
        return 1;
    }

    QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("Caption"));
    ChannelSet set;
    set.load(st, dev->name);
    if (set.size() != dev->maxInputChannels)
        set.resize(dev->maxInputChannels);

    const QStringList names =
        AudioEngine::channelNames(dev->name, dev->maxInputChannels);
    for (auto &c : set.all())
        c.enabled = false;
    for (int ch : parseChannels(chSpec, dev->maxInputChannels)) {
        if (ch < 0 || ch >= set.size())
            continue;
        ChannelConfig &c = set.all()[size_t(ch)];
        c.enabled = true;
        if (c.name.isEmpty())
            c.name = ch < names.size() && !names[ch].isEmpty()
                         ? names[ch]
                         : QStringLiteral("Ch %1").arg(ch + 1);
        if (!c.color.isValid())
            c.color = set.nextColor();
        if (ch < names.size())
            c.deviceChannel = names[ch];
    }
    set.save(st, dev->name);
    st.setValue(QStringLiteral("device"), dev->name);
    st.sync();

    std::printf("configured %s:\n", dev->name.toUtf8().constData());
    for (const auto &c : set.enabled())
        std::printf("  ch %-3d  %-20s  %s\n", c.index + 1,
                    c.displayName().toUtf8().constData(),
                    c.color.name().toUtf8().constData());
    return 0;
}

static void applyDarkPalette();

// Renders the transcript view offscreen with representative content and writes
// a PNG. This is how the layout gets reviewed without a display or a screen
// recording permission, and it makes font-preset changes reviewable in a diff.
static int renderMode(int argc, char **argv, const QString &path, int presetIdx,
                      int w, int h) {
    // The offscreen platform plugin is not bundled by macdeployqt (only cocoa
    // is), so use a real window parked off the visible desktop instead.
    QApplication app(argc, argv);
    QApplication::setStyle(QStringLiteral("Fusion"));
    applyDarkPalette();

    struct Sample {
        const char *name;
        const char *color;
        const char *text;
        double conf;
    };
    static const Sample kFinals[] = {
        {"Pastor", "#e0603a",
         "Good morning everyone, and welcome to the second service. Today we "
         "come to the letter to the Romans, chapter eight.", 0.94},
        {"Lectern", "#3ab0e0",
         "A reading from the letter of Paul to the church in Rome.", 0.88},
        {"Worship", "#57c26b",
         "Please stand as we sing together. The next song is Great Is Thy "
         "Faithfulness, in the key of G.", 0.77},
        {"Tech", "#4ec9c0",
         "Comms check, comms check. Camera two, can you give me a wider shot "
         "on the stage left riser please.", 0.21},
        {"Pastor", "#e0603a",
         "And we know that in all things God works for the good of those who "
         "love him, who have been called according to his purpose.", 0.91},
        {"Kids", "#e07aa8",
         "The children are dismissed to their classes now.", 0.86},
        {"Announce", "#e09040",
         "Coffee and tea are served in the courtyard immediately following "
         "the service. Everyone is welcome.", 0.97},
    };

    ChannelSet set;
    set.resize(8);
    const char *names[] = {"Pastor", "Lectern", "Worship", "Host",
                           "Guest",  "Kids",    "Tech",    "Announce"};
    const char *colors[] = {"#e0603a", "#3ab0e0", "#57c26b", "#e0c05c",
                            "#b070e0", "#e07aa8", "#4ec9c0", "#e09040"};
    for (int i = 0; i < 8; ++i) {
        set.all()[size_t(i)].enabled = true;
        set.all()[size_t(i)].name = QString::fromUtf8(names[i]);
        set.all()[size_t(i)].color = QColor(colors[i]);
    }

    TranscriptStore store;
    store.setLimits(200, 200);
    qint64 t = QDateTime::currentMSecsSinceEpoch() - 60000;
    int utt = 1;
    for (const Sample &s : kFinals) {
        int ch = 0;
        for (int i = 0; i < 8; ++i)
            if (set.all()[size_t(i)].name == QString::fromUtf8(s.name))
                ch = i;
        store.setChannelEpoch(ch, t);
        SttSegment seg;
        seg.channel = ch;
        seg.utt = quint64(utt++);
        seg.text = QString::fromUtf8(s.text);
        seg.confidence = s.conf;
        seg.isFinal = true;
        store.add(seg);
        t += 7000;
    }
    // Two channels mid-utterance, which is what the pinned band exists for.
    for (auto pair : {std::make_pair(0, "so as we look at this passage together"),
                      std::make_pair(4, "and I just want to say thank")}) {
        SttSegment seg;
        seg.channel = pair.first;
        seg.utt = quint64(utt++);
        seg.text = QString::fromUtf8(pair.second);
        seg.isFinal = false;
        store.add(seg);
    }

    auto *win = new QWidget;
    win->resize(w, h);
    auto *lay = new QHBoxLayout(win);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    auto *view = new TranscriptView;
    auto *rail = new ChannelRail;
    lay->addWidget(view, 1);
    lay->addWidget(rail, 0);
    view->setSources(&store, &set);
    view->setFontPreset(FontPreset(std::clamp(presetIdx, 0, 2)));

    std::vector<ChannelRail::Entry> entries;
    const double levels[] = {-14, -38, -21, -120, -46, -19, -27, -16};
    const bool open[] = {true, false, true, false, false, true, true, true};
    const SttState states[] = {SttState::Running,  SttState::Running,
                               SttState::Running,  SttState::Idle,
                               SttState::Running,  SttState::Running,
                               SttState::Degraded, SttState::Running};
    for (int i = 0; i < 8; ++i) {
        ChannelRail::Entry e;
        e.channel = i;
        e.name = QString::fromUtf8(names[i]);
        e.color = QColor(colors[i]);
        e.levelDb = levels[i];
        e.open = open[i];
        e.state = states[i];
        entries.push_back(e);
    }
    rail->setEntries(std::move(entries));

    win->move(-6000, -6000);
    win->show();
    QApplication::processEvents();
    view->scrollToBottom();
    view->refresh();
    QApplication::processEvents();

    const QPixmap pm = win->grab();
    if (!pm.save(path)) {
        std::printf("could not write %s\n", path.toUtf8().constData());
        return 1;
    }
    std::printf("wrote %s (%dx%d, preset %d)\n", path.toUtf8().constData(), w, h,
                presetIdx);
    return 0;
}

// ---------------------------------------------------------------------------

// Fusion plus an explicit dark palette, rather than a stylesheet. Qt's Fusion
// style draws its own combo/spin arrows, and any QSS box rule on those controls
// suppresses the glyphs — so the theme is a palette, not a sheet.
static void applyDarkPalette() {
    QPalette p;
    p.setColor(QPalette::Window, theme::bg);
    p.setColor(QPalette::WindowText, theme::text);
    p.setColor(QPalette::Base, theme::panel);
    p.setColor(QPalette::AlternateBase, theme::bg);
    p.setColor(QPalette::Text, theme::text);
    p.setColor(QPalette::Button, theme::panel);
    p.setColor(QPalette::ButtonText, theme::text);
    p.setColor(QPalette::Highlight, theme::accent);
    p.setColor(QPalette::HighlightedText, QColor("#10131a"));
    p.setColor(QPalette::ToolTipBase, theme::panel);
    p.setColor(QPalette::ToolTipText, theme::text);
    p.setColor(QPalette::PlaceholderText, theme::faint);
    p.setColor(QPalette::Disabled, QPalette::Text, theme::faint);
    p.setColor(QPalette::Disabled, QPalette::ButtonText, theme::faint);
    QApplication::setPalette(p);
}

// Runs capture + transcription + API with no window, using the same settings
// the GUI writes. Provision with --configure first.
//
// NOTE this must still be launched from INSIDE the signed .app bundle, or macOS
// attributes the microphone request to the shell and the app records silence.
static int headlessMode(int argc, char **argv, int port, const QString &bind) {
    // QGuiApplication rather than QCoreApplication: the macOS audio stack and
    // device enumeration still expect a GUI application even with no window.
    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName(QStringLiteral("ProdMesh Caption"));
    QGuiApplication::setOrganizationName(QStringLiteral("ProdMesh"));

    QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("Caption"));
    const QString deviceName = st.value(QStringLiteral("device")).toString();
    if (deviceName.isEmpty()) {
        std::printf("no device configured — run --configure <deviceIndex> "
                    "<channels> first\n");
        return 1;
    }

    const auto devs = AudioEngine::devices(true);
    const AudioDeviceInfo *dev = nullptr;
    for (const auto &d : devs)
        if (d.name == deviceName)
            dev = &d;
    if (!dev) {
        std::printf("configured device \"%s\" is not present\n",
                    deviceName.toUtf8().constData());
        return 1;
    }

    static ChannelSet channels;
    channels.load(st, deviceName);
    if (channels.size() != dev->maxInputChannels)
        channels.resize(dev->maxInputChannels);
    if (channels.enabledCount() == 0) {
        std::printf("no channels enabled for \"%s\"\n",
                    deviceName.toUtf8().constData());
        return 1;
    }

    static TranscriptStore store;
    static CapturePipeline pipe;
    static CaptionApi api;
    const int scrollback =
        st.value(QStringLiteral("display/scrollback"), 2000).toInt();
    store.setLimits(scrollback, scrollback);
    api.setSources(&store, &channels);

#if defined(PMC_HAVE_APPLE_STT)
    auto backend = std::unique_ptr<SttBackend>(new AppleBackend);
    const QString backendName = QStringLiteral("apple");
#else
    auto backend = std::unique_ptr<SttBackend>(new NullBackend);
    const QString backendName = QStringLiteral("null");
#endif
    pipe.setBackend(std::move(backend));
    pipe.automix().setEnabled(
        st.value(QStringLiteral("gate/enabled"), true).toBool());
    pipe.automix().setThresholdDb(
        st.value(QStringLiteral("gate/thresholdDb"), 15.0).toDouble());
    pipe.automix().setHoldMs(
        st.value(QStringLiteral("gate/holdMs"), 600.0).toDouble());
    pipe.automix().setFloorDb(
        st.value(QStringLiteral("gate/floorDb"), -50.0).toDouble());

    pipe.onSegment = [](const SttSegment &s) { api.publishSegment(store.add(s)); };
    pipe.onState = [](int ch, SttState state, const QString &detail) {
        api.publishState(ch, state, detail);
        std::printf("ch %d: %s%s%s\n", ch + 1, sttStateName(state),
                    detail.isEmpty() ? "" : " — ",
                    detail.toUtf8().constData());
    };

    SttOptions opts;
    opts.locale =
        st.value(QStringLiteral("locale"), QStringLiteral("en-US")).toString();
    opts.sampleRate = CapturePipeline::kSttRate;
    QString err;
    if (!pipe.start(*dev, channels, opts, &err)) {
        std::printf("could not start: %s\n", err.toUtf8().constData());
        return 2;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (int c : pipe.channels())
        store.setChannelEpoch(c, now);

    api.setInfo(deviceName, backendName, pipe.audio().sampleRate());
    const QHostAddress addr = bind == QLatin1String("0.0.0.0")
                                  ? QHostAddress(QHostAddress::Any)
                                  : QHostAddress(bind);
    if (!api.start(quint16(port), addr, &err)) {
        std::printf("could not listen on %s:%d — %s\n",
                    bind.toUtf8().constData(), port, err.toUtf8().constData());
        return 3;
    }

    std::printf("device : %s (%d ch @ %d Hz)\n",
                deviceName.toUtf8().constData(), dev->maxInputChannels,
                pipe.audio().sampleRate());
    std::printf("engine : %s, %s\n", backendName.toUtf8().constData(),
                opts.locale.toUtf8().constData());
    std::printf("api    : %s\n", api.url().toUtf8().constData());
    std::printf("http   : http://%s:%d/api/status\n",
                bind.toUtf8().constData(), port);
    for (const auto &c : channels.enabled())
        std::printf("  ch %-3d %s\n", c.index + 1,
                    c.displayName().toUtf8().constData());
    std::printf("\nrunning — Ctrl-C to stop\n");

    auto *tick = new QTimer(&app);
    QObject::connect(tick, &QTimer::timeout, [] { pipe.tick(); });
    tick->start(int(CapturePipeline::kTickMs));

    static std::map<int, bool> speaking;
    auto *beat = new QTimer(&app);
    QObject::connect(beat, &QTimer::timeout, [] {
        for (size_t i = 0; i < pipe.channels().size(); ++i) {
            const int ch = pipe.channels()[i];
            const bool open = pipe.isOpen(i);
            if (speaking[ch] != open) {
                speaking[ch] = open;
                api.publishSpeech(ch, open);
            }
        }
    });
    beat->start(100);

    auto *hb = new QTimer(&app);
    QObject::connect(hb, &QTimer::timeout, [] { api.publishTick(); });
    hb->start(5000);

    const int rc = app.exec();
    pipe.stop();
    api.stop();
    return rc;
}

int main(int argc, char **argv) {
    // Before any Q*Application: the selftest must run with no display.
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--selftest") == 0)
            return selftest();

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--devices") == 0)
            return listDevices();
        if (std::strcmp(argv[i], "--render") == 0) {
            const QString path = (i + 1 < argc) ? QString::fromUtf8(argv[i + 1])
                                                : QStringLiteral("transcript.png");
            const int preset = (i + 2 < argc) ? std::atoi(argv[i + 2]) : 0;
            const int w = (i + 3 < argc) ? std::atoi(argv[i + 3]) : 1180;
            const int h = (i + 4 < argc) ? std::atoi(argv[i + 4]) : 760;
            return renderMode(argc, argv, path, preset, w, h);
        }
        if (std::strcmp(argv[i], "--configure") == 0) {
            const int dev = (i + 1 < argc) ? std::atoi(argv[i + 1]) : -1;
            const QString chs = (i + 2 < argc) ? QString::fromUtf8(argv[i + 2])
                                               : QStringLiteral("all");
            return configureMode(argc, argv, dev, chs);
        }
        if (std::strcmp(argv[i], "--transcribe") == 0) {
            const int dev = (i + 1 < argc) ? std::atoi(argv[i + 1]) : -1;
            const QString chs = (i + 2 < argc) ? QString::fromUtf8(argv[i + 2])
                                               : QStringLiteral("all");
            const int secs = (i + 3 < argc) ? std::atoi(argv[i + 3]) : 20;
            return transcribeMode(argc, argv, dev, chs, secs);
        }
        if (std::strcmp(argv[i], "--meter") == 0) {
            // --meter <deviceIndex> [channels] [seconds]
            const int dev = (i + 1 < argc) ? std::atoi(argv[i + 1]) : -1;
            const QString chs = (i + 2 < argc) ? QString::fromUtf8(argv[i + 2])
                                               : QStringLiteral("all");
            const int secs = (i + 3 < argc) ? std::atoi(argv[i + 3]) : 5;
            return meterMode(argc, argv, dev, chs, secs);
        }
    }

    bool headless = false;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--headless") == 0)
            headless = true;

    if (headless) {
        int port = kDefaultApiPort;
        QString bind = QStringLiteral("0.0.0.0");
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--api") == 0 && i + 1 < argc)
                port = std::atoi(argv[i + 1]);
            if (std::strcmp(argv[i], "--bind") == 0 && i + 1 < argc)
                bind = QString::fromUtf8(argv[i + 1]);
        }
        return headlessMode(argc, argv, port, bind);
    }

    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("ProdMesh Caption"));
    QApplication::setOrganizationName(QStringLiteral("ProdMesh"));
    QApplication::setStyle(QStringLiteral("Fusion"));
    applyDarkPalette();
    MainWindow w;
    w.show();
    return app.exec();
}
