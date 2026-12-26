#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
#include <QtCore/QSet>
#include <QtCore/QSocketNotifier>
#include <QtCore/QTimer>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusConnectionInterface>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusMetaType>
#include <QtDBus/QDBusObjectPath>
#include <QtDBus/QDBusPendingCall>
#include <QtDBus/QDBusPendingCallWatcher>
#include <QtDBus/QDBusReply>
#include <QtDBus/QDBusServiceWatcher>
#include <QtDBus/QDBusUnixFileDescriptor>
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusVirtualObject>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using Interfaces = QMap<QString, QVariantMap>;
using Objects    = QMap<QDBusObjectPath, Interfaces>;
Q_DECLARE_METATYPE(Interfaces)
Q_DECLARE_METATYPE(Objects)

static bool parseHostRespStatus(const QByteArray &raw, QString *errOut = nullptr) {
    const QString text = QString::fromUtf8(raw).trimmed();
    if (text.isEmpty()) {
        if (errOut) *errOut = QStringLiteral("Empty host response");
        return false;
    }
    if (text == QLatin1String("0") || text.startsWith(QStringLiteral("0 "))
        || text.compare(QStringLiteral("ok"), Qt::CaseInsensitive) == 0
        || text.startsWith(QStringLiteral("ok "), Qt::CaseInsensitive)) {
        return true;
    }
    if (errOut) {
        const int sp = text.indexOf(QLatin1Char(' '));
        *errOut = (sp > 0) ? text.mid(sp + 1).trimmed() : text;
    }
    return false;
}

class SfosBluezBridge final : public QDBusVirtualObject {
    using Devices = QMap<QString, QVariantMap>;

    static constexpr int kMaxTxQueueBytes    = 1024 * 1024;
    static constexpr int kMaxScannedDevices  = 128;
    static constexpr qint64 kScannedTtlMs    = 180000;

    QDBusConnection bus = QDBusConnection::systemBus();
    QDBusServiceWatcher watcher;
    QTimer reconnectTimer;
    QTimer stateFallbackTimer;
    QTimer netCmdTimer;
    QTimer scanEvictTimer;

    struct PendingNetCmd {
        QString respPath;
        bool targetOn = false;
        qint64 deadlineMs = 0;
        std::function<void(bool, const QString &)> callback;
    };
    QList<PendingNetCmd> pendingNetCmds;
    QMap<QString, uint> cachedCallerUids;
    qint64 lastRespSweepMs = 0;

    const QString omIface      = QStringLiteral("org.freedesktop.DBus.ObjectManager");
    const QString propsIface   = QStringLiteral("org.freedesktop.DBus.Properties");
    const QString adapterIface = QStringLiteral("org.bluez.Adapter1");
    const QString advMgrIface  = QStringLiteral("org.bluez.LEAdvertisingManager1");
    const QString gattMgrIface = QStringLiteral("org.bluez.GattManager1");
    const QString profMgrIface = QStringLiteral("org.bluez.ProfileManager1");
    const QString devIface     = QStringLiteral("org.bluez.Device1");
    const QString gattSvcIface = QStringLiteral("org.bluez.GattService1");
    const QString gattChrIface = QStringLiteral("org.bluez.GattCharacteristic1");
    const QString adapterPath  = QStringLiteral("/org/bluez/hci0");
    const QString bridgeDir    = QStringLiteral("/run/sfos-bridge");
    const Interfaces rootManagers{
        {QStringLiteral("org.bluez.AgentManager1"), {}},
        {QStringLiteral("org.bluez.ProfileManager1"), {}}
    };

    QVariantMap adapterProps;
    QString adapterAddr = QStringLiteral("02:00:00:00:00:00");
    QString adapterName = QStringLiteral("Sailfish Android Bluetooth");
    bool hasLe = true;
    bool discovering = false;
    QString discoveryOwner;
    QStringList discoveryUuids;

    Devices pairedDevices;
    Devices scannedDevices;
    QMap<QString, qint64> scannedLastSeenMs;
    struct RemoteGattChar { QString devPath, svcPath, svcUuid, chrUuid; };
    QMap<QString, QVariantMap> remoteGattSvcs;
    QMap<QString, RemoteGattChar> remoteGattChars;

    struct RegAdv     { QString owner, objPath, key; QJsonObject startReq; };
    struct RegGatt    { QString owner, objPath, key; QJsonObject setReq; };
    struct RegProfile { QString owner, objPath, uuid, role, name; bool listening = false; };
    QMap<QString, RegAdv> regAdvs;
    QMap<QString, RegGatt> regGatts;
    QMap<QString, RegProfile> regProfs;

    struct PendingRxFd {
        quint64 streamOffset = 0;
        int fd = -1;
    };

    int bridgeFd = -1;
    QSocketNotifier *bridgeNotifier = nullptr;
    QSocketNotifier *bridgeWriteNotifier = nullptr;
    QByteArray rxBuf;
    QByteArray txBuf;
    quint64 rxStreamOffset = 0;
    QList<PendingRxFd> rxFds;
    int nextReqId = 1;
    int netCmdSeq = 1;
    QMap<int, std::function<void(bool, QString, QString, int)>> pendingReqs;

    static void closeFdList(QList<int> &fds) {
        for (int fd : fds) {
            if (fd >= 0) ::close(fd);
        }
        fds.clear();
    }

    bool isAuthorizedMutator(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString sender = msg.service();
        if (sender.isEmpty()) return false;
        if (!cachedCallerUids.contains(sender)) {
            QDBusConnectionInterface *ifc = conn.interface();
            if (!ifc) return false;
            const QDBusReply<uint> uidRep = ifc->serviceUid(sender);
            if (!uidRep.isValid()) return false;
            cachedCallerUids.insert(sender, uidRep.value());
        }
        const uint uid = cachedCallerUids.value(sender, UINT_MAX);
        return uid == 0U || uid == 100000U;
    }

    static QString devPathForMac(const QString &base, const QString &mac) {
        return base + QStringLiteral("/dev_") + QString(mac).toUpper().replace(QLatin1Char(':'), QLatin1Char('_'));
    }

    static QString macFromDevPath(const QString &base, const QString &dp) {
        const QString pfx = base + QStringLiteral("/dev_");
        if (!dp.startsWith(pfx)) return {};
        QString mac = dp.mid(pfx.size());
        if (mac.contains(QLatin1Char('/'))) mac = mac.left(mac.indexOf(QLatin1Char('/')));
        return mac.replace(QLatin1Char('_'), QLatin1Char(':')).toUpper();
    }

    static QString extractObjPath(const QVariant &v) {
        if (v.canConvert<QDBusObjectPath>()) return v.value<QDBusObjectPath>().path();
        if (v.canConvert<QDBusVariant>()) return extractObjPath(v.value<QDBusVariant>().variant());
        return v.toString();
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
                    QString k; QDBusVariant val;
                    arg >> k >> val;
                    arg.endMapEntry();
                    out.insert(k, val.variant());
                }
                arg.endMap();
            }
        }
        return out;
    }

    static QByteArray unpackByteArray(const QVariant &v) {
        if (v.type() == QVariant::ByteArray) return v.toByteArray();
        if (v.canConvert<QDBusVariant>()) return unpackByteArray(v.value<QDBusVariant>().variant());
        if (v.canConvert<QDBusArgument>()) {
            QByteArray bytes;
            v.value<QDBusArgument>() >> bytes;
            return bytes;
        }
        return {};
    }

    QVariantMap advMgrProps() const {
        return {
            {"ActiveInstances", QVariant::fromValue(uchar(regAdvs.size()))},
            {"SupportedInstances", QVariant::fromValue(uchar(5))},
            {"SupportedIncludes", QStringList{}}
        };
    }

    QVariantMap mergedDeviceProps(const QString &dp) const {
        QVariantMap m;
        if (scannedDevices.contains(dp)) m = scannedDevices.value(dp);
        if (pairedDevices.contains(dp)) {
            const auto pm = pairedDevices.value(dp);
            for (auto it = pm.cbegin(); it != pm.cend(); ++it) m.insert(it.key(), it.value());
        }
        return m;
    }

    bool hasDevice(const QString &dp) const {
        return pairedDevices.contains(dp) || scannedDevices.contains(dp);
    }

    bool isScannedDeviceEvictable(const QString &dp) const {
        if (pairedDevices.contains(dp)) return false;
        const QVariantMap &dev = scannedDevices.value(dp);
        if (dev.value(QStringLiteral("Connected")).toBool()) return false;
        if (dev.value(QStringLiteral("Paired")).toBool()) return false;
        return true;
    }

    void removeScannedDevice(const QString &dp) {
        if (!scannedDevices.contains(dp)) return;
        clearRemoteGatt(dp);
        scannedDevices.remove(dp);
        scannedLastSeenMs.remove(dp);
        if (!pairedDevices.contains(dp)) {
            auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
            sig << QVariant::fromValue(QDBusObjectPath(dp)) << QStringList{devIface};
            bus.send(sig);
        }
    }

    void evictStaleScannedDevices(bool forceClearAllUnpaired = false) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        QStringList toEvict;
        for (auto it = scannedDevices.cbegin(); it != scannedDevices.cend(); ++it) {
            const QString &dp = it.key();
            if (!isScannedDeviceEvictable(dp)) continue;
            const qint64 seen = scannedLastSeenMs.value(dp, 0);
            if (forceClearAllUnpaired || (nowMs - seen) > kScannedTtlMs) {
                toEvict.append(dp);
            }
        }
        for (const QString &dp : toEvict) removeScannedDevice(dp);

        while (scannedDevices.size() > kMaxScannedDevices) {
            QString oldestDp;
            qint64 oldestMs = LLONG_MAX;
            for (auto it = scannedDevices.cbegin(); it != scannedDevices.cend(); ++it) {
                if (!isScannedDeviceEvictable(it.key())) continue;
                const qint64 seen = scannedLastSeenMs.value(it.key(), 0);
                if (seen < oldestMs) {
                    oldestMs = seen;
                    oldestDp = it.key();
                }
            }
            if (oldestDp.isEmpty()) break;
            removeScannedDevice(oldestDp);
        }
    }

    void watchOwner(const QString &owner) {
        if (!owner.isEmpty() && !watcher.watchedServices().contains(owner))
            watcher.addWatchedService(owner);
    }

    void onOwnerVanished(const QString &owner) {
        watcher.removeWatchedService(owner);
        cachedCallerUids.remove(owner);
        for (auto it = regAdvs.begin(); it != regAdvs.end(); ) {
            if (it->owner == owner) { sendBridge({{"cmd", "adv_stop"}, {"key", it->key}}); it = regAdvs.erase(it); }
            else ++it;
        }
        for (auto it = regGatts.begin(); it != regGatts.end(); ) {
            if (it->owner == owner) { sendBridge({{"cmd", "gatt_srv_clear"}, {"key", it->key}}); it = regGatts.erase(it); }
            else ++it;
        }
        for (auto it = regProfs.begin(); it != regProfs.end(); ) {
            if (it->owner == owner) {
                if (it->listening) sendBridge({{"cmd", "rfcomm_unlisten"}, {"uuid", it->uuid}});
                it = regProfs.erase(it);
            } else ++it;
        }
        if (discovering && discoveryOwner == owner) {
            discovering = false;
            discoveryOwner.clear();
            sendBridge({{"cmd", "scan_stop"}});
            updateAdapterProp(QStringLiteral("Discovering"), false);
        }
    }

    void ensureAdapterCreated(bool powered) {
        if (adapterProps.isEmpty()) {
            adapterProps = {
                {"Address", adapterAddr},
                {"AddressType", QStringLiteral("public")},
                {"Name", adapterName},
                {"Alias", adapterName},
                {"Class", uint(0x5a020c)},
                {"Powered", powered},
                {"Discoverable", false},
                {"DiscoverableTimeout", uint(180)},
                {"Pairable", true},
                {"PairableTimeout", uint(0)},
                {"Discovering", powered && discovering},
                {"UUIDs", QStringList{}}
            };
            Interfaces ifaces{{adapterIface, adapterProps}};
            if (hasLe) {
                ifaces.insert(advMgrIface, advMgrProps());
                ifaces.insert(gattMgrIface, QVariantMap{});
            }
            auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
            sig << QVariant::fromValue(QDBusObjectPath(adapterPath)) << QVariant::fromValue(ifaces);
            bus.send(sig);
        } else {
            const bool wasPowered = adapterProps.value(QStringLiteral("Powered")).toBool();
            updateAdapterProp(QStringLiteral("Address"), adapterAddr);
            updateAdapterProp(QStringLiteral("Name"), adapterName);
            updateAdapterProp(QStringLiteral("Alias"), adapterName);
            updateAdapterProp(QStringLiteral("Powered"), powered);
            if (wasPowered && !powered) {
                discovering = false;
                discoveryOwner.clear();
                updateAdapterProp(QStringLiteral("Discovering"), false);
                evictStaleScannedDevices(true);
            }
        }
    }

    void updateAdapterProp(const QString &key, const QVariant &val) {
        if (adapterProps.isEmpty() || adapterProps.value(key) == val) return;
        adapterProps[key] = val;
        auto sig = QDBusMessage::createSignal(adapterPath, propsIface, QStringLiteral("PropertiesChanged"));
        sig << adapterIface << QVariantMap{{key, val}} << QStringList{};
        bus.send(sig);
    }

    void sweepStaleRespFiles(qint64 nowMs) {
        if (nowMs - lastRespSweepMs < 15000) return;
        lastRespSweepMs = nowMs;
        QSet<QString> activePaths;
        for (const auto &p : pendingNetCmds) activePaths.insert(p.respPath);
        QDir dir(bridgeDir + QStringLiteral("/net_resp"));
        if (!dir.exists()) return;
        const QFileInfoList entries = dir.entryInfoList(QStringList{QStringLiteral("bt_*.res"), QStringLiteral("bt_*.tmp")},
                                                        QDir::Files | QDir::NoSymLinks);
        for (const QFileInfo &fi : entries) {
            const QString fp = fi.absoluteFilePath();
            if (activePaths.contains(fp)) continue;
            if (fi.lastModified().toMSecsSinceEpoch() + 30000 < nowMs) {
                QFile::remove(fp);
            }
        }
    }

    // Root radio power toggle via sfos-host-netd (async, non-blocking, works on Android 13-17)
    void setHostBluetoothPowerAsync(bool on, std::function<void(bool, const QString &)> cb) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        sweepStaleRespFiles(nowMs);

        const QString id = QStringLiteral("bt_%1_%2").arg(QCoreApplication::applicationPid()).arg(netCmdSeq++);
        const QString cmdDir = bridgeDir + QStringLiteral("/net_cmd");
        const QString respDir = bridgeDir + QStringLiteral("/net_resp");
        QDir().mkpath(cmdDir);
        QDir().mkpath(respDir);
        const QString respPath = respDir + QLatin1Char('/') + id + QStringLiteral(".res");
        QFile::remove(respPath);

        const QString tmp = cmdDir + QLatin1Char('/') + id + QStringLiteral(".tmp");
        const QString dst = cmdDir + QLatin1Char('/') + id + QStringLiteral(".cmd");
        QFile f(tmp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            if (cb) cb(false, QStringLiteral("Failed to stage Bluetooth power command"));
            return;
        }
        f.write(QStringLiteral("bt_power %1\n").arg(on ? 1 : 0).toUtf8());
        f.flush();
        f.close();
        if (!QFile::rename(tmp, dst)) {
            QFile::remove(tmp);
            if (cb) cb(false, QStringLiteral("Failed to submit Bluetooth power command"));
            return;
        }
        PendingNetCmd item;
        item.respPath = respPath;
        item.targetOn = on;
        item.deadlineMs = nowMs + 4000;
        item.callback = std::move(cb);
        pendingNetCmds.append(std::move(item));
        if (!netCmdTimer.isActive()) netCmdTimer.start(40);
    }

    void pollPendingNetCmds() {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (int i = 0; i < pendingNetCmds.size(); ) {
            const QString rp = pendingNetCmds[i].respPath;
            if (QFile::exists(rp)) {
                QFile rf(rp);
                QByteArray data;
                if (rf.open(QIODevice::ReadOnly)) data = rf.readAll();
                QFile::remove(rp);
                const bool on = pendingNetCmds[i].targetOn;
                auto fn = std::move(pendingNetCmds[i].callback);
                pendingNetCmds.removeAt(i);
                QString errMsg;
                const bool ok = parseHostRespStatus(data, &errMsg);
                if (ok) {
                    ensureAdapterCreated(on);
                    if (bridgeFd >= 0) sendBridge({{"cmd", "refresh"}});
                }
                if (fn) fn(ok, errMsg);
                continue;
            }
            if (now >= pendingNetCmds[i].deadlineMs) {
                QFile::remove(rp);
                auto fn = std::move(pendingNetCmds[i].callback);
                pendingNetCmds.removeAt(i);
                if (fn) fn(false, QStringLiteral("Host Bluetooth power command timed out"));
                continue;
            }
            ++i;
        }
        if (pendingNetCmds.isEmpty()) {
            netCmdTimer.stop();
            sweepStaleRespFiles(now);
        }
    }

    void pollNetStateFallback() {
        if (bridgeFd >= 0) return;
        QFile f(bridgeDir + QStringLiteral("/net_state.txt"));
        if (!f.open(QIODevice::ReadOnly)) {
            if (adapterProps.isEmpty()) ensureAdapterCreated(false);
            return;
        }
        const QByteArray raw = f.readAll();
        bool powered = false;
        for (const QByteArray &bl : raw.split('\n')) {
            if (bl.trimmed() == "BT_POWERED=1") powered = true;
        }
        ensureAdapterCreated(powered);
    }

    void replayHostRegistrations() {
        if (bridgeFd < 0) return;
        sendBridge({{"cmd", "refresh"}});
        for (auto it = regAdvs.cbegin(); it != regAdvs.cend(); ++it) {
            if (!it->startReq.isEmpty()) {
                sendBridgeReq(it->startReq, [](bool, QString, QString, int fd) {
                    if (fd >= 0) ::close(fd);
                });
            }
        }
        for (auto it = regGatts.cbegin(); it != regGatts.cend(); ++it) {
            if (!it->setReq.isEmpty()) {
                sendBridgeReq(it->setReq, [](bool, QString, QString, int fd) {
                    if (fd >= 0) ::close(fd);
                });
            }
        }
        for (auto it = regProfs.cbegin(); it != regProfs.cend(); ++it) {
            if (it->listening) {
                sendBridgeReq(QJsonObject{{"cmd", "rfcomm_listen"}, {"uuid", it->uuid}, {"name", it->name}},
                              [](bool, QString, QString, int fd) {
                    if (fd >= 0) ::close(fd);
                });
            }
        }
        if (discovering) {
            QJsonArray uuids;
            for (const QString &u : discoveryUuids) uuids.append(u);
            sendBridgeReq(QJsonObject{{"cmd", "scan_start"}, {"uuids", uuids}},
                          [this](bool ok, QString, QString, int fd) {
                if (fd >= 0) ::close(fd);
                if (!ok) {
                    discovering = false;
                    discoveryOwner.clear();
                    updateAdapterProp(QStringLiteral("Discovering"), false);
                }
            });
        }
    }

    void connectBridge() {
        if (bridgeFd >= 0) return;
        const QByteArray sp = (bridgeDir + QStringLiteral("/bt-bridge.sock")).toUtf8();
        struct sockaddr_un su{};
        if (sp.size() >= int(sizeof(su.sun_path))) return;
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        su.sun_family = AF_UNIX;
        std::memcpy(su.sun_path, sp.constData(), size_t(sp.size()) + 1);
        if (::connect(fd, reinterpret_cast<struct sockaddr *>(&su), sizeof(su)) != 0) {
            ::close(fd);
            return;
        }
        const int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        bridgeFd = fd;
        rxBuf.clear();
        txBuf.clear();
        rxStreamOffset = 0;
        bridgeNotifier = new QSocketNotifier(bridgeFd, QSocketNotifier::Read, this);
        connect(bridgeNotifier, &QSocketNotifier::activated, this, [this] { onBridgeReadable(); });
        bridgeWriteNotifier = new QSocketNotifier(bridgeFd, QSocketNotifier::Write, this);
        bridgeWriteNotifier->setEnabled(false);
        connect(bridgeWriteNotifier, &QSocketNotifier::activated, this, [this] { onBridgeWritable(); });
        fprintf(stderr, "sfos-bluez-bridge: connected to Android HostBluetooth (%s)\n", sp.constData());
        replayHostRegistrations();
    }

    void clearAllRemoteGattAndConnections() {
        for (auto it = remoteGattChars.begin(); it != remoteGattChars.end(); ) {
            auto rem = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
            rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattChrIface};
            bus.send(rem);
            it = remoteGattChars.erase(it);
        }
        for (auto it = remoteGattSvcs.begin(); it != remoteGattSvcs.end(); ) {
            auto rem = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
            rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattSvcIface};
            bus.send(rem);
            it = remoteGattSvcs.erase(it);
        }
        for (auto it = scannedDevices.begin(); it != scannedDevices.end(); ++it) {
            const bool wasConn = it.value().value(QStringLiteral("Connected")).toBool();
            const bool wasRes  = it.value().value(QStringLiteral("ServicesResolved")).toBool();
            if (wasConn || wasRes) {
                it.value()[QStringLiteral("Connected")] = false;
                it.value()[QStringLiteral("ServicesResolved")] = false;
                auto ch = QDBusMessage::createSignal(it.key(), propsIface, QStringLiteral("PropertiesChanged"));
                ch << devIface << QVariantMap{{"Connected", false}, {"ServicesResolved", false}} << QStringList{};
                bus.send(ch);
            }
        }
        for (auto it = pairedDevices.begin(); it != pairedDevices.end(); ++it) {
            const bool wasConn = it.value().value(QStringLiteral("Connected")).toBool();
            const bool wasRes  = it.value().value(QStringLiteral("ServicesResolved")).toBool();
            if (wasConn || wasRes) {
                it.value()[QStringLiteral("Connected")] = false;
                it.value()[QStringLiteral("ServicesResolved")] = false;
                auto ch = QDBusMessage::createSignal(it.key(), propsIface, QStringLiteral("PropertiesChanged"));
                ch << devIface << QVariantMap{{"Connected", false}, {"ServicesResolved", false}} << QStringList{};
                bus.send(ch);
            }
        }
    }

    void closeBridge() {
        const bool wasOpen = (bridgeFd >= 0);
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
        for (const auto &entry : rxFds) {
            if (entry.fd >= 0) ::close(entry.fd);
        }
        rxFds.clear();
        rxBuf.clear();
        txBuf.clear();
        rxStreamOffset = 0;

        if (wasOpen) {
            clearAllRemoteGattAndConnections();
        }

        const auto pending = pendingReqs;
        pendingReqs.clear();
        for (const auto &cb : pending) cb(false, QStringLiteral("Android BT bridge disconnected"), {}, -1);
    }

    void onBridgeWritable() {
        if (bridgeFd < 0) return;
        while (!txBuf.isEmpty()) {
            const ssize_t n = ::send(bridgeFd, txBuf.constData(), size_t(txBuf.size()), MSG_NOSIGNAL);
            if (n > 0) {
                txBuf.remove(0, int(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                closeBridge();
                return;
            }
        }
        if (txBuf.isEmpty() && bridgeWriteNotifier) {
            bridgeWriteNotifier->setEnabled(false);
        }
    }

    bool sendBridge(const QJsonObject &obj) {
        if (bridgeFd < 0) connectBridge();
        if (bridgeFd < 0) return false;
        const QByteArray body = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        QByteArray pkt;
        pkt.reserve(4 + body.size());
        const quint32 len = quint32(body.size());
        pkt.append(char((len >> 24) & 0xff));
        pkt.append(char((len >> 16) & 0xff));
        pkt.append(char((len >> 8) & 0xff));
        pkt.append(char(len & 0xff));
        pkt.append(body);

        if (txBuf.size() + pkt.size() > kMaxTxQueueBytes) {
            // Exceeded outbound buffer cap: close immediately rather than corrupting length-prefixed framing!
            closeBridge();
            return false;
        }
        if (!txBuf.isEmpty()) {
            txBuf.append(pkt);
            if (bridgeWriteNotifier) bridgeWriteNotifier->setEnabled(true);
            return true;
        }

        int sent = 0;
        while (sent < pkt.size()) {
            const ssize_t n = ::send(bridgeFd, pkt.constData() + sent, size_t(pkt.size() - sent), MSG_NOSIGNAL);
            if (n > 0) {
                sent += int(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                txBuf.append(pkt.constData() + sent, pkt.size() - sent);
                if (bridgeWriteNotifier) bridgeWriteNotifier->setEnabled(true);
                return true;
            } else {
                closeBridge();
                return false;
            }
        }
        return true;
    }

    int sendBridgeReq(QJsonObject obj, std::function<void(bool, QString, QString, int)> cb) {
        const int id = nextReqId++;
        if (nextReqId <= 0) nextReqId = 1;
        obj.insert(QStringLiteral("id"), id);
        if (!sendBridge(obj)) {
            cb(false, QStringLiteral("Android Bluetooth app bridge not connected (open Sailfish OS app)"), {}, -1);
            return -1;
        }
        pendingReqs[id] = std::move(cb);
        QTimer::singleShot(15000, this, [this, id] {
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(false, QStringLiteral("Bluetooth bridge request timed out"), {}, -1);
            }
        });
        return id;
    }

    void onBridgeReadable() {
        while (bridgeFd >= 0) {
            char data[16384];
            char ctrl[CMSG_SPACE(sizeof(int) * 8)]{};
            struct iovec iov{data, sizeof(data)};
            struct msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = ctrl;
            msg.msg_controllen = sizeof(ctrl);
            const ssize_t n = ::recvmsg(bridgeFd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                closeBridge();
                return;
            }
            if (n == 0) {
                closeBridge();
                return;
            }

            QList<int> chunkFds;
            for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                    const int cnt = int((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                    const int *fds = reinterpret_cast<const int *>(CMSG_DATA(cm));
                    for (int i = 0; i < cnt; ++i) {
                        if (fds[i] >= 0) chunkFds.append(fds[i]);
                    }
                }
            }
            if (msg.msg_flags & MSG_CTRUNC) {
                fprintf(stderr, "sfos-bluez-bridge: SCM_RIGHTS ancillary data truncated (MSG_CTRUNC), resetting bridge\n");
                closeFdList(chunkFds);
                closeBridge();
                return;
            }

            const quint64 chunkStartOffset = rxStreamOffset + quint64(rxBuf.size());
            for (int fd : chunkFds) {
                rxFds.append(PendingRxFd{chunkStartOffset, fd});
            }
            rxBuf.append(data, int(n));

            while (rxBuf.size() >= 4) {
                const quint32 len = (quint32(uchar(rxBuf.at(0))) << 24)
                                  | (quint32(uchar(rxBuf.at(1))) << 16)
                                  | (quint32(uchar(rxBuf.at(2))) << 8)
                                  | quint32(uchar(rxBuf.at(3)));
                if (len == 0 || len > 512 * 1024) {
                    closeBridge();
                    return;
                }
                const int pktWireLen = 4 + int(len);
                if (rxBuf.size() < pktWireLen) break;

                const quint64 pktEndOffset = rxStreamOffset + quint64(pktWireLen);
                QList<int> pktFds;
                while (!rxFds.isEmpty() && rxFds.first().streamOffset < pktEndOffset) {
                    pktFds.append(rxFds.takeFirst().fd);
                }

                const QByteArray payload = rxBuf.mid(4, int(len));
                rxBuf.remove(0, pktWireLen);
                rxStreamOffset = pktEndOffset;

                const auto doc = QJsonDocument::fromJson(payload);
                if (doc.isObject()) {
                    handleBridgeEvent(doc.object(), pktFds);
                }
                // Guarantee zero leaked/desynced FDs if packet had extra FDs or invalid JSON.
                closeFdList(pktFds);
            }
        }
    }

    void setPairedDevices(const Devices &next) {
        for (const QString &k : pairedDevices.keys()) {
            if (!next.contains(k) && !scannedDevices.contains(k)) {
                clearRemoteGatt(k);
                auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
                sig << QVariant::fromValue(QDBusObjectPath(k)) << QStringList{devIface};
                bus.send(sig);
            }
        }
        for (auto it = next.cbegin(); it != next.cend(); ++it) {
            if (!pairedDevices.contains(it.key()) && !scannedDevices.contains(it.key())) {
                auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
                sig << QVariant::fromValue(QDBusObjectPath(it.key()))
                    << QVariant::fromValue(Interfaces{{devIface, it.value()}});
                bus.send(sig);
            } else if (pairedDevices.value(it.key()) != it.value()) {
                auto sig = QDBusMessage::createSignal(it.key(), propsIface, QStringLiteral("PropertiesChanged"));
                sig << devIface << it.value() << QStringList{};
                bus.send(sig);
            }
        }
        pairedDevices = next;
    }

    void handleBridgeEvent(const QJsonObject &ev, QList<int> &pktFds) {
        const QString type = ev.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("adapter")) {
            const QString addr = ev.value(QStringLiteral("address")).toString().toUpper();
            if (!addr.isEmpty()) adapterAddr = addr;
            const QString name = ev.value(QStringLiteral("name")).toString();
            if (!name.isEmpty()) adapterName = name;
            hasLe = ev.value(QStringLiteral("le")).toBool(true);
            ensureAdapterCreated(ev.value(QStringLiteral("powered")).toBool(false));

            Devices nextBonded;
            for (const auto &v : ev.value(QStringLiteral("bonded")).toArray()) {
                const QJsonObject o = v.toObject();
                const QString mac = o.value(QStringLiteral("addr")).toString().toUpper();
                if (mac.isEmpty()) continue;
                const QString dp = devPathForMac(adapterPath, mac);
                const QString nm = o.value(QStringLiteral("name")).toString(mac);
                nextBonded[dp] = {
                    {"Address", mac},
                    {"Name", nm},
                    {"Alias", nm},
                    {"Class", uint(o.value(QStringLiteral("cls")).toInt(0))},
                    {"Adapter", QVariant::fromValue(QDBusObjectPath(adapterPath))},
                    {"Paired", true},
                    {"Trusted", true},
                    {"Blocked", false},
                    {"Connected", o.value(QStringLiteral("connected")).toBool(false)},
                    {"ServicesResolved", false}
                };
            }
            setPairedDevices(nextBonded);
            return;
        }
        if (type == QLatin1String("reply")) {
            const int id = ev.value(QStringLiteral("id")).toInt(-1);
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(ev.value(QStringLiteral("ok")).toBool(),
                   ev.value(QStringLiteral("error")).toString(),
                   ev.value(QStringLiteral("data")).toString(),
                   -1);
            }
            return;
        }
        if (type == QLatin1String("rfcomm_out")) {
            const int id = ev.value(QStringLiteral("id")).toInt(-1);
            const int fd = pktFds.isEmpty() ? -1 : pktFds.takeFirst();
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(ev.value(QStringLiteral("ok")).toBool() && fd >= 0,
                   ev.value(QStringLiteral("error")).toString(),
                   ev.value(QStringLiteral("addr")).toString(),
                   fd);
            } else if (fd >= 0) {
                ::close(fd);
            }
            return;
        }
        if (type == QLatin1String("rfcomm_in")) {
            const int fd = pktFds.isEmpty() ? -1 : pktFds.takeFirst();
            if (fd < 0) return;
            const QString uuid = ev.value(QStringLiteral("uuid")).toString().toLower();
            const QString addr = ev.value(QStringLiteral("addr")).toString().toUpper();
            const QString dp = ensurePeer(addr);
            for (const auto &p : regProfs) {
                if (p.uuid == uuid && p.role != QLatin1String("client")) {
                    deliverNewConnection(p, dp, fd);
                    break;
                }
            }
            ::close(fd);
            return;
        }
        if (type == QLatin1String("scan")) {
            const QString addr = ev.value(QStringLiteral("addr")).toString().toUpper();
            if (addr.isEmpty()) return;
            const QString dp = devPathForMac(adapterPath, addr);
            const bool isNew = !hasDevice(dp);
            QVariantMap dev = scannedDevices.value(dp);
            dev[QStringLiteral("Address")] = addr;
            const QString nm = ev.value(QStringLiteral("name")).toString();
            if (!nm.isEmpty()) {
                dev[QStringLiteral("Name")] = nm;
                dev[QStringLiteral("Alias")] = nm;
            } else if (!dev.contains(QStringLiteral("Alias"))) {
                dev[QStringLiteral("Alias")] = addr;
            }
            dev[QStringLiteral("Adapter")] = QVariant::fromValue(QDBusObjectPath(adapterPath));
            if (ev.contains(QStringLiteral("cls"))) dev[QStringLiteral("Class")] = uint(ev.value(QStringLiteral("cls")).toInt(0));
            if (ev.contains(QStringLiteral("rssi"))) dev[QStringLiteral("RSSI")] = qint16(ev.value(QStringLiteral("rssi")).toInt(-65));
            if (!dev.contains(QStringLiteral("Paired"))) dev[QStringLiteral("Paired")] = false;
            if (!dev.contains(QStringLiteral("Trusted"))) dev[QStringLiteral("Trusted")] = false;
            if (!dev.contains(QStringLiteral("Blocked"))) dev[QStringLiteral("Blocked")] = false;
            if (!dev.contains(QStringLiteral("Connected"))) dev[QStringLiteral("Connected")] = false;
            if (!dev.contains(QStringLiteral("ServicesResolved"))) dev[QStringLiteral("ServicesResolved")] = false;
            QVariantMap sd;
            const QJsonObject sdObj = ev.value(QStringLiteral("serviceData")).toObject();
            for (auto it = sdObj.constBegin(); it != sdObj.constEnd(); ++it)
                sd.insert(it.key().toLower(), QByteArray::fromBase64(it.value().toString().toLatin1()));
            dev[QStringLiteral("ServiceData")] = sd;
            scannedDevices[dp] = dev;
            scannedLastSeenMs[dp] = QDateTime::currentMSecsSinceEpoch();

            if (isNew) {
                auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
                sig << QVariant::fromValue(QDBusObjectPath(dp))
                    << QVariant::fromValue(Interfaces{{devIface, mergedDeviceProps(dp)}});
                bus.send(sig);
            } else {
                auto sig = QDBusMessage::createSignal(dp, propsIface, QStringLiteral("PropertiesChanged"));
                sig << devIface << dev << QStringList{};
                bus.send(sig);
            }
            evictStaleScannedDevices(false);
            return;
        }
        if (type == QLatin1String("gatt_conn")) {
            const QString addr = ev.value(QStringLiteral("addr")).toString().toUpper();
            const QString dp = devPathForMac(adapterPath, addr);
            const bool connected = ev.value(QStringLiteral("connected")).toBool();
            clearRemoteGatt(dp);
            if (connected) {
                int sIdx = 1;
                for (const auto &sv : ev.value(QStringLiteral("services")).toArray()) {
                    const QJsonObject sObj = sv.toObject();
                    const QString su = sObj.value(QStringLiteral("uuid")).toString().toLower();
                    const QString sp = QStringLiteral("%1/service%2").arg(dp).arg(sIdx++, 4, 16, QLatin1Char('0'));
                    QVariantMap sProps{
                        {"UUID", su}, {"Primary", true},
                        {"Device", QVariant::fromValue(QDBusObjectPath(dp))}
                    };
                    remoteGattSvcs[sp] = sProps;
                    auto sAdd = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
                    sAdd << QVariant::fromValue(QDBusObjectPath(sp)) << QVariant::fromValue(Interfaces{{gattSvcIface, sProps}});
                    bus.send(sAdd);
                    int cIdx = 1;
                    for (const auto &cv : sObj.value(QStringLiteral("chars")).toArray()) {
                        const QString cu = cv.toString().toLower();
                        const QString cp = QStringLiteral("%1/char%2").arg(sp).arg(cIdx++, 4, 16, QLatin1Char('0'));
                        remoteGattChars[cp] = {dp, sp, su, cu};
                        QVariantMap cProps{
                            {"UUID", cu},
                            {"Service", QVariant::fromValue(QDBusObjectPath(sp))},
                            {"Flags", QStringList{QStringLiteral("read"), QStringLiteral("write")}}
                        };
                        auto cAdd = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
                        cAdd << QVariant::fromValue(QDBusObjectPath(cp)) << QVariant::fromValue(Interfaces{{gattChrIface, cProps}});
                        bus.send(cAdd);
                    }
                }
            }
            if (scannedDevices.contains(dp)) {
                scannedDevices[dp][QStringLiteral("Connected")] = connected;
                scannedDevices[dp][QStringLiteral("ServicesResolved")] = connected;
                scannedLastSeenMs[dp] = QDateTime::currentMSecsSinceEpoch();
            }
            if (pairedDevices.contains(dp)) {
                pairedDevices[dp][QStringLiteral("Connected")] = connected;
                pairedDevices[dp][QStringLiteral("ServicesResolved")] = connected;
            }
            if (hasDevice(dp)) {
                auto ch = QDBusMessage::createSignal(dp, propsIface, QStringLiteral("PropertiesChanged"));
                ch << devIface << QVariantMap{{"Connected", connected}, {"ServicesResolved", connected}} << QStringList{};
                bus.send(ch);
            }
        }
    }

    void clearRemoteGatt(const QString &dp) {
        for (auto it = remoteGattChars.begin(); it != remoteGattChars.end(); ) {
            if (it->devPath == dp) {
                auto rem = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
                rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattChrIface};
                bus.send(rem);
                it = remoteGattChars.erase(it);
            } else ++it;
        }
        for (auto it = remoteGattSvcs.begin(); it != remoteGattSvcs.end(); ) {
            if (it.key().startsWith(dp + QLatin1Char('/'))) {
                auto rem = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
                rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattSvcIface};
                bus.send(rem);
                it = remoteGattSvcs.erase(it);
            } else ++it;
        }
    }

    QString ensurePeer(const QString &mac) {
        const QString up = mac.toUpper();
        const QString dp = devPathForMac(adapterPath, up);
        if (!hasDevice(dp)) {
            QVariantMap dev{
                {"Address", up}, {"Name", up}, {"Alias", up},
                {"Adapter", QVariant::fromValue(QDBusObjectPath(adapterPath))},
                {"Paired", false}, {"Trusted", false}, {"Blocked", false},
                {"Connected", false}, {"ServicesResolved", false}
            };
            scannedDevices[dp] = dev;
            scannedLastSeenMs[dp] = QDateTime::currentMSecsSinceEpoch();
            auto added = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesAdded"));
            added << QVariant::fromValue(QDBusObjectPath(dp)) << QVariant::fromValue(Interfaces{{devIface, dev}});
            bus.send(added);
            evictStaleScannedDevices(false);
        } else if (scannedDevices.contains(dp)) {
            scannedLastSeenMs[dp] = QDateTime::currentMSecsSinceEpoch();
        }
        return dp;
    }

    void deliverNewConnection(const RegProfile &prof, const QString &dp, int fd) {
        QDBusUnixFileDescriptor dbusFd(fd);
        if (!dbusFd.isValid()) return;
        auto call = QDBusMessage::createMethodCall(prof.owner, prof.objPath, QStringLiteral("org.bluez.Profile1"), QStringLiteral("NewConnection"));
        call << QVariant::fromValue(QDBusObjectPath(dp)) << QVariant::fromValue(dbusFd) << QVariantMap{};
        bus.asyncCall(call, 10000);
    }

    void handleRegisterAdvertisement(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString owner = msg.service();
        const QString advPath = extractObjPath(msg.arguments().at(0));
        const QString key = owner + QLatin1Char('|') + advPath;
        msg.setDelayedReply(true);
        watchOwner(owner);
        auto getProps = QDBusMessage::createMethodCall(owner, advPath, propsIface, QStringLiteral("GetAll"));
        getProps << QStringLiteral("org.bluez.LEAdvertisement1");
        auto *w = new QDBusPendingCallWatcher(conn.asyncCall(getProps, 5000), this);
        QDBusMessage pendingMsg = msg;
        QDBusConnection c = conn;
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, owner, advPath, key, pendingMsg, c](QDBusPendingCallWatcher *) {
            w->deleteLater();
            const auto rep = w->reply();
            if (rep.type() != QDBusMessage::ReplyMessage || rep.arguments().isEmpty()) {
                c.send(pendingMsg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("Could not read LEAdvertisement1")));
                return;
            }
            const QVariantMap advProps = unpackVariantMap(rep.arguments().first());
            const QVariantMap sdMap = unpackVariantMap(advProps.value(QStringLiteral("ServiceData")));
            QJsonObject sdJson;
            for (auto it = sdMap.cbegin(); it != sdMap.cend(); ++it)
                sdJson.insert(it.key().toLower(), QString::fromLatin1(unpackByteArray(it.value()).toBase64()));
            QJsonArray suJson;
            for (const QString &u : advProps.value(QStringLiteral("ServiceUUIDs")).toStringList()) suJson.append(u.toLower());
            QJsonObject req{
                {"cmd", "adv_start"}, {"key", key},
                {"connectable", advProps.value(QStringLiteral("Type")).toString() != QLatin1String("broadcast")},
                {"serviceData", sdJson}, {"serviceUuids", suJson}
            };
            sendBridgeReq(req, [this, owner, advPath, key, req, pendingMsg, c](bool ok, QString err, QString, int fd) {
                if (fd >= 0) ::close(fd);
                if (ok) {
                    regAdvs[key] = {owner, advPath, key, req};
                    c.send(pendingMsg.createReply());
                } else {
                    c.send(pendingMsg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                }
            });
        });
    }

    void handleRegisterApplication(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString owner = msg.service();
        const QString appPath = extractObjPath(msg.arguments().at(0));
        const QString key = owner + QLatin1Char('|') + appPath;
        msg.setDelayedReply(true);
        watchOwner(owner);
        auto getObjs = QDBusMessage::createMethodCall(owner, appPath, omIface, QStringLiteral("GetManagedObjects"));
        auto *w = new QDBusPendingCallWatcher(conn.asyncCall(getObjs, 5000), this);
        QDBusMessage pendingMsg = msg;
        QDBusConnection c = conn;
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, owner, appPath, key, pendingMsg, c](QDBusPendingCallWatcher *) {
            w->deleteLater();
            const auto rep = w->reply();
            if (rep.type() != QDBusMessage::ReplyMessage || rep.arguments().isEmpty()) {
                c.send(pendingMsg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("Could not read GATT app")));
                return;
            }
            Objects objs;
            if (rep.arguments().first().canConvert<QDBusArgument>())
                rep.arguments().first().value<QDBusArgument>() >> objs;
            QJsonArray svcArr;
            for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
                if (!it.value().contains(gattSvcIface)) continue;
                const auto sp = it.value().value(gattSvcIface);
                QJsonArray cArr;
                for (auto cit = objs.cbegin(); cit != objs.cend(); ++cit) {
                    if (!cit.value().contains(gattChrIface)) continue;
                    const auto cp = cit.value().value(gattChrIface);
                    if (extractObjPath(cp.value(QStringLiteral("Service"))) == it.key().path()) {
                        cArr.append(QJsonObject{{"uuid", cp.value(QStringLiteral("UUID")).toString().toLower()}, {"value", ""}});
                    }
                }
                svcArr.append(QJsonObject{{"uuid", sp.value(QStringLiteral("UUID")).toString().toLower()},
                                          {"primary", sp.value(QStringLiteral("Primary"), true).toBool()},
                                          {"chars", cArr}});
            }
            const QJsonObject req{{"cmd", "gatt_srv_set"}, {"key", key}, {"services", svcArr}};
            sendBridgeReq(req,
                [this, owner, appPath, key, req, pendingMsg, c](bool ok, QString err, QString, int fd) {
                    if (fd >= 0) ::close(fd);
                    if (ok) {
                        regGatts[key] = {owner, appPath, key, req};
                        c.send(pendingMsg.createReply());
                    } else {
                        c.send(pendingMsg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                    }
                });
        });
    }

public:
    ~SfosBluezBridge() override { closeBridge(); }

    bool start() {
        qDBusRegisterMetaType<Interfaces>();
        qDBusRegisterMetaType<Objects>();
        if (!bus.isConnected()) {
            fprintf(stderr, "sfos-bluez-bridge: system bus unavailable\n");
            return false;
        }
        watcher.setConnection(bus);
        watcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(&watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &s) { onOwnerVanished(s); });
        connect(&reconnectTimer, &QTimer::timeout, this, [this] { if (bridgeFd < 0) connectBridge(); });
        connect(&stateFallbackTimer, &QTimer::timeout, this, [this] { pollNetStateFallback(); });
        connect(&netCmdTimer, &QTimer::timeout, this, [this] { pollPendingNetCmds(); });
        connect(&scanEvictTimer, &QTimer::timeout, this, [this] { evictStaleScannedDevices(false); });

        sweepStaleRespFiles(QDateTime::currentMSecsSinceEpoch());
        pollNetStateFallback();
        connectBridge();
        if (!bus.registerVirtualObject(QStringLiteral("/"), this, QDBusConnection::SubPath)) return false;
        if (!bus.registerService(QStringLiteral("org.bluez"))) {
            fprintf(stderr, "sfos-bluez-bridge: registerService(org.bluez) failed: %s\n",
                    qPrintable(bus.lastError().message()));
            return false;
        }
        reconnectTimer.start(1500);
        stateFallbackTimer.start(2000);
        scanEvictTimer.start(30000);
        fprintf(stderr, "sfos-bluez-bridge: active on system D-Bus as org.bluez\n");
        return true;
    }

    QString introspect(const QString &mp) const override {
        static const QString propsXml = QStringLiteral(
            "<interface name=\"org.freedesktop.DBus.Properties\">"
            "<method name=\"Get\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"name\" type=\"s\" direction=\"in\"/><arg name=\"value\" type=\"v\" direction=\"out\"/></method>"
            "<method name=\"GetAll\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"properties\" type=\"a{sv}\" direction=\"out\"/></method>"
            "<method name=\"Set\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"name\" type=\"s\" direction=\"in\"/><arg name=\"value\" type=\"v\" direction=\"in\"/></method>"
            "</interface>");
        if (mp == QLatin1String("/")) {
            return QStringLiteral(
                "<interface name=\"org.freedesktop.DBus.ObjectManager\">"
                "<method name=\"GetManagedObjects\"><arg name=\"objects\" type=\"a{oa{sa{sv}}}\" direction=\"out\"/></method>"
                "</interface><node name=\"org\"/>");
        }
        if (mp == QLatin1String("/org")) return QStringLiteral("<node name=\"bluez\"/>");
        if (mp == QLatin1String("/org/bluez")) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.AgentManager1\"/>"
                "<interface name=\"org.bluez.ProfileManager1\"/>"
                "<node name=\"hci0\"/>");
        }
        if (mp == adapterPath) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.Adapter1\">"
                "<method name=\"StartDiscovery\"/><method name=\"StopDiscovery\"/>"
                "<method name=\"SetDiscoveryFilter\"><arg type=\"a{sv}\" direction=\"in\"/></method>"
                "<method name=\"RemoveDevice\"><arg type=\"o\" direction=\"in\"/></method>"
                "</interface>"
                "<interface name=\"org.bluez.LEAdvertisingManager1\"/>"
                "<interface name=\"org.bluez.GattManager1\"/>");
        }
        return propsXml;
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString mp = msg.path(), iface = msg.interface(), member = msg.member();

        if (iface == QLatin1String("org.freedesktop.DBus.Introspectable") && member == QLatin1String("Introspect")) {
            const QString xml = QStringLiteral("<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
                                               "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n<node>\n")
                              + introspect(mp) + QStringLiteral("\n</node>\n");
            return conn.send(msg.createReply(xml));
        }

        if (mp == QLatin1String("/") && iface == omIface && member == QLatin1String("GetManagedObjects")) {
            Objects objects{{QDBusObjectPath(QStringLiteral("/org/bluez")), rootManagers}};
            if (!adapterProps.isEmpty()) {
                Interfaces adIfaces{{adapterIface, adapterProps}};
                if (hasLe) {
                    adIfaces.insert(advMgrIface, advMgrProps());
                    adIfaces.insert(gattMgrIface, QVariantMap{});
                }
                objects[QDBusObjectPath(adapterPath)] = adIfaces;
            }
            QSet<QString> allDevs;
            for (const auto &k : pairedDevices.keys()) allDevs.insert(k);
            for (const auto &k : scannedDevices.keys()) allDevs.insert(k);
            for (const auto &dp : allDevs)
                objects[QDBusObjectPath(dp)] = Interfaces{{devIface, mergedDeviceProps(dp)}};
            for (auto it = remoteGattSvcs.cbegin(); it != remoteGattSvcs.cend(); ++it)
                objects[QDBusObjectPath(it.key())] = Interfaces{{gattSvcIface, it.value()}};
            for (auto it = remoteGattChars.cbegin(); it != remoteGattChars.cend(); ++it) {
                objects[QDBusObjectPath(it.key())] = Interfaces{{gattChrIface, {
                    {"UUID", it->chrUuid},
                    {"Service", QVariant::fromValue(QDBusObjectPath(it->svcPath))},
                    {"Flags", QStringList{QStringLiteral("read"), QStringLiteral("write")}}
                }}};
            }
            return conn.send(msg.createReply(QVariant::fromValue(objects)));
        }

        if (mp == QLatin1String("/org/bluez")) {
            if (iface == propsIface && member == QLatin1String("GetAll")) return conn.send(msg.createReply(QVariantMap()));
            if (!isAuthorizedMutator(msg, conn)) {
                return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.NotAuthorized"),
                                                      QStringLiteral("Not authorized")));
            }
            if (iface == profMgrIface && member == QLatin1String("RegisterProfile") && msg.arguments().size() >= 3) {
                const QString owner = msg.service();
                const QString profPath = extractObjPath(msg.arguments().at(0));
                const QString uuid = msg.arguments().at(1).toString().toLower();
                const QVariantMap opts = unpackVariantMap(msg.arguments().at(2));
                const QString role = opts.value(QStringLiteral("Role")).toString().toLower();
                const QString name = opts.value(QStringLiteral("Name"), QStringLiteral("Sailfish")).toString();
                const QString key = owner + QLatin1Char('|') + profPath;
                watchOwner(owner);
                if (role == QLatin1String("client")) {
                    regProfs[key] = {owner, profPath, uuid, role, name, false};
                    return conn.send(msg.createReply());
                }
                msg.setDelayedReply(true);
                QDBusMessage pm = msg; QDBusConnection c = conn;
                sendBridgeReq(QJsonObject{{"cmd", "rfcomm_listen"}, {"uuid", uuid}, {"name", name}},
                    [this, owner, profPath, uuid, role, name, key, pm, c](bool ok, QString err, QString, int fd) {
                        if (fd >= 0) ::close(fd);
                        if (ok) {
                            regProfs[key] = {owner, profPath, uuid, role, name, true};
                            c.send(pm.createReply());
                        } else {
                            c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                        }
                    });
                return true;
            }
            if (iface == profMgrIface && member == QLatin1String("UnregisterProfile") && !msg.arguments().isEmpty()) {
                const QString key = msg.service() + QLatin1Char('|') + extractObjPath(msg.arguments().at(0));
                if (regProfs.contains(key)) {
                    const auto p = regProfs.take(key);
                    if (p.listening) sendBridge({{"cmd", "rfcomm_unlisten"}, {"uuid", p.uuid}});
                }
                return conn.send(msg.createReply());
            }
            if (iface == QLatin1String("org.bluez.AgentManager1")) return conn.send(msg.createReply());
            return false;
        }

        if (mp == adapterPath && !adapterProps.isEmpty()) {
            if (iface == propsIface) {
                const QString ti = msg.arguments().value(0).toString();
                QVariantMap vals;
                if (ti == adapterIface) vals = adapterProps;
                else if (ti == advMgrIface) vals = advMgrProps();
                else if (ti == gattMgrIface) vals = QVariantMap{};
                else return false;
                if (member == QLatin1String("GetAll")) return conn.send(msg.createReply(vals));
                if (member == QLatin1String("Get")) {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                    return false;
                }
                if (member == QLatin1String("Set") && ti == adapterIface && msg.arguments().size() == 3) {
                    if (!isAuthorizedMutator(msg, conn)) {
                        return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.NotAuthorized"),
                                                              QStringLiteral("Not authorized")));
                    }
                    const QString k = msg.arguments().at(1).toString();
                    QVariant v = msg.arguments().at(2);
                    if (v.canConvert<QDBusVariant>()) v = v.value<QDBusVariant>().variant();
                    if (k == QLatin1String("Powered")) {
                        msg.setDelayedReply(true);
                        QDBusMessage pm = msg;
                        QDBusConnection c = conn;
                        setHostBluetoothPowerAsync(v.toBool(), [pm, c](bool ok, const QString &err) {
                            if (ok) c.send(pm.createReply());
                            else c.send(pm.createErrorReply(
                                    QStringLiteral("org.bluez.Error.Failed"),
                                    err.isEmpty() ? QStringLiteral("Bluetooth power toggle failed") : err));
                        });
                        return true;
                    }
                    if (k == QLatin1String("Alias") || k == QLatin1String("Discoverable") || k == QLatin1String("Pairable")) {
                        updateAdapterProp(k, v);
                        return conn.send(msg.createReply());
                    }
                }
                return false;
            }
            if (!isAuthorizedMutator(msg, conn)) {
                return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.NotAuthorized"),
                                                      QStringLiteral("Not authorized")));
            }
            if (iface == advMgrIface) {
                if (member == QLatin1String("RegisterAdvertisement") && msg.arguments().size() >= 2) { handleRegisterAdvertisement(msg, conn); return true; }
                if (member == QLatin1String("UnregisterAdvertisement") && !msg.arguments().isEmpty()) {
                    const QString key = msg.service() + QLatin1Char('|') + extractObjPath(msg.arguments().at(0));
                    if (regAdvs.remove(key) > 0) sendBridge({{"cmd", "adv_stop"}, {"key", key}});
                    return conn.send(msg.createReply());
                }
            }
            if (iface == gattMgrIface) {
                if (member == QLatin1String("RegisterApplication") && msg.arguments().size() >= 2) { handleRegisterApplication(msg, conn); return true; }
                if (member == QLatin1String("UnregisterApplication") && !msg.arguments().isEmpty()) {
                    const QString key = msg.service() + QLatin1Char('|') + extractObjPath(msg.arguments().at(0));
                    if (regGatts.remove(key) > 0) sendBridge({{"cmd", "gatt_srv_clear"}, {"key", key}});
                    return conn.send(msg.createReply());
                }
            }
            if (iface == adapterIface) {
                if (member == QLatin1String("SetDiscoveryFilter") && !msg.arguments().isEmpty()) {
                    const QVariantMap f = unpackVariantMap(msg.arguments().first());
                    discoveryUuids.clear();
                    for (const QString &u : f.value(QStringLiteral("UUIDs")).toStringList()) discoveryUuids.append(u.toLower());
                    return conn.send(msg.createReply());
                }
                if (member == QLatin1String("StartDiscovery")) {
                    const QString owner = msg.service();
                    watchOwner(owner);
                    msg.setDelayedReply(true);
                    QDBusMessage pm = msg; QDBusConnection c = conn;
                    QJsonArray uuids;
                    for (const QString &u : discoveryUuids) uuids.append(u);
                    sendBridgeReq(QJsonObject{{"cmd", "scan_start"}, {"uuids", uuids}},
                        [this, owner, pm, c](bool ok, QString err, QString, int fd) {
                            if (fd >= 0) ::close(fd);
                            if (ok) {
                                discovering = true; discoveryOwner = owner;
                                updateAdapterProp(QStringLiteral("Discovering"), true);
                                c.send(pm.createReply());
                            } else c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                        });
                    return true;
                }
                if (member == QLatin1String("StopDiscovery")) {
                    discovering = false; discoveryOwner.clear();
                    sendBridge({{"cmd", "scan_stop"}});
                    updateAdapterProp(QStringLiteral("Discovering"), false);
                    evictStaleScannedDevices(false);
                    return conn.send(msg.createReply());
                }
                if (member == QLatin1String("RemoveDevice") && !msg.arguments().isEmpty()) {
                    const QString dp = extractObjPath(msg.arguments().first());
                    if (!hasDevice(dp)) {
                        return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.DoesNotExist"),
                                                              QStringLiteral("Device does not exist")));
                    }
                    const QString mac = macFromDevPath(adapterPath, dp);
                    if (!mac.isEmpty()) {
                        sendBridge({{"cmd", "gatt_disconnect"}, {"addr", mac}});
                    }
                    clearRemoteGatt(dp);
                    scannedDevices.remove(dp);
                    scannedLastSeenMs.remove(dp);
                    pairedDevices.remove(dp);
                    auto sig = QDBusMessage::createSignal(QStringLiteral("/"), omIface, QStringLiteral("InterfacesRemoved"));
                    sig << QVariant::fromValue(QDBusObjectPath(dp)) << QStringList{devIface};
                    bus.send(sig);
                    return conn.send(msg.createReply());
                }
            }
        }

        if (remoteGattChars.contains(mp)) {
            const auto info = remoteGattChars.value(mp);
            if (iface == propsIface && msg.arguments().value(0).toString() == gattChrIface) {
                const QVariantMap vals{
                    {"UUID", info.chrUuid},
                    {"Service", QVariant::fromValue(QDBusObjectPath(info.svcPath))},
                    {"Flags", QStringList{QStringLiteral("read"), QStringLiteral("write")}}
                };
                if (member == QLatin1String("GetAll")) return conn.send(msg.createReply(vals));
                if (member == QLatin1String("Get")) {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
                return false;
            }
            if (!isAuthorizedMutator(msg, conn)) {
                return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.NotAuthorized"),
                                                      QStringLiteral("Not authorized")));
            }
            if (iface == gattChrIface && member == QLatin1String("ReadValue")) {
                const QString mac = macFromDevPath(adapterPath, info.devPath);
                msg.setDelayedReply(true);
                QDBusMessage pm = msg; QDBusConnection c = conn;
                sendBridgeReq(QJsonObject{{"cmd", "gatt_read"}, {"addr", mac}, {"svc", info.svcUuid}, {"chr", info.chrUuid}},
                    [pm, c](bool ok, QString err, QString b64, int fd) {
                        if (fd >= 0) ::close(fd);
                        if (ok) c.send(pm.createReply(QByteArray::fromBase64(b64.toLatin1())));
                        else c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                    });
                return true;
            }
            if (iface == gattChrIface && member == QLatin1String("WriteValue") && !msg.arguments().isEmpty()) {
                const QString mac = macFromDevPath(adapterPath, info.devPath);
                const QByteArray raw = unpackByteArray(msg.arguments().first());
                msg.setDelayedReply(true);
                QDBusMessage pm = msg; QDBusConnection c = conn;
                sendBridgeReq(QJsonObject{{"cmd", "gatt_write"}, {"addr", mac}, {"svc", info.svcUuid},
                                          {"chr", info.chrUuid}, {"data", QString::fromLatin1(raw.toBase64())}},
                    [pm, c](bool ok, QString err, QString, int fd) {
                        if (fd >= 0) ::close(fd);
                        if (ok) c.send(pm.createReply());
                        else c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                    });
                return true;
            }
        }

        if (remoteGattSvcs.contains(mp)) {
            if (iface == propsIface && msg.arguments().value(0).toString() == gattSvcIface) {
                const auto vals = remoteGattSvcs.value(mp);
                if (member == QLatin1String("GetAll")) return conn.send(msg.createReply(vals));
                if (member == QLatin1String("Get")) {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
            }
            return false;
        }

        if (!adapterProps.isEmpty() && hasDevice(mp)) {
            if (iface == propsIface && msg.arguments().value(0).toString() == devIface) {
                const auto vals = mergedDeviceProps(mp);
                if (member == QLatin1String("GetAll")) return conn.send(msg.createReply(vals));
                if (member == QLatin1String("Get")) {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
                return false;
            }
            if (iface == devIface) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.NotAuthorized"),
                                                          QStringLiteral("Not authorized")));
                }
                const QString mac = macFromDevPath(adapterPath, mp);
                if (member == QLatin1String("Pair")) {
                    msg.setDelayedReply(true);
                    QDBusMessage pm = msg; QDBusConnection c = conn;
                    sendBridgeReq(QJsonObject{{"cmd", "pair"}, {"addr", mac}},
                        [pm, c](bool ok, QString err, QString, int fd) {
                            if (fd >= 0) ::close(fd);
                            if (ok) c.send(pm.createReply());
                            else c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                        });
                    return true;
                }
                if (member == QLatin1String("Connect")) {
                    msg.setDelayedReply(true);
                    QDBusMessage pm = msg; QDBusConnection c = conn;
                    sendBridgeReq(QJsonObject{{"cmd", "gatt_connect"}, {"addr", mac}},
                        [pm, c](bool ok, QString err, QString, int fd) {
                            if (fd >= 0) ::close(fd);
                            if (ok) c.send(pm.createReply());
                            else c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                        });
                    return true;
                }
                if (member == QLatin1String("Disconnect")) {
                    sendBridge({{"cmd", "gatt_disconnect"}, {"addr", mac}});
                    return conn.send(msg.createReply());
                }
                if (member == QLatin1String("ConnectProfile") && !msg.arguments().isEmpty()) {
                    const QString uuid = msg.arguments().first().toString().toLower();
                    RegProfile chosen; bool found = false;
                    for (const auto &p : regProfs) {
                        if (p.uuid == uuid) { chosen = p; found = true; break; }
                    }
                    if (!found) return conn.send(msg.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("No Profile1 registered")));
                    msg.setDelayedReply(true);
                    QDBusMessage pm = msg; QDBusConnection c = conn;
                    sendBridgeReq(QJsonObject{{"cmd", "rfcomm_connect"}, {"addr", mac}, {"uuid", uuid}},
                        [this, chosen, mp, pm, c](bool ok, QString err, QString, int fd) {
                            if (!ok || fd < 0) {
                                if (fd >= 0) ::close(fd);
                                c.send(pm.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), err));
                                return;
                            }
                            deliverNewConnection(chosen, mp, fd);
                            ::close(fd);
                            c.send(pm.createReply());
                        });
                    return true;
                }
            }
        }
        return false;
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    SfosBluezBridge bridge;
    if (!bridge.start()) return 1;
    return app.exec();
}
