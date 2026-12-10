// The operator-facing window: transcript, channel rail, menus, status bar.
//
// One 50 ms timer drives everything — pipeline tick and UI refresh together.
// That is deliberate: the whole app downstream of the audio callback is
// single-threaded, so there is exactly one place where state changes and
// exactly one place where it is drawn.
#pragma once

#include <QAction>

#include <cstdio>
#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMenuBar>
#include <QMessageBox>
#include <QSettings>
#include <QStatusBar>
#include <QTimer>

#include "api.h"
#include "dialogs.h"
#include "pipeline.h"
#include "stt_apple.h"
#include "stt_null.h"
#include "transcript.h"
#include "widgets.h"

class MainWindow : public QMainWindow {
public:
    MainWindow() {
        setWindowTitle(QStringLiteral("ProdMesh Caption %1")
                           .arg(QStringLiteral(APP_VERSION)));
        resize(1180, 760);

        auto *central = new QWidget;
        auto *lay = new QHBoxLayout(central);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(0);
        m_view = new TranscriptView;
        m_rail = new ChannelRail;
        lay->addWidget(m_view, 1);
        lay->addWidget(m_rail, 0);
        setCentralWidget(central);

        buildMenus();
        m_status = new QLabel;
        statusBar()->addWidget(m_status, 1);

        m_view->setSources(&m_store, &m_channels);
        m_api.setSources(&m_store, &m_channels);
        m_pipe.onSegment = [this](const SttSegment &s) {
            m_api.publishSegment(m_store.add(s));
        };
        m_pipe.onState = [this](int ch, SttState st, const QString &detail) {
            m_state[ch] = st;
            m_api.publishState(ch, st, detail);
            // Also to stderr: when a channel dies mid-service the status bar
            // message is gone in eight seconds, and this is the only record.
            if (st == SttState::Degraded || st == SttState::Failed)
                std::fprintf(stderr, "[caption] ch %d %s: %s\n", ch + 1,
                             sttStateName(st), detail.toUtf8().constData());
            if (st == SttState::Failed && !detail.isEmpty())
                statusBar()->showMessage(
                    QStringLiteral("Channel %1: %2").arg(ch + 1).arg(detail),
                    8000);
        };

        loadSettings();
        refreshDevices();

        m_timer = new QTimer(this);
        connect(m_timer, &QTimer::timeout, this, &MainWindow::onTick);
        m_timer->start(int(CapturePipeline::kTickMs));

        // Deferred so the window is on screen before a device is opened — a
        // slow or unresponsive device must not delay first paint.
        QTimer::singleShot(0, this, [this] { startCapture(); });
    }

    ~MainWindow() override { m_pipe.stop(); }

protected:
    void closeEvent(QCloseEvent *e) override {
        saveSettings();
        m_pipe.stop();
        QMainWindow::closeEvent(e);
    }

private:
    // --- setup ------------------------------------------------------------

    void buildMenus() {
        auto *file = menuBar()->addMenu(QStringLiteral("&File"));
        file->addAction(QStringLiteral("Quit"), QKeySequence::Quit, this,
                        [] { QApplication::quit(); });

        auto *set = menuBar()->addMenu(QStringLiteral("&Settings"));
        set->addAction(QStringLiteral("Input Device…"), this,
                       &MainWindow::pickDevice);
        set->addAction(QStringLiteral("Channels…"), this,
                       &MainWindow::editChannels);
        set->addSeparator();
        set->addAction(QStringLiteral("Transcription…"), this,
                       &MainWindow::editTranscription);
        set->addAction(QStringLiteral("Display…"), this,
                       &MainWindow::editDisplay);
        set->addAction(QStringLiteral("API…"), this, &MainWindow::editApi);

        auto *view = menuBar()->addMenu(QStringLiteral("&View"));
        view->addAction(QStringLiteral("Jump to Live"), this,
                        [this] { m_view->scrollToBottom(); });
        view->addAction(QStringLiteral("Clear Transcript"), this, [this] {
            m_store.clear();
            m_view->refresh();
        });

        auto *help = menuBar()->addMenu(QStringLiteral("&Help"));
        help->addAction(QStringLiteral("About"), this, [this] {
            QMessageBox::about(
                this, QStringLiteral("ProdMesh Caption"),
                QStringLiteral(
                    "<b>ProdMesh Caption %1</b><br><br>"
                    "Multi-channel live captioning. One audio channel per "
                    "speaker, transcribed on this machine.<br><br>"
                    "Engine: %2")
                    .arg(QStringLiteral(APP_VERSION), backendName()));
        });
    }

    QString backendName() {
        return m_pipe.backend() ? m_pipe.backend()->displayName()
                                : QStringLiteral("Not started");
    }

    static SttBackendPtr makeBackend() {
#if defined(PMC_HAVE_APPLE_STT)
        auto b = std::make_unique<AppleBackend>();
        if (b->available())
            return b;
#endif
        return std::make_unique<NullBackend>();
    }

    void refreshDevices() {
        m_devices = AudioEngine::devices(true);
        if (m_deviceName.isEmpty() && !m_devices.empty()) {
            for (const auto &d : m_devices)
                if (d.isDefaultInput)
                    m_deviceName = d.name;
            if (m_deviceName.isEmpty())
                m_deviceName = m_devices.front().name;
        }
        syncChannelSetToDevice();
    }

    const AudioDeviceInfo *currentDevice() const {
        for (const auto &d : m_devices)
            if (d.name == m_deviceName)
                return &d;
        return nullptr;
    }

    // Resizes the channel set to the device width and warns if the channel a
    // speaker was assigned to now reports a different name — on an aggregate
    // device, losing a sub-device shifts every index below it.
    void syncChannelSetToDevice() {
        const AudioDeviceInfo *d = currentDevice();
        if (!d)
            return;
        QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("Caption"));
        m_channels.load(st, d->name);
        if (m_channels.size() != d->maxInputChannels)
            m_channels.resize(d->maxInputChannels);
        m_deviceChannelNames =
            AudioEngine::channelNames(d->name, d->maxInputChannels);
        const QStringList drift = m_channels.driftWarnings(m_deviceChannelNames);
        if (!drift.isEmpty())
            QMessageBox::warning(
                this, QStringLiteral("Channel layout changed"),
                QStringLiteral("This device's channels have moved since these "
                               "speakers were assigned:\n\n%1\n\nCheck "
                               "Settings → Channels before going live.")
                    .arg(drift.join(QStringLiteral("\n"))));
    }

    // --- capture ----------------------------------------------------------

    void startCapture() {
        m_pipe.stop();
        m_state.clear();
        const AudioDeviceInfo *d = currentDevice();
        if (!d) {
            setStatus(QStringLiteral("No input device."));
            return;
        }
        if (m_channels.enabledCount() == 0) {
            setStatus(QStringLiteral("No channels enabled — Settings → Channels…"));
            return;
        }

        m_pipe.setBackend(makeBackend());
        m_pipe.automix().setEnabled(m_gateEnabled);
        m_pipe.automix().setThresholdDb(m_gateThresholdDb);
        m_pipe.automix().setHoldMs(m_gateHoldMs);
        m_pipe.automix().setFloorDb(m_gateFloorDb);

        m_pipe.audio().onFailed = [this](const QString &why) {
            setStatus(QStringLiteral("Device error: %1").arg(why));
            QMessageBox::warning(this, QStringLiteral("Audio device"), why);
        };
        m_pipe.audio().onOpened = [this] { m_openedAtMs = QDateTime::currentMSecsSinceEpoch(); };

        SttOptions opts;
        opts.locale = m_locale;
        opts.sampleRate = CapturePipeline::kSttRate;
        QString err;
        setStatus(QStringLiteral("Preparing %1 …").arg(m_locale));
        QApplication::processEvents();
        if (!m_pipe.start(*d, m_channels, opts, &err)) {
            setStatus(QStringLiteral("Could not start: %1").arg(err));
            QMessageBox::warning(this, QStringLiteral("Transcription"), err);
            return;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (int c : m_pipe.channels())
            m_store.setChannelEpoch(c, now);

        m_api.setInfo(d->name, m_pipe.backend() ? m_pipe.backend()->id() : QStringLiteral("null"), m_pipe.audio().sampleRate());
        startApi();
    }

    void startApi() {
        m_api.stop();
        if (!m_apiEnabled)
            return;
        QString err;
        const QHostAddress bind = m_apiBind == QLatin1String("0.0.0.0")
                                      ? QHostAddress(QHostAddress::Any)
                                      : QHostAddress(m_apiBind);
        if (!m_api.start(m_apiPort, bind, &err))
            QMessageBox::warning(
                this, QStringLiteral("API"),
                QStringLiteral("Could not listen on %1:%2 — %3")
                    .arg(m_apiBind).arg(m_apiPort).arg(err));
        else
            m_api.publishChannels();
    }

    void editApi() {
        ApiDialog dlg(m_apiEnabled, m_apiPort, m_apiBind,
                      m_api.running() ? m_api.url() : QString(), this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        m_apiEnabled = dlg.enabled();
        m_apiPort = dlg.port();
        m_apiBind = dlg.bind();
        saveSettings();
        startApi();
    }

    void onTick() {
        m_pipe.tick();
        m_view->refresh();

        std::vector<ChannelRail::Entry> entries;
        for (size_t i = 0; i < m_pipe.channels().size(); ++i) {
            const int ch = m_pipe.channels()[i];
            const ChannelConfig *cc = m_channels.byIndex(ch);
            ChannelRail::Entry e;
            e.channel = ch;
            e.name = cc ? cc->displayName() : QStringLiteral("Ch %1").arg(ch + 1);
            e.color = cc && cc->color.isValid() ? cc->color : theme::dim;
            e.levelDb = m_pipe.levelDb(i);
            e.open = m_pipe.isOpen(i);
            const auto it = m_state.find(ch);
            e.state = it == m_state.end() ? SttState::Idle : it->second;
            entries.push_back(e);
        }
        m_rail->setEntries(std::move(entries));

        // Speech edges are published as they happen, not polled by clients.
        for (size_t i = 0; i < m_pipe.channels().size(); ++i) {
            const int ch = m_pipe.channels()[i];
            const bool open = m_pipe.isOpen(i);
            if (m_speaking[ch] != open) {
                m_speaking[ch] = open;
                m_api.publishSpeech(ch, open);
            }
        }

        if (++m_statusTicks >= 10) {  // 2 Hz is plenty for the status bar
            m_statusTicks = 0;
            updateStatus();
        }
        if (++m_apiTicks >= 100) {  // 5 s heartbeat
            m_apiTicks = 0;
            m_api.publishTick();
        }
    }

    void updateStatus() {
        const AudioDeviceInfo *d = currentDevice();
        if (!d) {
            setStatus(QStringLiteral("No input device."));
            return;
        }
        int running = 0;
        for (const auto &kv : m_state)
            if (kv.second == SttState::Running || kv.second == SttState::Degraded)
                ++running;

        QString extra;
        if (m_pipe.backend() && m_pipe.backend()->id() == QLatin1String("null")) {
            setStatus(QStringLiteral("Capture only — no transcription engine available"));
            return;
        }
        // "Opened but silent" is its own state and has to be said out loud: it
        // is indistinguishable from a working, quiet show until someone tries
        // to caption something.
        if (m_pipe.audio().isRunning() && m_pipe.audio().callbackCount() > 0) {
            bool anySignal = false;
            for (size_t i = 0; i < m_pipe.channels().size(); ++i)
                if (m_pipe.levelDb(i) > -90.0)
                    anySignal = true;
            const qint64 up = QDateTime::currentMSecsSinceEpoch() - m_openedAtMs;
            if (!anySignal && up > 3000)
                extra = QStringLiteral("   ⚠ device is silent — no source?");
        } else if (m_pipe.audio().isRunning()) {
            extra = QStringLiteral("   ⚠ device is not clocking");
        }

        setStatus(QStringLiteral("%1   ·   %2 Hz   ·   %3/%4 channels running"
                                 "   ·   %5%6")
                      .arg(d->name)
                      .arg(m_pipe.audio().sampleRate())
                      .arg(running)
                      .arg(m_channels.enabledCount())
                      .arg(m_gateEnabled
                               ? QStringLiteral("gate %1 dB").arg(m_gateThresholdDb, 0, 'f', 0)
                               : QStringLiteral("gate off"))
                      .arg(extra)
                  + (m_api.running()
                         ? QStringLiteral("   ·   %1   ·   %2 client(s)")
                               .arg(m_api.url())
                               .arg(m_api.clientCount())
                         : QStringLiteral("   ·   API off")));
    }

    void setStatus(const QString &s) { m_status->setText(QStringLiteral("  ") + s); }

    // --- dialogs ----------------------------------------------------------

    void pickDevice() {
        m_devices = AudioEngine::devices(true);
        DeviceDialog dlg(m_devices, m_deviceName, this);
        if (dlg.exec() != QDialog::Accepted || dlg.selected() == m_deviceName)
            return;
        saveSettings();
        m_pipe.stop();
        m_deviceName = dlg.selected();
        syncChannelSetToDevice();
        saveSettings();
        startCapture();
    }

    void republishChannels() { m_api.publishChannels(); }

    void editChannels() {
        const AudioDeviceInfo *d = currentDevice();
        if (!d)
            return;
        // Live levels come straight from the running pipeline, so the meters in
        // the dialog are the same numbers the rail is showing.
        auto level = [this](int deviceChannel) -> double {
            for (size_t i = 0; i < m_pipe.channels().size(); ++i)
                if (m_pipe.channels()[i] == deviceChannel)
                    return m_pipe.levelDb(i);
            return -120.0;
        };
        ChannelsDialog dlg(&m_channels, m_deviceChannelNames, level, this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        assignMissingColors();
        saveSettings();
        startCapture();
        republishChannels();
    }

    void editTranscription() {
        TranscriptionDialog dlg(&m_pipe.automix(), m_locale, installedLocales(),
                                this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        const bool localeChanged = dlg.locale() != m_locale;
        m_locale = dlg.locale();
        m_gateEnabled = m_pipe.automix().enabled();
        m_gateThresholdDb = m_pipe.automix().thresholdDb();
        m_gateHoldMs = m_pipe.automix().holdMs();
        m_gateFloorDb = m_pipe.automix().floorDb();
        saveSettings();
        // Gate changes apply live; a language change needs new analyzers.
        if (localeChanged)
            startCapture();
    }

    void editDisplay() {
        DisplayDialog dlg(m_view->fontPreset(), m_view->showTimestamps(),
                          m_scrollback, this);
        if (dlg.exec() != QDialog::Accepted)
            return;
        m_view->setFontPreset(dlg.preset());
        m_view->setShowTimestamps(dlg.timestamps());
        m_scrollback = dlg.scrollback();
        m_store.setLimits(m_scrollback, m_scrollback);
        m_view->refresh();
        saveSettings();
    }

    QStringList installedLocales() const {
#if defined(PMC_HAVE_APPLE_STT)
        char buf[2048] = {0};
        pmc_installed_locales(buf, sizeof(buf));
        const QString s = QString::fromUtf8(buf);
        if (!s.isEmpty())
            return s.split(QLatin1Char(','), Qt::SkipEmptyParts);
#endif
        return {QStringLiteral("en-US")};
    }

    void assignMissingColors() {
        for (auto &c : m_channels.all())
            if (c.enabled && !c.color.isValid())
                c.color = m_channels.nextColor();
    }

    // --- persistence ------------------------------------------------------

    void loadSettings() {
        QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("Caption"));
        m_deviceName = st.value(QStringLiteral("device")).toString();
        m_locale = st.value(QStringLiteral("locale"),
                            QStringLiteral("en-US")).toString();
        m_gateEnabled = st.value(QStringLiteral("gate/enabled"), true).toBool();
        m_gateThresholdDb =
            st.value(QStringLiteral("gate/thresholdDb"), 15.0).toDouble();
        m_gateHoldMs = st.value(QStringLiteral("gate/holdMs"), 600.0).toDouble();
        m_gateFloorDb = st.value(QStringLiteral("gate/floorDb"), -50.0).toDouble();
        m_apiEnabled = st.value(QStringLiteral("api/enabled"), true).toBool();
        m_apiPort = quint16(st.value(QStringLiteral("api/port"),
                                     kDefaultApiPort).toUInt());
        m_apiBind = st.value(QStringLiteral("api/bind"),
                             QStringLiteral("0.0.0.0")).toString();
        m_scrollback = st.value(QStringLiteral("display/scrollback"), 2000).toInt();
        m_store.setLimits(m_scrollback, m_scrollback);
        m_view->setFontPreset(FontPreset(
            st.value(QStringLiteral("display/fontPreset"), 0).toInt()));
        m_view->setShowTimestamps(
            st.value(QStringLiteral("display/timestamps"), true).toBool());
        const QByteArray geo =
            st.value(QStringLiteral("window/geometry")).toByteArray();
        if (!geo.isEmpty())
            restoreGeometry(geo);
    }

    void saveSettings() {
        QSettings st(QStringLiteral("ProdMesh"), QStringLiteral("Caption"));
        st.setValue(QStringLiteral("device"), m_deviceName);
        st.setValue(QStringLiteral("locale"), m_locale);
        st.setValue(QStringLiteral("gate/enabled"), m_gateEnabled);
        st.setValue(QStringLiteral("gate/thresholdDb"), m_gateThresholdDb);
        st.setValue(QStringLiteral("gate/holdMs"), m_gateHoldMs);
        st.setValue(QStringLiteral("gate/floorDb"), m_gateFloorDb);
        st.setValue(QStringLiteral("api/enabled"), m_apiEnabled);
        st.setValue(QStringLiteral("api/port"), m_apiPort);
        st.setValue(QStringLiteral("api/bind"), m_apiBind);
        st.setValue(QStringLiteral("display/scrollback"), m_scrollback);
        st.setValue(QStringLiteral("display/fontPreset"),
                    int(m_view->fontPreset()));
        st.setValue(QStringLiteral("display/timestamps"),
                    m_view->showTimestamps());
        st.setValue(QStringLiteral("window/geometry"), saveGeometry());
        if (!m_deviceName.isEmpty())
            m_channels.save(st, m_deviceName);
    }

    TranscriptView *m_view = nullptr;
    ChannelRail *m_rail = nullptr;
    QLabel *m_status = nullptr;
    QTimer *m_timer = nullptr;

    CapturePipeline m_pipe;
    TranscriptStore m_store;
    ChannelSet m_channels;
    std::vector<AudioDeviceInfo> m_devices;
    QStringList m_deviceChannelNames;
    std::map<int, SttState> m_state;

    QString m_deviceName;
    QString m_locale = QStringLiteral("en-US");
    bool m_gateEnabled = true;
    double m_gateThresholdDb = 15.0;
    double m_gateHoldMs = 600.0;
    double m_gateFloorDb = -50.0;
    int m_scrollback = 2000;
    int m_statusTicks = 0;
    int m_apiTicks = 0;
    qint64 m_openedAtMs = 0;
    CaptionApi m_api;
    bool m_apiEnabled = true;
    quint16 m_apiPort = kDefaultApiPort;
    QString m_apiBind = QStringLiteral("0.0.0.0");
    std::map<int, bool> m_speaking;
};
