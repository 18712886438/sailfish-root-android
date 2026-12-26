// Sailfish OS 5.2 Orientation & Sensorfw Bridge
// Connects to Android SailfishOrientationBridge via /run/sfos-bridge/orientation.sock
// and feeds real Sailfish Lipstick QOrientationSensor via:
//   1. com.nokia.SensorService on system D-Bus (/SensorManager + /SensorManager/orientationsensor)
//   2. /run/sensord.sock binary SocketHandler protocol (exact sensorfw TimedUnsigned framing)
//   3. User dconf /lipstick/orientationLock sync ('dynamic' when Android auto-rotate ON,
//      'portrait' when Android auto-rotate OFF) without PAM /bin/su session churn.
//
// Dependencies: Qt5Core + Qt5DBus only (POSIX AF_UNIX + QSocketNotifier, zero moc).

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QMap>
#include <QtCore/QProcess>
#include <QtCore/QProcessEnvironment>
#include <QtCore/QSocketNotifier>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QVector>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusConnectionInterface>
#include <QtDBus/QDBusError>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusMetaType>
#include <QtDBus/QDBusReply>
#include <QtDBus/QDBusServiceWatcher>
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusVirtualObject>

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

// Wire layout matching Sailfish sensorfw's TimedUnsigned (datatypes/timedunsigned.h + genericdata.h)
// on aarch64: quint64 timestamp_ (microseconds) + unsigned int value_ + 4-byte tail padding.
struct SensorfwTimedUnsigned {
    quint64 timestamp = 0;
    quint32 value = 0;
    quint32 padding = 0;
};
static_assert(sizeof(SensorfwTimedUnsigned) == 16, "TimedUnsigned size must be 16 bytes on aarch64");

// D-Bus marshalling for sensorfw's Unsigned struct "(tu)".
struct SensorfwUnsigned {
    quint64 timestamp = 0;
    quint32 value = 0;
};
Q_DECLARE_METATYPE(SensorfwUnsigned)

static QDBusArgument &operator<<(QDBusArgument &out, const SensorfwUnsigned &u) {
    out.beginStructure();
    out << u.timestamp << u.value;
    out.endStructure();
    return out;
}

static const QDBusArgument &operator>>(const QDBusArgument &in, SensorfwUnsigned &u) {
    in.beginStructure();
    in >> u.timestamp >> u.value;
    in.endStructure();
    return in;
}

// D-Bus DataRange "(ddd)" and IntegerRange "(ii)" used by libsensorclient-qt5.
struct SensorfwDataRange {
    double min = 0.0;
    double max = 0.0;
    double resolution = 0.0;
};
Q_DECLARE_METATYPE(SensorfwDataRange)
Q_DECLARE_METATYPE(QList<SensorfwDataRange>)

static QDBusArgument &operator<<(QDBusArgument &out, const SensorfwDataRange &r) {
    out.beginStructure();
    out << r.min << r.max << r.resolution;
    out.endStructure();
    return out;
}

static const QDBusArgument &operator>>(const QDBusArgument &in, SensorfwDataRange &r) {
    in.beginStructure();
    in >> r.min >> r.max >> r.resolution;
    in.endStructure();
    return in;
}

struct SensorfwIntRange {
    qint32 min = 0;
    qint32 max = 0;
};
Q_DECLARE_METATYPE(SensorfwIntRange)
Q_DECLARE_METATYPE(QList<SensorfwIntRange>)

static QDBusArgument &operator<<(QDBusArgument &out, const SensorfwIntRange &r) {
    out.beginStructure();
    out << r.min << r.max;
    out.endStructure();
    return out;
}

static const QDBusArgument &operator>>(const QDBusArgument &in, SensorfwIntRange &r) {
    in.beginStructure();
    in >> r.min >> r.max;
    in.endStructure();
    return in;
}

namespace {
static constexpr const char *kOrientSock   = "/run/sfos-bridge/orientation.sock";
static constexpr const char *kSensordSock  = "/run/sensord.sock";
static constexpr const char *kSensorSvc    = "com.nokia.SensorService";
static constexpr const char *kManagerPath  = "/SensorManager";
static constexpr const char *kOrientPath   = "/SensorManager/orientationsensor";
static constexpr const char *kManagerIface = "local.SensorManager";
static constexpr const char *kOrientIface  = "local.OrientationSensor";
static constexpr const char *kPropsIface   = "org.freedesktop.DBus.Properties";

static constexpr uid_t kDefaultUserUid     = 100000;
static constexpr gid_t kDefaultUserGid     = 100000;
static constexpr int   kMaxPendingClients  = 16;
static constexpr int   kMaxActiveSessions  = 64;
static constexpr qint64 kPendingTimeoutMs  = 2000;
static constexpr int   kMaxSessionTxBytes  = 64 * 1024;

// Sailfish sensorfw PoseData::Orientation enum (datatypes/posedata.h):
//   0=Undefined, 1=LeftUp (InvLandscape), 2=RightUp (Landscape),
//   3=BottomUp (InvPortrait), 4=BottomDown (Portrait/TopUp), 5=FaceDown, 6=FaceUp.
static constexpr quint32 kPoseLeftUp     = 1;
static constexpr quint32 kPoseRightUp    = 2;
static constexpr quint32 kPoseBottomUp   = 3;
static constexpr quint32 kPoseBottomDown = 4;

static quint64 monotonicMicros() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return quint64(ts.tv_sec) * 1000000ULL + quint64(ts.tv_nsec) / 1000ULL;
}

static quint32 qtOrientToPose(int qtOrient) {
    switch (qtOrient) {
        case 1: return kPoseBottomDown; // Qt::PortraitOrientation -> TopUp
        case 2: return kPoseRightUp;    // Qt::LandscapeOrientation -> RightUp
        case 4: return kPoseBottomUp;   // Qt::InvertedPortraitOrientation -> TopDown
        case 8: return kPoseLeftUp;     // Qt::InvertedLandscapeOrientation -> LeftUp
        default: return kPoseBottomDown;
    }
}

static QVector<gid_t> resolveDefaultUserGroups() {
    int ngroups = 16;
    QVector<gid_t> groups(ngroups);
    if (::getgrouplist("defaultuser", kDefaultUserGid, groups.data(), &ngroups) == -1 && ngroups > 0 && ngroups <= 128) {
        groups.resize(ngroups);
        if (::getgrouplist("defaultuser", kDefaultUserGid, groups.data(), &ngroups) >= 0) {
            groups.resize(ngroups);
            return groups;
        }
    } else if (ngroups > 0) {
        groups.resize(ngroups);
        return groups;
    }
    return QVector<gid_t>{kDefaultUserGid, 994, 990, 63, 39, 100};
}

class DefaultUserProcess final : public QProcess {
    QVector<gid_t> gids;
public:
    explicit DefaultUserProcess(const QVector<gid_t> &groups, QObject *parent = nullptr)
        : QProcess(parent), gids(groups) {}
protected:
    void setupChildProcess() override {
        (void)::setpgid(0, 0);
        if (!gids.isEmpty()) {
            (void)::setgroups(size_t(gids.size()), gids.constData());
        } else {
            const gid_t baseGid = kDefaultUserGid;
            (void)::setgroups(1, &baseGid);
        }
        if (::setresgid(kDefaultUserGid, kDefaultUserGid, kDefaultUserGid) != 0) _exit(126);
        if (::setresuid(kDefaultUserUid, kDefaultUserUid, kDefaultUserUid) != 0) _exit(126);
    }
};

static void stopProcessAsync(QProcess *proc) {
    if (!proc) return;
    QObject::disconnect(proc, nullptr, nullptr, nullptr);
    QObject::connect(proc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                     proc, &QObject::deleteLater);
    if (proc->state() == QProcess::NotRunning) {
        proc->deleteLater();
        return;
    }
    const qint64 pid = proc->processId();
    if (pid > 1) (void)::kill(-pid_t(pid), SIGTERM);
    else proc->terminate();
    QTimer::singleShot(200, proc, [proc, pid] {
        if (proc->state() != QProcess::NotRunning) {
            if (pid > 1) (void)::kill(-pid_t(pid), SIGKILL);
            proc->kill();
        }
    });
}
} // namespace

class SfosOrientationBridge final : public QDBusVirtualObject {
    QDBusConnection bus = QDBusConnection::systemBus();
    QDBusServiceWatcher watcher;
    QTimer reconnectTimer;
    QTimer dconfRetryTimer;
    QTimer pendingSweepTimer;
    QVector<gid_t> defaultUserGroups;
    QMap<QString, uint> cachedCallerUids;

    // Client connection to Android /run/sfos-bridge/orientation.sock
    int hostFd = -1;
    QSocketNotifier *hostNotifier = nullptr;

    // Server socket /run/sensord.sock for Sailfish libsensorclient-qt5 (Lipstick)
    int sensordListenFd = -1;
    QSocketNotifier *sensordAcceptNotifier = nullptr;

    struct PendingClient {
        int fd = -1;
        uid_t peerUid = UINT_MAX;
        qint64 deadlineMs = 0;
        QSocketNotifier *readNotifier = nullptr;
        QSocketNotifier *writeNotifier = nullptr;
        QByteArray rxBuf;
        QByteArray txBuf;
    };
    QMap<int, PendingClient> pendingSockets; // fd -> PendingClient

    struct Session {
        int id = 0;
        QString owner;
        uint ownerUid = UINT_MAX;
        int sockFd = -1;
        QSocketNotifier *readNotifier = nullptr;
        QSocketNotifier *writeNotifier = nullptr;
        QByteArray txBuf;
        bool started = false;
    };
    int nextSessionId = 1;
    QMap<int, Session> sessions; // sessionId -> Session

    bool autoRotateEnabled = false;
    bool haveAutoRotateState = false;
    bool dconfSynced = false;
    QString desiredDconfLock;
    QString inFlightDconfLock;
    QProcess *dconfProc = nullptr;
    int currentQtOrient = 1;
    quint32 currentPose = kPoseBottomDown;
    quint64 currentTimestamp = 0;
    int threshold = 0;

    bool resolveCallerUid(const QDBusMessage &msg, const QDBusConnection &conn, uint &outUid) {
        const QString sender = msg.service();
        if (sender.isEmpty()) return false;
        if (!cachedCallerUids.contains(sender)) {
            QDBusConnectionInterface *ifc = conn.interface();
            if (!ifc) return false;
            const QDBusReply<uint> rep = ifc->serviceUid(sender);
            if (!rep.isValid()) return false;
            cachedCallerUids.insert(sender, rep.value());
        }
        outUid = cachedCallerUids.value(sender, UINT_MAX);
        return (outUid == 0U || outUid == uint(kDefaultUserUid));
    }

    void closeHostSocket() {
        if (hostNotifier) {
            hostNotifier->setEnabled(false);
            hostNotifier->deleteLater();
            hostNotifier = nullptr;
        }
        if (hostFd >= 0) {
            ::close(hostFd);
            hostFd = -1;
        }
    }

    void tryConnectHost() {
        if (hostFd >= 0) return;
        if (!QFile::exists(QString::fromLatin1(kOrientSock))) return;
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, kOrientSock, sizeof(addr.sun_path) - 1);
        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            return;
        }
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        hostFd = fd;
        hostNotifier = new QSocketNotifier(hostFd, QSocketNotifier::Read, this);
        connect(hostNotifier, &QSocketNotifier::activated, this, [this](int) { onHostReadable(); });
        fprintf(stderr, "sfos-orientation-bridge: connected to %s\n", kOrientSock);
    }

    void onHostReadable() {
        if (hostFd < 0) return;
        unsigned char buf[64];
        bool gotAny = false;
        unsigned char lastWire = 0;
        for (;;) {
            const ssize_t n = ::recv(hostFd, buf, sizeof(buf), 0);
            if (n > 0) {
                lastWire = buf[n - 1];
                gotAny = true;
            } else if (n == 0) {
                fprintf(stderr, "sfos-orientation-bridge: host socket closed\n");
                closeHostSocket();
                return;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                closeHostSocket();
                return;
            }
        }
        if (gotAny) applyHostWireByte(lastWire);
    }

    void applyHostWireByte(unsigned char wire) {
        const bool autoRot = (wire & 0x80) != 0;
        const int qtOrient = wire & 0x0F;
        const quint32 pose = qtOrientToPose(autoRot ? qtOrient : 1);

        const bool autoChanged = !haveAutoRotateState || (autoRot != autoRotateEnabled);
        haveAutoRotateState = true;
        autoRotateEnabled = autoRot;
        currentQtOrient = autoRot ? qtOrient : 1;

        if (autoChanged) {
            desiredDconfLock = autoRot ? QStringLiteral("'dynamic'") : QStringLiteral("'portrait'");
            dconfSynced = false;
            syncOrientationLockDconf();
        }

        const bool poseChanged = (pose != currentPose) || (currentTimestamp == 0);
        currentPose = pose;
        currentTimestamp = monotonicMicros();
        if (poseChanged || autoChanged) {
            fprintf(stderr, "sfos-orientation-bridge: auto=%d qtOrient=%d pose=%u\n",
                    int(autoRot), currentQtOrient, currentPose);
            pushPoseToAllStartedSessions();
        }
    }

    static QString findUserSessionBusPath() {
        const QString p1 = QStringLiteral("/run/user/100000/dbus/user_bus_socket");
        if (QFile::exists(p1)) return p1;
        const QString p2 = QStringLiteral("/run/user/100000/bus");
        if (QFile::exists(p2)) return p2;
        return {};
    }

    void syncOrientationLockDconf() {
        if (desiredDconfLock.isEmpty()) return;
        // Serialize strictly to a single in-flight dconf write; follow-up runs on finished if desiredDconfLock changed.
        if (dconfProc != nullptr) return;

        const QString busSock = findUserSessionBusPath();
        if (busSock.isEmpty()) {
            if (!dconfRetryTimer.isActive()) dconfRetryTimer.start(1500);
            return;
        }

        inFlightDconfLock = desiredDconfLock;
        auto *p = new DefaultUserProcess(defaultUserGroups, this);
        dconfProc = p;

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), QStringLiteral("/home/defaultuser"));
        env.insert(QStringLiteral("USER"), QStringLiteral("defaultuser"));
        env.insert(QStringLiteral("LOGNAME"), QStringLiteral("defaultuser"));
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/100000"));
        env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("unix:path=") + busSock);
        p->setProcessEnvironment(env);

        connect(p, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                this, [this, p](int code, QProcess::ExitStatus status) {
            if (dconfProc == p) dconfProc = nullptr;
            p->deleteLater();

            if (inFlightDconfLock != desiredDconfLock) {
                // Newer toggle arrived while in-flight: immediately write latest target value.
                syncOrientationLockDconf();
                return;
            }
            if (status == QProcess::NormalExit && code == 0) {
                dconfSynced = true;
                dconfRetryTimer.stop();
            } else if (!dconfRetryTimer.isActive()) {
                dconfRetryTimer.start(2000);
            }
        });

        p->start(QStringLiteral("/usr/bin/dconf"),
                 {QStringLiteral("write"), QStringLiteral("/lipstick/orientationLock"), inFlightDconfLock});
    }

    // --- /run/sensord.sock Server (exact sensorfw SocketHandler protocol) ---
    bool startSensordSocket() {
        ::unlink(kSensordSock);
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, kSensordSock, sizeof(addr.sun_path) - 1);
        if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
            fprintf(stderr, "sfos-orientation-bridge: bind(%s) failed: %s\n", kSensordSock, std::strerror(errno));
            ::close(fd);
            return false;
        }
        // Owner = defaultuser (100000), Group = root (0), Mode = 0660:
        // Allows both root (0) and defaultuser (100000, including Lipstick under `sg privileged`)
        // while kernel VFS blocks all other container UIDs before accept().
        (void)::chown(kSensordSock, kDefaultUserUid, 0);
        if (::chmod(kSensordSock, 0660) != 0) {
            ::close(fd);
            ::unlink(kSensordSock);
            return false;
        }
        if (::listen(fd, 16) < 0) {
            ::close(fd);
            ::unlink(kSensordSock);
            return false;
        }
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        sensordListenFd = fd;
        sensordAcceptNotifier = new QSocketNotifier(sensordListenFd, QSocketNotifier::Read, this);
        connect(sensordAcceptNotifier, &QSocketNotifier::activated, this, [this](int) { onSensordAccept(); });
        fprintf(stderr, "sfos-orientation-bridge: listening on %s\n", kSensordSock);
        return true;
    }

    void closePendingClient(int cfd) {
        if (!pendingSockets.contains(cfd)) return;
        PendingClient pc = pendingSockets.take(cfd);
        if (pc.writeNotifier) {
            pc.writeNotifier->setEnabled(false);
            pc.writeNotifier->deleteLater();
        }
        if (pc.readNotifier) {
            pc.readNotifier->setEnabled(false);
            pc.readNotifier->deleteLater();
        }
        if (pc.fd >= 0) ::close(pc.fd);
        if (pendingSockets.isEmpty()) pendingSweepTimer.stop();
    }

    void sweepExpiredPendingClients() {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QList<int> expired;
        for (auto it = pendingSockets.cbegin(); it != pendingSockets.cend(); ++it) {
            if (now >= it->deadlineMs) expired.append(it.key());
        }
        for (int fd : expired) closePendingClient(fd);
        if (pendingSockets.isEmpty()) pendingSweepTimer.stop();
    }

    void onPendingWritable(int cfd) {
        if (!pendingSockets.contains(cfd)) return;
        auto &pc = pendingSockets[cfd];
        while (!pc.txBuf.isEmpty()) {
            const ssize_t w = ::send(cfd, pc.txBuf.constData(), size_t(pc.txBuf.size()), MSG_NOSIGNAL);
            if (w > 0) {
                pc.txBuf.remove(0, int(w));
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                closePendingClient(cfd);
                return;
            }
        }
        if (pc.txBuf.isEmpty() && pc.writeNotifier) {
            pc.writeNotifier->setEnabled(false);
        }
    }

    void onSensordAccept() {
        for (;;) {
            int cfd = ::accept4(sensordListenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                break;
            }

            if (pendingSockets.size() >= kMaxPendingClients || sessions.size() >= kMaxActiveSessions) {
                ::close(cfd);
                continue;
            }

            struct ucred cred{};
            socklen_t credLen = sizeof(cred);
            if (::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &credLen) != 0
                || (cred.uid != 0U && cred.uid != kDefaultUserUid)) {
                fprintf(stderr, "sfos-orientation-bridge: rejected unauthorized sensord.sock peer uid=%u\n",
                        unsigned(cred.uid));
                ::close(cfd);
                continue;
            }

            PendingClient pc;
            pc.fd = cfd;
            pc.peerUid = cred.uid;
            pc.deadlineMs = QDateTime::currentMSecsSinceEpoch() + kPendingTimeoutMs;

            // Exact sensorfw SocketHandler::newConnection() handshake: send "\n" (1 byte).
            const char nl = '\n';
            const ssize_t w = ::send(cfd, &nl, 1, MSG_NOSIGNAL);
            if (w == 0 || (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                ::close(cfd);
                continue;
            }
            if (w != 1) {
                pc.txBuf.append(&nl, 1);
            }

            pc.readNotifier = new QSocketNotifier(cfd, QSocketNotifier::Read, this);
            connect(pc.readNotifier, &QSocketNotifier::activated, this, [this, cfd](int) { onPendingReadable(cfd); });
            pc.writeNotifier = new QSocketNotifier(cfd, QSocketNotifier::Write, this);
            pc.writeNotifier->setEnabled(!pc.txBuf.isEmpty());
            connect(pc.writeNotifier, &QSocketNotifier::activated, this, [this, cfd](int) { onPendingWritable(cfd); });

            pendingSockets.insert(cfd, pc);
            if (!pendingSweepTimer.isActive()) pendingSweepTimer.start(500);
        }
    }

    void onPendingReadable(int cfd) {
        if (!pendingSockets.contains(cfd)) return;
        auto &pc = pendingSockets[cfd];
        char tmp[16];
        const ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
            closePendingClient(cfd);
            return;
        }
        pc.rxBuf.append(tmp, int(n));
        if (pc.rxBuf.size() < int(sizeof(int))) return;

        int sid = -1;
        std::memcpy(&sid, pc.rxBuf.constData(), sizeof(int));
        const uid_t peerUid = pc.peerUid;
        const QByteArray leftoverTx = pc.txBuf;

        if (pc.writeNotifier) {
            pc.writeNotifier->setEnabled(false);
            pc.writeNotifier->deleteLater();
        }
        if (pc.readNotifier) {
            pc.readNotifier->setEnabled(false);
            pc.readNotifier->deleteLater();
        }
        pendingSockets.remove(cfd);
        if (pendingSockets.isEmpty()) pendingSweepTimer.stop();

        // Enforce strict session isolation:
        // 1. sid must exist
        // 2. s.sockFd must not already be attached (prevents hijacking Lipstick's active sid=1!)
        // 3. SO_PEERCRED uid must match the D-Bus owner uid that called requestSensor()
        if (sid >= 0 && sessions.contains(sid)) {
            auto &s = sessions[sid];
            if (s.sockFd >= 0 || uint(peerUid) != s.ownerUid) {
                fprintf(stderr, "sfos-orientation-bridge: rejected sensord.sock sid=%d hijack/mismatch (peerUid=%u ownerUid=%u attached=%d)\n",
                        sid, unsigned(peerUid), unsigned(s.ownerUid), int(s.sockFd >= 0));
                ::close(cfd);
                return;
            }
            s.sockFd = cfd;
            s.txBuf = leftoverTx;
            s.readNotifier = new QSocketNotifier(cfd, QSocketNotifier::Read, this);
            connect(s.readNotifier, &QSocketNotifier::activated, this, [this, sid](int) {
                if (!sessions.contains(sid)) return;
                char d[16];
                const ssize_t r = ::recv(sessions[sid].sockFd, d, sizeof(d), 0);
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    removeSession(sid);
                }
            });
            s.writeNotifier = new QSocketNotifier(cfd, QSocketNotifier::Write, this);
            s.writeNotifier->setEnabled(!s.txBuf.isEmpty());
            connect(s.writeNotifier, &QSocketNotifier::activated, this, [this, sid](int) {
                onSessionWritable(sid);
            });
            if (!s.txBuf.isEmpty()) onSessionWritable(sid);
            if (sessions.contains(sid) && sessions[sid].started) {
                writePoseToSession(sessions[sid]);
            }
        } else {
            ::close(cfd);
        }
    }

    void onSessionWritable(int sid) {
        if (!sessions.contains(sid)) return;
        auto &s = sessions[sid];
        if (s.sockFd < 0) return;
        while (!s.txBuf.isEmpty()) {
            const ssize_t w = ::send(s.sockFd, s.txBuf.constData(), size_t(s.txBuf.size()), MSG_NOSIGNAL);
            if (w > 0) {
                s.txBuf.remove(0, int(w));
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                removeSession(sid);
                return;
            }
        }
        if (s.txBuf.isEmpty() && s.writeNotifier) {
            s.writeNotifier->setEnabled(false);
        }
    }

    void writePoseToSession(Session &s) {
        if (s.sockFd < 0) return;
        const quint32 count = 1;
        SensorfwTimedUnsigned sample{};
        sample.timestamp = currentTimestamp ? currentTimestamp : monotonicMicros();
        sample.value = currentPose;
        sample.padding = 0;

        char pkt[sizeof(quint32) + sizeof(SensorfwTimedUnsigned)];
        std::memcpy(pkt, &count, sizeof(count));
        std::memcpy(pkt + sizeof(count), &sample, sizeof(sample));

        const int pktLen = int(sizeof(pkt));
        if (s.txBuf.size() + pktLen > kMaxSessionTxBytes) {
            // Queue full: close session socket immediately rather than dropping partial binary bytes!
            removeSession(s.id);
            return;
        }
        if (!s.txBuf.isEmpty()) {
            s.txBuf.append(pkt, pktLen);
            if (s.writeNotifier) s.writeNotifier->setEnabled(true);
            return;
        }

        int sent = 0;
        while (sent < pktLen) {
            const ssize_t w = ::send(s.sockFd, pkt + sent, size_t(pktLen - sent), MSG_NOSIGNAL);
            if (w > 0) {
                sent += int(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                s.txBuf.append(pkt + sent, pktLen - sent);
                if (s.writeNotifier) s.writeNotifier->setEnabled(true);
                return;
            } else {
                removeSession(s.id);
                return;
            }
        }
    }

    void pushPoseToAllStartedSessions() {
        const quint64 ts = currentTimestamp ? currentTimestamp : monotonicMicros();
        const QList<int> sids = sessions.keys();
        for (const int sid : sids) {
            if (!sessions.contains(sid)) continue;
            auto &s = sessions[sid];
            if (s.started) writePoseToSession(s);
        }
        // Also emit D-Bus orientationChanged(Unsigned) signal for listeners using D-Bus signal directly.
        auto sig = QDBusMessage::createSignal(
                QString::fromLatin1(kOrientPath),
                QString::fromLatin1(kOrientIface),
                QStringLiteral("orientationChanged"));
        sig << QVariant::fromValue(SensorfwUnsigned{ts, currentPose});
        bus.send(sig);
    }

    void removeSession(int sid) {
        if (!sessions.contains(sid)) return;
        Session s = sessions.take(sid);
        if (s.writeNotifier) {
            s.writeNotifier->setEnabled(false);
            s.writeNotifier->deleteLater();
        }
        if (s.readNotifier) {
            s.readNotifier->setEnabled(false);
            s.readNotifier->deleteLater();
        }
        if (s.sockFd >= 0) ::close(s.sockFd);
    }

    void onOwnerUnregistered(const QString &owner) {
        watcher.removeWatchedService(owner);
        cachedCallerUids.remove(owner);
        QList<int> stale;
        for (auto it = sessions.cbegin(); it != sessions.cend(); ++it) {
            if (it->owner == owner) stale.append(it.key());
        }
        for (int sid : stale) removeSession(sid);
    }

    QVariantMap orientProps() const {
        const quint64 ts = currentTimestamp ? currentTimestamp : monotonicMicros();
        return {
            {"isValid", true},
            {"errorString", QString()},
            {"errorCodeInt", qint32(0)},
            {"description", QStringLiteral("Android Orientation Sensor Bridge")},
            {"id", QStringLiteral("orientationsensor")},
            {"type", QStringLiteral("orientationsensor")},
            {"interval", quint32(0)},
            {"standbyOverride", false},
            {"bufferInterval", quint32(0)},
            {"bufferSize", quint32(1)},
            {"hwBuffering", false},
            {"threshold", qint32(threshold)},
            {"orientation", QVariant::fromValue(SensorfwUnsigned{ts, currentPose})}
        };
    }

public:
    explicit SfosOrientationBridge(QObject *parent = nullptr)
        : QDBusVirtualObject(parent),
          watcher(QString(), bus, QDBusServiceWatcher::WatchForUnregistration),
          defaultUserGroups(resolveDefaultUserGroups()) {
        qDBusRegisterMetaType<SensorfwUnsigned>();
        qDBusRegisterMetaType<SensorfwDataRange>();
        qDBusRegisterMetaType<QList<SensorfwDataRange>>();
        qDBusRegisterMetaType<SensorfwIntRange>();
        qDBusRegisterMetaType<QList<SensorfwIntRange>>();

        connect(&watcher, &QDBusServiceWatcher::serviceUnregistered,
                this, [this](const QString &o) { onOwnerUnregistered(o); });
        connect(&reconnectTimer, &QTimer::timeout, this, [this] { tryConnectHost(); });
        connect(&pendingSweepTimer, &QTimer::timeout, this, [this] { sweepExpiredPendingClients(); });
        connect(&dconfRetryTimer, &QTimer::timeout, this, [this] {
            if (!dconfSynced) syncOrientationLockDconf();
            else dconfRetryTimer.stop();
        });
    }

    ~SfosOrientationBridge() override {
        closeHostSocket();
        if (dconfProc) {
            stopProcessAsync(dconfProc);
            dconfProc = nullptr;
        }
        const QList<int> sids = sessions.keys();
        for (int sid : sids) removeSession(sid);
        const QList<int> pfds = pendingSockets.keys();
        for (int fd : pfds) closePendingClient(fd);
        if (sensordAcceptNotifier) {
            sensordAcceptNotifier->setEnabled(false);
            sensordAcceptNotifier->deleteLater();
        }
        if (sensordListenFd >= 0) ::close(sensordListenFd);
        ::unlink(kSensordSock);
    }

    bool start() {
        if (!bus.isConnected()) {
            fprintf(stderr, "sfos-orientation-bridge: system D-Bus unavailable\n");
            return false;
        }
        if (!startSensordSocket()) {
            return false;
        }
        if (!bus.registerVirtualObject(QString::fromLatin1(kManagerPath), this, QDBusConnection::SubPath)) {
            fprintf(stderr, "sfos-orientation-bridge: registerVirtualObject(%s) failed\n", kManagerPath);
            return false;
        }
        if (!bus.registerService(QString::fromLatin1(kSensorSvc))) {
            fprintf(stderr, "sfos-orientation-bridge: registerService(%s) failed: %s\n",
                    kSensorSvc, qPrintable(bus.lastError().message()));
            return false;
        }
        tryConnectHost();
        reconnectTimer.start(1000);
        fprintf(stderr, "sfos-orientation-bridge: active on system D-Bus as %s\n", kSensorSvc);
        return true;
    }

    QString introspect(const QString &path) const override {
        if (path == QLatin1String(kManagerPath)) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"local.SensorManager\">"
                "  <method name=\"loadPlugin\"><arg type=\"s\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
                "  <method name=\"pluginAvailable\"><arg type=\"s\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
                "  <method name=\"availablePlugins\"><arg type=\"as\" direction=\"out\"/></method>"
                "  <method name=\"availableSensorPlugins\"><arg type=\"as\" direction=\"out\"/></method>"
                "  <method name=\"requestSensor\"><arg type=\"s\" direction=\"in\"/><arg type=\"x\" direction=\"in\"/><arg type=\"i\" direction=\"out\"/></method>"
                "  <method name=\"releaseSensor\"><arg type=\"s\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/><arg type=\"x\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
                "  <property name=\"errorString\" type=\"s\" access=\"read\"/>"
                "  <property name=\"errorCodeInt\" type=\"i\" access=\"read\"/>"
                "</interface>"
                "<node name=\"orientationsensor\"/>"
                "</node>");
        }
        return QStringLiteral(
            "<node>"
            "<interface name=\"local.OrientationSensor\">"
            "  <method name=\"start\"><arg type=\"i\" direction=\"in\"/></method>"
            "  <method name=\"stop\"><arg type=\"i\" direction=\"in\"/></method>"
            "  <method name=\"orientation\"><arg type=\"(tu)\" direction=\"out\"/></method>"
            "  <method name=\"threshold\"><arg type=\"i\" direction=\"out\"/></method>"
            "  <method name=\"setThreshold\"><arg type=\"i\" direction=\"in\"/></method>"
            "  <method name=\"setInterval\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/></method>"
            "  <method name=\"setDataRate\"><arg type=\"i\" direction=\"in\"/><arg type=\"d\" direction=\"in\"/></method>"
            "  <method name=\"setDefaultInterval\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
            "  <method name=\"setStandbyOverride\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
            "  <method name=\"setDownsampling\"><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"in\"/></method>"
            "  <method name=\"setBufferInterval\"><arg type=\"i\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>"
            "  <method name=\"setBufferSize\"><arg type=\"i\" direction=\"in\"/><arg type=\"u\" direction=\"in\"/></method>"
            "  <method name=\"setDataRangeIndex\"><arg type=\"i\" direction=\"in\"/><arg type=\"i\" direction=\"in\"/><arg type=\"b\" direction=\"out\"/></method>"
            "  <method name=\"getAvailableIntervals\"><arg type=\"a(ddd)\" direction=\"out\"/></method>"
            "  <method name=\"getAvailableDataRanges\"><arg type=\"a(ddd)\" direction=\"out\"/></method>"
            "  <method name=\"getCurrentDataRange\"><arg type=\"(ddd)\" direction=\"out\"/></method>"
            "  <method name=\"getAvailableBufferIntervals\"><arg type=\"a(ii)\" direction=\"out\"/></method>"
            "  <method name=\"getAvailableBufferSizes\"><arg type=\"a(ii)\" direction=\"out\"/></method>"
            "  <signal name=\"orientationChanged\"><arg type=\"(tu)\"/></signal>"
            "</interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString path = msg.path();
        const QString iface = msg.interface();
        const QString method = msg.member();

        if (path == QLatin1String(kManagerPath)) {
            if (iface == QLatin1String(kPropsIface)) {
                QVariantMap mp{{"errorString", QString()}, {"errorCodeInt", qint32(0)}, {"magneticDeviation", qint32(0)}};
                if (method == QLatin1String("GetAll")) return conn.send(msg.createReply(mp));
                if (method == QLatin1String("Get") && msg.arguments().size() >= 2) {
                    const QString k = msg.arguments().at(1).toString();
                    return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(mp.value(k)))));
                }
            }
            if (iface == QLatin1String(kManagerIface) || iface.isEmpty()) {
                if (method == QLatin1String("loadPlugin") || method == QLatin1String("pluginAvailable")) {
                    const QString name = msg.arguments().value(0).toString();
                    const bool ok = (name == QLatin1String("orientationsensor"));
                    return conn.send(msg.createReply(ok));
                }
                if (method == QLatin1String("availablePlugins") || method == QLatin1String("availableSensorPlugins")) {
                    return conn.send(msg.createReply(QStringList{QStringLiteral("orientationsensor")}));
                }
                if (method == QLatin1String("requestSensor")) {
                    uint callerUid = UINT_MAX;
                    if (!resolveCallerUid(msg, conn, callerUid)) {
                        return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                              QStringLiteral("Not authorized")));
                    }
                    const QString id = msg.arguments().value(0).toString();
                    if (id != QLatin1String("orientationsensor") || sessions.size() >= kMaxActiveSessions) {
                        return conn.send(msg.createReply(qint32(-1)));
                    }
                    if (!msg.service().isEmpty() && !watcher.watchedServices().contains(msg.service())) {
                        watcher.addWatchedService(msg.service());
                    }
                    const int sid = nextSessionId++;
                    if (nextSessionId <= 0) nextSessionId = 1;
                    Session s;
                    s.id = sid;
                    s.owner = msg.service();
                    s.ownerUid = callerUid;
                    sessions.insert(sid, s);
                    return conn.send(msg.createReply(qint32(sid)));
                }
                if (method == QLatin1String("releaseSensor")) {
                    const int sid = msg.arguments().value(1).toInt();
                    if (!sessions.contains(sid) || sessions[sid].owner != msg.service()) {
                        return conn.send(msg.createReply(false));
                    }
                    removeSession(sid);
                    return conn.send(msg.createReply(true));
                }
                if (method == QLatin1String("errorString")) return conn.send(msg.createReply(QString()));
                if (method == QLatin1String("errorCodeInt")) return conn.send(msg.createReply(qint32(0)));
                if (method == QLatin1String("magneticDeviation")) return conn.send(msg.createReply(0.0));
                if (method == QLatin1String("setMagneticDeviation")) {
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
            }
        }

        if (path == QLatin1String(kOrientPath)) {
            if (iface == QLatin1String(kPropsIface)) {
                const QVariantMap op = orientProps();
                if (method == QLatin1String("GetAll")) return conn.send(msg.createReply(op));
                if (method == QLatin1String("Get") && msg.arguments().size() >= 2) {
                    const QString k = msg.arguments().at(1).toString();
                    if (!op.contains(k)) return conn.send(msg.createErrorReply(QDBusError::UnknownProperty, k));
                    return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(op.value(k)))));
                }
                if (method == QLatin1String("Set") && msg.arguments().size() >= 3) {
                    uint callerUid = UINT_MAX;
                    if (!resolveCallerUid(msg, conn, callerUid)) {
                        return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                              QStringLiteral("Not authorized")));
                    }
                    if (msg.arguments().at(1).toString() == QLatin1String("threshold")) {
                        QVariant v = msg.arguments().at(2);
                        if (v.canConvert<QDBusVariant>()) v = v.value<QDBusVariant>().variant();
                        threshold = v.toInt();
                    }
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
            }
            if (iface == QLatin1String(kOrientIface) || iface.isEmpty()) {
                if (method == QLatin1String("start")) {
                    const int sid = msg.arguments().value(0).toInt();
                    if (!sessions.contains(sid) || sessions[sid].owner != msg.service()) {
                        return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                              QStringLiteral("Invalid sensor session")));
                    }
                    sessions[sid].started = true;
                    writePoseToSession(sessions[sid]);
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
                if (method == QLatin1String("stop")) {
                    const int sid = msg.arguments().value(0).toInt();
                    if (!sessions.contains(sid) || sessions[sid].owner != msg.service()) {
                        return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                              QStringLiteral("Invalid sensor session")));
                    }
                    sessions[sid].started = false;
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
                if (method == QLatin1String("orientation")) {
                    const quint64 ts = currentTimestamp ? currentTimestamp : monotonicMicros();
                    return conn.send(msg.createReply(QVariant::fromValue(SensorfwUnsigned{ts, currentPose})));
                }
                if (method == QLatin1String("threshold")) return conn.send(msg.createReply(qint32(threshold)));
                if (method == QLatin1String("setThreshold")) {
                    uint callerUid = UINT_MAX;
                    if (!resolveCallerUid(msg, conn, callerUid)) {
                        return conn.send(msg.createErrorReply(QDBusError::AccessDenied,
                                                              QStringLiteral("Not authorized")));
                    }
                    threshold = msg.arguments().value(0).toInt();
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
                if (method == QLatin1String("isValid")) return conn.send(msg.createReply(true));
                if (method == QLatin1String("errorString")) return conn.send(msg.createReply(QString()));
                if (method == QLatin1String("errorCodeInt")) return conn.send(msg.createReply(qint32(0)));
                if (method == QLatin1String("description")) return conn.send(msg.createReply(QStringLiteral("Android Orientation Sensor Bridge")));
                if (method == QLatin1String("id") || method == QLatin1String("type"))
                    return conn.send(msg.createReply(QStringLiteral("orientationsensor")));
                if (method == QLatin1String("interval") || method == QLatin1String("bufferInterval"))
                    return conn.send(msg.createReply(quint32(0)));
                if (method == QLatin1String("bufferSize")) return conn.send(msg.createReply(quint32(1)));
                if (method == QLatin1String("standbyOverride") || method == QLatin1String("hwBuffering"))
                    return conn.send(msg.createReply(false));
                if (method == QLatin1String("setDefaultInterval")
                        || method == QLatin1String("setStandbyOverride")
                        || method == QLatin1String("setDataRangeIndex")) {
                    return conn.send(msg.createReply(true));
                }
                if (method == QLatin1String("getAvailableIntervals")
                        || method == QLatin1String("getAvailableDataRanges")) {
                    QList<SensorfwDataRange> list{SensorfwDataRange{0.0, 6.0, 1.0}};
                    return conn.send(msg.createReply(QVariant::fromValue(list)));
                }
                if (method == QLatin1String("getCurrentDataRange")) {
                    return conn.send(msg.createReply(QVariant::fromValue(SensorfwDataRange{0.0, 6.0, 1.0})));
                }
                if (method == QLatin1String("getAvailableBufferIntervals")
                        || method == QLatin1String("getAvailableBufferSizes")) {
                    QList<SensorfwIntRange> list{SensorfwIntRange{1, 1}};
                    return conn.send(msg.createReply(QVariant::fromValue(list)));
                }
                if (method == QLatin1String("setInterval") || method == QLatin1String("setDataRate")
                        || method == QLatin1String("setDownsampling")
                        || method == QLatin1String("setBufferInterval")
                        || method == QLatin1String("setBufferSize")
                        || method == QLatin1String("requestDataRange")
                        || method == QLatin1String("removeDataRangeRequest")) {
                    return !msg.isReplyRequired() || conn.send(msg.createReply());
                }
            }
        }
        return false;
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    SfosOrientationBridge bridge;
    if (!bridge.start()) return 1;
    return app.exec();
}
