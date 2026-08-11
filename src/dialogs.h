// Settings dialogs. Per the project convention, every user-facing option lives
// in one of these rather than as an inline control in the main window.
#pragma once

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

#include "audio.h"
#include "automix.h"
#include "channels.h"
#include "api.h"
#include "widgets.h"

// A cell that paints a live level bar, so the operator can identify which
// physical mic is on which channel by talking into it and watching the row
// move. On a 64-channel Dante device this is the only practical way to map
// channels to people.
class MeterCell : public QWidget {
public:
    void setLevel(double db) {
        if (qFuzzyCompare(db, m_db))
            return;
        m_db = db;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        const QRect bar = rect().adjusted(2, 6, -2, -6);
        p.fillRect(bar, QColor("#0f1116"));
        const double norm = std::clamp((m_db + 60.0) / 60.0, 0.0, 1.0);
        if (norm > 0.001) {
            QRect fill = bar;
            fill.setWidth(int(bar.width() * norm));
            p.fillRect(fill, m_db > -3.0 ? theme::alert : theme::accent);
        }
    }

private:
    double m_db = -120.0;
};

class ChannelsDialog : public QDialog {
public:
    // `level` returns the current dBFS for a device channel index, or -120.
    ChannelsDialog(ChannelSet *set, const QStringList &deviceChannelNames,
                   std::function<double(int)> level, QWidget *parent = nullptr)
        : QDialog(parent), m_set(set), m_names(deviceChannelNames),
          m_level(std::move(level)) {
        setWindowTitle(QStringLiteral("Channels"));
        resize(720, 520);

        auto *lay = new QVBoxLayout(this);
        auto *top = new QHBoxLayout;
        m_showAll = new QCheckBox(
            QStringLiteral("Show all %1 device channels").arg(set->size()));
        // A 112-channel bridge would otherwise open as an unusable wall of
        // rows, so the default view is only what is already in use.
        m_showAll->setChecked(set->enabledCount() == 0);
        top->addWidget(m_showAll);
        top->addStretch();
        lay->addLayout(top);

        m_table = new QTableWidget(this);
        m_table->setColumnCount(6);
        m_table->setHorizontalHeaderLabels(
            {QStringLiteral("Ch"), QStringLiteral("On"), QStringLiteral("Speaker"),
             QStringLiteral("Color"), QStringLiteral("Level"),
             QStringLiteral("Device name")});
        m_table->verticalHeader()->setVisible(false);
        m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        m_table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Fixed);
        m_table->setColumnWidth(0, 44);
        m_table->setColumnWidth(1, 36);
        m_table->setColumnWidth(3, 64);
        m_table->setColumnWidth(4, 120);
        m_table->setColumnWidth(5, 150);
        lay->addWidget(m_table);

        auto *hint = new QLabel(QStringLiteral(
            "Talk into a mic and watch the Level column to find its channel."));
        hint->setStyleSheet(QStringLiteral("color:#8a92a6;"));
        lay->addWidget(hint);

        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok
                                         | QDialogButtonBox::Cancel);
        connect(box, &QDialogButtonBox::accepted, this, &ChannelsDialog::commit);
        connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        lay->addWidget(box);

        connect(m_showAll, &QCheckBox::toggled, this, &ChannelsDialog::populate);
        populate();

        auto *t = new QTimer(this);
        connect(t, &QTimer::timeout, this, &ChannelsDialog::pollLevels);
        t->start(80);
    }

private:
    void populate() {
        m_rows.clear();
        m_meters.clear();
        m_table->setRowCount(0);
        for (int i = 0; i < m_set->size(); ++i) {
            const ChannelConfig &c = m_set->all()[size_t(i)];
            if (!m_showAll->isChecked() && !c.enabled)
                continue;
            const int r = m_table->rowCount();
            m_table->insertRow(r);
            m_rows.push_back(i);

            auto *num = new QTableWidgetItem(QString::number(i + 1));
            num->setFlags(Qt::ItemIsEnabled);
            m_table->setItem(r, 0, num);

            auto *on = new QCheckBox;
            on->setChecked(c.enabled);
            auto *wrap = new QWidget;
            auto *wl = new QHBoxLayout(wrap);
            wl->setContentsMargins(0, 0, 0, 0);
            wl->setAlignment(Qt::AlignCenter);
            wl->addWidget(on);
            m_table->setCellWidget(r, 1, wrap);

            auto *name = new QLineEdit(c.name);
            name->setPlaceholderText(QStringLiteral("Ch %1").arg(i + 1));
            m_table->setCellWidget(r, 2, name);

            auto *col = new QPushButton;
            QColor initial = c.color.isValid() ? c.color : m_set->nextColor();
            setSwatch(col, initial);
            connect(col, &QPushButton::clicked, this, [this, col] {
                const QColor picked = QColorDialog::getColor(
                    col->property("color").value<QColor>(), this,
                    QStringLiteral("Speaker color"));
                if (picked.isValid())
                    setSwatch(col, picked);
            });
            m_table->setCellWidget(r, 3, col);

            auto *meter = new MeterCell;
            m_meters.push_back(meter);
            m_table->setCellWidget(r, 4, meter);

            auto *dev = new QTableWidgetItem(
                i < m_names.size() ? m_names[i] : QString());
            dev->setFlags(Qt::ItemIsEnabled);
            m_table->setItem(r, 5, dev);
        }
    }

    static void setSwatch(QPushButton *b, const QColor &c) {
        b->setProperty("color", c);
        // Only background-color, no border rule — box rules on some Qt controls
        // suppress native glyph rendering, and this keeps the habit consistent.
        b->setStyleSheet(QStringLiteral("background-color:%1;").arg(c.name()));
    }

    void pollLevels() {
        if (!m_level)
            return;
        // Held directly rather than fetched with qobject_cast: MeterCell has no
        // Q_OBJECT macro, and adding one just to look it up would be silly.
        for (size_t r = 0; r < m_meters.size() && r < m_rows.size(); ++r)
            m_meters[r]->setLevel(m_level(m_rows[r]));
    }

    void commit() {
        for (int r = 0; r < int(m_rows.size()); ++r) {
            const int idx = m_rows[size_t(r)];
            ChannelConfig &c = m_set->all()[size_t(idx)];
            auto *wrap = m_table->cellWidget(r, 1);
            auto *on = wrap ? wrap->findChild<QCheckBox *>() : nullptr;
            auto *name = qobject_cast<QLineEdit *>(m_table->cellWidget(r, 2));
            auto *col = qobject_cast<QPushButton *>(m_table->cellWidget(r, 3));
            if (on)
                c.enabled = on->isChecked();
            if (name)
                c.name = name->text().trimmed();
            if (col)
                c.color = col->property("color").value<QColor>();
            // Remember what the device called this channel, so an aggregate
            // device losing a member can be detected rather than silently
            // renaming everyone downstream.
            if (idx < m_names.size())
                c.deviceChannel = m_names[idx];
        }
        accept();
    }

    ChannelSet *m_set;
    QStringList m_names;
    std::function<double(int)> m_level;
    QTableWidget *m_table = nullptr;
    QCheckBox *m_showAll = nullptr;
    std::vector<int> m_rows;
    std::vector<MeterCell *> m_meters;
};

// ---------------------------------------------------------------------------

class DeviceDialog : public QDialog {
public:
    DeviceDialog(const std::vector<AudioDeviceInfo> &devs, const QString &current,
                 QWidget *parent = nullptr)
        : QDialog(parent) {
        setWindowTitle(QStringLiteral("Input Device"));
        auto *lay = new QVBoxLayout(this);
        auto *form = new QFormLayout;
        m_combo = new QComboBox;
        for (const auto &d : devs)
            m_combo->addItem(QStringLiteral("%1  (%2 ch)")
                                 .arg(d.name)
                                 .arg(d.maxInputChannels),
                             d.name);
        const int i = m_combo->findData(current);
        if (i >= 0)
            m_combo->setCurrentIndex(i);
        form->addRow(QStringLiteral("Device"), m_combo);
        lay->addLayout(form);

        auto *note = new QLabel(QStringLiteral(
            "Channel assignments are remembered per device, so switching "
            "between a rehearsal laptop and the rack does not disturb either."));
        note->setWordWrap(true);
        note->setStyleSheet(QStringLiteral("color:#8a92a6;"));
        lay->addWidget(note);

        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok
                                         | QDialogButtonBox::Cancel);
        connect(box, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        lay->addWidget(box);
    }

    QString selected() const { return m_combo->currentData().toString(); }

private:
    QComboBox *m_combo = nullptr;
};

// ---------------------------------------------------------------------------

class TranscriptionDialog : public QDialog {
public:
    TranscriptionDialog(Automixer *gate, QString locale, QStringList locales,
                        QWidget *parent = nullptr)
        : QDialog(parent), m_gate(gate) {
        setWindowTitle(QStringLiteral("Transcription"));
        auto *lay = new QVBoxLayout(this);
        auto *form = new QFormLayout;

        m_locale = new QComboBox;
        for (const QString &l : locales)
            m_locale->addItem(l);
        if (m_locale->findText(locale) < 0)
            m_locale->addItem(locale);
        m_locale->setCurrentText(locale);
        form->addRow(QStringLiteral("Language"), m_locale);

        m_gateOn = new QCheckBox(QStringLiteral("Suppress bleed between mics"));
        m_gateOn->setChecked(gate->enabled());
        form->addRow(QString(), m_gateOn);

        m_threshold = new QDoubleSpinBox;
        m_threshold->setRange(3.0, 40.0);
        m_threshold->setSuffix(QStringLiteral(" dB"));
        m_threshold->setValue(gate->thresholdDb());
        form->addRow(QStringLiteral("Transcribe within"), m_threshold);

        m_hold = new QDoubleSpinBox;
        m_hold->setRange(0.0, 3000.0);
        m_hold->setSingleStep(50.0);
        m_hold->setSuffix(QStringLiteral(" ms"));
        m_hold->setValue(gate->holdMs());
        form->addRow(QStringLiteral("Hold open for"), m_hold);

        m_floor = new QDoubleSpinBox;
        m_floor->setRange(-90.0, -20.0);
        m_floor->setSuffix(QStringLiteral(" dBFS"));
        m_floor->setValue(gate->floorDb());
        form->addRow(QStringLiteral("Ignore below"), m_floor);

        lay->addLayout(form);
        auto *note = new QLabel(QStringLiteral(
            "A channel is transcribed while it is within the threshold of the "
            "loudest channel. Bleed from a neighbouring mic usually sits 15-25 dB "
            "below the direct signal — set the threshold inside that gap. Too "
            "tight and quiet speakers stop being captioned."));
        note->setWordWrap(true);
        note->setStyleSheet(QStringLiteral("color:#8a92a6;"));
        lay->addWidget(note);

        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok
                                         | QDialogButtonBox::Cancel);
        connect(box, &QDialogButtonBox::accepted, this, [this] {
            m_gate->setEnabled(m_gateOn->isChecked());
            m_gate->setThresholdDb(m_threshold->value());
            m_gate->setHoldMs(m_hold->value());
            m_gate->setFloorDb(m_floor->value());
            accept();
        });
        connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        lay->addWidget(box);
    }

    QString locale() const { return m_locale->currentText(); }

private:
    Automixer *m_gate;
    QComboBox *m_locale = nullptr;
    QCheckBox *m_gateOn = nullptr;
    QDoubleSpinBox *m_threshold = nullptr;
    QDoubleSpinBox *m_hold = nullptr;
    QDoubleSpinBox *m_floor = nullptr;
};

// ---------------------------------------------------------------------------

class DisplayDialog : public QDialog {
public:
    DisplayDialog(FontPreset preset, bool timestamps, int scrollback,
                  QWidget *parent = nullptr)
        : QDialog(parent) {
        setWindowTitle(QStringLiteral("Display"));
        auto *lay = new QVBoxLayout(this);
        auto *form = new QFormLayout;

        m_size = new QComboBox;
        m_size->addItems({QStringLiteral("Normal (at the desk)"),
                          QStringLiteral("Large"),
                          QStringLiteral("FOH (across the room)")});
        m_size->setCurrentIndex(int(preset));
        form->addRow(QStringLiteral("Text size"), m_size);

        m_time = new QCheckBox(QStringLiteral("Show timestamps"));
        m_time->setChecked(timestamps);
        form->addRow(QString(), m_time);

        m_scrollback = new QSpinBox;
        m_scrollback->setRange(100, 20000);
        m_scrollback->setSingleStep(100);
        m_scrollback->setValue(scrollback);
        form->addRow(QStringLiteral("Lines kept"), m_scrollback);

        lay->addLayout(form);
        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok
                                         | QDialogButtonBox::Cancel);
        connect(box, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        lay->addWidget(box);
    }

    FontPreset preset() const { return FontPreset(m_size->currentIndex()); }
    bool timestamps() const { return m_time->isChecked(); }
    int scrollback() const { return m_scrollback->value(); }

private:
    QComboBox *m_size = nullptr;
    QCheckBox *m_time = nullptr;
    QSpinBox *m_scrollback = nullptr;
};

// ---------------------------------------------------------------------------

class ApiDialog : public QDialog {
public:
    ApiDialog(bool enabled, quint16 port, const QString &bind,
              const QString &url, QWidget *parent = nullptr)
        : QDialog(parent) {
        setWindowTitle(QStringLiteral("API"));
        auto *lay = new QVBoxLayout(this);
        auto *form = new QFormLayout;

        m_on = new QCheckBox(QStringLiteral("Serve transcripts on the network"));
        m_on->setChecked(enabled);
        form->addRow(QString(), m_on);

        m_port = new QSpinBox;
        m_port->setRange(1024, 65535);
        m_port->setValue(port);
        form->addRow(QStringLiteral("Port"), m_port);

        m_bind = new QComboBox;
        m_bind->setEditable(true);
        m_bind->addItem(QStringLiteral("0.0.0.0"));
        m_bind->addItem(QStringLiteral("127.0.0.1"));
        for (const QHostAddress &a : QNetworkInterface::allAddresses())
            if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback())
                m_bind->addItem(a.toString());
        m_bind->setCurrentText(bind);
        form->addRow(QStringLiteral("Listen on"), m_bind);

        lay->addLayout(form);

        auto *addr = new QLabel(url.isEmpty()
                                    ? QStringLiteral("Not running.")
                                    : QStringLiteral("Clients connect to:\n%1").arg(url));
        addr->setTextInteractionFlags(Qt::TextSelectableByMouse);
        lay->addWidget(addr);

        auto *note = new QLabel(QStringLiteral(
            "Read-only: clients can subscribe to speakers but cannot change "
            "anything. No password and no encryption \u2014 keep this on a "
            "production network, and pin \u201cListen on\u201d to that "
            "network\u2019s address rather than 0.0.0.0 if the machine is also "
            "on a public one."));
        note->setWordWrap(true);
        note->setStyleSheet(QStringLiteral("color:#8a92a6;"));
        lay->addWidget(note);

        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok
                                         | QDialogButtonBox::Cancel);
        connect(box, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
        lay->addWidget(box);
    }

    bool enabled() const { return m_on->isChecked(); }
    quint16 port() const { return quint16(m_port->value()); }
    QString bind() const { return m_bind->currentText().trimmed(); }

private:
    QCheckBox *m_on = nullptr;
    QSpinBox *m_port = nullptr;
    QComboBox *m_bind = nullptr;
};
