#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMap>
#include <QtCore/QSet>
#include <QtCore/QStringList>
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
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusVirtualObject>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>

// ConnMan D-Bus wire type: a(oa{sv})
struct BusEntry {
    QDBusObjectPath path;
    QVariantMap properties;
};
Q_DECLARE_METATYPE(BusEntry)

static QDBusArgument &operator<<(QDBusArgument &out, const BusEntry &item) {
    out.beginStructure();
    out << item.path << item.properties;
    out.endStructure();
    return out;
}

static const QDBusArgument &operator>>(const QDBusArgument &in, BusEntry &item) {
    in.beginStructure();
    in >> item.path >> item.properties;
    in.endStructure();
    return in;
}

static uchar rssiToStrength(int rssi) {
    if (rssi >= -50) return 100;
    if (rssi <= -100) return 10;
    return uchar(2 * (rssi + 100));
}

static QString securityFromFlags(const QString &flags) {
    if (flags.contains("EAP", Qt::CaseInsensitive)) return QStringLiteral("ieee8021x");
    if (flags.contains("SAE", Qt::CaseInsensitive) || flags.contains("WPA3", Qt::CaseInsensitive))
        return QStringLiteral("psk");
    if (flags.contains("WPA", Qt::CaseInsensitive) || flags.contains("RSN", Qt::CaseInsensitive)
        || flags.contains("PSK", Qt::CaseInsensitive))
        return QStringLiteral("psk");
    if (flags.contains("WEP", Qt::CaseInsensitive)) return QStringLiteral("wep");
    return QStringLiteral("none");
}

static QString authModeFromFlags(const QString &flags) {
    if (flags.contains("SAE", Qt::CaseInsensitive) || flags.contains("WPA3", Qt::CaseInsensitive)) {
        return QStringLiteral("wpa3");
    }
    if (flags.contains("OWE", Qt::CaseInsensitive)) return QStringLiteral("owe");
    if (flags.contains("WEP", Qt::CaseInsensitive)) return QStringLiteral("wep");
    if (flags.contains("WPA", Qt::CaseInsensitive) || flags.contains("RSN", Qt::CaseInsensitive)
        || flags.contains("PSK", Qt::CaseInsensitive))
        return QStringLiteral("wpa2");
    return QStringLiteral("open");
}

static QString serviceIdForWifi(const QString &ssid, const QString &sec) {
    const QByteArray hex = QCryptographicHash::hash(ssid.toUtf8(), QCryptographicHash::Sha1).toHex().left(16);
    return QStringLiteral("wifi_android_%1_managed_%2").arg(QString::fromLatin1(hex), sec);
}

static QString stripCrLfOnly(QString s) {
    s.remove(QLatin1Char('\r'));
    s.remove(QLatin1Char('\n'));
    return s;
}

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

class SfosConnmanBridge final : public QDBusVirtualObject {
    using Entries = QMap<QString, QVariantMap>;

    struct PendingHostCmd {
        QString respPath;
        qint64 deadlineMs = 0;
        std::function<void(bool, const QString &)> callback;
    };

    QDBusConnection bus;
    QDBusServiceWatcher agentWatcher;
    QTimer pollTimer;
    QTimer cmdTimer;
    QList<PendingHostCmd> pendingCmds;
    QMap<QString, uint> cachedCallerUids;

    QVariantMap managerProps;
    Entries technologies;
    Entries services;
    QMap<QString, QString> serviceSsid;
    QMap<QString, QString> serviceSec;
    QMap<QString, QString> serviceAuth;
    QByteArray lastRawState;
    bool gpsPowered = true;
    bool lastHostGpsEnabled = true;
    bool hasHostGpsBaseline = false;
    bool hasUserGpsOverride = false;
    bool userGpsPowered = true;
    qint64 lastRespSweepMs = 0;
    int cmdSeq = 1;

    // Registered ConnMan agent (e.g., Jolla Settings password dialog)
    QString agentOwner;
    QString agentPath;

    const QString rootIface = QStringLiteral("net.connman.Manager");
    const QString techIface = QStringLiteral("net.connman.Technology");
    const QString svcIface  = QStringLiteral("net.connman.Service");
    const QString bridgeDir = QStringLiteral("/run/sfos-bridge");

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

    static int serviceRank(const QVariantMap &p) {
        const QString st = p.value(QStringLiteral("State")).toString();
        if (st == QLatin1String("online")) return 0;
        if (st == QLatin1String("ready")) return 1;
        if (p.value(QStringLiteral("Saved")).toBool() || p.value(QStringLiteral("Favorite")).toBool()) return 2;
        return 3;
    }

    static QVariant toEntryList(const Entries &items) {
        QList<QString> keys = items.keys();
        std::sort(keys.begin(), keys.end(), [&items](const QString &a, const QString &b) {
            const QVariantMap &pa = items[a];
            const QVariantMap &pb = items[b];
            const int ra = serviceRank(pa);
            const int rb = serviceRank(pb);
            if (ra != rb) return ra < rb;
            const int sa = pa.value(QStringLiteral("Strength")).toInt();
            const int sb = pb.value(QStringLiteral("Strength")).toInt();
            if (sa != sb) return sa > sb;
            return a < b;
        });
        QDBusArgument list;
        list.beginArray(qMetaTypeId<BusEntry>());
        for (const QString &k : keys) {
            list << BusEntry{QDBusObjectPath(k), items.value(k)};
        }
        list.endArray();
        return QVariant::fromValue(list);
    }

    static QVariant unwrapVariant(const QVariant &v) {
        if (v.canConvert<QDBusVariant>()) return v.value<QDBusVariant>().variant();
        return v;
    }

    void emitPropDiff(const QString &path, const QString &iface,
                      const QVariantMap &oldMap, const QVariantMap &newMap) {
        for (auto it = newMap.cbegin(); it != newMap.cend(); ++it) {
            if (oldMap.value(it.key()) == it.value()) continue;
            auto sig = QDBusMessage::createSignal(path, iface, QStringLiteral("PropertyChanged"));
            sig << it.key() << QVariant::fromValue(QDBusVariant(it.value()));
            bus.send(sig);
        }
    }

    void sweepStaleRespFiles(qint64 nowMs) {
        if (nowMs - lastRespSweepMs < 15000) return;
        lastRespSweepMs = nowMs;
        QSet<QString> activePaths;
        for (const auto &p : pendingCmds) activePaths.insert(p.respPath);
        QDir dir(bridgeDir + QStringLiteral("/net_resp"));
        if (!dir.exists()) return;
        const QFileInfoList entries = dir.entryInfoList(QStringList{QStringLiteral("*.res"), QStringLiteral("*.tmp")},
                                                        QDir::Files | QDir::NoSymLinks);
        for (const QFileInfo &fi : entries) {
            const QString fp = fi.absoluteFilePath();
            if (activePaths.contains(fp)) continue;
            if (fi.lastModified().toMSecsSinceEpoch() + 30000 < nowMs) {
                QFile::remove(fp);
            }
        }
    }

    void sendHostCmdAsync(const QString &cmdLine, int timeoutMs,
                          std::function<void(bool, const QString &)> cb) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        sweepStaleRespFiles(nowMs);

        const QString id = QStringLiteral("%1_%2").arg(QCoreApplication::applicationPid()).arg(cmdSeq++);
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
            if (cb) cb(false, QStringLiteral("Failed to stage host network command"));
            return;
        }
        f.write((cmdLine + QLatin1Char('\n')).toUtf8());
        f.flush();
        f.close();
        if (!QFile::rename(tmp, dst)) {
            QFile::remove(tmp);
            if (cb) cb(false, QStringLiteral("Failed to submit host network command"));
            return;
        }

        PendingHostCmd item;
        item.respPath = respPath;
        item.deadlineMs = nowMs + qMax(200, timeoutMs);
        item.callback = std::move(cb);
        pendingCmds.append(std::move(item));
        if (!cmdTimer.isActive()) cmdTimer.start(40);
    }

    void pollPendingCmds() {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        bool completedAny = false;
        for (int i = 0; i < pendingCmds.size(); ) {
            const QString rp = pendingCmds[i].respPath;
            if (QFile::exists(rp)) {
                QFile rf(rp);
                QByteArray data;
                if (rf.open(QIODevice::ReadOnly)) data = rf.readAll();
                QFile::remove(rp);
                QString errMsg;
                const bool ok = parseHostRespStatus(data, &errMsg);
                auto fn = std::move(pendingCmds[i].callback);
                pendingCmds.removeAt(i);
                completedAny = true;
                if (fn) fn(ok, errMsg);
                continue;
            }
            if (now >= pendingCmds[i].deadlineMs) {
                QFile::remove(rp);
                auto fn = std::move(pendingCmds[i].callback);
                pendingCmds.removeAt(i);
                completedAny = true;
                if (fn) fn(false, QStringLiteral("Host network command timed out"));
                continue;
            }
            ++i;
        }
        if (completedAny) pollState(true);
        if (pendingCmds.isEmpty()) {
            cmdTimer.stop();
            sweepStaleRespFiles(now);
        }
    }

    static QStringList splitDnsServers(const QString &rawDns) {
        QStringList dnsList;
        const QStringList parts = rawDns.split(QLatin1Char(','), QString::SkipEmptyParts);
        for (const QString &part : parts) {
            const QString ip = part.trimmed();
            if (!ip.isEmpty() && !dnsList.contains(ip)) {
                dnsList.append(ip);
            }
        }
        if (dnsList.isEmpty()) {
            dnsList << QStringLiteral("8.8.8.8") << QStringLiteral("1.1.1.1");
        }
        return dnsList;
    }

    void pollState(bool force = false) {
        QFile f(bridgeDir + QStringLiteral("/net_state.txt"));
        if (!f.open(QIODevice::ReadOnly)) {
            if (managerProps.isEmpty()) buildFallbackOnline();
            return;
        }
        const QByteArray raw = f.readAll();
        f.close();

        bool gpsHostEnabled = lastHostGpsEnabled;
        bool sawHostGpsFile = false;
        {
            QFile lf(bridgeDir + QStringLiteral("/location_state.txt"));
            if (lf.open(QIODevice::ReadOnly)) {
                const QByteArray lraw = lf.readAll();
                if (lraw.contains("GPS_ENABLED=0")) { gpsHostEnabled = false; sawHostGpsFile = true; }
                else if (lraw.contains("GPS_ENABLED=1")) { gpsHostEnabled = true; sawHostGpsFile = true; }
            }
        }
        if (sawHostGpsFile) {
            if (!hasHostGpsBaseline || gpsHostEnabled != lastHostGpsEnabled) {
                hasHostGpsBaseline = true;
                lastHostGpsEnabled = gpsHostEnabled;
                // Host toggle overrides container-local override; otherwise preserve user toggle.
                hasUserGpsOverride = false;
                gpsPowered = gpsHostEnabled;
            }
        }
        if (hasUserGpsOverride) {
            gpsPowered = userGpsPowered;
        }

        const QByteArray combinedRaw = raw + (gpsPowered ? "\n_GPS=1" : "\n_GPS=0");
        if (!force && combinedRaw == lastRawState && !managerProps.isEmpty()) return;
        lastRawState = combinedRaw;

        bool wifiEnabled = true, wifiConn = false, cellConn = false, offline = false, btPowered = false;
        QString wifiSsid, wifiBssid, wifiIp = QStringLiteral("172.28.155.221");
        QString wifiMask = QStringLiteral("255.255.255.0"), wifiGw = QStringLiteral("172.28.0.1");
        QString wifiSec = QStringLiteral("psk"), wifiAuth = QStringLiteral("wpa2");
        QString dns = QStringLiteral("8.8.8.8");
        int wifiRssi = -55;

        struct ScanAp {
            QString ssid, bssid, sec, auth;
            int rssi;
        };
        QMap<QString, ScanAp> scanned;

        const QList<QByteArray> lines = raw.split('\n');
        for (const QByteArray &bl : lines) {
            const QString line = stripCrLfOnly(QString::fromUtf8(bl));
            if (line.trimmed().isEmpty()) continue;
            if (line.startsWith(QStringLiteral("SCAN\t"))) {
                const QStringList parts = line.split(QLatin1Char('\t'));
                if (parts.size() >= 6) {
                    const QString bssid = parts[1].trimmed();
                    const int rssi = parts[3].trimmed().toInt();
                    const QString flags = parts[4].trimmed();
                    // Preserve leading/trailing spaces in valid Wi-Fi SSIDs; only strip CR/LF!
                    const QString ssid = stripCrLfOnly(parts.mid(5).join(QLatin1Char('\t')));
                    if (ssid.isEmpty()) continue;
                    const QString sec = securityFromFlags(flags);
                    const QString auth = authModeFromFlags(flags);
                    if (!scanned.contains(ssid) || rssi > scanned[ssid].rssi) {
                        scanned[ssid] = {ssid, bssid, sec, auth, rssi};
                    }
                }
                continue;
            }
            const int eq = line.indexOf(QLatin1Char('='));
            if (eq <= 0) continue;
            const QString k = line.left(eq).trimmed();
            const QString vRaw = line.mid(eq + 1);
            const QString v = vRaw.trimmed();
            if (k == QLatin1String("WIFI_ENABLED")) wifiEnabled = (v == QLatin1String("1"));
            else if (k == QLatin1String("WIFI_CONNECTED")) wifiConn = (v == QLatin1String("1"));
            else if (k == QLatin1String("WIFI_SSID")) wifiSsid = vRaw; // Preserve exact SSID whitespace!
            else if (k == QLatin1String("WIFI_BSSID")) wifiBssid = v;
            else if (k == QLatin1String("WIFI_RSSI")) wifiRssi = v.toInt();
            else if (k == QLatin1String("WIFI_IP") && !v.isEmpty()) wifiIp = v;
            else if (k == QLatin1String("WIFI_NETMASK") && !v.isEmpty()) wifiMask = v;
            else if (k == QLatin1String("WIFI_GW") && !v.isEmpty()) wifiGw = v;
            else if (k == QLatin1String("WIFI_SEC") && !v.isEmpty()) wifiSec = v;
            else if (k == QLatin1String("WIFI_AUTH") && !v.isEmpty()) wifiAuth = v;
            else if (k == QLatin1String("CELLULAR_CONNECTED")) cellConn = (v == QLatin1String("1"));
            else if (k == QLatin1String("OFFLINE_MODE")) offline = (v == QLatin1String("1"));
            else if (k == QLatin1String("BT_POWERED")) btPowered = (v == QLatin1String("1"));
            else if (k == QLatin1String("DNS") && !v.isEmpty()) dns = v;
        }

        Entries nextTech, nextSvcs;
        QMap<QString, QString> nextSsid, nextSec, nextAuth;

        nextTech[QStringLiteral("/net/connman/technology/wifi")] = {
            {"Type", QStringLiteral("wifi")},
            {"Name", QStringLiteral("Wi-Fi")},
            {"Powered", wifiEnabled},
            {"Connected", wifiEnabled && wifiConn},
            {"Tethering", false}
        };
        nextTech[QStringLiteral("/net/connman/technology/bluetooth")] = {
            {"Type", QStringLiteral("bluetooth")},
            {"Name", QStringLiteral("Bluetooth")},
            {"Powered", btPowered},
            {"Connected", false},
            {"Tethering", false}
        };
        if (cellConn) {
            nextTech[QStringLiteral("/net/connman/technology/cellular")] = {
                {"Type", QStringLiteral("cellular")},
                {"Name", QStringLiteral("Cellular")},
                {"Powered", !offline},
                {"Connected", true},
                {"Tethering", false}
            };
        }
        nextTech[QStringLiteral("/net/connman/technology/gps")] = {
            {"Type", QStringLiteral("gps")},
            {"Name", QStringLiteral("GPS")},
            {"Powered", gpsPowered},
            {"Connected", false},
            {"Tethering", false}
        };

        QString defaultSvcPath = QStringLiteral("/");
        QString globalState = offline ? QStringLiteral("offline") : QStringLiteral("idle");

        const QVariantMap ipv4Cfg{
            {"Method", QStringLiteral("dhcp")},
            {"Address", wifiIp},
            {"Netmask", wifiMask},
            {"Gateway", wifiGw}
        };
        const QVariantMap ipv6Cfg{{"Method", QStringLiteral("off")}};
        const QVariantMap proxyCfg{{"Method", QStringLiteral("direct")}};
        const QVariantMap ethCfg{
            {"Method", QStringLiteral("auto")},
            {"Interface", QStringLiteral("eth0")},
            {"Address", wifiBssid.isEmpty() ? QStringLiteral("02:00:00:00:00:01") : wifiBssid}
        };
        const QStringList dnsList = splitDnsServers(dns);

        if (wifiEnabled && wifiConn) {
            const QString ssid = wifiSsid.isEmpty() ? QStringLiteral("Android Wi-Fi") : wifiSsid;
            const QString path = QStringLiteral("/net/connman/service/") + serviceIdForWifi(ssid, wifiSec);
            defaultSvcPath = path;
            globalState = QStringLiteral("online");
            nextSvcs[path] = {
                {"Type", QStringLiteral("wifi")},
                {"Name", ssid},
                {"State", QStringLiteral("online")},
                {"Strength", QVariant::fromValue(rssiToStrength(wifiRssi))},
                {"Security", QStringList{wifiSec}},
                {"Saved", true},
                {"Favorite", true},
                {"AutoConnect", true},
                {"Immutable", false},
                {"Available", true},
                {"Supported", true},
                {"IPv4", ipv4Cfg},
                {"IPv4.Configuration", ipv4Cfg},
                {"IPv6", ipv6Cfg},
                {"IPv6.Configuration", ipv6Cfg},
                {"Nameservers", dnsList},
                {"Nameservers.Configuration", QStringList{}},
                {"Domains", QStringList{}},
                {"Domains.Configuration", QStringList{}},
                {"Timeservers", QStringList{}},
                {"Proxy", proxyCfg},
                {"Proxy.Configuration", proxyCfg},
                {"Ethernet", ethCfg}
            };
            nextSsid[path] = ssid;
            nextSec[path] = wifiSec;
            nextAuth[path] = wifiAuth;
        }

        if (wifiEnabled) {
            for (auto it = scanned.cbegin(); it != scanned.cend(); ++it) {
                const ScanAp &ap = it.value();
                if (wifiConn && ap.ssid == wifiSsid) continue;
                const QString path = QStringLiteral("/net/connman/service/") + serviceIdForWifi(ap.ssid, ap.sec);
                if (nextSvcs.contains(path)) continue;
                nextSvcs[path] = {
                    {"Type", QStringLiteral("wifi")},
                    {"Name", ap.ssid},
                    {"State", QStringLiteral("idle")},
                    {"Strength", QVariant::fromValue(rssiToStrength(ap.rssi))},
                    {"Security", QStringList{ap.sec}},
                    {"Saved", false},
                    {"Favorite", false},
                    {"AutoConnect", false},
                    {"Immutable", false},
                    {"Available", true},
                    {"Supported", true},
                    {"IPv4", QVariantMap{}},
                    {"IPv4.Configuration", QVariantMap{{"Method", QStringLiteral("dhcp")}}},
                    {"IPv6", ipv6Cfg},
                    {"Nameservers", QStringList{}},
                    {"Domains", QStringList{}},
                    {"Proxy", proxyCfg},
                    {"Ethernet", QVariantMap{{"Interface", QStringLiteral("eth0")}, {"Address", ap.bssid}}}
                };
                nextSsid[path] = ap.ssid;
                nextSec[path] = ap.sec;
                nextAuth[path] = ap.auth;
            }
        }

        if (defaultSvcPath == QLatin1String("/") && cellConn && !offline) {
            const QString path = QStringLiteral("/net/connman/service/cellular_android_default");
            defaultSvcPath = path;
            globalState = QStringLiteral("online");
            nextSvcs[path] = {
                {"Type", QStringLiteral("cellular")},
                {"Name", QStringLiteral("Android Mobile Data")},
                {"State", QStringLiteral("online")},
                {"Strength", QVariant::fromValue(uchar(85))},
                {"Saved", true},
                {"Favorite", true},
                {"AutoConnect", true},
                {"Immutable", true},
                {"Available", true},
                {"Supported", true},
                {"IPv4", ipv4Cfg},
                {"Nameservers", dnsList},
                {"Proxy", proxyCfg},
                {"Ethernet", ethCfg}
            };
        }

        QVariantMap nextMgr{
            {"State", globalState},
            {"OfflineMode", offline},
            {"SessionMode", false}
        };

        applyState(nextMgr, nextTech, nextSvcs, nextSsid, nextSec, nextAuth);
    }

    void buildFallbackOnline() {
        Entries tech, svcs;
        QMap<QString, QString> ss, sc, sa;
        tech[QStringLiteral("/net/connman/technology/wifi")] = {
            {"Type", QStringLiteral("wifi")}, {"Name", QStringLiteral("Wi-Fi")},
            {"Powered", true}, {"Connected", true}, {"Tethering", false}
        };
        tech[QStringLiteral("/net/connman/technology/bluetooth")] = {
            {"Type", QStringLiteral("bluetooth")}, {"Name", QStringLiteral("Bluetooth")},
            {"Powered", false}, {"Connected", false}, {"Tethering", false}
        };
        tech[QStringLiteral("/net/connman/technology/gps")] = {
            {"Type", QStringLiteral("gps")}, {"Name", QStringLiteral("GPS")},
            {"Powered", gpsPowered}, {"Connected", false}, {"Tethering", false}
        };
        const QString p = QStringLiteral("/net/connman/service/wifi_android_default_managed_psk");
        svcs[p] = {
            {"Type", QStringLiteral("wifi")}, {"Name", QStringLiteral("Android Wi-Fi")},
            {"State", QStringLiteral("online")}, {"Strength", QVariant::fromValue(uchar(90))},
            {"Security", QStringList{QStringLiteral("psk")}}, {"Saved", true}, {"Favorite", true},
            {"AutoConnect", true}, {"Available", true}, {"Supported", true}
        };
        ss[p] = QStringLiteral("Android Wi-Fi");
        sc[p] = QStringLiteral("psk");
        sa[p] = QStringLiteral("wpa2");
        QVariantMap mgr{
            {"State", QStringLiteral("online")},
            {"OfflineMode", false},
            {"SessionMode", false}
        };
        applyState(mgr, tech, svcs, ss, sc, sa);
    }

    void applyState(const QVariantMap &nextMgr, const Entries &nextTech,
                    const Entries &nextSvcs, const QMap<QString, QString> &nextSsid,
                    const QMap<QString, QString> &nextSec,
                    const QMap<QString, QString> &nextAuth) {
        const bool initial = managerProps.isEmpty();
        if (!initial && managerProps == nextMgr && technologies == nextTech && services == nextSvcs)
            return;

        const QVariantMap oldMgr = managerProps;
        const Entries oldTech = technologies;
        const Entries oldSvcs = services;

        managerProps = nextMgr;
        technologies = nextTech;
        services = nextSvcs;
        serviceSsid = nextSsid;
        serviceSec = nextSec;
        serviceAuth = nextAuth;

        if (initial) return;

        for (auto it = oldTech.cbegin(); it != oldTech.cend(); ++it) {
            if (technologies.contains(it.key())) continue;
            auto sig = QDBusMessage::createSignal(QStringLiteral("/"), rootIface, QStringLiteral("TechnologyRemoved"));
            sig << QVariant::fromValue(QDBusObjectPath(it.key()));
            bus.send(sig);
        }
        for (auto it = technologies.cbegin(); it != technologies.cend(); ++it) {
            if (oldTech.contains(it.key())) {
                emitPropDiff(it.key(), techIface, oldTech.value(it.key()), it.value());
            } else {
                auto sig = QDBusMessage::createSignal(QStringLiteral("/"), rootIface, QStringLiteral("TechnologyAdded"));
                sig << QVariant::fromValue(QDBusObjectPath(it.key())) << it.value();
                bus.send(sig);
            }
        }
        if (oldSvcs != services) {
            QList<QDBusObjectPath> removed;
            for (const QString &k : oldSvcs.keys()) {
                if (!services.contains(k)) removed << QDBusObjectPath(k);
            }
            auto sig = QDBusMessage::createSignal(QStringLiteral("/"), rootIface, QStringLiteral("ServicesChanged"));
            sig << toEntryList(services) << QVariant::fromValue(removed);
            bus.send(sig);
            for (auto it = services.cbegin(); it != services.cend(); ++it) {
                if (oldSvcs.contains(it.key())) {
                    emitPropDiff(it.key(), svcIface, oldSvcs.value(it.key()), it.value());
                }
            }
        }
        emitPropDiff(QStringLiteral("/"), rootIface, oldMgr, managerProps);
    }

    void handleConnectService(const QString &path, const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString ssid = serviceSsid.value(path);
        const QString sec = serviceSec.value(path, QStringLiteral("psk"));
        const QString auth = serviceAuth.value(path, sec == QLatin1String("none") ? QStringLiteral("open") : QStringLiteral("wpa2"));
        if (ssid.isEmpty()) {
            conn.send(msg.createReply());
            return;
        }
        if (services.value(path).value(QStringLiteral("State")).toString() == QLatin1String("online")) {
            conn.send(msg.createReply());
            return;
        }
        const QString b64Ssid = QString::fromLatin1(ssid.toUtf8().toBase64());
        if (sec == QLatin1String("none")) {
            msg.setDelayedReply(true);
            QDBusMessage pending = msg;
            QDBusConnection c = conn;
            sendHostCmdAsync(QStringLiteral("wifi_connect %1 %2").arg(auth, b64Ssid), 6000,
                             [pending, c](bool ok, const QString &err) {
                if (ok) c.send(pending.createReply());
                else c.send(pending.createErrorReply(QStringLiteral("net.connman.Error.Failed"),
                                                     err.isEmpty() ? QStringLiteral("Connect failed") : err));
            });
            return;
        }
        if (agentOwner.isEmpty() || agentPath.isEmpty()) {
            conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.NotRegistered"),
                                           QStringLiteral("No ConnMan agent registered for passphrase")));
            return;
        }
        msg.setDelayedReply(true);
        QVariantMap reqFields;
        reqFields[QStringLiteral("Passphrase")] = QVariantMap{
            {"Type", sec == QLatin1String("wep") ? QStringLiteral("wep") : QStringLiteral("psk")},
            {"Requirement", QStringLiteral("mandatory")}
        };
        auto call = QDBusMessage::createMethodCall(agentOwner, agentPath,
                                                   QStringLiteral("net.connman.Agent"),
                                                   QStringLiteral("RequestInput"));
        call << QVariant::fromValue(QDBusObjectPath(path)) << reqFields;
        auto *w = new QDBusPendingCallWatcher(bus.asyncCall(call, 60000), this);
        QDBusMessage pending = msg;
        QDBusConnection c = conn;
        connect(w, &QDBusPendingCallWatcher::finished, this,
                [this, w, auth, b64Ssid, pending, c](QDBusPendingCallWatcher *) {
            w->deleteLater();
            const QDBusMessage rep = w->reply();
            if (rep.type() != QDBusMessage::ReplyMessage || rep.arguments().isEmpty()) {
                c.send(pending.createErrorReply(QStringLiteral("net.connman.Error.Canceled"),
                                                QStringLiteral("User canceled input")));
                return;
            }
            QVariantMap inputs;
            if (rep.arguments().first().canConvert<QDBusArgument>()) {
                const auto arg = rep.arguments().first().value<QDBusArgument>();
                arg.beginMap();
                while (!arg.atEnd()) {
                    arg.beginMapEntry();
                    QString k; QDBusVariant v;
                    arg >> k >> v;
                    arg.endMapEntry();
                    inputs.insert(k, v.variant());
                }
                arg.endMap();
            } else {
                inputs = rep.arguments().first().toMap();
            }
            const QString psk = inputs.value(QStringLiteral("Passphrase")).toString();
            const QString b64Psk = QString::fromLatin1(psk.toUtf8().toBase64());
            sendHostCmdAsync(QStringLiteral("wifi_connect %1 %2 %3").arg(auth, b64Ssid, b64Psk), 8000,
                             [this, auth, b64Ssid, b64Psk, pending, c](bool ok, const QString &err) {
                if (ok) {
                    c.send(pending.createReply());
                } else if (auth == QLatin1String("wpa3")) {
                    // Fallback to WPA2-PSK on WPA2/WPA3 mixed APs if strict SAE connect failed
                    sendHostCmdAsync(QStringLiteral("wifi_connect wpa2 %1 %2").arg(b64Ssid, b64Psk), 8000,
                                     [pending, c](bool ok2, const QString &err2) {
                        if (ok2) c.send(pending.createReply());
                        else c.send(pending.createErrorReply(
                                QStringLiteral("net.connman.Error.Failed"),
                                err2.isEmpty() ? QStringLiteral("Android Wi-Fi connect failed") : err2));
                    });
                } else {
                    c.send(pending.createErrorReply(
                            QStringLiteral("net.connman.Error.Failed"),
                            err.isEmpty() ? QStringLiteral("Android Wi-Fi connect failed") : err));
                }
            });
        });
    }

public:
    explicit SfosConnmanBridge(QObject *parent = nullptr)
        : QDBusVirtualObject(parent),
          bus(QDBusConnection::systemBus()),
          agentWatcher(QString(), bus, QDBusServiceWatcher::WatchForUnregistration) {
        connect(&pollTimer, &QTimer::timeout, this, [this] { pollState(false); });
        connect(&cmdTimer, &QTimer::timeout, this, [this] { pollPendingCmds(); });
        connect(&agentWatcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &owner) {
            agentWatcher.removeWatchedService(owner);
            cachedCallerUids.remove(owner);
            if (agentOwner == owner) {
                agentOwner.clear();
                agentPath.clear();
            }
        });
    }

    bool start() {
        qDBusRegisterMetaType<BusEntry>();
        qDBusRegisterMetaType<QList<BusEntry>>();
        if (!bus.isConnected()) {
            fprintf(stderr, "sfos-connman-bridge: system bus unavailable\n");
            return false;
        }
        sweepStaleRespFiles(QDateTime::currentMSecsSinceEpoch());
        pollState(true);
        if (!bus.registerVirtualObject(QStringLiteral("/"), this, QDBusConnection::SubPath)) {
            fprintf(stderr, "sfos-connman-bridge: registerVirtualObject failed\n");
            return false;
        }
        if (!bus.registerService(QStringLiteral("net.connman"))) {
            fprintf(stderr, "sfos-connman-bridge: registerService(net.connman) failed: %s\n",
                    qPrintable(bus.lastError().message()));
            return false;
        }
        pollTimer.start(1000);
        fprintf(stderr, "sfos-connman-bridge: active on system D-Bus as net.connman\n");
        return true;
    }

    QString introspect(const QString &path) const override {
        if (path == QLatin1String("/")) {
            return QStringLiteral(
                "<node>"
                "<interface name='net.connman.Manager'>"
                "<method name='GetProperties'><arg type='a{sv}' direction='out'/></method>"
                "<method name='SetProperty'><arg type='s' direction='in'/><arg type='v' direction='in'/></method>"
                "<method name='GetTechnologies'><arg type='a(oa{sv})' direction='out'/></method>"
                "<method name='GetServices'><arg type='a(oa{sv})' direction='out'/></method>"
                "<method name='RegisterAgent'><arg type='o' direction='in'/></method>"
                "<method name='UnregisterAgent'><arg type='o' direction='in'/></method>"
                "<method name='GetTetheringClientsDetails'><arg type='a{sv}' direction='out'/></method>"
                "</interface>"
                "</node>");
        }
        return {};
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString iface = msg.interface();
        const QString path = msg.path();
        const QString method = msg.member();

        if (path == QLatin1String("/") && (iface == rootIface || iface.isEmpty())) {
            if (method == QLatin1String("GetProperties")) return conn.send(msg.createReply(managerProps));
            if (method == QLatin1String("GetTechnologies")) return conn.send(msg.createReply(toEntryList(technologies)));
            if (method == QLatin1String("GetServices")) return conn.send(msg.createReply(toEntryList(services)));
            if (method == QLatin1String("GetTetheringClientsDetails")) return conn.send(msg.createReply(QVariantMap()));

            if (method == QLatin1String("RegisterAgent") && !msg.arguments().isEmpty()) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                if (!agentOwner.isEmpty() && agentOwner != msg.service()) {
                    agentWatcher.removeWatchedService(agentOwner);
                }
                agentOwner = msg.service();
                agentPath = msg.arguments().first().value<QDBusObjectPath>().path();
                if (!agentOwner.isEmpty() && !agentWatcher.watchedServices().contains(agentOwner)) {
                    agentWatcher.addWatchedService(agentOwner);
                }
                return conn.send(msg.createReply());
            }
            if (method == QLatin1String("UnregisterAgent")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                if (msg.service() == agentOwner) {
                    agentWatcher.removeWatchedService(agentOwner);
                    agentOwner.clear();
                    agentPath.clear();
                }
                return conn.send(msg.createReply());
            }
            if (method == QLatin1String("SetProperty") && msg.arguments().size() == 2) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                const QString key = msg.arguments().at(0).toString();
                const QVariant val = unwrapVariant(msg.arguments().at(1));
                if (key == QLatin1String("OfflineMode")) {
                    msg.setDelayedReply(true);
                    QDBusMessage pending = msg;
                    QDBusConnection c = conn;
                    sendHostCmdAsync(QStringLiteral("offline %1").arg(val.toBool() ? 1 : 0), 4000,
                                     [pending, c](bool ok, const QString &err) {
                        if (ok) c.send(pending.createReply());
                        else c.send(pending.createErrorReply(
                                QStringLiteral("net.connman.Error.Failed"),
                                err.isEmpty() ? QStringLiteral("OfflineMode toggle failed") : err));
                    });
                    return true;
                }
            }
        }

        if ((iface == techIface || iface.isEmpty()) && technologies.contains(path)) {
            if (method == QLatin1String("GetProperties")) return conn.send(msg.createReply(technologies.value(path)));
            if (method == QLatin1String("Scan")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                if (!path.endsWith(QStringLiteral("/wifi"))) return conn.send(msg.createReply());
                msg.setDelayedReply(true);
                QDBusMessage pending = msg;
                QDBusConnection c = conn;
                sendHostCmdAsync(QStringLiteral("wifi_scan"), 5000,
                                 [pending, c](bool ok, const QString &err) {
                    if (ok) c.send(pending.createReply());
                    else c.send(pending.createErrorReply(
                            QStringLiteral("net.connman.Error.Failed"),
                            err.isEmpty() ? QStringLiteral("Wi-Fi scan failed") : err));
                });
                return true;
            }
            if (method == QLatin1String("SetProperty") && msg.arguments().size() == 2) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                const QString key = msg.arguments().at(0).toString();
                const QVariant val = unwrapVariant(msg.arguments().at(1));
                if (key == QLatin1String("Powered")) {
                    const bool on = val.toBool();
                    if (path.endsWith(QStringLiteral("/wifi"))) {
                        msg.setDelayedReply(true);
                        QDBusMessage pending = msg;
                        QDBusConnection c = conn;
                        sendHostCmdAsync(QStringLiteral("wifi_power %1").arg(on ? 1 : 0), 4000,
                                         [pending, c](bool ok, const QString &err) {
                            if (ok) c.send(pending.createReply());
                            else c.send(pending.createErrorReply(
                                    QStringLiteral("net.connman.Error.Failed"),
                                    err.isEmpty() ? QStringLiteral("Wi-Fi power toggle failed") : err));
                        });
                        return true;
                    }
                    if (path.endsWith(QStringLiteral("/bluetooth"))) {
                        msg.setDelayedReply(true);
                        QDBusMessage pending = msg;
                        QDBusConnection c = conn;
                        sendHostCmdAsync(QStringLiteral("bt_power %1").arg(on ? 1 : 0), 4000,
                                         [pending, c](bool ok, const QString &err) {
                            if (ok) c.send(pending.createReply());
                            else c.send(pending.createErrorReply(
                                    QStringLiteral("net.connman.Error.Failed"),
                                    err.isEmpty() ? QStringLiteral("Bluetooth power toggle failed") : err));
                        });
                        return true;
                    }
                    if (path.endsWith(QStringLiteral("/gps"))) {
                        hasUserGpsOverride = true;
                        userGpsPowered = on;
                        gpsPowered = on;
                        pollState(true);
                        return conn.send(msg.createReply());
                    }
                }
            }
        }

        if ((iface == svcIface || iface.isEmpty()) && services.contains(path)) {
            if (method == QLatin1String("GetProperties")) return conn.send(msg.createReply(services.value(path)));
            if (method == QLatin1String("Connect")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                handleConnectService(path, msg, conn);
                return true;
            }
            if (method == QLatin1String("Remove")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                const QString ssid = serviceSsid.value(path);
                if (ssid.isEmpty()) return conn.send(msg.createReply());
                msg.setDelayedReply(true);
                QDBusMessage pending = msg;
                QDBusConnection c = conn;
                const QString b64Ssid = QString::fromLatin1(ssid.toUtf8().toBase64());
                sendHostCmdAsync(QStringLiteral("wifi_forget ") + b64Ssid, 4000,
                                 [pending, c](bool ok, const QString &err) {
                    if (ok) c.send(pending.createReply());
                    else c.send(pending.createErrorReply(
                            QStringLiteral("net.connman.Error.Failed"),
                            err.isEmpty() ? QStringLiteral("Wi-Fi forget failed") : err));
                });
                return true;
            }
            if (method == QLatin1String("Disconnect")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                return conn.send(msg.createReply());
            }
            if (method == QLatin1String("CheckAccess")) {
                auto rep = msg.createReply();
                rep << uint(0) << uint(0) << uint(0xFF);
                return conn.send(rep);
            }
            if (method == QLatin1String("SetProperty")) {
                if (!isAuthorizedMutator(msg, conn)) {
                    return conn.send(msg.createErrorReply(QStringLiteral("net.connman.Error.PermissionDenied"),
                                                          QStringLiteral("Not authorized")));
                }
                return conn.send(msg.createReply());
            }
        }

        return false;
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    SfosConnmanBridge bridge;
    if (!bridge.start()) return 1;
    return app.exec();
}
