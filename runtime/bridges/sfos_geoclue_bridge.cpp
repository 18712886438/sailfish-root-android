// Sailfish OS 5.2 GeoClue 1 D-Bus Master & Android GPS Provider Bridge
// Connects to Android SailfishLocationBridge via /run/sfos-bridge/location.sock
// and serves org.freedesktop.Geoclue.Master on the user session D-Bus for
// Qt5Positioning (libqtposition_geoclue.so), Pure Maps, Organic Maps, Browser, etc.
//
// Dependencies: Qt5Core + Qt5DBus only (POSIX AF_UNIX + QSocketNotifier).

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
#include <QtCore/qnumeric.h>
#include <QtCore/QSocketNotifier>
#include <QtCore/QTimer>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusError>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusMetaType>
#include <QtDBus/QDBusObjectPath>
#include <QtDBus/QDBusServiceWatcher>
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusVirtualObject>

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// GeoClue 1 Accuracy struct: D-Bus signature "(idd)".
struct GeoclueAccuracy {
    qint32 level = 0;      // 0=None, 5=Street, 6=Detailed (GPS)
    double horizontal = 0; // meters (or NaN)
    double vertical = 0;   // meters (or NaN)
};
Q_DECLARE_METATYPE(GeoclueAccuracy)

static QDBusArgument &operator<<(QDBusArgument &out, const GeoclueAccuracy &acc) {
    out.beginStructure();
    out << acc.level << acc.horizontal << acc.vertical;
    out.endStructure();
    return out;
}

static const QDBusArgument &operator>>(const QDBusArgument &in, GeoclueAccuracy &acc) {
    in.beginStructure();
    in >> acc.level >> acc.horizontal >> acc.vertical;
    in.endStructure();
    return in;
}

class SfosGeoclueBridge final : public QDBusVirtualObject {
    static constexpr const char *kService      = "org.freedesktop.Geoclue.Master";
    static constexpr const char *kProvService  = "org.freedesktop.Geoclue.Providers.Android";
    static constexpr const char *kMasterPath   = "/org/freedesktop/Geoclue/Master";
    static constexpr const char *kProviderPath = "/org/freedesktop/Geoclue/Providers/Android";
    static constexpr const char *kProviderName = "Android GPS";
    static constexpr const char *kProviderDesc = "Android Location Service";
    static constexpr const char *kSockPath     = "/run/sfos-bridge/location.sock";

    static constexpr int kDefaultIntervalMs     = 1000;
    static constexpr int kMinIntervalMs         = 500;
    static constexpr int kMaxIntervalMs         = 60000;
    static constexpr int kMaxClientsPerOwner    = 16;
    static constexpr qint64 kIdleCreateTtlMs    = 120000;
    static constexpr int kMaxBridgeTxQueueBytes = 256 * 1024;

    QDBusConnection bus = QDBusConnection::sessionBus();
    QDBusServiceWatcher watcher;
    QTimer reconnectTimer;
    QTimer housekeepingTimer;

    int bridgeFd = -1;
    QSocketNotifier *bridgeNotifier = nullptr;
    QSocketNotifier *bridgeWriteNotifier = nullptr;
    QByteArray rxBuf;
    QByteArray txBuf;

    struct Client {
        QString owner;
        QString path;
        int refs = 1; // Initial creator reference from Master.Create()
        bool explicitReferenced = false;
        bool posStarted = false;
        int intervalMs = 0; // 0 = unspecified (uses default 1000ms)
        qint64 createdMs = 0;
    };
    int nextClientId = 1;
    QMap<QString, Client> clients;          // client object path -> Client
    QMap<QString, int> providerRefs;        // D-Bus sender -> ref count on kProviderPath
    QMap<QString, int> providerIntervalsMs; // D-Bus sender -> requested interval on kProviderPath

    bool hostEnabled = true;
    bool hostHasPerm = false;
    bool stateInitialized = false;
    bool trackingActive = false;
    int updateIntervalMs = kDefaultIntervalMs;

    struct Fix {
        bool valid = false;
        qint32 posFields = 0;
        qint32 velFields = 0;
        qint32 timestamp = 0;
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        GeoclueAccuracy accuracy{0, qQNaN(), qQNaN()};
        double speedKnots = 0.0;
        double bearing = 0.0;
    } lastFix;

    static int clampIntervalMs(int iv) {
        if (iv < kMinIntervalMs) return kMinIntervalMs;
        if (iv > kMaxIntervalMs) return kMaxIntervalMs;
        return iv;
    }

    static QVariantMap unpackVariantMap(const QVariant &v) {
        if (v.canConvert<QDBusVariant>()) return unpackVariantMap(v.value<QDBusVariant>().variant());
        if (v.canConvert<QVariantMap>()) return v.toMap();
        QVariantMap out;
        if (v.canConvert<QDBusArgument>()) {
            const auto arg = v.value<QDBusArgument>();
            if (arg.currentType() == QDBusArgument::MapType) {
                arg.beginMap();
                while (!arg.atEnd()) {
                    arg.beginMapEntry();
                    QString k;
                    QDBusVariant val;
                    arg >> k >> val;
                    arg.endMapEntry();
                    out.insert(k, val.variant());
                }
                arg.endMap();
            }
        }
        return out;
    }

    void watchOwner(const QString &owner) {
        if (!owner.isEmpty() && !watcher.watchedServices().contains(owner)) {
            watcher.addWatchedService(owner);
        }
    }

    bool ownerStillHasResources(const QString &owner) const {
        if (providerRefs.value(owner) > 0) return true;
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (it->owner == owner) return true;
        }
        return false;
    }

    static bool isClientActive(const Client &c) {
        return c.posStarted || c.explicitReferenced;
    }

    int totalActiveClients() const {
        int total = 0;
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (isClientActive(*it)) ++total;
        }
        for (auto it = providerRefs.cbegin(); it != providerRefs.cend(); ++it) {
            if (it.value() > 0) ++total;
        }
        return total;
    }

    int computeMinIntervalMs() const {
        int best = INT_MAX;
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (isClientActive(*it) && it->intervalMs > 0) {
                if (it->intervalMs < best) best = it->intervalMs;
            }
        }
        for (auto it = providerRefs.cbegin(); it != providerRefs.cend(); ++it) {
            if (it.value() > 0 && providerIntervalsMs.contains(it.key())) {
                const int iv = providerIntervalsMs.value(it.key());
                if (iv > 0 && iv < best) best = iv;
            }
        }
        return (best == INT_MAX) ? kDefaultIntervalMs : clampIntervalMs(best);
    }

    void sweepIdleUnstartedClients() {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (auto it = clients.begin(); it != clients.end();) {
            if (!isClientActive(*it) && (now - it->createdMs) > kIdleCreateTtlMs) {
                const QString owner = it->owner;
                it = clients.erase(it);
                if (!ownerStillHasResources(owner)) watcher.removeWatchedService(owner);
            } else {
                ++it;
            }
        }
    }

    void enforceOwnerClientCap(const QString &owner) {
        int ownerCount = 0;
        QString oldestIdlePath;
        qint64 oldestCreated = LLONG_MAX;
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (it->owner != owner) continue;
            ++ownerCount;
            if (!isClientActive(*it) && it->createdMs < oldestCreated) {
                oldestCreated = it->createdMs;
                oldestIdlePath = it.key();
            }
        }
        if (ownerCount >= kMaxClientsPerOwner && !oldestIdlePath.isEmpty()) {
            clients.remove(oldestIdlePath);
        }
    }

    void closeBridgeSocket() {
        if (bridgeWriteNotifier) {
            bridgeWriteNotifier->setEnabled(false);
            bridgeWriteNotifier->deleteLater();
            bridgeWriteNotifier = nullptr;
        }
        if (bridgeNotifier) {
            bridgeNotifier->setEnabled(false);
            bridgeNotifier->deleteLater();
            bridgeNotifier = nullptr;
        }
        if (bridgeFd >= 0) {
            ::close(bridgeFd);
            bridgeFd = -1;
        }
        rxBuf.clear();
        txBuf.clear();
    }

    void onBridgeWritable() {
        if (bridgeFd < 0) return;
        while (!txBuf.isEmpty()) {
            const ssize_t w = ::send(bridgeFd, txBuf.constData(), size_t(txBuf.size()), MSG_NOSIGNAL);
            if (w > 0) {
                txBuf.remove(0, int(w));
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                closeBridgeSocket();
                return;
            }
        }
        if (txBuf.isEmpty() && bridgeWriteNotifier) {
            bridgeWriteNotifier->setEnabled(false);
        }
    }

    void sendBridgeJson(const QJsonObject &obj) {
        if (bridgeFd < 0) return;
        const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        const quint32 len = quint32(payload.size());
        QByteArray pkt;
        pkt.reserve(4 + payload.size());
        pkt.append(char((len >> 24) & 0xFF));
        pkt.append(char((len >> 16) & 0xFF));
        pkt.append(char((len >> 8) & 0xFF));
        pkt.append(char(len & 0xFF));
        pkt.append(payload);

        if (txBuf.size() + pkt.size() > kMaxBridgeTxQueueBytes) {
            closeBridgeSocket();
            return;
        }
        if (!txBuf.isEmpty()) {
            txBuf.append(pkt);
            if (bridgeWriteNotifier) bridgeWriteNotifier->setEnabled(true);
            return;
        }

        int sent = 0;
        while (sent < pkt.size()) {
            const ssize_t w = ::send(bridgeFd, pkt.constData() + sent, size_t(pkt.size() - sent), MSG_NOSIGNAL);
            if (w > 0) {
                sent += int(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                txBuf.append(pkt.constData() + sent, pkt.size() - sent);
                if (bridgeWriteNotifier) bridgeWriteNotifier->setEnabled(true);
                return;
            } else {
                closeBridgeSocket();
                return;
            }
        }
    }

    void tryConnectBridge() {
        if (bridgeFd >= 0) return;
        if (!QFile::exists(QString::fromLatin1(kSockPath))) return;

        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, kSockPath, sizeof(addr.sun_path) - 1);
        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            return;
        }

        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        bridgeFd = fd;
        rxBuf.clear();
        txBuf.clear();
        bridgeNotifier = new QSocketNotifier(bridgeFd, QSocketNotifier::Read, this);
        connect(bridgeNotifier, &QSocketNotifier::activated, this, [this](int) { onBridgeReadable(); });
        bridgeWriteNotifier = new QSocketNotifier(bridgeFd, QSocketNotifier::Write, this);
        bridgeWriteNotifier->setEnabled(false);
        connect(bridgeWriteNotifier, &QSocketNotifier::activated, this, [this](int) { onBridgeWritable(); });
        fprintf(stderr, "sfos-geoclue-bridge: connected to %s\n", kSockPath);

        sendBridgeJson(QJsonObject{{"cmd", "refresh"}});
        if (trackingActive) {
            sendBridgeJson(QJsonObject{{"cmd", "start"}, {"interval_ms", updateIntervalMs}});
        }
    }

    void onBridgeReadable() {
        if (bridgeFd < 0) return;
        char tmp[4096];
        for (;;) {
            const ssize_t n = ::recv(bridgeFd, tmp, sizeof(tmp), 0);
            if (n > 0) {
                rxBuf.append(tmp, int(n));
            } else if (n == 0) {
                fprintf(stderr, "sfos-geoclue-bridge: host socket closed\n");
                closeBridgeSocket();
                return;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                closeBridgeSocket();
                return;
            }
        }

        while (rxBuf.size() >= 4) {
            const quint32 len = (quint32(uchar(rxBuf[0])) << 24)
                    | (quint32(uchar(rxBuf[1])) << 16)
                    | (quint32(uchar(rxBuf[2])) << 8)
                    | quint32(uchar(rxBuf[3]));
            if (len == 0 || len > 65536) {
                closeBridgeSocket();
                return;
            }
            if (rxBuf.size() < int(4 + len)) break;
            const QByteArray payload = rxBuf.mid(4, int(len));
            rxBuf.remove(0, int(4 + len));
            handleBridgePacket(payload);
        }
    }

    void syncTracking() {
        const bool want = totalActiveClients() > 0;
        const int nextInterval = computeMinIntervalMs();
        const bool intervalChanged = (nextInterval != updateIntervalMs);
        updateIntervalMs = nextInterval;

        if (want != trackingActive) {
            trackingActive = want;
            fprintf(stderr, "sfos-geoclue-bridge: tracking=%d interval=%dms\n", int(want), updateIntervalMs);
            if (want) {
                sendBridgeJson(QJsonObject{{"cmd", "start"}, {"interval_ms", updateIntervalMs}});
            } else {
                sendBridgeJson(QJsonObject{{"cmd", "stop"}});
            }
            emitStatusChanged(currentStatus());
        } else if (trackingActive && intervalChanged) {
            fprintf(stderr, "sfos-geoclue-bridge: interval=%dms\n", updateIntervalMs);
            sendBridgeJson(QJsonObject{{"cmd", "interval"}, {"ms", updateIntervalMs}});
        }
    }

    qint32 currentStatus() const {
        if (!hostEnabled) return 1; // GEOCLUE_STATUS_UNAVAILABLE
        if (lastFix.valid) return 3; // GEOCLUE_STATUS_AVAILABLE
        return trackingActive ? 2 : 3; // GEOCLUE_STATUS_ACQUIRING : AVAILABLE
    }

    void emitStatusChanged(qint32 status) {
        auto sig = QDBusMessage::createSignal(
                QString::fromLatin1(kProviderPath),
                QStringLiteral("org.freedesktop.Geoclue"),
                QStringLiteral("StatusChanged"));
        sig << status;
        bus.send(sig);
    }

    void emitProviderChanged(const QString &clientPath) {
        if (!clients.contains(clientPath)) return;
        auto sig = QDBusMessage::createSignal(
                clientPath,
                QStringLiteral("org.freedesktop.Geoclue.MasterClient"),
                QStringLiteral("PositionProviderChanged"));
        if (hostEnabled) {
            sig << QString::fromLatin1(kProviderName)
                << QString::fromLatin1(kProviderDesc)
                << QString::fromLatin1(kService)
                << QString::fromLatin1(kProviderPath);
        } else {
            sig << QString() << QString() << QString() << QString();
        }
        bus.send(sig);
    }

    void emitFixOnPath(const QString &objPath) {
        if (!lastFix.valid) return;
        if (lastFix.velFields != 0) {
            auto vel = QDBusMessage::createSignal(
                    objPath,
                    QStringLiteral("org.freedesktop.Geoclue.Velocity"),
                    QStringLiteral("VelocityChanged"));
            vel << lastFix.velFields << lastFix.timestamp << lastFix.speedKnots << lastFix.bearing << 0.0;
            bus.send(vel);
        }
        auto pos = QDBusMessage::createSignal(
                objPath,
                QStringLiteral("org.freedesktop.Geoclue.Position"),
                QStringLiteral("PositionChanged"));
        pos << lastFix.posFields << lastFix.timestamp << lastFix.lat << lastFix.lon << lastFix.alt
            << QVariant::fromValue(lastFix.accuracy);
        bus.send(pos);
    }

    void broadcastFix() {
        if (!lastFix.valid) return;
        emitFixOnPath(QString::fromLatin1(kProviderPath));
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (it->posStarted) emitFixOnPath(it.key());
        }
    }

    void handleBridgePacket(const QByteArray &raw) {
        const auto doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) return;
        const auto obj = doc.object();
        const QString evt = obj.value(QStringLiteral("evt")).toString();

        if (evt == QLatin1String("state")) {
            const bool en = obj.value(QStringLiteral("enabled")).toBool(true);
            const bool perm = obj.value(QStringLiteral("hasPerm")).toBool(false);
            const bool changed = !stateInitialized || (en != hostEnabled) || (perm != hostHasPerm);
            stateInitialized = true;
            hostEnabled = en;
            hostHasPerm = perm;
            if (!hostEnabled || (stateInitialized && !hostHasPerm)) {
                // Invalidate stale cached coordinates when host location is disabled or permission revoked.
                lastFix = Fix{};
            }
            if (changed) {
                emitStatusChanged(currentStatus());
                for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
                    if (it->posStarted) emitProviderChanged(it.key());
                }
            }
        } else if (evt == QLatin1String("fix")) {
            if (!hostEnabled) return;
            const double lat = obj.value(QStringLiteral("lat")).toDouble(qQNaN());
            const double lon = obj.value(QStringLiteral("lon")).toDouble(qQNaN());
            if (!std::isfinite(lat) || !std::isfinite(lon)) return;

            Fix f;
            f.valid = true;
            f.posFields = 1 | 2; // Latitude | Longitude
            f.lat = lat;
            f.lon = lon;
            if (obj.value(QStringLiteral("hasAlt")).toBool()) {
                f.posFields |= 4; // Altitude
                f.alt = obj.value(QStringLiteral("alt")).toDouble(0.0);
            }
            const double rawTimeSec = obj.value(QStringLiteral("timeSec")).toDouble(0.0);
            const qint64 sec64 = (std::isfinite(rawTimeSec) && rawTimeSec > 0.0)
                    ? (rawTimeSec >= double(INT_MAX) ? qint64(INT_MAX) : qint64(rawTimeSec))
                    : 0;
            f.timestamp = qint32(qBound<qint64>(0, sec64, INT_MAX));
            const bool sat = obj.value(QStringLiteral("satellite")).toBool(false);
            f.accuracy.level = sat ? 6 : 5; // Detailed (GPS) : Street (Network/Fused)
            f.accuracy.horizontal = obj.value(QStringLiteral("hasAcc")).toBool()
                    ? obj.value(QStringLiteral("hAcc")).toDouble(qQNaN()) : qQNaN();
            f.accuracy.vertical = obj.value(QStringLiteral("hasVAcc")).toBool()
                    ? obj.value(QStringLiteral("vAcc")).toDouble(qQNaN()) : qQNaN();
            if (obj.value(QStringLiteral("hasSpeed")).toBool()) {
                // GeoClue Velocity uses knots; QtPositioning converts knots * 1852 / 3600 -> m/s.
                f.velFields |= 1;
                f.speedKnots = obj.value(QStringLiteral("speedMps")).toDouble(0.0) * 3600.0 / 1852.0;
            }
            if (obj.value(QStringLiteral("hasBearing")).toBool()) {
                f.velFields |= 2;
                f.bearing = obj.value(QStringLiteral("bearing")).toDouble(0.0);
            }
            const bool first = !lastFix.valid;
            lastFix = f;
            if (first) emitStatusChanged(3);
            broadcastFix();
        }
    }

    void onOwnerUnregistered(const QString &owner) {
        watcher.removeWatchedService(owner);
        bool removedAny = false;
        for (auto it = clients.begin(); it != clients.end();) {
            if (it->owner == owner) {
                it = clients.erase(it);
                removedAny = true;
            } else {
                ++it;
            }
        }
        if (providerRefs.remove(owner) > 0) removedAny = true;
        providerIntervalsMs.remove(owner);
        if (removedAny) syncTracking();
    }

public:
    explicit SfosGeoclueBridge(QObject *parent = nullptr)
        : QDBusVirtualObject(parent),
          watcher(QString(), bus, QDBusServiceWatcher::WatchForUnregistration) {
        qDBusRegisterMetaType<GeoclueAccuracy>();
        connect(&watcher, &QDBusServiceWatcher::serviceUnregistered,
                this, [this](const QString &s) { onOwnerUnregistered(s); });
        connect(&reconnectTimer, &QTimer::timeout, this, [this] { tryConnectBridge(); });
        connect(&housekeepingTimer, &QTimer::timeout, this, [this] { sweepIdleUnstartedClients(); });
    }

    ~SfosGeoclueBridge() override {
        closeBridgeSocket();
    }

    bool start() {
        if (!bus.isConnected()) {
            fprintf(stderr, "sfos-geoclue-bridge: session D-Bus unavailable\n");
            return false;
        }
        if (!bus.registerVirtualObject(QStringLiteral("/org/freedesktop/Geoclue"),
                                       this, QDBusConnection::SubPath)) {
            fprintf(stderr, "sfos-geoclue-bridge: registerVirtualObject failed\n");
            return false;
        }
        if (!bus.registerService(QString::fromLatin1(kService))) {
            fprintf(stderr, "sfos-geoclue-bridge: registerService(%s) failed: %s\n",
                    kService, qPrintable(bus.lastError().message()));
            return false;
        }
        bus.registerService(QString::fromLatin1(kProvService));
        tryConnectBridge();
        reconnectTimer.start(1000);
        housekeepingTimer.start(30000);
        fprintf(stderr, "sfos-geoclue-bridge: active on session D-Bus as %s\n", kService);
        return true;
    }

    QString introspect(const QString &path) const override {
        static const QString posAndVelXml = QStringLiteral(
            "<interface name=\"org.freedesktop.Geoclue.Position\">"
            "  <method name=\"GetPosition\">"
            "    <arg name=\"fields\" type=\"i\" direction=\"out\"/>"
            "    <arg name=\"timestamp\" type=\"i\" direction=\"out\"/>"
            "    <arg name=\"latitude\" type=\"d\" direction=\"out\"/>"
            "    <arg name=\"longitude\" type=\"d\" direction=\"out\"/>"
            "    <arg name=\"altitude\" type=\"d\" direction=\"out\"/>"
            "    <arg name=\"accuracy\" type=\"(idd)\" direction=\"out\"/>"
            "  </method>"
            "  <signal name=\"PositionChanged\">"
            "    <arg name=\"fields\" type=\"i\"/><arg name=\"timestamp\" type=\"i\"/>"
            "    <arg name=\"latitude\" type=\"d\"/><arg name=\"longitude\" type=\"d\"/>"
            "    <arg name=\"altitude\" type=\"d\"/><arg name=\"accuracy\" type=\"(idd)\"/>"
            "  </signal>"
            "</interface>"
            "<interface name=\"org.freedesktop.Geoclue.Velocity\">"
            "  <method name=\"GetVelocity\">"
            "    <arg name=\"fields\" type=\"i\" direction=\"out\"/>"
            "    <arg name=\"timestamp\" type=\"i\" direction=\"out\"/>"
            "    <arg name=\"speed\" type=\"d\" direction=\"out\"/>"
            "    <arg name=\"direction\" type=\"d\" direction=\"out\"/>"
            "    <arg name=\"climb\" type=\"d\" direction=\"out\"/>"
            "  </method>"
            "  <signal name=\"VelocityChanged\">"
            "    <arg name=\"fields\" type=\"i\"/><arg name=\"timestamp\" type=\"i\"/>"
            "    <arg name=\"speed\" type=\"d\"/><arg name=\"direction\" type=\"d\"/>"
            "    <arg name=\"climb\" type=\"d\"/>"
            "  </signal>"
            "</interface>");

        if (path == QLatin1String(kMasterPath)) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"org.freedesktop.Geoclue.Master\">"
                "  <method name=\"Create\"><arg name=\"path\" type=\"o\" direction=\"out\"/></method>"
                "</interface>"
                "</node>");
        }
        if (path == QLatin1String(kProviderPath)) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"org.freedesktop.Geoclue\">"
                "  <method name=\"AddReference\"/>"
                "  <method name=\"RemoveReference\"/>"
                "  <method name=\"SetOptions\"><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
                "  <method name=\"GetStatus\"><arg name=\"status\" type=\"i\" direction=\"out\"/></method>"
                "  <method name=\"GetProviderInfo\">"
                "    <arg name=\"name\" type=\"s\" direction=\"out\"/>"
                "    <arg name=\"description\" type=\"s\" direction=\"out\"/>"
                "  </method>"
                "  <signal name=\"StatusChanged\"><arg name=\"status\" type=\"i\"/></signal>"
                "</interface>")
                + posAndVelXml
                + QStringLiteral("</node>");
        }
        return QStringLiteral(
            "<node>"
            "<interface name=\"org.freedesktop.Geoclue\">"
            "  <method name=\"AddReference\"/><method name=\"RemoveReference\"/>"
            "  <method name=\"SetOptions\"><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
            "  <method name=\"GetStatus\"><arg name=\"status\" type=\"i\" direction=\"out\"/></method>"
            "  <method name=\"GetProviderInfo\">"
            "    <arg name=\"name\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"description\" type=\"s\" direction=\"out\"/>"
            "  </method>"
            "  <signal name=\"StatusChanged\"><arg name=\"status\" type=\"i\"/></signal>"
            "</interface>"
            "<interface name=\"org.freedesktop.Geoclue.MasterClient\">"
            "  <method name=\"SetRequirements\">"
            "    <arg name=\"accuracyLevel\" type=\"i\" direction=\"in\"/>"
            "    <arg name=\"time\" type=\"i\" direction=\"in\"/>"
            "    <arg name=\"requireUpdates\" type=\"b\" direction=\"in\"/>"
            "    <arg name=\"allowedResources\" type=\"i\" direction=\"in\"/>"
            "  </method>"
            "  <method name=\"PositionStart\"/><method name=\"AddressStart\"/>"
            "  <method name=\"GetPositionProvider\">"
            "    <arg name=\"name\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"description\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"service\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"path\" type=\"s\" direction=\"out\"/>"
            "  </method>"
            "  <method name=\"GetAddressProvider\">"
            "    <arg name=\"name\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"description\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"service\" type=\"s\" direction=\"out\"/>"
            "    <arg name=\"path\" type=\"s\" direction=\"out\"/>"
            "  </method>"
            "  <signal name=\"PositionProviderChanged\">"
            "    <arg name=\"name\" type=\"s\"/><arg name=\"description\" type=\"s\"/>"
            "    <arg name=\"service\" type=\"s\"/><arg name=\"path\" type=\"s\"/>"
            "  </signal>"
            "</interface>")
            + posAndVelXml
            + QStringLiteral("</node>");
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString iface = msg.interface();
        const QString path = msg.path();
        const QString method = msg.member();
        const QString sender = msg.service();

        if (path == QLatin1String(kMasterPath)
                && (iface == QLatin1String("org.freedesktop.Geoclue.Master") || iface.isEmpty())
                && method == QLatin1String("Create")) {
            sweepIdleUnstartedClients();
            enforceOwnerClientCap(sender);
            const QString cpath = QStringLiteral("/org/freedesktop/Geoclue/Master/client%1").arg(nextClientId++);
            Client cl;
            cl.owner = sender;
            cl.path = cpath;
            cl.refs = 1;
            cl.explicitReferenced = false;
            cl.posStarted = false;
            cl.intervalMs = 0;
            cl.createdMs = QDateTime::currentMSecsSinceEpoch();
            clients.insert(cpath, cl);
            watchOwner(sender);
            auto reply = msg.createReply();
            reply << QVariant::fromValue(QDBusObjectPath(cpath));
            return conn.send(reply);
        }

        // Enforce strict per-client D-Bus sender isolation on every client object path.
        if (clients.contains(path) && clients[path].owner != sender) {
            return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                  QStringLiteral("GeoClue client owned by another D-Bus peer")));
        }

        if ((iface == QLatin1String("org.freedesktop.Geoclue.MasterClient") || iface.isEmpty())
                && clients.contains(path)) {
            auto &c = clients[path];
            if (method == QLatin1String("SetRequirements")) {
                if (msg.arguments().size() >= 2) {
                    const int reqTime = msg.arguments().at(1).toInt();
                    if (reqTime > 0 && c.intervalMs == 0) {
                        // GeoClue 1 MasterClient.SetRequirements `time` is in seconds (or ms if >= 500).
                        const int ms = (reqTime < 500) ? (reqTime * 1000) : reqTime;
                        c.intervalMs = clampIntervalMs(ms);
                        syncTracking();
                    }
                }
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == QLatin1String("PositionStart")) {
                c.posStarted = true;
                syncTracking();
                const bool ok = !msg.isReplyRequired() || conn.send(msg.createReply());
                QTimer::singleShot(0, this, [this, path] {
                    if (!clients.contains(path)) return;
                    emitProviderChanged(path);
                    if (hostEnabled && lastFix.valid) emitFixOnPath(path);
                });
                return ok;
            }
            if (method == QLatin1String("AddressStart")) {
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == QLatin1String("GetPositionProvider")) {
                auto reply = msg.createReply();
                if (hostEnabled) {
                    reply << QString::fromLatin1(kProviderName)
                          << QString::fromLatin1(kProviderDesc)
                          << QString::fromLatin1(kService)
                          << QString::fromLatin1(kProviderPath);
                } else {
                    reply << QString() << QString() << QString() << QString();
                }
                return conn.send(reply);
            }
            if (method == QLatin1String("GetAddressProvider")) {
                auto reply = msg.createReply();
                reply << QString() << QString() << QString() << QString();
                return conn.send(reply);
            }
        }

        if ((iface == QLatin1String("org.freedesktop.Geoclue") || iface.isEmpty())
                && (path == QLatin1String(kProviderPath) || clients.contains(path))) {
            if (method == QLatin1String("AddReference")) {
                watchOwner(sender);
                if (path == QLatin1String(kProviderPath)) {
                    providerRefs[sender] = providerRefs.value(sender) + 1;
                } else {
                    auto &c = clients[path];
                    c.refs++;
                    c.explicitReferenced = true;
                }
                syncTracking();
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == QLatin1String("RemoveReference")) {
                if (path == QLatin1String(kProviderPath)) {
                    const int n = providerRefs.value(sender) - 1;
                    if (n <= 0) {
                        providerRefs.remove(sender);
                        providerIntervalsMs.remove(sender);
                    } else {
                        providerRefs[sender] = n;
                    }
                } else if (clients.contains(path)) {
                    auto &c = clients[path];
                    c.refs--;
                    if (c.refs <= 0) {
                        clients.remove(path);
                    } else if (c.refs == 1) {
                        c.explicitReferenced = false;
                    }
                }
                if (!ownerStillHasResources(sender)) watcher.removeWatchedService(sender);
                syncTracking();
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == QLatin1String("SetOptions")) {
                if (!msg.arguments().isEmpty()) {
                    const QVariantMap map = unpackVariantMap(msg.arguments().first());
                    if (map.contains(QStringLiteral("UpdateInterval"))) {
                        const int iv = clampIntervalMs(map.value(QStringLiteral("UpdateInterval")).toInt());
                        if (path == QLatin1String(kProviderPath)) {
                            providerIntervalsMs[sender] = iv;
                        } else if (clients.contains(path)) {
                            clients[path].intervalMs = iv;
                        }
                        syncTracking();
                    }
                }
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == QLatin1String("GetStatus")) {
                auto reply = msg.createReply();
                reply << currentStatus();
                return conn.send(reply);
            }
            if (method == QLatin1String("GetProviderInfo")) {
                auto reply = msg.createReply();
                reply << QString::fromLatin1(kProviderName) << QString::fromLatin1(kProviderDesc);
                return conn.send(reply);
            }
        }

        if ((iface == QLatin1String("org.freedesktop.Geoclue.Position") || iface.isEmpty())
                && (path == QLatin1String(kProviderPath) || clients.contains(path))) {
            if (method == QLatin1String("GetPosition")) {
                auto reply = msg.createReply();
                if (hostEnabled && lastFix.valid) {
                    reply << lastFix.posFields << lastFix.timestamp
                          << lastFix.lat << lastFix.lon << lastFix.alt
                          << QVariant::fromValue(lastFix.accuracy);
                } else {
                    reply << qint32(0) << qint32(0) << 0.0 << 0.0 << 0.0
                          << QVariant::fromValue(GeoclueAccuracy{0, 0.0, 0.0});
                }
                return conn.send(reply);
            }
        }

        if ((iface == QLatin1String("org.freedesktop.Geoclue.Velocity") || iface.isEmpty())
                && (path == QLatin1String(kProviderPath) || clients.contains(path))) {
            if (method == QLatin1String("GetVelocity")) {
                auto reply = msg.createReply();
                if (hostEnabled && lastFix.valid && lastFix.velFields != 0) {
                    reply << lastFix.velFields << lastFix.timestamp
                          << lastFix.speedKnots << lastFix.bearing << 0.0;
                } else {
                    reply << qint32(0) << qint32(0) << 0.0 << 0.0 << 0.0;
                }
                return conn.send(reply);
            }
        }

        return false;
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    SfosGeoclueBridge bridge;
    if (!bridge.start()) return 1;
    return app.exec();
}
