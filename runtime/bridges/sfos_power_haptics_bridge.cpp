// Sailfish OS 5.2 Power, Brightness, Haptics (NGFD) & PulseAudio Volume Bridge
// Runs as root on the system D-Bus and bridges:
//   1. Android Battery / Charging / Power-Save (/run/sfos-bridge/power.sock) ->
//      org.freedesktop.UPower (for Sailfish MCE battery-upower.so) + MCE PSM config.
//   2. Bidirectional Sailfish Top Menu / Settings Display brightness slider <->
//      Android screen/window brightness via com.nokia.mce.signal.config_change_ind
//      and com.nokia.mce.request.set_config (+ virtual /run/sfos-power/{brightness,max_brightness}).
//   3. Sailfish NGFD D-Bus backend (com.nokia.NonGraphicFeedback1.Backend at
//      /com/nokia/NonGraphicFeedback1) -> Android VibratorManager (/run/sfos-bridge/haptics.sock)
//      + real Sailfish notification/ringtone/alarm/UI sounds via PulseAudio paplay.
//   4. Bidirectional PulseAudio default sink volume <-> Android STREAM_MUSIC volume
//      using direct non-PAM setgroups/setresgid/setresuid/setpgid/execve.
//
// Dependencies: Qt5Core + Qt5DBus only (POSIX AF_UNIX + QSocketNotifier + moc).

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
#include <QtCore/QProcess>
#include <QtCore/QProcessEnvironment>
#include <QtCore/QRegularExpression>
#include <QtCore/QSocketNotifier>
#include <QtCore/QTimer>
#include <QtCore/QVector>
#include <QtDBus/QDBusArgument>
#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusConnectionInterface>
#include <QtDBus/QDBusError>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusMetaType>
#include <QtDBus/QDBusObjectPath>
#include <QtDBus/QDBusPendingCall>
#include <QtDBus/QDBusPendingCallWatcher>
#include <QtDBus/QDBusReply>
#include <QtDBus/QDBusServiceWatcher>
#include <QtDBus/QDBusVariant>
#include <QtDBus/QDBusVirtualObject>

#include <cerrno>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <grp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
static constexpr const char *kPowerSock      = "/run/sfos-bridge/power.sock";
static constexpr const char *kHapticsSock    = "/run/sfos-bridge/haptics.sock";
static constexpr const char *kVirtualBlDir   = "/run/sfos-power";
static constexpr const char *kVirtualBlFile  = "/run/sfos-power/brightness";
static constexpr const char *kVirtualMaxFile = "/run/sfos-power/max_brightness";
static constexpr const char *kPulseSockPath  = "/run/user/100000/pulse/native";
static constexpr const char *kUPowerService  = "org.freedesktop.UPower";
static constexpr const char *kUPowerPath     = "/org/freedesktop/UPower";
static constexpr const char *kUPowerBatPath  = "/org/freedesktop/UPower/devices/battery_BAT0";
static constexpr const char *kUPowerDispPath = "/org/freedesktop/UPower/devices/DisplayDevice";
static constexpr const char *kNgfService     = "com.nokia.NonGraphicFeedback1.Backend";
static constexpr const char *kNgfPath        = "/com/nokia/NonGraphicFeedback1";
static constexpr const char *kNgfIface       = "com.nokia.NonGraphicFeedback1";
static constexpr const char *kNgfBackIface   = "com.nokia.NonGraphicFeedback1.Backend";
static constexpr const char *kMceService     = "com.nokia.mce";
static constexpr const char *kMceReqPath     = "/com/nokia/mce/request";
static constexpr const char *kMceReqIface    = "com.nokia.mce.request";
static constexpr const char *kMceSigPath     = "/com/nokia/mce/signal";
static constexpr const char *kMceSigIface    = "com.nokia.mce.signal";
static constexpr const char *kPropsIface     = "org.freedesktop.DBus.Properties";

static constexpr const char *kKeyBrightness     = "/system/osso/dsm/display/display_brightness";
static constexpr const char *kKeyBrightnessStep = "/system/osso/dsm/display/display_brightness_level_step";
static constexpr const char *kKeyMaxBrightness  = "/system/osso/dsm/display/max_display_brightness_levels";
static constexpr const char *kKeyAlsEnabled     = "/system/osso/dsm/display/als_enabled";
static constexpr const char *kKeyAlsAuto        = "/system/osso/dsm/display/als_autobrightness";
static constexpr const char *kKeyEnablePsm      = "/system/osso/dsm/energymanagement/enable_power_saving";
static constexpr const char *kKeyForcePsm       = "/system/osso/dsm/energymanagement/force_power_saving";

static constexpr uid_t kDefaultUserUid      = 100000;
static constexpr gid_t kDefaultUserGid      = 100000;
static constexpr int   kMaxSocketTxBytes    = 256 * 1024;
static constexpr int   kSoundTimeoutMs      = 60000;

// NGFD Status codes (libngf ABI)
static constexpr quint32 kNgfStatusCompleted = 1;
static constexpr quint32 kNgfStatusPlaying   = 2;
static constexpr quint32 kNgfStatusPaused    = 3;

// UPower Device State enum (matches sailfishos/mce/modules/battery-upower.c)
static constexpr quint32 kUPowerStateUnknown          = 0;
static constexpr quint32 kUPowerStateCharging         = 1;
static constexpr quint32 kUPowerStateDischarging      = 2;
static constexpr quint32 kUPowerStateEmpty            = 3;
static constexpr quint32 kUPowerStateFullyCharged     = 4;
static constexpr quint32 kUPowerStatePendingCharge    = 5;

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

// Direct non-PAM subprocess launcher: drops root -> defaultuser (100000:100000) in its own process group.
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

// Terminates the entire child process group (-pid) and schedules deleteLater() ONLY after QProcess::finished
// so ~QProcess() NEVER blocks the system D-Bus event loop for 30s!
static void stopUserProcAsync(QProcess *proc) {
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

static bool initVirtualBacklightFiles() {
    if (!QDir().mkpath(QString::fromLatin1(kVirtualBlDir))) return false;
    (void)::chmod(kVirtualBlDir, 0755);

    auto writeSysfsInt = [](const char *path, const char *val) -> bool {
        struct stat st{};
        if (::lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
            ::unlink(path);
        }
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0) return false;
        const size_t n = std::strlen(val);
        const bool ok = (::write(fd, val, n) == ssize_t(n));
        (void)::fchmod(fd, 0644);
        ::close(fd);
        return ok;
    };

    const bool okMax = writeSysfsInt(kVirtualMaxFile, "100\n");
    struct stat curSt{};
    bool okCur = (::lstat(kVirtualBlFile, &curSt) == 0 && S_ISREG(curSt.st_mode));
    if (!okCur) okCur = writeSysfsInt(kVirtualBlFile, "80\n");
    return okMax && okCur;
}

static QVariantMap unpackNgfProps(const QVariant &v) {
    QVariantMap out;
    if (v.canConvert<QVariantMap>()) return v.toMap();
    if (v.canConvert<QDBusVariant>()) return unpackNgfProps(v.value<QDBusVariant>().variant());
    if (!v.canConvert<QDBusArgument>()) return out;
    const QDBusArgument arg = v.value<QDBusArgument>();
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
    } else if (arg.currentType() == QDBusArgument::ArrayType) {
        // libngf0 may marshal proplist as a(sv) (array of (string, variant) structs).
        arg.beginArray();
        while (!arg.atEnd()) {
            arg.beginStructure();
            QString k;
            QDBusVariant val;
            arg >> k >> val;
            arg.endStructure();
            out.insert(k, val.variant());
        }
        arg.endArray();
    }
    return out;
}

static QByteArray frameJsonPacket(const QJsonObject &obj) {
    const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const quint32 len = quint32(payload.size());
    QByteArray pkt;
    pkt.reserve(4 + payload.size());
    pkt.append(char((len >> 24) & 0xFF));
    pkt.append(char((len >> 16) & 0xFF));
    pkt.append(char((len >> 8) & 0xFF));
    pkt.append(char(len & 0xFF));
    pkt.append(payload);
    return pkt;
}

static int connectUnixSocket(const char *path) {
    struct stat st{};
    if (::lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) return -1;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

static bool isAllowedRegularSoundPath(const QString &rawPath, QString *outCanonical) {
    if (rawPath.isEmpty() || rawPath.contains(QChar(0)) || !rawPath.startsWith(QLatin1Char('/'))) {
        return false;
    }
    // Check prefix BEFORE touching the filesystem so root-private directories (/root, etc.) cannot be probed!
    if (!rawPath.startsWith(QStringLiteral("/usr/share/sounds/"))
        && !rawPath.startsWith(QStringLiteral("/home/defaultuser/"))) {
        return false;
    }
    char resolved[PATH_MAX];
    if (::realpath(QFile::encodeName(rawPath).constData(), resolved) == nullptr) {
        return false;
    }
    const QString canon = QFile::decodeName(resolved);
    if (!canon.startsWith(QStringLiteral("/usr/share/sounds/"))
        && !canon.startsWith(QStringLiteral("/home/defaultuser/"))) {
        return false;
    }
    struct stat st{};
    if (::stat(resolved, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    // Must be world-readable or readable by defaultuser (UID 100000) so paplay can open it cleanly.
    const bool readable = ((st.st_mode & S_IROTH) != 0)
            || (st.st_uid == kDefaultUserUid && (st.st_mode & S_IRUSR) != 0);
    if (!readable) return false;
    if (outCanonical) *outCanonical = canon;
    return true;
}

static QString pickSoundFile(const QString &event, const QVariantMap &props) {
    // Allow explicit caller override via NGFD property ONLY for canonicalized regular files
    // under /usr/share/sounds/ or /home/defaultuser/.
    const QString custom = props.value(QStringLiteral("sound.filename")).toString().trimmed();
    QString canonicalCustom;
    if (isAllowedRegularSoundPath(custom, &canonicalCustom)) {
        return canonicalCustom;
    }

    auto firstExisting = [](const QStringList &candidates) -> QString {
        for (const QString &p : candidates) {
            QString canon;
            if (isAllowedRegularSoundPath(p, &canon)) return canon;
        }
        return {};
    };

    if (event == QLatin1String("ringtone") || event == QLatin1String("voip_ringtone")
            || event == QLatin1String("call")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ringtones/stereo/jolla-ringtone.ogg"),
            QStringLiteral("/usr/share/sounds/jolla-ringtones/stereo/jolla-ringtone.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/phone-incoming-call.oga"),
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/jolla-related-message.wav")
        });
    }
    if (event == QLatin1String("clock") || event == QLatin1String("alarm")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ringtones/stereo/jolla-alarm.ogg"),
            QStringLiteral("/usr/share/sounds/jolla-ringtones/stereo/jolla-alarm.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/alarm-clock-elapsed.oga"),
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/general_warning.wav")
        });
    }
    if (event == QLatin1String("sms") || event == QLatin1String("sms_fg")
            || event == QLatin1String("sms_exists") || event == QLatin1String("chat")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/jolla-related-message.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/message-new-instant.oga"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/message.oga")
        });
    }
    if (event == QLatin1String("email") || event == QLatin1String("calendar")
            || event == QLatin1String("social") || event == QLatin1String("notifier")
            || event == QLatin1String("sw_update")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/message.oga"),
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/jolla-related-message.wav")
        });
    }
    if (event == QLatin1String("camera_shutter")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/camera_shutter.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/camera-shutter.oga")
        });
    }
    if (event == QLatin1String("video_record_start") || event == QLatin1String("video_record_stop")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/positive_confirmation.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/complete.oga")
        });
    }
    if (event == QLatin1String("battery_low")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/battery_low.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/dialog-warning.oga")
        });
    }
    if (event == QLatin1String("battery_empty")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/battery_empty.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/dialog-error.oga")
        });
    }
    if (event == QLatin1String("general_warning")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/general_warning.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/dialog-warning.oga")
        });
    }
    if (event == QLatin1String("positive_confirmation")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/positive_confirmation.wav"),
            QStringLiteral("/usr/share/sounds/freedesktop/stereo/complete.oga")
        });
    }
    if (event == QLatin1String("close_app")) {
        return firstExisting({
            QStringLiteral("/usr/share/sounds/jolla-ambient/stereo/close_app.wav")
        });
    }
    return {};
}

struct HapticMapping {
    QString effect; // empty means no vibration
    QString usage;  // touch | notification | ringtone | alarm
    bool repeat = false;
};

static HapticMapping mapNgfHaptic(const QString &event, const QVariantMap &props) {
    if (props.contains(QStringLiteral("media.vibra")) && !props.value(QStringLiteral("media.vibra")).toBool()) {
        return {};
    }
    if (props.value(QStringLiteral("play.mode")).toString() == QLatin1String("silent")) {
        return {};
    }

    const QString customEffect = props.value(QStringLiteral("haptic.effect")).toString().trimmed();
    if (!customEffect.isEmpty()) {
        const QString htype = props.value(QStringLiteral("haptic.type")).toString();
        return {customEffect, htype == QLatin1String("event") ? QStringLiteral("notification") : QStringLiteral("touch"), false};
    }

    if (event == QLatin1String("ringtone") || event == QLatin1String("voip_ringtone")) {
        const bool shortMode = (props.value(QStringLiteral("play.mode")).toString() == QLatin1String("short"));
        return {shortMode ? QStringLiteral("strong") : QStringLiteral("ringtone"),
                QStringLiteral("ringtone"), !shortMode};
    }
    if (event == QLatin1String("clock") || event == QLatin1String("alarm")) {
        return {QStringLiteral("alarm"), QStringLiteral("alarm"), true};
    }
    if (event == QLatin1String("sms") || event == QLatin1String("sms_fg")
            || event == QLatin1String("sms_exists") || event == QLatin1String("chat")
            || event == QLatin1String("email")) {
        return {QStringLiteral("message"), QStringLiteral("notification"), false};
    }
    if (event == QLatin1String("calendar") || event == QLatin1String("social")
            || event == QLatin1String("notifier") || event == QLatin1String("sw_update")
            || event == QLatin1String("general_warning") || event == QLatin1String("battery_low")
            || event == QLatin1String("battery_empty")) {
        return {QStringLiteral("notice"), QStringLiteral("notification"), false};
    }
    if (event == QLatin1String("vibra")) {
        return {QStringLiteral("notice"), QStringLiteral("notification"), false};
    }
    if (event == QLatin1String("feedback_press_weak") || event == QLatin1String("keyboard_letter")
            || event == QLatin1String("pulldown_highlight")) {
        return {QStringLiteral("tick"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("feedback_press") || event == QLatin1String("feedback_alert")
            || event == QLatin1String("keyboard_option") || event == QLatin1String("push_gesture")
            || event == QLatin1String("close_app")) {
        return {QStringLiteral("click"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("feedback_press_strong") || event == QLatin1String("pulldown_lock")
            || event == QLatin1String("positive_confirmation") || event == QLatin1String("unlock_device")
            || event == QLatin1String("pwrkey") || event == QLatin1String("nfc_touch")) {
        return {QStringLiteral("heavy_click"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("unlock_failed")) {
        return {QStringLiteral("double_click"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("feedback_release") || event == QLatin1String("feedback_release_weak")
            || event == QLatin1String("feedback_drag_start")) {
        return {QStringLiteral("tick"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("feedback_release_strong")
            || event == QLatin1String("feedback_drag_cross_boundary")
            || event == QLatin1String("feedback_drag_drop_in_zone")
            || event == QLatin1String("feedback_drag_drop_out_of_zone")) {
        return {QStringLiteral("click"), QStringLiteral("touch"), false};
    }
    if (event == QLatin1String("camera_shutter") || event == QLatin1String("video_record_start")
            || event == QLatin1String("video_record_stop")) {
        return {QStringLiteral("click"), QStringLiteral("touch"), false};
    }
    return {};
}
} // namespace

class UPowerVirtualObject final : public QDBusVirtualObject {
public:
    QVariantMap rootProps{
        {"DaemonVersion", QStringLiteral("0.99.20")},
        {"OnBattery", true},
        {"LidIsClosed", false},
        {"LidIsPresent", false}
    };
    QVariantMap batProps{
        {"NativePath", QStringLiteral("battery")}, // Required exact literal by MCE battery-upower.c
        {"Vendor", QStringLiteral("Android")},
        {"Model", QStringLiteral("Host Battery")},
        {"Type", quint32(2)}, // UPOWER_TYPE_BATTERY
        {"PowerSupply", true},
        {"HasHistory", false},
        {"HasStatistics", false},
        {"Online", false},
        {"IsPresent", true},
        {"IsRechargeable", true},
        {"State", kUPowerStateDischarging},
        {"Percentage", 100.0},
        {"Temperature", 25.0},
        {"Voltage", 4.0},
        {"Technology", quint32(1)} // Li-Ion
    };

    explicit UPowerVirtualObject(QObject *parent = nullptr) : QDBusVirtualObject(parent) {}

    QString introspect(const QString &path) const override {
        if (path == QLatin1String(kUPowerPath)) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"org.freedesktop.UPower\">"
                "  <method name=\"EnumerateDevices\"><arg type=\"ao\" direction=\"out\"/></method>"
                "  <method name=\"GetDisplayDevice\"><arg type=\"o\" direction=\"out\"/></method>"
                "  <signal name=\"DeviceAdded\"><arg type=\"s\"/></signal>"
                "  <signal name=\"DeviceChanged\"><arg type=\"s\"/></signal>"
                "  <signal name=\"DeviceRemoved\"><arg type=\"s\"/></signal>"
                "</interface>"
                "<interface name=\"org.freedesktop.DBus.Properties\">"
                "  <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>"
                "  <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
                "</interface>"
                "</node>");
        }
        return QStringLiteral(
            "<node>"
            "<interface name=\"org.freedesktop.UPower.Device\">"
            "  <method name=\"Refresh\"/>"
            "</interface>"
            "<interface name=\"org.freedesktop.DBus.Properties\">"
            "  <method name=\"Get\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"v\" direction=\"out\"/></method>"
            "  <method name=\"GetAll\"><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
            "</interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString path = msg.path();
        const QString iface = msg.interface();
        const QString method = msg.member();

        if (path == QLatin1String(kUPowerPath)) {
            if (iface == QLatin1String(kUPowerService) || iface.isEmpty()) {
                if (method == QLatin1String("EnumerateDevices")) {
                    QList<QDBusObjectPath> devs{QDBusObjectPath(QString::fromLatin1(kUPowerBatPath))};
                    return conn.send(msg.createReply(QVariant::fromValue(devs)));
                }
                if (method == QLatin1String("GetDisplayDevice")) {
                    return conn.send(msg.createReply(
                            QVariant::fromValue(QDBusObjectPath(QString::fromLatin1(kUPowerDispPath)))));
                }
            }
            if (iface == QLatin1String(kPropsIface)) {
                if (method == QLatin1String("GetAll")) {
                    return conn.send(msg.createReply(rootProps));
                }
                if (method == QLatin1String("Get") && msg.arguments().size() >= 2) {
                    const QString key = msg.arguments().at(1).toString();
                    if (!rootProps.contains(key)) {
                        return conn.send(msg.createErrorReply(QDBusError::UnknownProperty, key));
                    }
                    return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(rootProps.value(key)))));
                }
            }
        }

        if (path == QLatin1String(kUPowerBatPath) || path == QLatin1String(kUPowerDispPath)) {
            if (iface == QLatin1String(kPropsIface)) {
                if (method == QLatin1String("GetAll")) {
                    return conn.send(msg.createReply(batProps));
                }
                if (method == QLatin1String("Get") && msg.arguments().size() >= 2) {
                    const QString key = msg.arguments().at(1).toString();
                    if (!batProps.contains(key)) {
                        return conn.send(msg.createErrorReply(QDBusError::UnknownProperty, key));
                    }
                    return conn.send(msg.createReply(QVariant::fromValue(QDBusVariant(batProps.value(key)))));
                }
            }
            if (method == QLatin1String("Refresh")) {
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
        }
        return false;
    }
};

class NgfVirtualObject final : public QDBusVirtualObject {
public:
    std::function<bool(const QDBusMessage &, const QDBusConnection &)> checkAuth;
    std::function<quint32(const QString &, const QString &, const QVariantMap &)> onPlay;
    std::function<quint32(const QString &, quint32)> onStop;
    std::function<quint32(const QString &, quint32, bool)> onPause;

    explicit NgfVirtualObject(QObject *parent = nullptr) : QDBusVirtualObject(parent) {}

    QString introspect(const QString &) const override {
        return QStringLiteral(
            "<node>"
            "<interface name=\"com.nokia.NonGraphicFeedback1.Backend\">"
            "  <method name=\"Play\">"
            "    <arg name=\"event\" type=\"s\" direction=\"in\"/>"
            "    <arg name=\"properties\" type=\"a{sv}\" direction=\"in\"/>"
            "    <arg name=\"event_id\" type=\"u\" direction=\"out\"/>"
            "  </method>"
            "  <method name=\"Pause\">"
            "    <arg name=\"event_id\" type=\"u\" direction=\"in\"/>"
            "    <arg name=\"pause\" type=\"b\" direction=\"in\"/>"
            "    <arg name=\"result\" type=\"u\" direction=\"out\"/>"
            "  </method>"
            "  <method name=\"Stop\">"
            "    <arg name=\"event_id\" type=\"u\" direction=\"in\"/>"
            "    <arg name=\"result\" type=\"u\" direction=\"out\"/>"
            "  </method>"
            "  <signal name=\"Status\">"
            "    <arg name=\"event_id\" type=\"u\"/>"
            "    <arg name=\"state\" type=\"u\"/>"
            "  </signal>"
            "</interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString iface = msg.interface();
        if (!iface.isEmpty() && iface != QLatin1String(kNgfIface) && iface != QLatin1String(kNgfBackIface)) {
            return false;
        }
        if (checkAuth && !checkAuth(msg, conn)) {
            return conn.send(msg.createErrorReply(QDBusError::AccessDenied, QStringLiteral("Not authorized")));
        }
        const QString method = msg.member();
        if (method == QLatin1String("Play") && !msg.arguments().isEmpty()) {
            const QString event = msg.arguments().at(0).toString();
            const QVariantMap props = msg.arguments().size() >= 2
                    ? unpackNgfProps(msg.arguments().at(1)) : QVariantMap{};
            const quint32 id = onPlay ? onPlay(msg.service(), event, props) : 0;
            return conn.send(msg.createReply(QVariant::fromValue(id)));
        }
        if (method == QLatin1String("Stop") && !msg.arguments().isEmpty()) {
            const quint32 id = msg.arguments().at(0).toUInt();
            const quint32 rc = onStop ? onStop(msg.service(), id) : 0;
            return conn.send(msg.createReply(QVariant::fromValue(rc)));
        }
        if (method == QLatin1String("Pause") && msg.arguments().size() >= 2) {
            const quint32 id = msg.arguments().at(0).toUInt();
            const bool pause = msg.arguments().at(1).toBool();
            const quint32 rc = onPause ? onPause(msg.service(), id, pause) : 0;
            return conn.send(msg.createReply(QVariant::fromValue(rc)));
        }
        return false;
    }
};

class SfosPowerHapticsBridge final : public QObject {
    Q_OBJECT

    QDBusConnection bus = QDBusConnection::systemBus();
    QDBusServiceWatcher ngfClientWatcher;
    QDBusServiceWatcher mceWatcher;
    UPowerVirtualObject upowerObj;
    NgfVirtualObject ngfObj;
    QVector<gid_t> defaultUserGroups;
    QMap<QString, uint> cachedCallerUids;

    QTimer reconnectTimer;
    QTimer paPollDebounce;
    QTimer paApplyDebounce;
    QTimer hapticRestoreTimer;
    QTimer hapticHeartbeatTimer;

    int powerFd = -1;
    QSocketNotifier *powerNotifier = nullptr;
    QSocketNotifier *powerWriteNotifier = nullptr;
    QByteArray powerRxBuf;
    QByteArray powerTxBuf;

    int hapticsFd = -1;
    QSocketNotifier *hapticsNotifier = nullptr;
    QSocketNotifier *hapticsWriteNotifier = nullptr;
    QByteArray hapticsTxBuf;

    // Brightness & MCE state (loop-guarded)
    int mceMaxBrightnessLevels = 100;
    int lastAndroidBrightnessPct = -1;
    int lastAndroidAutoBright = -1;
    int lastAndroidPowerSave = -1;
    qint64 suppressBrightnessEchoUntilMs = 0;
    qint64 suppressAutoEchoUntilMs = 0;
    bool emittedDeviceAdded = false;

    // PulseAudio volume sync state (loop-guarded, coalesced, zero /bin/su)
    QProcess *paSubProc = nullptr;
    QByteArray paSubLineBuf;
    qint64 paSubStartedMs = 0;
    qint64 nextPaSubRetryMs = 0;
    int paSubFailStreak = 0;

    bool hasPendingPaVol = false;
    int pendingPaVolPct = 80;
    bool pendingPaMuted = false;
    bool paVolInFlight = false;
    bool paQueryInFlight = false;

    int lastAndroidVolPct = -1;
    int lastAndroidMuted = -1;
    qint64 suppressPaToAndroidUntilMs = 0;
    qint64 suppressAndroidToPaUntilMs = 0;

    // Active NGFD playback events
    struct ActiveNgfEvent {
        quint32 id = 0;
        quint64 orderSeq = 0;
        QString owner;
        QString event;
        QString soundFile;
        HapticMapping haptic;
        bool loopSound = false;
        bool repeatingHaptic = false;
        bool paused = false;
        QProcess *soundProc = nullptr;
    };
    quint32 nextNgfId = 1;
    quint64 nextNgfOrderSeq = 1;
    QMap<quint32, ActiveNgfEvent> activeNgfEvents;

    bool isAuthorizedNgfCaller(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString sender = msg.service();
        if (sender.isEmpty()) return false;
        if (!cachedCallerUids.contains(sender)) {
            QDBusConnectionInterface *ifc = conn.interface();
            if (!ifc) return false;
            const QDBusReply<uint> rep = ifc->serviceUid(sender);
            if (!rep.isValid()) return false;
            cachedCallerUids.insert(sender, rep.value());
        }
        const uint uid = cachedCallerUids.value(sender, UINT_MAX);
        return uid == 0U || uid == uint(kDefaultUserUid);
    }

    void closePowerSocket() {
        if (powerWriteNotifier) {
            powerWriteNotifier->setEnabled(false);
            powerWriteNotifier->deleteLater();
            powerWriteNotifier = nullptr;
        }
        if (powerNotifier) {
            powerNotifier->setEnabled(false);
            powerNotifier->deleteLater();
            powerNotifier = nullptr;
        }
        if (powerFd >= 0) {
            ::close(powerFd);
            powerFd = -1;
        }
        powerRxBuf.clear();
        powerTxBuf.clear();

        // Reset lastAndroid* suppression cache across power.sock reconnects so host state resyncs cleanly.
        lastAndroidBrightnessPct = -1;
        lastAndroidAutoBright = -1;
        lastAndroidPowerSave = -1;
        lastAndroidVolPct = -1;
        lastAndroidMuted = -1;
    }

    void closeHapticsSocket() {
        if (hapticsWriteNotifier) {
            hapticsWriteNotifier->setEnabled(false);
            hapticsWriteNotifier->deleteLater();
            hapticsWriteNotifier = nullptr;
        }
        if (hapticsNotifier) {
            hapticsNotifier->setEnabled(false);
            hapticsNotifier->deleteLater();
            hapticsNotifier = nullptr;
        }
        if (hapticsFd >= 0) {
            ::close(hapticsFd);
            hapticsFd = -1;
        }
        hapticsTxBuf.clear();
    }

    void drainTxQueue(int fd, QByteArray &txBuf, QSocketNotifier *writeNotifier, const std::function<void()> &onClose) {
        if (fd < 0) return;
        while (!txBuf.isEmpty()) {
            const ssize_t w = ::send(fd, txBuf.constData(), size_t(txBuf.size()), MSG_NOSIGNAL);
            if (w > 0) {
                txBuf.remove(0, int(w));
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                onClose();
                return;
            }
        }
        if (txBuf.isEmpty() && writeNotifier) {
            writeNotifier->setEnabled(false);
        }
    }

    void enqueueFramedJson(int fd, QByteArray &txBuf, QSocketNotifier *writeNotifier,
                           const QJsonObject &obj, const std::function<void()> &onClose) {
        if (fd < 0) return;
        const QByteArray pkt = frameJsonPacket(obj);
        if (txBuf.size() + pkt.size() > kMaxSocketTxBytes) {
            onClose();
            return;
        }
        if (!txBuf.isEmpty()) {
            txBuf.append(pkt);
            if (writeNotifier) writeNotifier->setEnabled(true);
            return;
        }
        int sent = 0;
        while (sent < pkt.size()) {
            const ssize_t w = ::send(fd, pkt.constData() + sent, size_t(pkt.size() - sent), MSG_NOSIGNAL);
            if (w > 0) {
                sent += int(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                txBuf.append(pkt.constData() + sent, pkt.size() - sent);
                if (writeNotifier) writeNotifier->setEnabled(true);
                return;
            } else {
                onClose();
                return;
            }
        }
    }

    void sendPowerCmd(const QJsonObject &obj) {
        if (powerFd < 0) tryConnectSockets();
        if (powerFd < 0) return;
        enqueueFramedJson(powerFd, powerTxBuf, powerWriteNotifier, obj, [this] { closePowerSocket(); });
    }

    void sendHapticsCmd(const QJsonObject &obj) {
        if (hapticsFd < 0) tryConnectSockets();
        if (hapticsFd < 0) return;
        enqueueFramedJson(hapticsFd, hapticsTxBuf, hapticsWriteNotifier, obj, [this] { closeHapticsSocket(); });
    }

    void tryConnectSockets() {
        if (powerFd < 0) {
            int fd = connectUnixSocket(kPowerSock);
            if (fd >= 0) {
                powerFd = fd;
                powerRxBuf.clear();
                powerTxBuf.clear();
                powerNotifier = new QSocketNotifier(powerFd, QSocketNotifier::Read, this);
                connect(powerNotifier, &QSocketNotifier::activated, this, [this](int) { onPowerReadable(); });
                powerWriteNotifier = new QSocketNotifier(powerFd, QSocketNotifier::Write, this);
                powerWriteNotifier->setEnabled(false);
                connect(powerWriteNotifier, &QSocketNotifier::activated, this, [this](int) {
                    drainTxQueue(powerFd, powerTxBuf, powerWriteNotifier, [this] { closePowerSocket(); });
                });
                fprintf(stderr, "sfos-power-haptics-bridge: connected to %s\n", kPowerSock);
                sendPowerCmd(QJsonObject{{"cmd", "refresh"}});
            }
        }
        if (hapticsFd < 0) {
            int fd = connectUnixSocket(kHapticsSock);
            if (fd >= 0) {
                hapticsFd = fd;
                hapticsTxBuf.clear();
                hapticsNotifier = new QSocketNotifier(hapticsFd, QSocketNotifier::Read, this);
                connect(hapticsNotifier, &QSocketNotifier::activated, this, [this](int) {
                    char drain[64];
                    const ssize_t n = ::recv(hapticsFd, drain, sizeof(drain), 0);
                    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                        closeHapticsSocket();
                    }
                });
                hapticsWriteNotifier = new QSocketNotifier(hapticsFd, QSocketNotifier::Write, this);
                hapticsWriteNotifier->setEnabled(false);
                connect(hapticsWriteNotifier, &QSocketNotifier::activated, this, [this](int) {
                    drainTxQueue(hapticsFd, hapticsTxBuf, hapticsWriteNotifier, [this] { closeHapticsSocket(); });
                });
                fprintf(stderr, "sfos-power-haptics-bridge: connected to %s\n", kHapticsSock);
                // Re-assert any active unpaused ringtone/alarm repeating vibration immediately on host reconnect!
                reassertActiveRepeatingHaptic();
            }
        }
        ensurePaSubscriber();
    }

    void onPowerReadable() {
        if (powerFd < 0) return;
        char tmp[4096];
        for (;;) {
            const ssize_t n = ::recv(powerFd, tmp, sizeof(tmp), 0);
            if (n > 0) {
                powerRxBuf.append(tmp, int(n));
            } else if (n == 0) {
                fprintf(stderr, "sfos-power-haptics-bridge: power.sock closed\n");
                closePowerSocket();
                return;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                closePowerSocket();
                return;
            }
        }
        while (powerRxBuf.size() >= 4) {
            const quint32 len = (quint32(uchar(powerRxBuf[0])) << 24)
                    | (quint32(uchar(powerRxBuf[1])) << 16)
                    | (quint32(uchar(powerRxBuf[2])) << 8)
                    | quint32(uchar(powerRxBuf[3]));
            if (len == 0 || len > 65536) {
                closePowerSocket();
                return;
            }
            if (powerRxBuf.size() < int(4 + len)) break;
            const QByteArray payload = powerRxBuf.mid(4, int(len));
            powerRxBuf.remove(0, int(4 + len));
            handlePowerPacket(payload);
        }
    }

    void configureMceBrightnessRange() {
        setMceConfig(kKeyMaxBrightness, 100);
        setMceConfig(kKeyBrightnessStep, 1);
        queryMceMaxBrightness();
    }

    void queryMceMaxBrightness() {
        auto req = QDBusMessage::createMethodCall(
                QString::fromLatin1(kMceService),
                QString::fromLatin1(kMceReqPath),
                QString::fromLatin1(kMceReqIface),
                QStringLiteral("get_config"));
        req << QString::fromLatin1(kKeyMaxBrightness);
        auto *w = new QDBusPendingCallWatcher(bus.asyncCall(req, 2000), this);
        connect(w, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *done) {
            const QDBusMessage rep = done->reply();
            if (rep.type() == QDBusMessage::ReplyMessage && !rep.arguments().isEmpty()) {
                QVariant v = rep.arguments().first();
                if (v.canConvert<QDBusVariant>()) v = v.value<QDBusVariant>().variant();
                const int m = v.toInt();
                if (m >= 5 && m <= 1000) mceMaxBrightnessLevels = m;
            }
            done->deleteLater();
        });
    }

    void setMceConfig(const char *key, const QVariant &val) {
        auto req = QDBusMessage::createMethodCall(
                QString::fromLatin1(kMceService),
                QString::fromLatin1(kMceReqPath),
                QString::fromLatin1(kMceReqIface),
                QStringLiteral("set_config"));
        req << QString::fromLatin1(key) << QVariant::fromValue(QDBusVariant(val));
        bus.asyncCall(req, 1500);
    }

    void broadcastUPowerBattery(bool forceAdded) {
        const QString batPath = QString::fromLatin1(kUPowerBatPath);
        if (forceAdded || !emittedDeviceAdded) {
            emittedDeviceAdded = true;
            auto addSig = QDBusMessage::createSignal(
                    QString::fromLatin1(kUPowerPath),
                    QString::fromLatin1(kUPowerService),
                    QStringLiteral("DeviceAdded"));
            addSig << batPath; // DBUS_TYPE_STRING expected by MCE battery-upower.c
            bus.send(addSig);
        }
        auto chgSig = QDBusMessage::createSignal(
                QString::fromLatin1(kUPowerPath),
                QString::fromLatin1(kUPowerService),
                QStringLiteral("DeviceChanged"));
        chgSig << batPath; // DBUS_TYPE_STRING expected by MCE battery-upower.c
        bus.send(chgSig);

        for (const char *devPath : {kUPowerBatPath, kUPowerDispPath}) {
            auto propSig = QDBusMessage::createSignal(
                    QString::fromLatin1(devPath),
                    QString::fromLatin1(kPropsIface),
                    QStringLiteral("PropertiesChanged"));
            propSig << QStringLiteral("org.freedesktop.UPower.Device")
                    << upowerObj.batProps
                    << QStringList{};
            bus.send(propSig);
        }
    }

    void handlePowerPacket(const QByteArray &raw) {
        const auto doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) return;
        const auto obj = doc.object();
        if (obj.value(QStringLiteral("evt")).toString() != QLatin1String("power")) return;

        // 1. Battery & Charging -> UPower (consumed by real Sailfish MCE battery-upower.so)
        const int level = obj.value(QStringLiteral("level")).toInt(-1);
        const int androidStatus = obj.value(QStringLiteral("status")).toInt(1);
        const int plugged = obj.value(QStringLiteral("plugged")).toInt(0);
        const double tempC = obj.value(QStringLiteral("tempC")).toDouble(25.0);
        const int voltageMv = obj.value(QStringLiteral("voltageMv")).toInt(4000);
        const bool powerSave = obj.value(QStringLiteral("powerSave")).toBool(false);

        quint32 upState = kUPowerStateUnknown;
        switch (androidStatus) {
            case 2: // BATTERY_STATUS_CHARGING
                upState = kUPowerStateCharging;
                break;
            case 3: // BATTERY_STATUS_DISCHARGING
                upState = (level == 0) ? kUPowerStateEmpty : kUPowerStateDischarging;
                break;
            case 4: // BATTERY_STATUS_NOT_CHARGING
                upState = (plugged > 0) ? kUPowerStatePendingCharge : kUPowerStateDischarging;
                break;
            case 5: // BATTERY_STATUS_FULL
                upState = kUPowerStateFullyCharged;
                break;
            default:
                upState = (plugged > 0) ? kUPowerStateCharging : kUPowerStateDischarging;
                break;
        }

        const bool online = (plugged > 0);
        const bool onBattery = !online;
        const double voltageV = double(voltageMv) / 1000.0;
        bool batChanged = false;

        if (level >= 0 && level <= 100) {
            const double pct = double(level);
            if (upowerObj.batProps.value(QStringLiteral("Percentage")).toDouble() != pct) {
                upowerObj.batProps[QStringLiteral("Percentage")] = pct;
                batChanged = true;
            }
        }
        if (upowerObj.batProps.value(QStringLiteral("State")).toUInt() != upState) {
            upowerObj.batProps[QStringLiteral("State")] = upState;
            batChanged = true;
        }
        if (upowerObj.batProps.value(QStringLiteral("Online")).toBool() != online) {
            upowerObj.batProps[QStringLiteral("Online")] = online;
            batChanged = true;
        }
        if (std::abs(upowerObj.batProps.value(QStringLiteral("Temperature")).toDouble() - tempC) >= 0.05) {
            upowerObj.batProps[QStringLiteral("Temperature")] = tempC;
            batChanged = true;
        }
        if (std::abs(upowerObj.batProps.value(QStringLiteral("Voltage")).toDouble() - voltageV) >= 0.02) {
            upowerObj.batProps[QStringLiteral("Voltage")] = voltageV;
            batChanged = true;
        }

        const bool rootOnBatChanged = !emittedDeviceAdded
                || (upowerObj.rootProps.value(QStringLiteral("OnBattery")).toBool() != onBattery);
        upowerObj.rootProps[QStringLiteral("OnBattery")] = onBattery;
        if (rootOnBatChanged) {
            auto rootPropSig = QDBusMessage::createSignal(
                    QString::fromLatin1(kUPowerPath),
                    QString::fromLatin1(kPropsIface),
                    QStringLiteral("PropertiesChanged"));
            rootPropSig << QString::fromLatin1(kUPowerService)
                        << QVariantMap{{QStringLiteral("OnBattery"), onBattery}}
                        << QStringList{};
            bus.send(rootPropSig);
        }

        if (batChanged || !emittedDeviceAdded) {
            broadcastUPowerBattery(false);
        }

        // Sync Android Power Save Mode -> MCE PSM
        const int psmInt = powerSave ? 1 : 0;
        if (psmInt != lastAndroidPowerSave) {
            lastAndroidPowerSave = psmInt;
            setMceConfig(kKeyEnablePsm, true);
            setMceConfig(kKeyForcePsm, powerSave);
        }

        // 2. Android Display Brightness & Auto-Brightness -> MCE
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        const int brightPct = obj.value(QStringLiteral("brightness")).toInt(-1);
        const bool autoBright = obj.value(QStringLiteral("autoBrightness")).toBool(false);

        if (brightPct >= 1 && brightPct <= 100 && brightPct != lastAndroidBrightnessPct) {
            lastAndroidBrightnessPct = brightPct;
            const int mceVal = qBound(1,
                    int(std::lround(double(brightPct) * mceMaxBrightnessLevels / 100.0)),
                    mceMaxBrightnessLevels);
            suppressBrightnessEchoUntilMs = nowMs + 450;
            setMceConfig(kKeyAlsEnabled, true);
            setMceConfig(kKeyBrightness, mceVal);
        }
        const int autoInt = autoBright ? 1 : 0;
        if (autoInt != lastAndroidAutoBright) {
            lastAndroidAutoBright = autoInt;
            suppressAutoEchoUntilMs = nowMs + 450;
            setMceConfig(kKeyAlsAuto, autoBright);
        }

        // 3. Android Media Volume -> Sailfish PulseAudio default sink
        if (obj.contains(QStringLiteral("mediaVolume"))) {
            const int volPct = qBound(0, obj.value(QStringLiteral("mediaVolume")).toInt(80), 100);
            const int muted = obj.value(QStringLiteral("mediaMuted")).toBool(false) ? 1 : 0;
            if ((volPct != lastAndroidVolPct || muted != lastAndroidMuted)
                    && nowMs >= suppressAndroidToPaUntilMs) {
                lastAndroidVolPct = volPct;
                lastAndroidMuted = muted;
                applyVolumeToPulseAudio(volPct, muted != 0);
            }
        }
    }

    // --- PulseAudio Volume Bridge (direct defaultuser UID 100000 execve, zero /bin/su PAM) ---
    static QProcessEnvironment defaultUserPulseEnv() {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
        env.insert(QStringLiteral("LANG"), QStringLiteral("C"));
        env.insert(QStringLiteral("USER"), QStringLiteral("defaultuser"));
        env.insert(QStringLiteral("LOGNAME"), QStringLiteral("defaultuser"));
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), QStringLiteral("/run/user/100000"));
        env.insert(QStringLiteral("PULSE_RUNTIME_PATH"), QStringLiteral("/run/user/100000/pulse"));
        env.insert(QStringLiteral("PULSE_SERVER"), QStringLiteral("unix:/run/user/100000/pulse/native"));
        env.insert(QStringLiteral("HOME"), QStringLiteral("/home/defaultuser"));
        return env;
    }

    static bool pulseSocketReady() {
        struct stat st{};
        return (::lstat(kPulseSockPath, &st) == 0 && S_ISSOCK(st.st_mode));
    }

    void applyVolumeToPulseAudio(int pct, bool muted) {
        if (!pulseSocketReady()) return;
        pendingPaVolPct = qBound(0, pct, 100);
        pendingPaMuted = muted;
        hasPendingPaVol = true;
        suppressPaToAndroidUntilMs = QDateTime::currentMSecsSinceEpoch() + 500;
        if (!paVolInFlight && !paApplyDebounce.isActive()) {
            paApplyDebounce.start(40);
        }
    }

    void flushPendingPaVolume() {
        if (!hasPendingPaVol || paVolInFlight) return;
        if (!pulseSocketReady()) {
            hasPendingPaVol = false;
            return;
        }
        const int targetPct = pendingPaVolPct;
        const bool targetMuted = pendingPaMuted;
        hasPendingPaVol = false;
        paVolInFlight = true;
        suppressPaToAndroidUntilMs = QDateTime::currentMSecsSinceEpoch() + 500;

        auto *muteProc = new DefaultUserProcess(defaultUserGroups, this);
        muteProc->setProcessEnvironment(defaultUserPulseEnv());
        muteProc->setStandardOutputFile(QProcess::nullDevice());
        muteProc->setStandardErrorFile(QProcess::nullDevice());
        connect(muteProc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                this, [this, muteProc, targetPct](int, QProcess::ExitStatus) {
            muteProc->deleteLater();
            if (!pulseSocketReady()) {
                paVolInFlight = false;
                return;
            }
            auto *volProc = new DefaultUserProcess(defaultUserGroups, this);
            volProc->setProcessEnvironment(defaultUserPulseEnv());
            volProc->setStandardOutputFile(QProcess::nullDevice());
            volProc->setStandardErrorFile(QProcess::nullDevice());
            connect(volProc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                    this, [this, volProc](int, QProcess::ExitStatus) {
                volProc->deleteLater();
                paVolInFlight = false;
                if (hasPendingPaVol && !paApplyDebounce.isActive()) {
                    paApplyDebounce.start(40);
                }
            });
            volProc->start(QStringLiteral("/usr/bin/pactl"),
                           {QStringLiteral("set-sink-volume"),
                            QStringLiteral("@DEFAULT_SINK@"),
                            QStringLiteral("%1%").arg(targetPct)});
        });
        muteProc->start(QStringLiteral("/usr/bin/pactl"),
                        {QStringLiteral("set-sink-mute"),
                         QStringLiteral("@DEFAULT_SINK@"),
                         targetMuted ? QStringLiteral("1") : QStringLiteral("0")});
    }

    void ensurePaSubscriber() {
        if (paSubProc != nullptr) return;
        if (!pulseSocketReady()) {
            paSubFailStreak = 0;
            nextPaSubRetryMs = 0;
            return;
        }
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (nowMs < nextPaSubRetryMs) return;

        paSubStartedMs = nowMs;
        paSubLineBuf.clear();
        auto *proc = new DefaultUserProcess(defaultUserGroups, this);
        paSubProc = proc;
        proc->setProcessEnvironment(defaultUserPulseEnv());
        proc->setStandardErrorFile(QProcess::nullDevice());

        connect(proc, &QProcess::readyReadStandardOutput, this, [this] {
            if (!paSubProc) return;
            paSubLineBuf.append(paSubProc->readAllStandardOutput());
            if (paSubLineBuf.size() > 16384) {
                paSubLineBuf.remove(0, paSubLineBuf.size() - 4096);
            }
            bool sawSinkChange = false;
            int nl = -1;
            while ((nl = paSubLineBuf.indexOf('\n')) >= 0) {
                const QByteArray line = paSubLineBuf.left(nl);
                paSubLineBuf.remove(0, nl + 1);
                paSubFailStreak = 0;
                if (line.contains("Event 'change' on sink #")) {
                    sawSinkChange = true;
                }
            }
            if (sawSinkChange && QDateTime::currentMSecsSinceEpoch() >= suppressPaToAndroidUntilMs) {
                paPollDebounce.start(120);
            }
        });
        connect(proc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                this, [this, proc](int, QProcess::ExitStatus) {
            const qint64 endedMs = QDateTime::currentMSecsSinceEpoch();
            if (paSubProc == proc) paSubProc = nullptr;
            paSubLineBuf.clear();
            proc->deleteLater();
            if ((endedMs - paSubStartedMs) < 3000) {
                paSubFailStreak = qMin(paSubFailStreak + 1, 5);
                const qint64 backoffMs = qMin<qint64>(15000, 1000LL * (1LL << paSubFailStreak));
                nextPaSubRetryMs = endedMs + backoffMs;
            } else {
                paSubFailStreak = 0;
                nextPaSubRetryMs = endedMs + 1000;
            }
        });
        proc->start(QStringLiteral("/usr/bin/pactl"), {QStringLiteral("subscribe")});
    }

    void syncPulseVolumeToAndroid() {
        if (paQueryInFlight || !pulseSocketReady() || powerFd < 0) return;
        if (QDateTime::currentMSecsSinceEpoch() < suppressPaToAndroidUntilMs) return;

        paQueryInFlight = true;
        auto *volProc = new DefaultUserProcess(defaultUserGroups, this);
        volProc->setProcessEnvironment(defaultUserPulseEnv());
        volProc->setStandardErrorFile(QProcess::nullDevice());
        connect(volProc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                this, [this, volProc](int volCode, QProcess::ExitStatus) {
            const QString volOut = QString::fromUtf8(volProc->readAllStandardOutput());
            volProc->deleteLater();
            if (volCode != 0 || !pulseSocketReady() || powerFd < 0) {
                paQueryInFlight = false;
                return;
            }

            auto *muteProc = new DefaultUserProcess(defaultUserGroups, this);
            muteProc->setProcessEnvironment(defaultUserPulseEnv());
            muteProc->setStandardErrorFile(QProcess::nullDevice());
            connect(muteProc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                    this, [this, muteProc, volOut](int muteCode, QProcess::ExitStatus) {
                const QString muteOut = QString::fromUtf8(muteProc->readAllStandardOutput());
                muteProc->deleteLater();
                paQueryInFlight = false;
                if (muteCode != 0 || powerFd < 0) return;
                if (QDateTime::currentMSecsSinceEpoch() < suppressPaToAndroidUntilMs) return;

                const QRegularExpression volRe(QStringLiteral("(\\d+)%"));
                const auto m = volRe.match(volOut);
                if (!m.hasMatch()) return;
                const int pct = qBound(0, m.captured(1).toInt(), 100);
                const bool muted = muteOut.contains(QStringLiteral("Mute: yes"), Qt::CaseInsensitive);
                if (pct == lastAndroidVolPct && (muted ? 1 : 0) == lastAndroidMuted) return;

                lastAndroidVolPct = pct;
                lastAndroidMuted = muted ? 1 : 0;
                suppressAndroidToPaUntilMs = QDateTime::currentMSecsSinceEpoch() + 500;
                sendPowerCmd(QJsonObject{{"cmd", "set_volume"}, {"pct", pct}, {"muted", muted}});
            });
            muteProc->start(QStringLiteral("/usr/bin/pactl"),
                            {QStringLiteral("get-sink-mute"), QStringLiteral("@DEFAULT_SINK@")});
        });
        volProc->start(QStringLiteral("/usr/bin/pactl"),
                       {QStringLiteral("get-sink-volume"), QStringLiteral("@DEFAULT_SINK@")});
    }

    // --- NGFD Backend (Haptics + PulseAudio Event Sounds) ---
    void emitNgfStatus(quint32 eventId, quint32 state) {
        auto sig = QDBusMessage::createSignal(
                QString::fromLatin1(kNgfPath),
                QString::fromLatin1(kNgfIface),
                QStringLiteral("Status"));
        sig << eventId << state;
        bus.send(sig);
    }

    const ActiveNgfEvent *findHighestPriorityRepeatingHaptic() const {
        const ActiveNgfEvent *best = nullptr;
        for (auto it = activeNgfEvents.cbegin(); it != activeNgfEvents.cend(); ++it) {
            const ActiveNgfEvent &ev = it.value();
            if (!ev.repeatingHaptic || ev.paused || ev.haptic.effect.isEmpty()) continue;
            if (!best) {
                best = &ev;
                continue;
            }
            const bool evIsAlarm = (ev.haptic.usage == QLatin1String("alarm"));
            const bool bestIsAlarm = (best->haptic.usage == QLatin1String("alarm"));
            if (evIsAlarm != bestIsAlarm) {
                if (evIsAlarm) best = &ev;
            } else if (ev.orderSeq > best->orderSeq) {
                best = &ev;
            }
        }
        return best;
    }

    void updateHapticHeartbeatTimer() {
        if (findHighestPriorityRepeatingHaptic() != nullptr) {
            if (!hapticHeartbeatTimer.isActive()) hapticHeartbeatTimer.start(20000);
        } else {
            hapticHeartbeatTimer.stop();
        }
    }

    void reassertActiveRepeatingHaptic() {
        updateHapticHeartbeatTimer();
        const ActiveNgfEvent *rep = findHighestPriorityRepeatingHaptic();
        if (!rep) return;
        sendHapticsCmd(QJsonObject{
            {"cmd", "effect"},
            {"name", rep->haptic.effect},
            {"usage", rep->haptic.usage},
            {"repeat", true}
        });
    }

    void startSoundForEvent(quint32 id) {
        if (!activeNgfEvents.contains(id)) return;
        auto &ev = activeNgfEvents[id];
        if (ev.soundFile.isEmpty() || !pulseSocketReady() || ev.paused) return;
        if (ev.soundProc != nullptr) {
            stopUserProcAsync(ev.soundProc);
            ev.soundProc = nullptr;
        }

        auto *proc = new DefaultUserProcess(defaultUserGroups, this);
        proc->setProcessEnvironment(defaultUserPulseEnv());
        proc->setStandardOutputFile(QProcess::nullDevice());
        proc->setStandardErrorFile(QProcess::nullDevice());
        ev.soundProc = proc;

        // Hard timeout watchdog: kill process group (-pid) if paplay hangs on a stalled sink.
        QTimer::singleShot(kSoundTimeoutMs, proc, [proc] {
            if (proc->state() != QProcess::NotRunning) {
                const qint64 pid = proc->processId();
                if (pid > 1) (void)::kill(-pid_t(pid), SIGKILL);
                proc->kill();
            }
        });

        connect(proc, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
                this, [this, id, proc](int, QProcess::ExitStatus) {
            proc->deleteLater();
            if (!activeNgfEvents.contains(id)) return;
            auto &e = activeNgfEvents[id];
            if (e.soundProc == proc) e.soundProc = nullptr;
            if (e.loopSound && !e.paused) {
                QTimer::singleShot(450, this, [this, id] { startSoundForEvent(id); });
            } else if (!e.paused && !e.repeatingHaptic) {
                activeNgfEvents.remove(id);
                emitNgfStatus(id, kNgfStatusCompleted);
            }
        });

        proc->start(QStringLiteral("/usr/bin/paplay"), {ev.soundFile});
    }

    quint32 handleNgfPlay(const QString &owner, const QString &event, const QVariantMap &props) {
        const quint32 id = nextNgfId++;
        if (nextNgfId == 0) nextNgfId = 1;

        const HapticMapping hm = mapNgfHaptic(event, props);
        const bool audioDisabled = props.contains(QStringLiteral("media.audio"))
                && !props.value(QStringLiteral("media.audio")).toBool();
        const bool silentMode = (props.value(QStringLiteral("play.mode")).toString() == QLatin1String("silent"));
        const QString soundFile = (!audioDisabled && !silentMode) ? pickSoundFile(event, props) : QString();
        const bool loopSound = (!soundFile.isEmpty())
                && (event == QLatin1String("ringtone") || event == QLatin1String("voip_ringtone")
                    || event == QLatin1String("clock") || event == QLatin1String("alarm"));

        if (!soundFile.isEmpty() || hm.repeat) {
            if (!owner.isEmpty() && !ngfClientWatcher.watchedServices().contains(owner)) {
                ngfClientWatcher.addWatchedService(owner);
            }
            ActiveNgfEvent ev;
            ev.id = id;
            ev.orderSeq = nextNgfOrderSeq++;
            ev.owner = owner;
            ev.event = event;
            ev.soundFile = soundFile;
            ev.haptic = hm;
            ev.loopSound = loopSound;
            ev.repeatingHaptic = hm.repeat;
            activeNgfEvents.insert(id, ev);
        }

        if (!hm.effect.isEmpty()) {
            if (hm.repeat) {
                hapticRestoreTimer.stop();
                reassertActiveRepeatingHaptic();
            } else {
                sendHapticsCmd(QJsonObject{
                    {"cmd", "effect"},
                    {"name", hm.effect},
                    {"usage", hm.usage},
                    {"repeat", false}
                });
                // If an incoming call ringtone or clock alarm is actively vibrating, restore its repeating
                // waveform right after this one-shot haptic finishes on Android's single Vibrator!
                if (findHighestPriorityRepeatingHaptic() != nullptr) {
                    hapticRestoreTimer.start(160);
                }
            }
        }

        if (!soundFile.isEmpty() || hm.repeat) {
            QTimer::singleShot(0, this, [this, id] {
                if (!activeNgfEvents.contains(id)) return;
                emitNgfStatus(id, kNgfStatusPlaying);
                startSoundForEvent(id);
            });
        } else {
            // One-shot touch/UI haptic: emit Playing -> Completed cleanly without retaining state.
            QTimer::singleShot(0, this, [this, id] {
                emitNgfStatus(id, kNgfStatusPlaying);
                emitNgfStatus(id, kNgfStatusCompleted);
            });
        }
        return id;
    }

    void stopNgfEventInternal(quint32 id, bool emitCompleted) {
        if (!activeNgfEvents.contains(id)) return;
        ActiveNgfEvent ev = activeNgfEvents.take(id);
        if (ev.soundProc) {
            stopUserProcAsync(ev.soundProc);
            ev.soundProc = nullptr;
        }
        if (ev.repeatingHaptic) {
            updateHapticHeartbeatTimer();
            if (findHighestPriorityRepeatingHaptic() != nullptr) {
                reassertActiveRepeatingHaptic();
            } else {
                hapticRestoreTimer.stop();
                sendHapticsCmd(QJsonObject{{"cmd", "cancel"}});
            }
        }
        if (emitCompleted) emitNgfStatus(id, kNgfStatusCompleted);
    }

    quint32 handleNgfStop(const QString &caller, quint32 id) {
        if (activeNgfEvents.contains(id)) {
            if (!activeNgfEvents[id].owner.isEmpty() && activeNgfEvents[id].owner != caller) {
                return 0;
            }
            stopNgfEventInternal(id, true);
        } else {
            // One-shot event ID not in activeNgfEvents: NEVER cancel an active repeating alarm/ringtone!
            if (findHighestPriorityRepeatingHaptic() == nullptr) {
                sendHapticsCmd(QJsonObject{{"cmd", "cancel"}});
            }
            emitNgfStatus(id, kNgfStatusCompleted);
        }
        return id;
    }

    quint32 handleNgfPause(const QString &caller, quint32 id, bool pause) {
        if (!activeNgfEvents.contains(id)) return 0;
        auto &ev = activeNgfEvents[id];
        if (!ev.owner.isEmpty() && ev.owner != caller) return 0;
        if (ev.paused == pause) return id;
        ev.paused = pause;
        if (pause) {
            if (ev.soundProc) {
                stopUserProcAsync(ev.soundProc);
                ev.soundProc = nullptr;
            }
            if (ev.repeatingHaptic) {
                updateHapticHeartbeatTimer();
                if (findHighestPriorityRepeatingHaptic() != nullptr) {
                    reassertActiveRepeatingHaptic();
                } else {
                    hapticRestoreTimer.stop();
                    sendHapticsCmd(QJsonObject{{"cmd", "cancel"}});
                }
            }
            emitNgfStatus(id, kNgfStatusPaused);
        } else {
            emitNgfStatus(id, kNgfStatusPlaying);
            startSoundForEvent(id);
            if (ev.repeatingHaptic) {
                reassertActiveRepeatingHaptic();
            }
        }
        return id;
    }

    void onNgfClientVanished(const QString &owner) {
        ngfClientWatcher.removeWatchedService(owner);
        cachedCallerUids.remove(owner);
        QList<quint32> toStop;
        for (auto it = activeNgfEvents.cbegin(); it != activeNgfEvents.cend(); ++it) {
            if (it->owner == owner) toStop.append(it.key());
        }
        for (quint32 id : toStop) stopNgfEventInternal(id, false);
    }

private Q_SLOTS:
    void onMceConfigChanged(const QString &key, const QDBusVariant &wrapped) {
        const QVariant val = wrapped.variant();
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

        if (key == QLatin1String(kKeyBrightness)) {
            if (nowMs < suppressBrightnessEchoUntilMs) return;
            const int raw = val.toInt();
            const int pct = qBound(1, int(std::lround(double(raw) * 100.0 / qMax(1, mceMaxBrightnessLevels))), 100);
            if (pct == lastAndroidBrightnessPct) return;
            lastAndroidBrightnessPct = pct;
            fprintf(stderr, "sfos-power-haptics-bridge: MCE brightness -> Android pct=%d\n", pct);
            sendPowerCmd(QJsonObject{{"cmd", "set_brightness"}, {"pct", pct}});
        } else if (key == QLatin1String(kKeyAlsAuto)) {
            if (nowMs < suppressAutoEchoUntilMs) return;
            const bool autoOn = val.toBool();
            if ((autoOn ? 1 : 0) == lastAndroidAutoBright) return;
            lastAndroidAutoBright = autoOn ? 1 : 0;
            fprintf(stderr, "sfos-power-haptics-bridge: MCE auto-brightness -> Android auto=%d\n", int(autoOn));
            sendPowerCmd(QJsonObject{{"cmd", "set_auto_brightness"}, {"auto", autoOn}});
        } else if (key == QLatin1String(kKeyMaxBrightness)) {
            const int m = val.toInt();
            if (m >= 5 && m <= 1000) mceMaxBrightnessLevels = m;
        }
    }

public:
    explicit SfosPowerHapticsBridge(QObject *parent = nullptr)
        : QObject(parent),
          ngfClientWatcher(QString(), bus, QDBusServiceWatcher::WatchForUnregistration),
          mceWatcher(QString::fromLatin1(kMceService), bus, QDBusServiceWatcher::WatchForRegistration),
          upowerObj(this),
          ngfObj(this),
          defaultUserGroups(resolveDefaultUserGroups()) {
        paPollDebounce.setSingleShot(true);
        paApplyDebounce.setSingleShot(true);
        hapticRestoreTimer.setSingleShot(true);

        connect(&paPollDebounce, &QTimer::timeout, this, [this] { syncPulseVolumeToAndroid(); });
        connect(&paApplyDebounce, &QTimer::timeout, this, [this] { flushPendingPaVolume(); });
        connect(&hapticRestoreTimer, &QTimer::timeout, this, [this] { reassertActiveRepeatingHaptic(); });
        connect(&hapticHeartbeatTimer, &QTimer::timeout, this, [this] { reassertActiveRepeatingHaptic(); });
        connect(&reconnectTimer, &QTimer::timeout, this, [this] { tryConnectSockets(); });
        connect(&ngfClientWatcher, &QDBusServiceWatcher::serviceUnregistered,
                this, [this](const QString &o) { onNgfClientVanished(o); });
        connect(&mceWatcher, &QDBusServiceWatcher::serviceRegistered,
                this, [this](const QString &) {
            configureMceBrightnessRange();
            broadcastUPowerBattery(true);
            sendPowerCmd(QJsonObject{{"cmd", "refresh"}});
        });

        ngfObj.checkAuth = [this](const QDBusMessage &m, const QDBusConnection &c) {
            return isAuthorizedNgfCaller(m, c);
        };
        ngfObj.onPlay = [this](const QString &owner, const QString &ev, const QVariantMap &p) {
            return handleNgfPlay(owner, ev, p);
        };
        ngfObj.onStop = [this](const QString &caller, quint32 id) {
            return handleNgfStop(caller, id);
        };
        ngfObj.onPause = [this](const QString &caller, quint32 id, bool pause) {
            return handleNgfPause(caller, id, pause);
        };
    }

    ~SfosPowerHapticsBridge() override {
        closePowerSocket();
        closeHapticsSocket();
        for (auto it = activeNgfEvents.begin(); it != activeNgfEvents.end(); ++it) {
            if (it->soundProc) {
                stopUserProcAsync(it->soundProc);
                it->soundProc = nullptr;
            }
        }
        if (paSubProc) {
            stopUserProcAsync(paSubProc);
            paSubProc = nullptr;
        }
    }

    bool start() {
        if (!bus.isConnected()) {
            fprintf(stderr, "sfos-power-haptics-bridge: system D-Bus unavailable\n");
            return false;
        }

        // 0. Materialize virtual backlight sysfs-compatible nodes (/run/sfos-power/{brightness,max_brightness})
        // before UPower BusName registration signals systemd ready -> mce.service start.
        (void)initVirtualBacklightFiles();

        // 1. Register NGFD D-Bus backend FIRST (haptics + system sounds)
        if (!bus.registerVirtualObject(QString::fromLatin1(kNgfPath), &ngfObj, QDBusConnection::SingleNode)) {
            fprintf(stderr, "sfos-power-haptics-bridge: registerVirtualObject(%s) failed\n", kNgfPath);
            return false;
        }
        if (!bus.registerService(QString::fromLatin1(kNgfService))) {
            fprintf(stderr, "sfos-power-haptics-bridge: registerService(%s) failed: %s\n",
                    kNgfService, qPrintable(bus.lastError().message()));
            return false;
        }

        // 2. Register UPower service (consumed by Sailfish MCE battery-upower.so; BusName for Type=dbus)
        if (!bus.registerVirtualObject(QString::fromLatin1(kUPowerPath), &upowerObj, QDBusConnection::SubPath)) {
            fprintf(stderr, "sfos-power-haptics-bridge: registerVirtualObject(%s) failed\n", kUPowerPath);
            return false;
        }
        if (!bus.registerService(QString::fromLatin1(kUPowerService))) {
            fprintf(stderr, "sfos-power-haptics-bridge: registerService(%s) failed: %s\n",
                    kUPowerService, qPrintable(bus.lastError().message()));
            return false;
        }

        // 3. Subscribe to real Sailfish MCE brightness & ALS config change signals
        const bool connectedMce = bus.connect(
                QString::fromLatin1(kMceService),
                QString::fromLatin1(kMceSigPath),
                QString::fromLatin1(kMceSigIface),
                QStringLiteral("config_change_ind"),
                this,
                SLOT(onMceConfigChanged(QString, QDBusVariant)));
        fprintf(stderr, "sfos-power-haptics-bridge: MCE config_change_ind hook=%d\n", int(connectedMce));

        configureMceBrightnessRange();
        tryConnectSockets();
        reconnectTimer.start(1000);
        fprintf(stderr, "sfos-power-haptics-bridge: active (%s + %s)\n", kUPowerService, kNgfService);
        return true;
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    SfosPowerHapticsBridge bridge;
    if (!bridge.start()) return 1;
    return app.exec();
}

#include "sfos_power_haptics_bridge.moc"
