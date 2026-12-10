// LAN API: a WebSocket stream of per-speaker transcript updates, plus a small
// read-only HTTP surface for curl.
//
// Both live on ONE port. A QTcpServer subclass peeks (does not consume) the
// first bytes: a WebSocket upgrade is handed to QWebSocketServer with its
// handshake untouched, anything else goes to the HTTP responder. One port means
// one thing to open on a show network and one thing to type into a client.
//
// The API is read-only and side-effect-free by design: a caption encoder must
// not be able to rename a speaker or stop capture mid-service. No auth and no
// TLS — closed show networks, and a self-signed cert would put a full-page
// browser interstitial in front of every client. Bind address is configurable
// so it can be pinned to a production VLAN.
#pragma once

#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <QWebSocket>
#include <QWebSocketServer>

#include <set>
#include <map>

#include "channels.h"
#include "stt.h"
#include "transcript.h"

// Protocol version. Bump only on a breaking change; clients check it.
inline constexpr int kProtoVersion = 1;
inline constexpr quint16 kDefaultApiPort = 8518;

class CaptionApi {
public:
    ~CaptionApi() { stop(); }

    void setSources(const TranscriptStore *store, const ChannelSet *channels) {
        m_store = store;
        m_channels = channels;
    }
    void setInfo(const QString &device, const QString &backend, int sampleRate) {
        m_device = device;
        m_backend = backend;
        m_sampleRate = sampleRate;
    }

    bool start(quint16 port, const QHostAddress &bind, QString *error) {
        stop();
        m_sessionId = QStringLiteral("%1").arg(
            QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));

        m_ws = new QWebSocketServer(QStringLiteral("prodmesh-caption"),
                                    QWebSocketServer::NonSecureMode);
        m_listener = new Listener;
        m_listener->api = this;
        if (!m_listener->listen(bind, port)) {
            if (error)
                *error = m_listener->errorString();
            stop();
            return false;
        }
        QObject::connect(m_ws, &QWebSocketServer::newConnection, m_ws,
                         [this] { acceptWs(); });
        m_port = m_listener->serverPort();
        m_bind = bind;
        return true;
    }

    void stop() {
        for (Client &c : m_clients)
            if (c.sock)
                c.sock->deleteLater();
        m_clients.clear();
        if (m_listener) {
            m_listener->close();
            m_listener->deleteLater();
            m_listener = nullptr;
        }
        if (m_ws) {
            m_ws->close();
            m_ws->deleteLater();
            m_ws = nullptr;
        }
    }

    bool running() const { return m_listener != nullptr; }
    quint16 port() const { return m_port; }
    int clientCount() const { return int(m_clients.size()); }

    QString url() const {
        QString host = m_bind == QHostAddress::Any
                           ? lanAddress()
                           : m_bind.toString();
        return QStringLiteral("ws://%1:%2/api/stream").arg(host).arg(m_port);
    }

    // --- publishing -------------------------------------------------------

    void publishSegment(const Utterance &u) {
        QJsonObject o = segmentJson(u);
        broadcast(o, u.isFinal ? QStringLiteral("final")
                               : QStringLiteral("partial"),
                  u.channel);
    }

    void publishState(int channel, SttState st, const QString &detail) {
        QJsonObject o{{"type", "state"},
                      {"ch", channel},
                      {"state", QString::fromUtf8(sttStateName(st))}};
        if (!detail.isEmpty())
            o.insert("detail", detail);
        m_states[channel] = o;
        broadcast(o, QStringLiteral("state"), channel);
    }

    void publishSpeech(int channel, bool speaking) {
        broadcast(QJsonObject{{"type", "speech"},
                              {"ch", channel},
                              {"speaking", speaking}},
                  QStringLiteral("speech"), channel);
    }

    // Channel roster changed (names, colors, enabled set).
    void publishChannels() {
        for (auto it = m_states.begin(); it != m_states.end();) {
            const auto *c = m_channels ? m_channels->byIndex(it->first) : nullptr;
            if (!c || !c->enabled) it = m_states.erase(it);
            else ++it;
        }
        broadcast(channelsJson(), QStringLiteral("state"), -1);
    }

    // Every 5 s. A crashed app looks exactly like a quiet one, so the staleness
    // of this message is half the health check a client can do.
    void publishTick() {
        broadcast(QJsonObject{{"type", "tick"},
                              {"clients", int(m_clients.size())}},
                  QStringLiteral("state"), -1);
    }

private:
    struct Client {
        QWebSocket *sock = nullptr;
        bool allChannels = true;
        std::set<int> channels;
        std::set<QString> events{QStringLiteral("partial"),
                                 QStringLiteral("final"),
                                 QStringLiteral("state")};
    };

    // Peeks rather than consumes, so QWebSocketServer still sees an untouched
    // handshake. Documented fallback if this ever misbehaves: run the WS on
    // `port` and HTTP on `port + 1`.
    class Listener : public QTcpServer {
    public:
        CaptionApi *api = nullptr;

    protected:
        void incomingConnection(qintptr sd) override {
            auto *sock = new QTcpSocket(this);
            if (!sock->setSocketDescriptor(sd)) {
                sock->deleteLater();
                return;
            }
            QObject::connect(sock, &QTcpSocket::readyRead, this, [this, sock] {
                if (sock->property("handled").toBool())
                    return;
                const QByteArray head = sock->peek(2048);
                const int end = head.indexOf("\r\n\r\n");
                if (end < 0 && head.size() < 2048)
                    return;  // wait for the rest of the header
                sock->setProperty("handled", true);
                sock->disconnect(this);
                if (head.toLower().contains("upgrade: websocket"))
                    api->handOffToWs(sock);
                else
                    api->serveHttp(sock, head);
            });
            QObject::connect(sock, &QTcpSocket::disconnected, sock,
                             &QObject::deleteLater);
        }
    };

    void handOffToWs(QTcpSocket *sock) {
        // Ownership moves to QWebSocketServer, which completes the handshake.
        sock->setParent(nullptr);
        m_ws->handleConnection(sock);
    }

    void acceptWs() {
        QWebSocket *s = m_ws->nextPendingConnection();
        if (!s)
            return;
        Client c;
        c.sock = s;
        m_clients.push_back(c);

        QObject::connect(s, &QWebSocket::textMessageReceived, s,
                         [this, s](const QString &msg) { onMessage(s, msg); });
        QObject::connect(s, &QWebSocket::disconnected, s, [this, s] {
            for (size_t i = 0; i < m_clients.size(); ++i)
                if (m_clients[i].sock == s) {
                    m_clients.erase(m_clients.begin() + long(i));
                    break;
                }
            s->deleteLater();
        });

        send(s, QJsonObject{
                    {"type", "welcome"},
                    {"proto", kProtoVersion},
                    {"app", "prodmesh-caption"},
                    {"version", QStringLiteral(APP_VERSION)},
                    {"session_id", m_sessionId},
                    {"capabilities",
                     QJsonArray{"subscribe", "unsubscribe", "replay", "get",
                                "ping", "speech"}},
                });
        send(s, channelsJson());
        for (const auto &entry : m_states) {
            const auto *c = m_channels ? m_channels->byIndex(entry.first) : nullptr;
            if (c && c->enabled) send(s, entry.second);
        }
    }

    void onMessage(QWebSocket *s, const QString &msg) {
        QJsonParseError perr{};
        const QJsonDocument doc = QJsonDocument::fromJson(msg.toUtf8(), &perr);
        if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
            send(s, QJsonObject{{"type", "error"},
                                {"code", "bad_json"},
                                {"message", perr.errorString()}});
            return;
        }
        const QJsonObject o = doc.object();
        const QString type = o.value(QStringLiteral("type")).toString();
        const QJsonValue id = o.value(QStringLiteral("id"));

        Client *c = clientFor(s);
        if (!c)
            return;

        if (type == QLatin1String("subscribe")
            || type == QLatin1String("unsubscribe")) {
            const bool sub = type == QLatin1String("subscribe");
            const QJsonValue ch = o.value(QStringLiteral("channels"));
            if (ch.isString() && ch.toString() == QLatin1String("all")) {
                c->allChannels = sub;
                c->channels.clear();
            } else if (ch.isArray()) {
                for (const QJsonValue &v : ch.toArray()) {
                    const int n = v.toInt(-1);
                    if (n < 0)
                        continue;
                    if (sub) {
                        c->allChannels = false;
                        c->channels.insert(n);
                    } else {
                        c->channels.erase(n);
                    }
                }
            }
            if (o.contains(QStringLiteral("events"))) {
                c->events.clear();
                for (const QJsonValue &v :
                     o.value(QStringLiteral("events")).toArray())
                    c->events.insert(v.toString());
            }
            QJsonObject ack{{"type", "subscribed"},
                            {"channels", c->allChannels
                                             ? QJsonValue(QStringLiteral("all"))
                                             : QJsonValue(toArray(c->channels))},
                            {"events", toArray(c->events)}};
            if (!id.isUndefined())
                ack.insert("ref", id);
            send(s, ack);
            return;
        }

        if (type == QLatin1String("replay")) {
            const quint64 since =
                quint64(o.value(QStringLiteral("since_seq")).toDouble(0));
            bool truncated = false;
            const auto history = m_store ? m_store->replaySince(since, &truncated)
                                         : std::vector<Utterance>{};
            std::vector<Utterance> items;
            for (const auto &u : history)
                if (wants(c->allChannels, c->channels, c->events,
                          u.isFinal ? QStringLiteral("final") : QStringLiteral("partial"),
                          u.channel))
                    items.push_back(u);
            QJsonObject head{{"type", "replay_begin"},
                             {"since_seq", double(since)},
                             {"count", int(items.size())},
                             {"truncated", truncated}};
            if (!id.isUndefined())
                head.insert("ref", id);
            send(s, head);
            for (const Utterance &u : items)
                send(s, segmentJson(u));
            send(s, QJsonObject{{"type", "replay_end"}});
            return;
        }

        if (type == QLatin1String("get")) {
            const QString what = o.value(QStringLiteral("what")).toString();
            QJsonObject out = what == QLatin1String("status") ? statusJson()
                                                              : channelsJson();
            if (!id.isUndefined())
                out.insert("ref", id);
            send(s, out);
            return;
        }

        if (type == QLatin1String("ping")) {
            QJsonObject pong{{"type", "pong"}};
            if (!id.isUndefined())
                pong.insert("ref", id);
            send(s, pong);
            return;
        }

        QJsonObject err{{"type", "error"},
                        {"code", "unsupported"},
                        {"message", QStringLiteral("unknown type '%1'").arg(type)}};
        if (!id.isUndefined())
            err.insert("ref", id);
        send(s, err);
    }

    Client *clientFor(QWebSocket *s) {
        for (Client &c : m_clients)
            if (c.sock == s)
                return &c;
        return nullptr;
    }

    static QJsonArray toArray(const std::set<int> &v) {
        QJsonArray a;
        for (int i : v)
            a.append(i);
        return a;
    }
    static QJsonArray toArray(const std::set<QString> &v) {
        QJsonArray a;
        for (const QString &s : v)
            a.append(s);
        return a;
    }

public:
    // Public so the selftest can check message shapes without a socket.
    QJsonObject segmentJson(const Utterance &u) const {
        QJsonObject o{{"type", u.isFinal ? "final" : "partial"},
                      {"ch", u.channel},
                      {"utt", double(u.utt)},
                      {"rev", double(u.rev)},
                      {"text", u.text},
                      {"t0", u.startS},
                      {"t1", u.endS},
                      {"wall_ms", double(u.wallMs)}};
        if (u.confidence >= 0.0)
            o.insert("conf", u.confidence);
        o.insert("seq", double(u.seq));
        return o;
    }

    QJsonObject channelsJson() const {
        QJsonArray arr;
        if (m_channels)
            for (const auto &c : m_channels->all()) {
                if (!c.enabled)
                    continue;
                arr.append(QJsonObject{
                    {"id", c.index},
                    {"name", c.displayName()},
                    {"color", c.color.isValid() ? c.color.name() : QString()},
                    {"locale", c.locale},
                });
            }
        return QJsonObject{{"type", "channels"},
                           {"device", m_device},
                           {"backend", m_backend},
                           {"sample_rate", m_sampleRate},
                           {"channels", arr}};
    }

    QJsonObject statusJson() const {
        return QJsonObject{{"type", "status"},
                           {"app", "prodmesh-caption"},
                           {"version", QStringLiteral(APP_VERSION)},
                           {"proto", kProtoVersion},
                           {"session_id", m_sessionId},
                           {"device", m_device},
                           {"backend", m_backend},
                           {"sample_rate", m_sampleRate},
                           {"clients", int(m_clients.size())},
                           {"seq", double(m_store ? m_store->seq() : 0)}};
    }

private:
    // Stamps every outgoing message with a server timestamp, so a client can
    // measure clock offset and detect a stalled server.
    void send(QWebSocket *s, QJsonObject o) {
        o.insert("server_time_ms", double(QDateTime::currentMSecsSinceEpoch()));
        s->sendTextMessage(
            QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)));
    }

    void broadcast(QJsonObject o, const QString &event, int channel) {
        if (m_clients.empty())
            return;
        o.insert("server_time_ms", double(QDateTime::currentMSecsSinceEpoch()));
        const QString payload =
            QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
        for (Client &c : m_clients)
            if (wants(c.allChannels, c.channels, c.events, event, channel))
                c.sock->sendTextMessage(payload);
    }

public:
    // The delivery rule, factored out so the selftest can exercise it without a
    // socket. `channel < 0` means the message is not channel-specific (roster,
    // tick) and always reaches subscribers, even a finals-only reader.
    static bool wants(bool allChannels, const std::set<int> &channels,
                      const std::set<QString> &events, const QString &event,
                      int channel) {
        if (channel < 0)
            return true;
        if (!events.count(event))
            return false;
        return allChannels || channels.count(channel) > 0;
    }

private:

    void serveHttp(QTcpSocket *sock, const QByteArray &head) {
        const int eol = head.indexOf("\r\n");
        const QByteArray reqLine = head.left(eol < 0 ? head.size() : eol);
        const QList<QByteArray> parts = reqLine.split(' ');
        const QByteArray method = parts.value(0);
        const QUrl url(QString::fromUtf8(parts.value(1)));
        const QString path = url.path();

        if (method == "OPTIONS") {
            respondRaw(sock, "204 No Content", QByteArray(), "text/plain");
            return;
        }
        if (method != "GET") {
            respond(sock, 405, QJsonObject{{"error", "GET only"}});
            return;
        }
        if (path == QLatin1String("/api") || path == QLatin1String("/")) {
            respond(sock, 200,
                    QJsonObject{{"app", "prodmesh-caption"},
                                {"version", QStringLiteral(APP_VERSION)},
                                {"endpoints",
                                 QJsonArray{"/api/status", "/api/channels",
                                            "/api/transcript?since_seq=&limit=",
                                            "ws: /api/stream"}}});
            return;
        }
        if (path == QLatin1String("/api/status")) {
            respond(sock, 200, statusJson());
            return;
        }
        if (path == QLatin1String("/api/channels")) {
            respond(sock, 200, channelsJson());
            return;
        }
        if (path == QLatin1String("/api/transcript")) {
            const QUrlQuery q(url);
            const quint64 since =
                q.queryItemValue(QStringLiteral("since_seq")).toULongLong();
            const int limit =
                q.hasQueryItem(QStringLiteral("limit"))
                    ? q.queryItemValue(QStringLiteral("limit")).toInt()
                    : 500;
            bool truncated = false;
            QJsonArray arr;
            if (m_store)
                for (const Utterance &u : m_store->replaySince(since, &truncated)) {
                    if (arr.size() >= limit)
                        break;
                    arr.append(segmentJson(u));
                }
            respond(sock, 200,
                    QJsonObject{{"type", "transcript"},
                                {"since_seq", double(since)},
                                {"truncated", truncated},
                                {"items", arr}});
            return;
        }
        respond(sock, 404, QJsonObject{{"error", "not found"}});
    }

    static void respond(QTcpSocket *sock, int code, const QJsonObject &o) {
        static const char *kNames[] = {"200 OK", "404 Not Found",
                                       "405 Method Not Allowed"};
        const char *status = code == 200   ? kNames[0]
                             : code == 404 ? kNames[1]
                                           : kNames[2];
        respondRaw(sock, status, QJsonDocument(o).toJson(QJsonDocument::Compact),
                   "application/json");
    }

    static void respondRaw(QTcpSocket *sock, const char *status,
                           const QByteArray &body, const char *type) {
        QByteArray h = "HTTP/1.1 ";
        h += status;
        h += "\r\nContent-Type: ";
        h += type;
        h += "\r\nContent-Length: " + QByteArray::number(body.size());
        // CORS wide open: read-only data on a closed show network, and a
        // browser-based caption page has to be able to fetch it.
        h += "\r\nAccess-Control-Allow-Origin: *";
        h += "\r\nConnection: close\r\n\r\n";
        sock->write(h);
        sock->write(body);
        sock->flush();
        sock->disconnectFromHost();
    }

    static QString lanAddress() {
        for (const QHostAddress &a : QNetworkInterface::allAddresses())
            if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback())
                return a.toString();
        return QStringLiteral("127.0.0.1");
    }

    QWebSocketServer *m_ws = nullptr;
    Listener *m_listener = nullptr;
    std::vector<Client> m_clients;
    std::map<int, QJsonObject> m_states;
    const TranscriptStore *m_store = nullptr;
    const ChannelSet *m_channels = nullptr;
    QString m_device, m_backend, m_sessionId;
    int m_sampleRate = 48000;
    quint16 m_port = 0;
    QHostAddress m_bind = QHostAddress::Any;
};
