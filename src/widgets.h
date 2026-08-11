// Transcript view and channel rail.
//
// The layout is built for a FOH monitor several metres away, not a desk: dense
// log lines, a fixed timestamp column, a colored speaker chip, and body text
// wrapped with a hanging indent so every line of a paragraph starts at the same
// x. That alignment is what makes eight interleaved speakers scannable.
//
// The load-bearing decision is that FINALS form the scrollback and live
// PARTIALS live in a fixed band pinned to the bottom. Letting eight partials
// rewrite themselves inside the scrollback makes the whole view twitch, and at
// three metres a twitching view is unreadable. Once an utterance finalises it
// leaves the band and lands in the log, where it never moves again.
#pragma once

#include <QAbstractScrollArea>
#include <QColor>
#include <QDateTime>
#include <QFont>
#include <QFontMetrics>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QWidget>

#include <algorithm>
#include <vector>

#include "channels.h"
#include "stt.h"
#include "transcript.h"

namespace theme {
inline const QColor bg("#14161c");
inline const QColor panel("#1a1d25");
inline const QColor grid("#2a2e39");
inline const QColor text("#e8ecf4");
inline const QColor dim("#8a92a6");
inline const QColor faint("#5a6274");
inline const QColor accent("#2fbf9b");
inline const QColor warn("#e0c05c");
inline const QColor alert("#e0603a");

// Chip text is black or white depending on the swatch, so an operator can pick
// any color they like without making a speaker's name unreadable.
inline QColor chipText(const QColor &fill) {
    const double l = 0.2126 * fill.redF() + 0.7152 * fill.greenF()
                     + 0.0722 * fill.blueF();
    return l > 0.55 ? QColor("#10131a") : QColor("#ffffff");
}

inline QColor stateColor(SttState s) {
    switch (s) {
    case SttState::Running: return accent;
    case SttState::Degraded: return warn;
    case SttState::Failed: return alert;
    case SttState::Loading: return dim;
    case SttState::Idle: break;
    }
    return faint;
}
}  // namespace theme

// Three sizes rather than a free point size: the operator picks the viewing
// distance, not a number.
enum class FontPreset { Normal = 0, Large = 1, Foh = 2 };

class TranscriptView : public QAbstractScrollArea {
public:
    TranscriptView() {
        viewport()->setAutoFillBackground(false);
        setFrameStyle(QFrame::NoFrame);
        setFontPreset(FontPreset::Normal);
    }

    void setSources(const TranscriptStore *store, const ChannelSet *channels) {
        m_store = store;
        m_channels = channels;
        rebuild();
    }

    // Not named setFont: that would hide QWidget::setFont(const QFont &).
    void setFontPreset(FontPreset p) {
        m_preset = p;
        const int pt = p == FontPreset::Foh ? 19
                       : p == FontPreset::Large ? 15
                                                : 12;
        m_body = QFont();
        m_body.setPointSize(pt);
        m_mono = QFont(QStringLiteral("Menlo"));
        m_mono.setPointSize(pt - 1);
        m_chip = m_body;
        m_chip.setBold(true);
        m_chip.setPointSize(pt - 1);
        m_lineH = QFontMetrics(m_body).height() + 3;
        rebuild();
    }
    FontPreset fontPreset() const { return m_preset; }

    void setShowTimestamps(bool on) {
        m_showTime = on;
        rebuild();
    }
    bool showTimestamps() const { return m_showTime; }

    // Called every UI tick. A full re-layout is O(scrollback), so it only runs
    // when the set of finals actually changed — at 20 Hz with 2000 lines,
    // relaying out unconditionally would be 40k row layouts per second for no
    // reason. Partials only ever repaint the band.
    void refresh() {
        const size_t n = m_store ? m_store->lines().size() : 0;
        const quint64 seq = m_store ? m_store->seq() : 0;
        if (n != m_lastCount || (n > 0 && m_lastTopSeq != m_store->lines().front().seq)) {
            m_lastCount = n;
            m_lastTopSeq = n ? m_store->lines().front().seq : 0;
            rebuild();
            if (m_stick)
                scrollToBottom();
        }
        if (seq != m_lastSeq) {
            m_lastSeq = seq;
            viewport()->update();
        }
    }

    void scrollToBottom() {
        verticalScrollBar()->setValue(verticalScrollBar()->maximum());
        m_stick = true;
        m_unseen = 0;
    }

protected:
    void resizeEvent(QResizeEvent *e) override {
        QAbstractScrollArea::resizeEvent(e);
        rebuild();
        if (m_stick)
            scrollToBottom();
    }

    void mousePressEvent(QMouseEvent *e) override {
        if (m_pill.contains(e->pos())) {
            scrollToBottom();
            viewport()->update();
        }
    }

    void scrollContentsBy(int dx, int dy) override {
        QAbstractScrollArea::scrollContentsBy(dx, dy);
        QScrollBar *sb = verticalScrollBar();
        const bool atBottom = sb->value() >= sb->maximum() - 2;
        if (atBottom) {
            m_stick = true;
            m_unseen = 0;
        } else if (dy != 0) {
            m_stick = false;
        }
        viewport()->update();
    }

    void paintEvent(QPaintEvent *) override {
        QPainter p(viewport());
        p.fillRect(viewport()->rect(), theme::bg);
        if (!m_store || !m_channels)
            return;

        const int bandH = bandHeight();
        const int logH = viewport()->height() - bandH;
        const int scroll = verticalScrollBar()->value();
        // Before the log fills the window, anchor it to the BOTTOM so new lines
        // appear just above the in-flight band and the eye never has to move.
        // Top-anchored, a service would start with the first line at the top of
        // a mostly empty screen and creep downwards for twenty minutes.
        const int anchor = std::max(0, logH - m_totalH);

        // --- scrollback (finals) ---
        p.save();
        p.setClipRect(0, 0, viewport()->width(), logH);
        for (const Row &r : m_rows) {
            const int y = r.y - scroll + anchor;
            if (y + r.height < 0)
                continue;
            if (y > logH)
                break;
            drawRow(p, r, y, false);
        }
        p.restore();

        // --- in-flight band ---
        if (bandH > 0) {
            const QRect band(0, logH, viewport()->width(), bandH);
            p.fillRect(band, theme::panel);
            p.setPen(QPen(theme::grid, 1));
            p.drawLine(band.topLeft(), band.topRight());
            p.setClipRect(band);
            int y = logH + 4;
            for (const auto &kv : m_store->inflight()) {
                if (y >= logH + bandH)
                    break;
                Row r = makeRow(kv.second, viewport()->width(), true);
                drawRow(p, r, y, true);
                y += r.height;
            }
            p.setClipping(false);
        }

        // --- jump-to-live pill ---
        m_pill = QRect();
        if (!m_stick) {
            const QString label = m_unseen > 0
                ? QStringLiteral("  ⤓  %1 new  ").arg(m_unseen)
                : QStringLiteral("  ⤓  jump to live  ");
            QFont f = m_body;
            f.setBold(true);
            p.setFont(f);
            const QFontMetrics fm(f);
            const int w = fm.horizontalAdvance(label) + 12;
            const int h = fm.height() + 10;
            m_pill = QRect((viewport()->width() - w) / 2, logH - h - 10, w, h);
            QPainterPath path;
            path.addRoundedRect(m_pill, h / 2.0, h / 2.0);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.fillPath(path, theme::accent);
            p.setPen(theme::chipText(theme::accent));
            p.drawText(m_pill, Qt::AlignCenter, label);
            p.setRenderHint(QPainter::Antialiasing, false);
        }
    }

private:
    struct Row {
        QString time;
        QString name;
        QColor color;
        QStringList body;
        int height = 0;
        int y = 0;
        double confidence = -1.0;
    };

    // Capped at a third of the window: with eight channels talking at once the
    // band would otherwise swallow the log it exists to protect.
    int bandHeight() const {
        if (!m_store || m_store->inflight().empty())
            return 0;
        const int n = int(m_store->inflight().size());
        return std::min(n * m_lineH + 8, std::max(m_lineH + 8,
                                                  viewport()->height() / 3));
    }

    int timeWidth() const {
        return m_showTime ? QFontMetrics(m_mono)
                                .horizontalAdvance(QStringLiteral("00:00:00")) + 14
                          : 0;
    }

    // One fixed chip column for everyone, sized to the widest enabled speaker.
    // Ragged chip widths would destroy the hanging indent that makes eight
    // interleaved speakers readable.
    int chipWidth() const {
        const QFontMetrics fm(m_chip);
        int w = fm.horizontalAdvance(QStringLiteral("SPEAKER"));
        if (m_channels)
            for (const auto &c : m_channels->all())
                if (c.enabled)
                    w = std::max(w, fm.horizontalAdvance(c.displayName().toUpper()));
        return std::min(w + 22, 260);
    }

    Row makeRow(const Utterance &u, int width, bool partial) const {
        Row r;
        r.confidence = u.confidence;
        if (m_showTime)
            r.time = QDateTime::fromMSecsSinceEpoch(u.wallMs)
                         .time()
                         .toString(QStringLiteral("HH:mm:ss"));
        const ChannelConfig *cc = m_channels ? m_channels->byIndex(u.channel)
                                             : nullptr;
        r.name = (cc ? cc->displayName()
                     : QStringLiteral("Ch %1").arg(u.channel + 1)).toUpper();
        r.color = cc && cc->color.isValid() ? cc->color : theme::dim;

        const int left = timeWidth() + chipWidth() + 10;
        const int avail = std::max(80, width - left - 12);
        r.body = wrap(partial ? u.text + QStringLiteral(" …") : u.text, avail);
        r.height = std::max(1, int(r.body.size())) * m_lineH + 2;
        return r;
    }

    QStringList wrap(const QString &text, int avail) const {
        QStringList out;
        const QFontMetrics fm(m_body);
        QString line;
        for (const QString &word : text.split(QLatin1Char(' '),
                                              Qt::SkipEmptyParts)) {
            const QString cand = line.isEmpty() ? word : line + ' ' + word;
            if (fm.horizontalAdvance(cand) <= avail) {
                line = cand;
            } else {
                if (!line.isEmpty())
                    out << line;
                line = word;
            }
        }
        if (!line.isEmpty())
            out << line;
        if (out.isEmpty())
            out << QString();
        return out;
    }

    void drawRow(QPainter &p, const Row &r, int y, bool partial) const {
        const int timeW = timeWidth();
        const int chipW = chipWidth();

        if (m_showTime) {
            p.setFont(m_mono);
            p.setPen(partial ? theme::faint : theme::dim);
            p.drawText(QRect(6, y, timeW - 14, m_lineH),
                       Qt::AlignLeft | Qt::AlignVCenter, r.time);
        }

        // Speaker chip.
        QColor fill = r.color;
        if (partial)
            fill.setAlpha(150);
        const QRect chip(timeW, y + 2, chipW - 8, m_lineH - 4);
        p.setRenderHint(QPainter::Antialiasing, true);
        QPainterPath path;
        path.addRoundedRect(chip, 3, 3);
        p.fillPath(path, fill);
        p.setRenderHint(QPainter::Antialiasing, false);
        p.setFont(m_chip);
        p.setPen(theme::chipText(r.color));
        p.drawText(chip.adjusted(6, 0, -6, 0),
                   Qt::AlignLeft | Qt::AlignVCenter, r.name);

        // Body, hanging-indented to the same column on every line.
        p.setFont(m_body);
        QColor bodyCol = partial ? theme::dim : theme::text;
        // A very low-confidence final is worth flagging: in a live room it is
        // usually a gated-out or bleeding channel, not a hard word.
        if (!partial && r.confidence >= 0.0 && r.confidence < 0.3)
            bodyCol = theme::warn;
        p.setPen(bodyCol);
        const int left = timeW + chipW + 10;
        int ly = y;
        for (const QString &line : r.body) {
            p.drawText(QRect(left, ly, viewport()->width() - left - 8, m_lineH),
                       Qt::AlignLeft | Qt::AlignVCenter, line);
            ly += m_lineH;
        }
    }

    void rebuild() {
        m_rows.clear();
        if (!m_store)
            return;
        const int w = viewport()->width();
        int y = 0;
        for (const Utterance &u : m_store->lines()) {
            Row r = makeRow(u, w, false);
            r.y = y;
            y += r.height;
            m_rows.push_back(std::move(r));
        }
        m_totalH = y;

        const int logH = std::max(1, viewport()->height() - bandHeight());
        QScrollBar *sb = verticalScrollBar();
        const int prev = sb->value();
        sb->setPageStep(logH);
        sb->setSingleStep(m_lineH);
        sb->setRange(0, std::max(0, m_totalH - logH));
        if (m_stick)
            sb->setValue(sb->maximum());
        else {
            sb->setValue(prev);
            ++m_unseen;
        }
    }

    const TranscriptStore *m_store = nullptr;
    const ChannelSet *m_channels = nullptr;
    std::vector<Row> m_rows;
    QFont m_body, m_mono, m_chip;
    FontPreset m_preset = FontPreset::Normal;
    int m_lineH = 18;
    int m_totalH = 0;
    bool m_showTime = true;
    bool m_stick = true;
    int m_unseen = 0;
    QRect m_pill;
    size_t m_lastCount = 0;
    quint64 m_lastTopSeq = 0;
    quint64 m_lastSeq = 0;
};

// ---------------------------------------------------------------------------

// Read-only status strip: who is enabled, how loud, whether the gate is open,
// and whether the engine is healthy. Read-only on purpose — controls live in
// Settings dialogs, per the project convention.
class ChannelRail : public QWidget {
public:
    struct Entry {
        int channel = 0;
        QString name;
        QColor color;
        double levelDb = -120.0;
        bool open = false;
        SttState state = SttState::Idle;
    };

    ChannelRail() {
        setMinimumWidth(210);
        setMaximumWidth(280);
    }

    void setEntries(std::vector<Entry> e) {
        m_entries = std::move(e);
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), theme::panel);
        p.setPen(QPen(theme::grid, 1));
        p.drawLine(0, 0, 0, height());

        QFont f = font();
        f.setBold(true);
        const int rowH = 34;
        int y = 6;
        for (const Entry &e : m_entries) {
            // Color swatch.
            p.fillRect(QRect(10, y + 6, 10, 10), e.color);

            p.setFont(f);
            p.setPen(theme::text);
            p.drawText(QRect(28, y, width() - 60, 16),
                       Qt::AlignLeft | Qt::AlignVCenter, e.name);

            // Engine state pip, right-aligned.
            p.setBrush(theme::stateColor(e.state));
            p.setPen(Qt::NoPen);
            p.drawEllipse(QPoint(width() - 16, y + 8), 4, 4);
            p.setBrush(Qt::NoBrush);

            // Level bar. -60..0 dBFS, with the gate state as the fill color so
            // "loud but not being transcribed" is visible at a glance — that is
            // the single most confusing state to debug in a live room.
            const QRect bar(28, y + 20, width() - 48, 6);
            p.fillRect(bar, QColor("#0f1116"));
            const double norm = std::clamp((e.levelDb + 60.0) / 60.0, 0.0, 1.0);
            if (norm > 0.001) {
                QRect fill = bar;
                fill.setWidth(int(bar.width() * norm));
                p.fillRect(fill, e.open ? e.color : theme::faint);
            }
            y += rowH;
        }

        if (m_entries.empty()) {
            p.setPen(theme::faint);
            p.drawText(rect().adjusted(12, 12, -12, 0),
                       Qt::AlignTop | Qt::AlignHCenter | Qt::TextWordWrap,
                       QStringLiteral("No channels enabled.\nSettings → Channels…"));
        }
    }

private:
    std::vector<Entry> m_entries;
};
