// The transcript model: finalised utterances plus the in-flight partial per
// channel, and the replay ring the WebSocket API serves late joiners from.
//
// Main-thread only, deliberately: every backend marshals its results onto the
// main thread, so nothing here needs a lock. Keep it that way — the moment this
// is touched from a worker the whole design's simplicity goes.
//
// `seq` is one global monotonic counter across all message types, so a client
// can say "everything after 1400" and get an exact, ordered replay.
#pragma once

#include <QColor>
#include <QDateTime>
#include <QString>

#include <deque>
#include <map>

#include "stt.h"

struct Utterance {
    quint64 seq = 0;
    int channel = -1;
    quint64 utt = 0;
    quint64 rev = 0;
    QString text;
    double startS = 0.0;
    double endS = 0.0;
    double confidence = -1.0;
    qint64 wallMs = 0;     // UTC epoch ms corresponding to startS
    bool isFinal = false;
};

class TranscriptStore {
public:
    // Scrollback of finalised lines, and how far back a client may replay.
    void setLimits(int scrollback, int replay) {
        m_scrollback = std::max(16, scrollback);
        m_replayMax = std::max(16, replay);
        trim();
    }

    quint64 nextSeq() { return ++m_seq; }
    quint64 seq() const { return m_seq; }

    // Wall-clock epoch ms for t=0 on a channel's audio timeline. Set when the
    // channel starts so audio timestamps can be turned into clock times.
    void setChannelEpoch(int channel, qint64 epochMs) {
        m_epoch[channel] = epochMs;
    }

    // Ingests a backend segment. Returns the stored record (with seq assigned).
    // A final supersedes every partial with the same (channel, utt): the
    // partial is dropped from the in-flight map and the final is appended.
    Utterance add(const SttSegment &s) {
        Utterance u;
        u.seq = ++m_seq;
        u.channel = s.channel;
        u.utt = s.utt;
        u.rev = s.rev;
        u.text = s.text;
        u.startS = s.startS;
        u.endS = s.endS;
        u.confidence = s.confidence;
        u.isFinal = s.isFinal;
        const auto e = m_epoch.find(s.channel);
        u.wallMs = (e == m_epoch.end() ? QDateTime::currentMSecsSinceEpoch()
                                       : e->second)
                   + qint64(s.startS * 1000.0);

        if (s.isFinal) {
            m_inflight.erase(s.channel);
            // A final with no words retires the partial but is not a line.
            bool words = false;
            for (const QChar &c : u.text)
                if (c.isLetterOrNumber())
                    words = true;
            if (!words)
                return u;
            m_lines.push_back(u);
        } else {
            // Out-of-order or coalesced partials: never let an older rev
            // overwrite a newer one.
            const auto it = m_inflight.find(s.channel);
            if (it != m_inflight.end() && it->second.utt == s.utt
                && it->second.rev > s.rev)
                return it->second;
            m_inflight[s.channel] = u;
        }
        m_replay.push_back(u);
        trim();
        return u;
    }

    void clearChannel(int channel) { m_inflight.erase(channel); }

    void clear() {
        m_lines.clear();
        m_inflight.clear();
        m_replay.clear();
    }

    const std::deque<Utterance> &lines() const { return m_lines; }
    const std::map<int, Utterance> &inflight() const { return m_inflight; }

    // Buffered records with seq > since, oldest first. Empty if `since` is
    // older than the ring, which the caller reports so the client can resync.
    std::vector<Utterance> replaySince(quint64 since, bool *truncated) const {
        std::vector<Utterance> out;
        if (truncated)
            *truncated = !m_replay.empty() && m_replay.front().seq > since + 1;
        for (const auto &u : m_replay)
            if (u.seq > since)
                out.push_back(u);
        return out;
    }

private:
    void trim() {
        while (int(m_lines.size()) > m_scrollback)
            m_lines.pop_front();
        while (int(m_replay.size()) > m_replayMax)
            m_replay.pop_front();
    }

    quint64 m_seq = 0;
    int m_scrollback = 2000;
    int m_replayMax = 2000;
    std::deque<Utterance> m_lines;      // finals only
    std::map<int, Utterance> m_inflight;  // current partial per channel
    std::deque<Utterance> m_replay;     // finals + partials, for late joiners
    std::map<int, qint64> m_epoch;
};
