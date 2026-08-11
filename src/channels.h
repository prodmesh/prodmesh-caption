// Channel -> speaker mapping and its persistence.
//
// One device channel is exactly one speaker. Config is keyed by DEVICE, so a
// rehearsal on a laptop's 2-channel input does not destroy the rack's 16-channel
// assignment, and plugging a different interface in does not scramble names.
//
// Both the channel index AND the device-reported channel name are persisted.
// On a macOS aggregate device the index space is the concatenation of the
// *active* sub-devices, so unplugging one interface silently shifts every
// downstream index — the stored name is how we notice and warn.
#pragma once

#include <QColor>
#include <QSettings>
#include <QString>
#include <QStringList>

#include <vector>

// High-contrast on the dark transcript background, and distinguishable at a
// distance on a FOH monitor. Assigned round-robin as channels are enabled.
inline const QColor *speakerPalette(int &count) {
    static const QColor kPalette[] = {
        QColor("#e0603a"), QColor("#3ab0e0"), QColor("#57c26b"),
        QColor("#e0c05c"), QColor("#b070e0"), QColor("#e07aa8"),
        QColor("#4ec9c0"), QColor("#e09040"), QColor("#7a92e0"),
        QColor("#9dc94e"), QColor("#e05c7a"), QColor("#5ce0bd"),
    };
    count = int(sizeof(kPalette) / sizeof(kPalette[0]));
    return kPalette;
}

struct ChannelConfig {
    int index = 0;            // 0-based device channel
    QString name;             // speaker name shown in the transcript
    QColor color;
    QString deviceChannel;    // name the device reported, for drift detection
    QString locale;           // empty = use the global locale
    bool enabled = false;

    QString displayName() const {
        return name.isEmpty() ? QStringLiteral("Ch %1").arg(index + 1) : name;
    }
};

class ChannelSet {
public:
    const std::vector<ChannelConfig> &all() const { return m_ch; }
    std::vector<ChannelConfig> &all() { return m_ch; }

    int size() const { return int(m_ch.size()); }

    std::vector<ChannelConfig> enabled() const {
        std::vector<ChannelConfig> out;
        for (const auto &c : m_ch)
            if (c.enabled)
                out.push_back(c);
        return out;
    }

    int enabledCount() const {
        int n = 0;
        for (const auto &c : m_ch)
            if (c.enabled)
                ++n;
        return n;
    }

    const ChannelConfig *byIndex(int index) const {
        for (const auto &c : m_ch)
            if (c.index == index)
                return &c;
        return nullptr;
    }

    // Grows or shrinks to `n` device channels, preserving existing assignments.
    void resize(int n) {
        const int old = int(m_ch.size());
        m_ch.resize(size_t(std::max(0, n)));
        for (int i = old; i < n; ++i) {
            m_ch[size_t(i)] = ChannelConfig{};
            m_ch[size_t(i)].index = i;
        }
    }

    // Next unused palette color, so two speakers don't get the same chip.
    QColor nextColor() const {
        int n = 0;
        const QColor *pal = speakerPalette(n);
        for (int i = 0; i < n; ++i) {
            bool used = false;
            for (const auto &c : m_ch)
                if (c.enabled && c.color == pal[i])
                    used = true;
            if (!used)
                return pal[i];
        }
        return pal[enabledCount() % n];
    }

    // Non-alphanumerics collapse to '_' so the device name is a settings key.
    static QString deviceKey(const QString &device) {
        QString k;
        for (const QChar &ch : device)
            k += ch.isLetterOrNumber() ? ch : QChar('_');
        return k.isEmpty() ? QStringLiteral("default") : k;
    }

    void save(QSettings &st, const QString &device) const {
        st.beginWriteArray(QStringLiteral("channels/") + deviceKey(device),
                           int(m_ch.size()));
        for (int i = 0; i < int(m_ch.size()); ++i) {
            st.setArrayIndex(i);
            const ChannelConfig &c = m_ch[size_t(i)];
            st.setValue("index", c.index);
            st.setValue("name", c.name);
            st.setValue("color", c.color.isValid() ? c.color.name() : QString());
            st.setValue("deviceChannel", c.deviceChannel);
            st.setValue("locale", c.locale);
            st.setValue("enabled", c.enabled);
        }
        st.endArray();
    }

    void load(QSettings &st, const QString &device) {
        const int n = st.beginReadArray(QStringLiteral("channels/")
                                        + deviceKey(device));
        m_ch.clear();
        m_ch.resize(size_t(n));
        for (int i = 0; i < n; ++i) {
            st.setArrayIndex(i);
            ChannelConfig c;
            c.index = st.value("index", i).toInt();
            c.name = st.value("name").toString();
            const QString col = st.value("color").toString();
            c.color = col.isEmpty() ? QColor() : QColor(col);
            c.deviceChannel = st.value("deviceChannel").toString();
            c.locale = st.value("locale").toString();
            c.enabled = st.value("enabled", false).toBool();
            m_ch[size_t(i)] = c;
        }
        st.endArray();
    }

    // Channels whose stored device-channel name no longer matches what the
    // device reports — almost always an aggregate device whose members changed.
    QStringList driftWarnings(const QStringList &deviceChannelNames) const {
        QStringList out;
        for (const auto &c : m_ch) {
            if (!c.enabled || c.deviceChannel.isEmpty())
                continue;
            if (c.index >= deviceChannelNames.size())
                continue;
            const QString &now = deviceChannelNames[c.index];
            if (!now.isEmpty() && now != c.deviceChannel)
                out << QStringLiteral("\"%1\" was on %2, which is now \"%3\"")
                           .arg(c.displayName(), c.deviceChannel, now);
        }
        return out;
    }

private:
    std::vector<ChannelConfig> m_ch;
};
