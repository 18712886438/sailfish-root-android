#include <QtCore/QAtomicInt>
#include <QtCore/QCoreApplication>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QGuiApplication>
#include <QtMultimedia/QAbstractVideoSurface>
#include <QtMultimedia/QAudioEncoderSettingsControl>
#include <QtMultimedia/QCameraControl>
#include <QtMultimedia/QCameraFlashControl>
#include <QtMultimedia/QCameraFocusControl>
#include <QtMultimedia/QCameraImageCaptureControl>
#include <QtMultimedia/QCameraInfoControl>
#include <QtMultimedia/QCameraLocksControl>
#include <QtMultimedia/QCameraViewfinderSettingsControl>
#include <QtMultimedia/QImageEncoderControl>
#include <QtMultimedia/QMediaContainerControl>
#include <QtMultimedia/QMediaMetaData>
#include <QtMultimedia/qmediaencodersettings.h>
#include <QtMultimedia/QMediaRecorderControl>
#include <QtMultimedia/QMediaServiceProviderPlugin>
#include <QtMultimedia/QMediaVideoProbeControl>
#include <QtMultimedia/QMetaDataWriterControl>
#include <QtMultimedia/QVideoDeviceSelectorControl>
#include <QtMultimedia/QVideoEncoderSettingsControl>
#include <QtMultimedia/QVideoRendererControl>
#include <QtMultimedia/QVideoSurfaceFormat>
#include <QtNetwork/QLocalSocket>

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
static const QString kBridgeDir   = QStringLiteral("/run/sfos-bridge");
static const QString kCamerasFile = QStringLiteral("/run/sfos-bridge/cameras.bin");
static const QString kCameraSock  = QStringLiteral("/run/sfos-bridge/camera.sock");
static const QString kMediaRoot   = QStringLiteral("/run/sfos-bridge/media");

static constexpr uint64_t kMaxWireFrameBytes = 0x00ffffffULL;

static bool isValidPreviewSize(int w, int h) {
    if (w < 2 || w > 4096 || h < 2 || h > 4096) return false;
    if ((w & 1) != 0 || (h & 1) != 0) return false;
    const uint64_t yuvBytes = (uint64_t(w) * uint64_t(h) * 3ULL) / 2ULL;
    const uint64_t rgbaBytes = uint64_t(w) * uint64_t(h) * 4ULL;
    return yuvBytes > 0ULL && yuvBytes <= kMaxWireFrameBytes && rgbaBytes <= uint64_t(INT_MAX);
}

static bool isValidEvenBoundedSize(int w, int h, int maxDim) {
    return w >= 2 && w <= maxDim && h >= 2 && h <= maxDim && (w & 1) == 0 && (h & 1) == 0;
}

static bool isValidRotationDeg(int angle) {
    return angle == 0 || angle == 90 || angle == 180 || angle == 270;
}

struct Lens {
    QCamera::Position face = QCamera::UnspecifiedPosition;
    int orientation = 0;    // Qt CCW degrees
    int rawOrientation = 0; // Android CW SENSOR_ORIENTATION
    QSize preview, photo, video;
    quint8 focus = 0;
    QString description() const {
        if (face == QCamera::UnspecifiedPosition) return {};
        return face == QCamera::FrontFace ? QStringLiteral("Front camera") : QStringLiteral("Rear camera");
    }
};

static QList<Lens> readLenses() {
    QFile file(kCamerasFile);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QDataStream data(&file);
    quint8 count = 0;
    data >> count;
    if (data.status() != QDataStream::Ok || count == 0 || count > 16 || file.size() != 1 + 16 * qint64(count)) {
        return {};
    }
    QList<Lens> result;
    for (int i = 0; i < count; ++i) {
        quint8 face = 0, focus = 0;
        quint16 angle = 0, w = 0, h = 0, pw = 0, ph = 0, vw = 0, vh = 0;
        data >> face >> angle >> w >> h >> pw >> ph >> vw >> vh >> focus;
        if (data.status() != QDataStream::Ok
            || (face != 1 && face != 2)
            || !isValidRotationDeg(int(angle))
            || !isValidPreviewSize(int(w), int(h))
            || !isValidEvenBoundedSize(int(pw), int(ph), 16384)) {
            return {};
        }
        QSize videoSz;
        if (vw != 0 || vh != 0) {
            if (isValidEvenBoundedSize(int(vw), int(vh), 4096)) {
                videoSz = QSize(int(vw), int(vh));
            }
        }
        const int qtAngle = (360 - int(angle)) % 360;
        result.append(Lens{face == 1 ? QCamera::BackFace : QCamera::FrontFace,
                           qtAngle, int(angle), QSize(int(w), int(h)), QSize(int(pw), int(ph)), videoSz, focus});
    }
    fprintf(stderr, "SFOS_CAMERA_PLUGIN: loaded %d lens(es) from %s\n",
            result.size(), qPrintable(kCamerasFile));
    return result;
}

static Lens lookupLens(const QList<Lens> &list, const QByteArray &id) {
    bool ok = false;
    int i = id.toInt(&ok);
    return (ok && i >= 0 && i < list.size()) ? list.at(i) : Lens{};
}

static QString sanitizeMediaLeaf(const QString &rawLeaf) {
    const QString trimmed = rawLeaf.trimmed();
    if (trimmed.isEmpty() || trimmed.contains(QChar(0))
        || trimmed.contains(QLatin1Char('/')) || trimmed.contains(QLatin1Char('\\'))) {
        return {};
    }
    const QString clean = QFileInfo(trimmed).fileName();
    if (clean.isEmpty() || clean != trimmed
        || clean == QLatin1String(".") || clean == QLatin1String("..")) {
        return {};
    }
    return clean;
}

static QString importMediaFile(const QString &subDir, const QString &leaf, const QString &overrideDest = {}) {
    static QAtomicInt sTempSeq(1);
    const QString cleanLeaf = sanitizeMediaLeaf(leaf);
    if (cleanLeaf.isEmpty()) return {};

    const QString src = kMediaRoot + QLatin1Char('/') + subDir + QLatin1Char('/') + cleanLeaf;
    const QByteArray srcBytes = QFile::encodeName(src);

    struct stat srcLstat{};
    if (::lstat(srcBytes.constData(), &srcLstat) != 0 || !S_ISREG(srcLstat.st_mode) || srcLstat.st_size <= 0) {
        return {};
    }

    const int sfd = ::open(srcBytes.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) return {};

    struct stat srcFstat{};
    if (::fstat(sfd, &srcFstat) != 0 || !S_ISREG(srcFstat.st_mode) || srcFstat.st_size <= 0) {
        ::close(sfd);
        return {};
    }

    QString dst = overrideDest.trimmed();
    if (dst.isEmpty()) {
        dst = QDir::home().absoluteFilePath(subDir + QLatin1Char('/') + cleanLeaf);
    } else if (QFileInfo(dst).isDir() || dst.endsWith(QLatin1Char('/'))) {
        dst = QDir(dst).absoluteFilePath(cleanLeaf);
    } else if (!dst.startsWith(QLatin1Char('/'))) {
        dst = QDir::home().absoluteFilePath(subDir + QLatin1Char('/') + dst);
    }

    const QFileInfo dstInfo(dst);
    const QString dstDir = dstInfo.absolutePath();
    if (dstDir.isEmpty() || !QDir().mkpath(dstDir)) {
        ::close(sfd);
        return {};
    }

    const QByteArray dstBytes = QFile::encodeName(dstInfo.absoluteFilePath());
    struct stat dstSt{};
    if (::lstat(dstBytes.constData(), &dstSt) == 0 && (S_ISLNK(dstSt.st_mode) || S_ISDIR(dstSt.st_mode))) {
        ::close(sfd);
        return {};
    }

    const int seq = sTempSeq.fetchAndAddRelaxed(1);
    const QString tmpPath = dstInfo.absoluteFilePath()
            + QStringLiteral(".part.%1.%2").arg(QCoreApplication::applicationPid()).arg(seq);
    const QByteArray tmpBytes = QFile::encodeName(tmpPath);

    const int dfd = ::open(tmpBytes.constData(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                           0644);
    if (dfd < 0) {
        ::close(sfd);
        return {};
    }

    char buf[262144];
    bool copyOk = true;
    qint64 totalWritten = 0;
    for (;;) {
        const ssize_t r = ::read(sfd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            copyOk = false;
            break;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            const ssize_t w = ::write(dfd, buf + off, size_t(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                copyOk = false;
                break;
            }
            if (w == 0) {
                copyOk = false;
                break;
            }
            off += w;
        }
        if (!copyOk) break;
        totalWritten += r;
    }

    ::close(sfd);
    if (copyOk && totalWritten > 0) {
        (void)::fchmod(dfd, 0644);
    } else {
        copyOk = false;
    }
    if (::close(dfd) != 0) copyOk = false;

    if (!copyOk || ::rename(tmpBytes.constData(), dstBytes.constData()) != 0) {
        (void)::unlink(tmpBytes.constData());
        return {};
    }

    (void)::unlink(srcBytes.constData());
    return dstInfo.absoluteFilePath();
}

class VideoImportThread final : public QThread {
public:
    QString subDir;
    QString leaf;
    QString overrideDest;
    qint64 durationMs = 0;
    QString resultPath;

    VideoImportThread(const QString &sd, const QString &lf, const QString &od, qint64 dur, QObject *parent = nullptr)
        : QThread(parent), subDir(sd), leaf(lf), overrideDest(od), durationMs(dur) {}

protected:
    void run() override {
        resultPath = importMediaFile(subDir, leaf, overrideDest);
    }
};

class Selector final : public QVideoDeviceSelectorControl {
    int index = 0;
public:
    const QList<Lens> lenses;
    explicit Selector(const QList<Lens> &l) : lenses(l) {}
    int deviceCount() const override { return lenses.size(); }
    int defaultDevice() const override { return 0; }
    int selectedDevice() const override { return index; }
    const Lens &current() const { return lenses.at(index); }
    QString deviceName(int i) const override { return (i >= 0 && i < lenses.size()) ? QString::number(i) : QString(); }
    QString deviceDescription(int i) const override { return deviceName(i).isEmpty() ? QString() : lenses.at(i).description(); }
    void setSelectedDevice(int i) override {
        if (i == index || i < 0 || i >= lenses.size()) return;
        index = i;
        emit selectedDeviceChanged(i);
        emit selectedDeviceChanged(deviceName(i));
    }
};

class Info final : public QCameraInfoControl {
    const Selector &sel;
public:
    explicit Info(const Selector &s) : sel(s) {}
    QCamera::Position cameraPosition(const QString &id) const override { return lookupLens(sel.lenses, id.toLatin1()).face; }
    int cameraOrientation(const QString &id) const override { return lookupLens(sel.lenses, id.toLatin1()).orientation; }
};

class Viewfinder final : public QCameraViewfinderSettingsControl2 {
    const Selector &sel;
public:
    explicit Viewfinder(const Selector &s) : sel(s) {}
    QCameraViewfinderSettings viewfinderSettings() const override {
        QCameraViewfinderSettings s;
        s.setResolution(sel.current().preview);
        s.setPixelFormat(QVideoFrame::Format_YUV420P);
        s.setPixelAspectRatio(1, 1);
        s.setMinimumFrameRate(30.0);
        s.setMaximumFrameRate(30.0);
        return s;
    }
    QList<QCameraViewfinderSettings> supportedViewfinderSettings() const override { return {viewfinderSettings()}; }
    void setViewfinderSettings(const QCameraViewfinderSettings &) override {}
};

class ViewfinderV1 final : public QCameraViewfinderSettingsControl {
    const Selector &sel;
public:
    explicit ViewfinderV1(const Selector &s) : sel(s) {}
    bool isViewfinderParameterSupported(ViewfinderParameter p) const override {
        return p == Resolution || p == PixelAspectRatio || p == PixelFormat
            || p == MinimumFrameRate || p == MaximumFrameRate;
    }
    QVariant viewfinderParameter(ViewfinderParameter p) const override {
        switch (p) {
        case Resolution: return sel.current().preview;
        case PixelAspectRatio: return QSize(1, 1);
        case PixelFormat: return QVariant::fromValue(QVideoFrame::Format_YUV420P);
        case MinimumFrameRate:
        case MaximumFrameRate: return 30.0;
        default: return {};
        }
    }
    void setViewfinderParameter(ViewfinderParameter, const QVariant &) override {}
};

class FlashControl final : public QCameraFlashControl {
    QCameraExposure::FlashModes cur = QCameraExposure::FlashOff;
    int pendingCmd = 0;
public:
    QCameraExposure::FlashModes flashMode() const override { return cur; }
    void setFlashMode(QCameraExposure::FlashModes m) override {
        bool want = (m & (QCameraExposure::FlashTorch | QCameraExposure::FlashVideoLight)) != 0;
        bool had  = (cur & (QCameraExposure::FlashTorch | QCameraExposure::FlashVideoLight)) != 0;
        cur = m;
        if (want != had) pendingCmd = want ? 7 : 8;
    }
    bool isFlashModeSupported(QCameraExposure::FlashModes m) const override {
        return m == QCameraExposure::FlashOff || m == QCameraExposure::FlashAuto
            || m == QCameraExposure::FlashTorch || m == QCameraExposure::FlashVideoLight;
    }
    bool isFlashReady() const override { return true; }
    int takeCommand() { int c = pendingCmd; pendingCmd = 0; return c; }
    void reset() { cur = QCameraExposure::FlashOff; pendingCmd = 0; }
};

class VideoProbe final : public QMediaVideoProbeControl {
public:
    explicit VideoProbe(QObject *p = nullptr) : QMediaVideoProbeControl(p) {}
};

class MetaDataWriter final : public QMetaDataWriterControl {
    QVariantMap values;
    bool orientSet = false;
    int orientCw = -1;
    bool dirty = false;
public:
    bool isWritable() const override { return true; }
    bool isMetaDataAvailable() const override { return !values.isEmpty(); }
    QVariant metaData(const QString &key) const override { return values.value(key); }
    void setMetaData(const QString &key, const QVariant &value) override {
        const bool wasEmpty = values.isEmpty();
        if (value.isValid()) values.insert(key, value);
        else values.remove(key);
        if (key == QMediaMetaData::Orientation) {
            if (value.isValid()) {
                int qtAngle = ((value.toInt() % 360) + 360) % 360;
                qtAngle = ((qtAngle + 45) / 90 * 90) % 360;
                const int cw = (360 - qtAngle) % 360;
                if (!orientSet || cw != orientCw) {
                    orientSet = true;
                    orientCw = cw;
                    dirty = true;
                }
            } else if (orientSet) {
                orientSet = false;
                orientCw = -1;
                dirty = true;
            }
        }
        if (wasEmpty != values.isEmpty()) emit metaDataAvailableChanged(!values.isEmpty());
        emit metaDataChanged();
        emit metaDataChanged(key, value);
    }
    QStringList availableMetaData() const override { return values.keys(); }
    void onConnected() { if (orientSet) dirty = true; }
    int takeCommand(quint16 &outCw) {
        if (!dirty) return 0;
        dirty = false;
        outCw = orientSet ? quint16(orientCw) : quint16(0xffff);
        return 9;
    }
};

class Encoder final : public QImageEncoderControl {
    const Selector &sel;
public:
    explicit Encoder(const Selector &s) : sel(s) {}
    QStringList supportedImageCodecs() const override { return {QStringLiteral("jpeg")}; }
    QString imageCodecDescription(const QString &c) const override { return c == "jpeg" ? QStringLiteral("JPEG") : QString(); }
    QList<QSize> supportedResolutions(const QImageEncoderSettings &s, bool *cont) const override {
        if (cont) *cont = false;
        if (!s.codec().isEmpty() && s.codec() != "jpeg") return {};
        return {sel.current().photo};
    }
    QImageEncoderSettings imageSettings() const override {
        QImageEncoderSettings s;
        s.setCodec(QStringLiteral("jpeg"));
        s.setResolution(sel.current().photo);
        return s;
    }
    void setImageSettings(const QImageEncoderSettings &) override {}
};

class VideoEncoder final : public QVideoEncoderSettingsControl {
    const Selector &sel;
public:
    explicit VideoEncoder(const Selector &s) : sel(s) {}
    QStringList supportedVideoCodecs() const override { return {QStringLiteral("video/x-h264")}; }
    QString videoCodecDescription(const QString &c) const override { return c == "video/x-h264" ? QStringLiteral("H.264") : QString(); }
    QList<QSize> supportedResolutions(const QVideoEncoderSettings &s, bool *cont) const override {
        if (cont) *cont = false;
        if (sel.current().video.isEmpty() || (!s.codec().isEmpty() && s.codec() != "video/x-h264")) return {};
        return {sel.current().video};
    }
    QList<qreal> supportedFrameRates(const QVideoEncoderSettings &s, bool *cont) const override {
        if (cont) *cont = false;
        return supportedResolutions(s, nullptr).isEmpty() ? QList<qreal>{} : QList<qreal>{30.0};
    }
    QVideoEncoderSettings videoSettings() const override {
        QVideoEncoderSettings s;
        s.setResolution(sel.current().video);
        s.setCodec(QStringLiteral("video/x-h264"));
        s.setFrameRate(30);
        s.setBitRate(10000000);
        return s;
    }
    void setVideoSettings(const QVideoEncoderSettings &) override {}
};

class AudioEncoder final : public QAudioEncoderSettingsControl {
public:
    QStringList supportedAudioCodecs() const override { return {QStringLiteral("audio/mpeg, mpegversion=(int)4")}; }
    QString codecDescription(const QString &c) const override { return supportedAudioCodecs().contains(c) ? QStringLiteral("AAC") : QString(); }
    QList<int> supportedSampleRates(const QAudioEncoderSettings &, bool *cont) const override {
        if (cont) *cont = false;
        return {48000};
    }
    QAudioEncoderSettings audioSettings() const override {
        QAudioEncoderSettings s;
        s.setCodec(supportedAudioCodecs().first());
        s.setSampleRate(48000);
        s.setChannelCount(2);
        s.setBitRate(128000);
        return s;
    }
    void setAudioSettings(const QAudioEncoderSettings &) override {}
};

class Container final : public QMediaContainerControl {
public:
    QStringList supportedContainers() const override { return {QStringLiteral("video/mp4")}; }
    QString containerFormat() const override { return QStringLiteral("video/mp4"); }
    QString containerDescription(const QString &f) const override { return f == "video/mp4" ? QStringLiteral("MPEG-4") : QString(); }
    void setContainerFormat(const QString &) override {}
};

class FocusControl final : public QCameraFocusControl {
    const Selector &sel;
    QCameraFocus::FocusModes mode;
    QCameraFocus::FocusPointMode pmode = QCameraFocus::FocusPointAuto;
    QPointF custom{0.5, 0.5};
    QCameraFocusZoneList zones;
public:
    explicit FocusControl(const Selector &s) : sel(s) { reset(); }
    bool automatic() const { return sel.current().focus & 1; }
    bool regions() const { return sel.current().focus & 2; }
    bool continuous() const { return sel.current().focus & 4; }
    void reset() {
        setFocusPointMode(QCameraFocus::FocusPointAuto);
        setFocusMode(continuous() ? QCameraFocus::ContinuousFocus
                                  : automatic() ? QCameraFocus::AutoFocus : QCameraFocus::InfinityFocus);
    }
    QCameraFocus::FocusModes focusMode() const override { return mode; }
    bool isFocusModeSupported(QCameraFocus::FocusModes v) const override {
        if (v == QCameraFocus::AutoFocus) return automatic();
        if (v == QCameraFocus::ContinuousFocus) return continuous();
        return !automatic() && !continuous() && v == QCameraFocus::InfinityFocus;
    }
    void setFocusMode(QCameraFocus::FocusModes v) override {
        if (v == mode || !isFocusModeSupported(v)) return;
        mode = v; emit focusModeChanged(mode);
    }
    QCameraFocus::FocusPointMode focusPointMode() const override { return pmode; }
    bool isFocusPointModeSupported(QCameraFocus::FocusPointMode v) const override {
        return v == QCameraFocus::FocusPointAuto || (v == QCameraFocus::FocusPointCustom && regions());
    }
    void setFocusPointMode(QCameraFocus::FocusPointMode v) override {
        if (v == pmode || !isFocusPointModeSupported(v)) return;
        pmode = v; emit focusPointModeChanged(pmode);
    }
    QPointF customFocusPoint() const override { return custom; }
    void setCustomFocusPoint(const QPointF &pt) override {
        if (!regions()) return;
        const qreal cx = std::isfinite(pt.x()) ? qBound(qreal(0.0), pt.x(), qreal(1.0)) : qreal(0.5);
        const qreal cy = std::isfinite(pt.y()) ? qBound(qreal(0.0), pt.y(), qreal(1.0)) : qreal(0.5);
        const QPointF clamped(cx, cy);
        if (clamped == custom) return;
        custom = clamped;
        emit customFocusPointChanged(custom);
    }
    QCameraFocusZoneList focusZones() const override { return zones; }
    void indicate(QCamera::LockStatus st) {
        zones.clear();
        if (st != QCamera::Unlocked && pmode == QCameraFocus::FocusPointCustom) {
            QRectF area(qBound(0.0, custom.x() - 0.08, 0.84), qBound(0.0, custom.y() - 0.08, 0.84), 0.16, 0.16);
            zones.append(QCameraFocusZone(area, st == QCamera::Locked ? QCameraFocusZone::Focused : QCameraFocusZone::Selected));
        }
        emit focusZonesChanged();
    }
};

class FocusLock final : public QCameraLocksControl {
    FocusControl &focus;
    QCamera::LockStatus st = QCamera::Unlocked;
    QTimer timeout;
    int pending = 0;
    bool active = false;
    void change(QCamera::LockStatus v, QCamera::LockChangeReason r) {
        st = v;
        if (st != QCamera::Searching) timeout.stop();
        focus.indicate(st);
        emit lockStatusChanged(QCamera::LockFocus, st, r);
    }
public:
    explicit FocusLock(FocusControl &f) : focus(f) {
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, [this] { pending = 0; result(3); });
    }
    QCamera::LockTypes supportedLocks() const override { return focus.automatic() ? QCamera::LockFocus : QCamera::NoLock; }
    QCamera::LockStatus lockStatus(QCamera::LockType t) const override { return t == QCamera::LockFocus ? st : QCamera::Unlocked; }
    void searchAndLock(QCamera::LockTypes l) override {
        if (!active || !(l & supportedLocks()) || st != QCamera::Unlocked) return;
        pending = 5; timeout.start(3000); change(QCamera::Searching, QCamera::UserRequest);
    }
    void unlock(QCamera::LockTypes l) override {
        if (!(l & QCamera::LockFocus) || st == QCamera::Unlocked) return;
        pending = active ? 6 : 0; change(QCamera::Unlocked, QCamera::UserRequest);
    }
    void setActive(bool v, bool open = true) {
        active = v;
        if (!active && st != QCamera::Unlocked) {
            pending = open ? 6 : 0; change(QCamera::Unlocked, QCamera::LockLost);
        }
    }
    int takeCommand() { int c = pending; pending = 0; return c; }
    void result(int code) {
        if (st != QCamera::Searching || pending) return;
        if (code == 2) change(QCamera::Locked, QCamera::LockAcquired);
        if (code == 3) { pending = 6; change(QCamera::Unlocked, QCamera::LockFailed); }
    }
};

class Recorder final : public QMediaRecorderControl {
    QMediaRecorder::Status cur = QMediaRecorder::UnloadedStatus;
    QMediaRecorder::State rec = QMediaRecorder::StoppedState;
    QUrl loc;
    QElapsedTimer clk;
    qint64 durMs = 0;
    bool muted = false, stopOnStart = false;
    bool backendReady = false;
    int pending = 0;
    VideoImportThread *importThread = nullptr;

    void update(QMediaRecorder::Status v) { if (cur != v) { cur = v; emit statusChanged(cur); } }
    void complete(bool ok) {
        pending = 0; stopOnStart = false; durMs = duration(); clk.invalidate();
        rec = QMediaRecorder::StoppedState;
        if (!ok) { loc.clear(); emit error(QMediaRecorder::ResourceError, QStringLiteral("Recording interrupted")); }
        emit durationChanged(durMs);
        emit stateChanged(rec);
    }
public:
    ~Recorder() override {
        if (importThread) {
            importThread->disconnect(this);
            importThread->wait();
            delete importThread;
            importThread = nullptr;
        }
    }
    QUrl outputLocation() const override { return loc; }
    bool setOutputLocation(const QUrl &u) override {
        if (rec != QMediaRecorder::StoppedState || importThread != nullptr) return false;
        loc = u; return true;
    }
    QMediaRecorder::State state() const override { return rec; }
    QMediaRecorder::Status status() const override { return cur; }
    qint64 duration() const override { return clk.isValid() ? clk.elapsed() : durMs; }
    bool isMuted() const override { return muted; }
    qreal volume() const override { return muted ? 0.0 : 1.0; }
    void setMuted(bool v) override { if (muted != v) { muted = v; emit mutedChanged(muted); emit volumeChanged(volume()); } }
    void setVolume(qreal v) override { setMuted(v <= 0); }
    void applySettings() override {}
    void setState(QMediaRecorder::State req) override {
        if (req == QMediaRecorder::RecordingState) {
            if (cur != QMediaRecorder::LoadedStatus || importThread != nullptr) {
                return emit error(QMediaRecorder::ResourceError, QStringLiteral("Preview not active"));
            }
            durMs = 0; pending = muted ? 4 : 2; rec = QMediaRecorder::RecordingState;
            update(QMediaRecorder::StartingStatus); emit stateChanged(rec);
        } else if (req == QMediaRecorder::StoppedState && cur == QMediaRecorder::StartingStatus) {
            if (pending) { complete(false); update(backendReady ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus); }
            else stopOnStart = true;
        } else if (req == QMediaRecorder::StoppedState && cur == QMediaRecorder::RecordingStatus) {
            pending = 3; update(QMediaRecorder::FinalizingStatus);
        }
    }
    void available(bool ready) {
        backendReady = ready;
        if (importThread != nullptr) {
            // Keep FinalizingStatus until worker thread finishes atomic MP4 import.
            return;
        }
        if (rec != QMediaRecorder::StoppedState && !ready) complete(false);
        update(ready ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus);
    }
    int takeCommand() { int c = pending; pending = 0; return c; }
    bool reply(int cmd, const QByteArray &data) {
        if ((cmd == 2 || cmd == 4) && cur == QMediaRecorder::StartingStatus) {
            if (data != "recording") {
                complete(false);
                update(backendReady ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus);
                return true;
            }
            clk.start(); update(QMediaRecorder::RecordingStatus);
            if (stopOnStart) setState(QMediaRecorder::StoppedState);
            return true;
        }
        if (cmd != 3 || cur != QMediaRecorder::FinalizingStatus) return false;
        const QStringList parts = QString::fromLatin1(data).split(QLatin1Char(' '));
        if (parts.size() < 2) {
            complete(false);
            update(backendReady ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus);
            return true;
        }
        const QString cleanLeaf = sanitizeMediaLeaf(parts[0]);
        if (cleanLeaf.isEmpty()) {
            complete(false);
            update(backendReady ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus);
            return true;
        }
        clk.invalidate();
        const qint64 finalDur = parts[1].toLongLong();
        auto *worker = new VideoImportThread(QStringLiteral("Videos/Camera"), cleanLeaf,
                                             loc.toLocalFile(), finalDur, this);
        importThread = worker;
        connect(worker, &QThread::finished, this, [this, worker] {
            const QString dest = worker->resultPath;
            const qint64 importedDur = worker->durationMs;
            if (importThread == worker) importThread = nullptr;
            worker->deleteLater();

            if (dest.isEmpty()) {
                complete(false);
            } else {
                durMs = importedDur;
                loc = QUrl::fromLocalFile(dest);
                emit actualLocationChanged(loc);
                complete(true);
            }
            update(backendReady ? QMediaRecorder::LoadedStatus : QMediaRecorder::UnloadedStatus);
        });
        worker->start();
        return true;
    }
};

class Renderer final : public QVideoRendererControl {
    QPointer<QAbstractVideoSurface> target;
    QByteArray scratch, rotated;
    static void transformPlane(const uchar *src, size_t sw, size_t sh, uchar *dst, int rotCw, bool mirrorX) {
        if (rotCw == 0) {
            if (!mirrorX) {
                memcpy(dst, src, sw * sh);
                return;
            }
            for (size_t y = 0; y < sh; ++y) {
                const uchar *srow = src + y * sw;
                uchar *drow = dst + y * sw;
                for (size_t x = 0; x < sw; ++x) drow[x] = srow[sw - 1U - x];
            }
            return;
        }
        if (rotCw == 180) {
            if (!mirrorX) {
                for (size_t y = 0; y < sh; ++y) {
                    const uchar *srow = src + (sh - 1U - y) * sw;
                    uchar *drow = dst + y * sw;
                    for (size_t x = 0; x < sw; ++x) drow[x] = srow[sw - 1U - x];
                }
            } else {
                for (size_t y = 0; y < sh; ++y) {
                    memcpy(dst + y * sw, src + (sh - 1U - y) * sw, sw);
                }
            }
            return;
        }
        const size_t dw = sh;
        const size_t dh = sw;
        if (rotCw == 90) {
            if (!mirrorX) {
                for (size_t y = 0; y < dh; ++y) {
                    uchar *drow = dst + y * dw;
                    const uchar *scol = src + y;
                    for (size_t x = 0; x < dw; ++x) drow[x] = scol[(sh - 1U - x) * sw];
                }
            } else {
                for (size_t y = 0; y < dh; ++y) {
                    uchar *drow = dst + y * dw;
                    const uchar *scol = src + y;
                    for (size_t x = 0; x < dw; ++x) drow[x] = scol[x * sw];
                }
            }
            return;
        }
        // rotCw == 270
        if (!mirrorX) {
            for (size_t y = 0; y < dh; ++y) {
                uchar *drow = dst + y * dw;
                const uchar *scol = src + (sw - 1U - y);
                for (size_t x = 0; x < dw; ++x) drow[x] = scol[x * sw];
            }
        } else {
            for (size_t y = 0; y < dh; ++y) {
                uchar *drow = dst + y * dw;
                const uchar *scol = src + (sw - 1U - y);
                for (size_t x = 0; x < dw; ++x) drow[x] = scol[(sh - 1U - x) * sw];
            }
        }
    }
    static QVideoFrame::PixelFormat pickFormat(QAbstractVideoSurface *s) {
        const auto fmts = s->supportedPixelFormats();
        if (fmts.isEmpty() || fmts.contains(QVideoFrame::Format_YUV420P)) return QVideoFrame::Format_YUV420P;
        if (fmts.contains(QVideoFrame::Format_NV21)) return QVideoFrame::Format_NV21;
        if (fmts.contains(QVideoFrame::Format_NV12)) return QVideoFrame::Format_NV12;
        if (fmts.contains(QVideoFrame::Format_RGB32)) return QVideoFrame::Format_RGB32;
        if (fmts.contains(QVideoFrame::Format_ARGB32)) return QVideoFrame::Format_ARGB32;
        return QVideoFrame::Format_YUV420P;
    }
    static QVideoFrame convertYuv420p(const uchar *yuv, int w, int h, QVideoFrame::PixelFormat fmt) {
        if (!yuv || !isValidPreviewSize(w, h)) return QVideoFrame();
        const size_t sw = size_t(w);
        const size_t sh = size_t(h);
        const size_t cw = sw / 2U;
        const size_t ch = sh / 2U;
        const size_t yb = sw * sh;
        const size_t uvb = cw * ch;
        const size_t yuvBytes = yb + 2U * uvb;
        const size_t rgbaBytes = yb * 4U;
        if (yuvBytes > size_t(INT_MAX) || rgbaBytes > size_t(INT_MAX)) return QVideoFrame();

        const uchar *yp = yuv;
        const uchar *up = yuv + yb;
        const uchar *vp = yuv + yb + uvb;
        if (fmt == QVideoFrame::Format_YUV420P) {
            QVideoFrame fr(int(yuvBytes), QSize(w, h), w, fmt);
            if (fr.map(QAbstractVideoBuffer::WriteOnly)) {
                memcpy(fr.bits(), yuv, yuvBytes);
                fr.unmap();
            }
            return fr;
        }
        if (fmt == QVideoFrame::Format_NV21 || fmt == QVideoFrame::Format_NV12) {
            QVideoFrame fr(int(yuvBytes), QSize(w, h), w, fmt);
            if (fr.map(QAbstractVideoBuffer::WriteOnly)) {
                uchar *dst = fr.bits();
                memcpy(dst, yp, yb);
                uchar *uvd = dst + yb;
                const bool nv21 = (fmt == QVideoFrame::Format_NV21);
                for (size_t i = 0; i < uvb; ++i) {
                    uvd[2U * i]      = nv21 ? vp[i] : up[i];
                    uvd[2U * i + 1U] = nv21 ? up[i] : vp[i];
                }
                fr.unmap();
            }
            return fr;
        }
        QVideoFrame fr(int(rgbaBytes), QSize(w, h), int(sw * 4U), fmt);
        if (fr.map(QAbstractVideoBuffer::WriteOnly)) {
            uchar *dst = fr.bits();
            for (size_t y = 0; y < sh; ++y) {
                const uchar *yr = yp + y * sw;
                const uchar *ur = up + (y >> 1U) * cw;
                const uchar *vr = vp + (y >> 1U) * cw;
                uchar *out = dst + y * sw * 4U;
                for (size_t x = 0; x < sw; ++x) {
                    const int c = int(yr[x]) - 16;
                    const int d = int(ur[x >> 1U]) - 128;
                    const int e = int(vr[x >> 1U]) - 128;
                    const int yv = 298 * c;
                    const int r = (yv + 409 * e + 128) >> 8;
                    const int g = (yv - 100 * d - 208 * e + 128) >> 8;
                    const int b = (yv + 516 * d + 128) >> 8;
                    out[0] = uchar(b < 0 ? 0 : (b > 255 ? 255 : b));
                    out[1] = uchar(g < 0 ? 0 : (g > 255 ? 255 : g));
                    out[2] = uchar(r < 0 ? 0 : (r > 255 ? 255 : r));
                    out[3] = 255;
                    out += 4;
                }
            }
            fr.unmap();
        }
        return fr;
    }
public:
    QAbstractVideoSurface *surface() const override { return target; }
    void setSurface(QAbstractVideoSurface *s) override { if (s != target) stop(); target = s; }
    void stop() { if (target && target->isActive()) target->stop(); }
    // Returns false ONLY on unrecoverable wire/protocol errors; transient surface backpressure drops are ignored.
    bool present(QLocalSocket &sock, QSize sz, int len, int rotCw, bool mirrored,
                 const QSet<VideoProbe *> *probes) {
        if (len <= 0 || !isValidPreviewSize(sz.width(), sz.height()) || !isValidRotationDeg(rotCw)) {
            return false;
        }
        const size_t sw = size_t(sz.width());
        const size_t sh = size_t(sz.height());
        const size_t yb = sw * sh;
        const size_t uvb = (sw / 2U) * (sh / 2U);
        const size_t expectedBytes = yb + 2U * uvb;
        if (size_t(len) != expectedBytes) return false;

        scratch.resize(len);
        if (sock.read(scratch.data(), len) != len) return false;

        const bool needTransform = (rotCw != 0 || mirrored);
        const bool swap = (rotCw == 90 || rotCw == 270);
        const QSize dstSize = swap ? QSize(sz.height(), sz.width()) : sz;
        const uchar *yuvPtr = reinterpret_cast<const uchar *>(scratch.constData());
        if (needTransform) {
            rotated.resize(len);
            uchar *dst = reinterpret_cast<uchar *>(rotated.data());
            transformPlane(yuvPtr, sw, sh, dst, rotCw, mirrored);
            transformPlane(yuvPtr + yb, sw / 2U, sh / 2U, dst + yb, rotCw, mirrored);
            transformPlane(yuvPtr + yb + uvb, sw / 2U, sh / 2U, dst + yb + uvb, rotCw, mirrored);
            yuvPtr = dst;
        }
        QVideoFrame yuvFrame;
        if (probes && !probes->isEmpty()) {
            yuvFrame = convertYuv420p(yuvPtr, dstSize.width(), dstSize.height(), QVideoFrame::Format_YUV420P);
            if (yuvFrame.isValid()) {
                for (auto *p : *probes) emit p->videoFrameProbed(yuvFrame);
            }
        }
        if (!target) return true;
        const auto fmt = pickFormat(target);
        if (!target->isActive() || target->surfaceFormat().frameSize() != dstSize || target->surfaceFormat().pixelFormat() != fmt) {
            if (target->isActive()) target->stop();
            if (!target->start(QVideoSurfaceFormat(dstSize, fmt))) {
                // Transient surface transition (e.g. QML cover/gallery switch): drop frame, keep session alive.
                return true;
            }
        }
        if (fmt == QVideoFrame::Format_YUV420P && yuvFrame.isValid()) {
            (void)target->present(yuvFrame);
            return true;
        }
        QVideoFrame fr = convertYuv420p(yuvPtr, dstSize.width(), dstSize.height(), fmt);
        if (fr.isValid()) {
            (void)target->present(fr);
        }
        return true;
    }
};

class Capture final : public QCameraImageCaptureControl {
    int seq = 0;
    bool active = false;
    QString reqPath;
public:
    int pending = 0;
    bool isReadyForCapture() const override { return active && !pending; }
    QCameraImageCapture::DriveMode driveMode() const override { return QCameraImageCapture::SingleImageCapture; }
    void setDriveMode(QCameraImageCapture::DriveMode) override {}
    int capture(const QString &loc) override {
        if (!isReadyForCapture()) { emit error(-1, QCameraImageCapture::NotReadyError, QStringLiteral("Camera not ready")); return -1; }
        reqPath = loc.trimmed(); pending = ++seq;
        emit readyForCaptureChanged(false);
        return pending;
    }
    void cancelCapture() override {
        if (!pending) return;
        int id = pending; pending = 0; reqPath.clear();
        emit error(id, QCameraImageCapture::ResourceError, QStringLiteral("Capture canceled"));
        if (active) emit readyForCaptureChanged(true);
    }
    void setActive(bool run) { if (run != active) { active = run; if (!active) cancelCapture(); emit readyForCaptureChanged(isReadyForCapture()); } }
    bool saved(const QByteArray &name, int id) {
        if (id != pending) return true;
        const QString finalPath = importMediaFile(QStringLiteral("Pictures/Camera"), QString::fromLatin1(name), reqPath);
        reqPath.clear();
        pending = 0;
        if (finalPath.isEmpty()) {
            emit error(id, QCameraImageCapture::ResourceError, QStringLiteral("Failed to import captured photo"));
            emit readyForCaptureChanged(isReadyForCapture());
            return true;
        }
        emit imageExposed(id);
        emit imageSaved(id, finalPath);
        emit readyForCaptureChanged(isReadyForCapture());
        return true;
    }
};

class Control final : public QCameraControl {
    const Selector &sel;
    const Recorder &rec;
    QCamera::State req = QCamera::UnloadedState;
    QCamera::Status act = QCamera::UnloadedStatus;
    QCamera::CaptureModes mode = QCamera::CaptureStillImage;
public:
    Control(const Selector &s, const Recorder &r) : sel(s), rec(r) {}
    QCamera::State state() const override { return req; }
    QCamera::Status status() const override { return act; }
    void setState(QCamera::State s) override {
        if (req == s && !(s == QCamera::ActiveState && act == QCamera::UnavailableStatus)) return;
        req = s; emit stateChanged(s);
    }
    void update(QCamera::Status s) { if (act != s) { act = s; emit statusChanged(s); } }
    QCamera::CaptureModes captureMode() const override { return mode; }
    bool isCaptureModeSupported(QCamera::CaptureModes v) const override {
        return v == QCamera::CaptureStillImage || (v == QCamera::CaptureVideo && !sel.current().video.isEmpty());
    }
    void setCaptureMode(QCamera::CaptureModes v) override {
        if (mode == v) return;
        if (!isCaptureModeSupported(v)) return emit error(QCamera::NotSupportedFeatureError, QStringLiteral("Unsupported mode"));
        if (rec.state() != QMediaRecorder::StoppedState) return emit error(QCamera::InvalidRequestError, QStringLiteral("Recording active"));
        mode = v; emit captureModeChanged(mode);
    }
    bool canChangeProperty(PropertyChangeType, QCamera::Status) const override { return true; }
};

class CameraService final : public QMediaService {
    Selector selector;
    Info info;
    Viewfinder viewfinder;
    ViewfinderV1 viewfinderV1;
    FlashControl flash;
    MetaDataWriter metaData;
    Encoder encoder;
    Renderer renderer;
    QSet<VideoProbe *> probes;
    Capture capture;
    VideoEncoder video;
    AudioEncoder audio;
    Container container;
    Recorder recorder;
    FocusControl focus;
    FocusLock locks;
    Control control;
    QLocalSocket socket;
    QTimer timeout;
    int length = 0, still = 0, command = 0, focusResult = 0, previewsSinceCap = 0;
    bool streaming = false;

    void updateMode() {
        bool act = streaming && control.status() == QCamera::ActiveStatus;
        capture.setActive(act && control.captureMode() == QCamera::CaptureStillImage);
        locks.setActive(act && control.captureMode() == QCamera::CaptureStillImage);
        recorder.available(act && control.captureMode() == QCamera::CaptureVideo && !selector.current().video.isEmpty());
    }
    void stop() {
        streaming = false; timeout.stop(); socket.abort();
        length = still = command = previewsSinceCap = 0;
        capture.setActive(false); locks.setActive(false, false); recorder.available(false);
        renderer.stop();
        for (auto *p : probes) emit p->flush();
    }
    void failed() {
        if (!streaming) return;
        stop();
        control.update(QCamera::UnavailableStatus);
        emit control.error(QCamera::InvalidRequestError, QStringLiteral("Android camera bridge unavailable"));
    }
    void sync() {
        stop();
        if (!control.isCaptureModeSupported(control.captureMode())) control.setCaptureMode(QCamera::CaptureStillImage);
        if (control.state() == QCamera::UnloadedState) return control.update(QCamera::UnloadedStatus);
        if (control.state() == QCamera::LoadedState) {
            if (control.status() == QCamera::LoadedStatus) return;
            control.update(QCamera::LoadingStatus);
            QTimer::singleShot(0, this, [this] {
                if (control.status() == QCamera::LoadingStatus) control.update(QCamera::LoadedStatus);
            });
            return;
        }
        streaming = true;
        control.update(QCamera::StartingStatus);
        timeout.start(12000);
        socket.connectToServer(kCameraSock);
    }
    void request() {
        if (!streaming) return;
        const bool recordingBusy = (recorder.state() != QMediaRecorder::StoppedState);
        still = (!recordingBusy && capture.pending && previewsSinceCap >= 2) ? capture.pending : 0;
        length = 0;
        quint16 metaOrientCw = 0xffff;
        command = flash.takeCommand();
        if (!command && !recordingBusy) command = metaData.takeCommand(metaOrientCw);
        if (!command && !recordingBusy) command = locks.takeCommand();
        if (!command) command = still ? 1 : recorder.takeCommand();
        if (!socket.putChar(char(command))) return failed();
        if (command == 9) {
            QDataStream ds(&socket);
            ds << metaOrientCw;
            if (ds.status() != QDataStream::Ok) return failed();
        } else if (command == 5) {
            const auto pt = focus.customFocusPoint();
            const qreal cx = std::isfinite(pt.x()) ? qBound(qreal(0.0), pt.x(), qreal(1.0)) : qreal(0.5);
            const qreal cy = std::isfinite(pt.y()) ? qBound(qreal(0.0), pt.y(), qreal(1.0)) : qreal(0.5);
            QDataStream ds(&socket);
            ds << quint8(focus.focusPointMode() == QCameraFocus::FocusPointCustom)
               << quint16(qBound(0, qRound(cx * 65535.0), 65535))
               << quint16(qBound(0, qRound(cy * 65535.0), 65535));
            if (ds.status() != QDataStream::Ok) return failed();
        }
        timeout.start(12000);
    }
    void receive() {
        if (!streaming) return;
        const auto sz = selector.current().preview;
        const uint64_t expectedPreviewBytes = (uint64_t(sz.width()) * uint64_t(sz.height()) * 3ULL) / 2ULL;
        if (!length) {
            if (socket.bytesAvailable() < 4) return;
            qint32 rawHdr = 0;
            QDataStream(&socket) >> rawHdr;
            uint32_t payloadBytes = uint32_t(rawHdr);
            if (!command) {
                focusResult = int(payloadBytes >> 24);
                payloadBytes &= 0x00ffffffU;
            }
            if (payloadBytes == 0U
                || (command ? payloadBytes > 256U : uint64_t(payloadBytes) != expectedPreviewBytes)) {
                return failed();
            }
            length = int(payloadBytes);
        }
        if (socket.bytesAvailable() < length) return;
        if (command == 9) {
            if (socket.read(length) != "ok") return failed();
        } else if (command == 7 || command == 8) {
            if (socket.read(length).isEmpty()) return failed();
        } else if (command == 5 || command == 6) {
            if (socket.read(length) != (command == 5 ? "searching" : "reset")) return failed();
        } else if (command >= 2) {
            if (!recorder.reply(command, socket.read(length))) return failed();
        } else if (still) {
            previewsSinceCap = 0;
            if (!capture.saved(socket.read(length), still)) return failed();
        } else {
            const auto &lens = selector.current();
            const bool mirrored = (lens.face == QCamera::FrontFace);
            if (!renderer.present(socket, sz, length, lens.rawOrientation, mirrored, &probes))
                return failed();
            if (previewsSinceCap < 1000) previewsSinceCap++;
            locks.result(focusResult);
            if (control.status() != QCamera::ActiveStatus) {
                const bool swap = (lens.rawOrientation == 90 || lens.rawOrientation == 270);
                fprintf(stderr, "SFOS_CAMERA_PREVIEW: dev=%d face=%d rawCw=%d qtCcw=%d src=%dx%d dst=%dx%d mirror=%d\n",
                        selector.selectedDevice(), int(lens.face), lens.rawOrientation, lens.orientation,
                        sz.width(), sz.height(), swap ? sz.height() : sz.width(), swap ? sz.width() : sz.height(),
                        mirrored ? 1 : 0);
                locks.setActive(control.captureMode() == QCamera::CaptureStillImage);
                control.update(QCamera::ActiveStatus);
                updateMode();
            }
        }
        request();
    }
public:
    explicit CameraService(const QList<Lens> &lenses)
        : QMediaService(nullptr), selector(lenses), info(selector), viewfinder(selector),
          viewfinderV1(selector), encoder(selector), video(selector),
          focus(selector), locks(focus), control(selector, recorder) {
        qint64 maxFrameBytes = (640LL * 480LL * 3LL) / 2LL;
        for (const auto &l : lenses) {
            const qint64 b = (qint64(l.preview.width()) * qint64(l.preview.height()) * 3LL) / 2LL;
            if (b > maxFrameBytes) maxFrameBytes = b;
        }
        socket.setReadBufferSize(maxFrameBytes + 256);
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, &CameraService::failed);
        connect(&control, &QCameraControl::stateChanged, this, &CameraService::sync);
        connect(&control, &QCameraControl::captureModeChanged, this, &CameraService::updateMode);
        connect(&selector, static_cast<void (QVideoDeviceSelectorControl::*)(int)>(
                &QVideoDeviceSelectorControl::selectedDeviceChanged), this, [this] { flash.reset(); sync(); focus.reset(); });
        connect(&socket, &QLocalSocket::connected, this, [this] {
            if (!socket.putChar(char(selector.selectedDevice()))) return failed();
            metaData.onConnected();
            request();
        });
        connect(&socket, &QLocalSocket::readyRead, this, &CameraService::receive);
        connect(&socket, &QLocalSocket::disconnected, this, &CameraService::failed);
        connect(&socket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(&QLocalSocket::error),
                this, &CameraService::failed);
    }
    ~CameraService() override { stop(); }
    QMediaControl *requestControl(const char *id) override {
        if (!qstrcmp(id, QCameraControl_iid)) return &control;
        if (!qstrcmp(id, QCameraFocusControl_iid)) return &focus;
        if (!qstrcmp(id, QCameraLocksControl_iid)) return &locks;
        if (!qstrcmp(id, QCameraInfoControl_iid)) return &info;
        if (!qstrcmp(id, QVideoDeviceSelectorControl_iid)) return &selector;
        if (!qstrcmp(id, QVideoRendererControl_iid)) return &renderer;
        if (!qstrcmp(id, QCameraViewfinderSettingsControl2_iid)) return &viewfinder;
        if (!qstrcmp(id, QCameraViewfinderSettingsControl_iid)) return &viewfinderV1;
        if (!qstrcmp(id, QCameraFlashControl_iid)) return &flash;
        if (!qstrcmp(id, QMetaDataWriterControl_iid)) return &metaData;
        if (!qstrcmp(id, QMediaVideoProbeControl_iid)) { auto *p = new VideoProbe(this); probes.insert(p); return p; }
        if (!qstrcmp(id, QImageEncoderControl_iid)) return &encoder;
        if (!qstrcmp(id, QCameraImageCaptureControl_iid)) return &capture;
        if (!qstrcmp(id, QMediaRecorderControl_iid)) return &recorder;
        if (!qstrcmp(id, QVideoEncoderSettingsControl_iid)) return &video;
        if (!qstrcmp(id, QAudioEncoderSettingsControl_iid)) return &audio;
        if (!qstrcmp(id, QMediaContainerControl_iid)) return &container;
        return nullptr;
    }
    void releaseControl(QMediaControl *c) override {
        if (c == &renderer) renderer.setSurface(nullptr);
        else if (auto *p = dynamic_cast<VideoProbe *>(c)) { probes.remove(p); delete p; }
    }
};
} // namespace

class SfosCameraPlugin final : public QMediaServiceProviderPlugin,
                               public QMediaServiceSupportedDevicesInterface,
                               public QMediaServiceDefaultDeviceInterface,
                               public QMediaServiceCameraInfoInterface {
    Q_OBJECT
    Q_INTERFACES(QMediaServiceSupportedDevicesInterface QMediaServiceDefaultDeviceInterface QMediaServiceCameraInfoInterface)
    Q_PLUGIN_METADATA(IID "org.qt-project.qt.mediaserviceproviderfactory/5.0" FILE "camera.json")
    mutable QList<Lens> lenses;
    mutable QDateTime lensesMtime;
    const QList<Lens> &ensureLenses() const {
        const QDateTime curMtime = QFileInfo(kCamerasFile).lastModified();
        if (lenses.isEmpty() || (curMtime.isValid() && curMtime != lensesMtime)) {
            const QList<Lens> fresh = readLenses();
            if (!fresh.isEmpty()) {
                lenses = fresh;
                lensesMtime = curMtime;
            }
        }
        return lenses;
    }
public:
    QMediaService *create(const QString &key) override {
        const auto &l = ensureLenses();
        return (key == Q_MEDIASERVICE_CAMERA && !l.isEmpty()) ? new CameraService(l) : nullptr;
    }
    void release(QMediaService *s) override { delete s; }
    QList<QByteArray> devices(const QByteArray &key) const override {
        QList<QByteArray> ids;
        if (key == Q_MEDIASERVICE_CAMERA) {
            const auto &l = ensureLenses();
            for (int i = 0; i < l.size(); ++i) ids << QByteArray::number(i);
        }
        return ids;
    }
    QByteArray defaultDevice(const QByteArray &key) const override { return devices(key).value(0); }
    QString deviceDescription(const QByteArray &, const QByteArray &dev) override {
        return lookupLens(ensureLenses(), dev).description();
    }
    QCamera::Position cameraPosition(const QByteArray &dev) const override {
        return lookupLens(ensureLenses(), dev).face;
    }
    int cameraOrientation(const QByteArray &dev) const override {
        return lookupLens(ensureLenses(), dev).orientation;
    }
};

#include "sfos_camera_plugin.moc"
