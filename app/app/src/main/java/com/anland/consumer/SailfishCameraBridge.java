package com.anland.consumer;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.SensorManager;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.media.MediaRecorder;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;
import android.util.Size;
import android.view.OrientationEventListener;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.time.LocalDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.Semaphore;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Android Camera2 + MediaRecorder bridge backing both:
 *  1) Sailfish OS native Qt5Multimedia plugin (libsfoscamera.so -> jolla-camera)
 *  2) Sailfish OS v4l2loopback feeder (sfos-v4l2-feeder -> /dev/video10, /dev/video11 for WebRTC/GStreamer)
 *
 * Wire protocol on /data/local/Droidspaces/Bridge/camera.sock:
 *   client connects -> sends 1 byte lens index (0..N-1)
 *   loop: client sends 1 byte command:
 *     0 = grab preview frame -> [4B (focusStatus<<24 | yuvBytes)][YUV420P bytes]
 *     1 = still JPEG capture -> [4B len][filename.jpg] saved under Bridge/media/Pictures/Camera/
 *     2 = start H.264 MP4 recording with audio -> [4B len]["recording" | "denied"]
 *     4 = start H.264 MP4 recording silent     -> [4B len]["recording" | "denied"]
 *     3 = stop recording                       -> [4B len]["filename.mp4 durationMs"]
 *     5 = focus lock (+1B custom +2B x +2B y)  -> [4B len]["searching"]
 *     6 = focus unlock                         -> [4B len]["reset"]
 *     7 = torch ON                             -> [4B len]["torch" | "off"]
 *     8 = torch OFF                            -> [4B len]["off"]
 *     9 = set capture CW orientation (+2B deg) -> [4B len]["ok"] (0/90/180/270, 0xFFFF=auto)
 */
public final class SailfishCameraBridge implements AutoCloseable {
    private static final String TAG = "SfosCamera";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/camera.sock";
    public static final String CAMERAS_FILE = SailfishDisplayPolicy.BRIDGE_DIR + "/cameras.bin";
    public static final String MEDIA_ROOT = SailfishDisplayPolicy.BRIDGE_DIR + "/media";
    private static final int CONTAINER_DEFAULTUSER_GID = 100000;
    private static final int PHOTO_PIXELS = 13_000_000;
    private static final int VIDEO_FPS = 30;
    private static final int VIDEO_BITRATE = 10_000_000;
    private static final DateTimeFormatter CAPTURE_TIME =
            DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss_SSS", Locale.ROOT);

    private static final class Lens {
        String id;
        int face; // 1 = back, 2 = front
        int rotation;
        Size preview, photo, video;
        Rect sensor;
        boolean autoFocus, continuous, flash;
    }

    private final Context context;
    private final CameraManager manager;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final List<Lens> lenses = new ArrayList<>();
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final HandlerThread camThread = new HandlerThread("SfosCam2");
    private final Handler camHandler;
    private final Executor camExecutor;
    private final ExecutorService handshakeWorkers = new ThreadPoolExecutor(
            0, 2, 30L, TimeUnit.SECONDS,
            new SynchronousQueue<>(),
            r -> {
                Thread t = new Thread(r, "SfosCamHandshake");
                t.setDaemon(true);
                return t;
            });
    private final ExecutorService worker = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SfosCamStream");
        t.setDaemon(true);
        return t;
    });
    private volatile Stream current;
    private volatile boolean closing;
    private volatile Runnable permissionRequester;
    private volatile long lastAudioPermRequestMs;
    private final Object orientLock = new Object();
    private OrientationEventListener orientListener;
    private volatile int deviceOrientationDeg = 0;

    public SailfishCameraBridge(Context ctx) throws IOException {
        this.context = ctx.getApplicationContext();
        this.manager = context.getSystemService(CameraManager.class);
        camThread.start();
        camHandler = new Handler(camThread.getLooper());
        camExecutor = camHandler::post;

        SailfishBridgeHost.prepareSocketPath(SOCK_PATH);
        ensureMediaDirectories();
        enumerateCameras();

        try {
            orientListener = new OrientationEventListener(context, SensorManager.SENSOR_DELAY_NORMAL) {
                @Override
                public void onOrientationChanged(int degrees) {
                    if (degrees == ORIENTATION_UNKNOWN) return;
                    deviceOrientationDeg = snapDeviceOrientation(degrees, deviceOrientationDeg);
                }
            };
        } catch (Throwable t) {
            Log.w(TAG, "OrientationEventListener unavailable: " + t.getMessage());
        }

        try {
            bound.bind(new LocalSocketAddress(SOCK_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
            SailfishBridgeHost.chmodSocketOrThrow(SOCK_PATH, 0666);
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            try { bound.close(); } catch (IOException ignored) {}
            camThread.quitSafely();
            throw e;
        }
        Thread t = new Thread(this::serveLoop, "SfosCamAccept");
        t.setDaemon(true);
        t.start();
        Log.i(TAG, "SFOS_CAMERA_BRIDGE=listening lenses=" + lenses.size() + " path=" + SOCK_PATH);
    }

    public void setPermissionRequester(Runnable requester) {
        this.permissionRequester = requester;
    }

    private void requestAudioPermissionIfNeeded() {
        long now = SystemClock.uptimeMillis();
        if (now - lastAudioPermRequestMs < 10_000L) return;
        lastAudioPermRequestMs = now;
        final Runnable req = permissionRequester;
        if (req != null) {
            mainHandler.post(() -> {
                try { req.run(); } catch (Throwable ignored) {}
            });
        }
    }

    /**
     * Ensures media directories exist and never carry world-readable/writable (0666/0777) modes:
     * leaf Camera capture dirs use 02770 (preserving setgid) when group is 100000, else 0700.
     */
    private static void ensureMediaDirectories() {
        File mediaRoot = new File(MEDIA_ROOT);
        File picParent = new File(mediaRoot, "Pictures");
        File vidParent = new File(mediaRoot, "Videos");
        File picDir = new File(picParent, "Camera");
        File vidDir = new File(vidParent, "Camera");
        picDir.mkdirs();
        vidDir.mkdirs();

        int myUid = Process.myUid();
        boolean stagedForContainer = false;
        try {
            stagedForContainer = Os.lstat(picDir.getAbsolutePath()).st_gid == CONTAINER_DEFAULTUSER_GID
                    || Os.lstat(vidDir.getAbsolutePath()).st_gid == CONTAINER_DEFAULTUSER_GID;
        } catch (Throwable ignored) {}
        for (File traversalDir : new File[]{mediaRoot, picParent, vidParent}) {
            try {
                StructStat st = Os.lstat(traversalDir.getAbsolutePath());
                if (!OsConstants.S_ISLNK(st.st_mode) && st.st_uid == myUid) {
                    int wantMode = (st.st_gid == CONTAINER_DEFAULTUSER_GID)
                            ? 0770
                            : (stagedForContainer ? 0711 : 0700);
                    if ((st.st_mode & 00777) != wantMode) {
                        Os.chmod(traversalDir.getAbsolutePath(), wantMode);
                    }
                }
            } catch (Throwable ignored) {}
        }
        for (File captureDir : new File[]{picDir, vidDir}) {
            try {
                StructStat st = Os.lstat(captureDir.getAbsolutePath());
                if (!OsConstants.S_ISLNK(st.st_mode) && st.st_uid == myUid) {
                    // Never call non-root Os.chmod() on a directory already staged by root as
                    // gid 100000 with S_ISGID (02770), because Linux setattr_prepare() silently
                    // strips S_ISGID when caller lacks CAP_FSETID and is not in gid 100000!
                    if (st.st_gid == CONTAINER_DEFAULTUSER_GID) {
                        int curPerms = st.st_mode & 07777;
                        if ((curPerms & 00770) == 00770 && (curPerms & 00007) == 0) {
                            continue;
                        }
                        Os.chmod(captureDir.getAbsolutePath(), 0770);
                    } else if ((st.st_mode & 07777) != 0700) {
                        Os.chmod(captureDir.getAbsolutePath(), 0700);
                    }
                }
            } catch (Throwable ignored) {}
        }
    }

    private void enumerateCameras() throws IOException {
        if (manager == null) return;
        try {
            for (String id : manager.getCameraIdList()) {
                if (lenses.size() == 16) break;
                CameraCharacteristics c = manager.getCameraCharacteristics(id);
                android.hardware.camera2.params.StreamConfigurationMap map =
                        c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
                Integer face = c.get(CameraCharacteristics.LENS_FACING);
                Integer rot = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
                if (map == null || face == null || rot == null || rot < 0 || rot >= 360 || rot % 90 != 0)
                    continue;
                Lens lens = new Lens();
                lens.id = id;
                lens.face = face == CameraCharacteristics.LENS_FACING_BACK ? 1
                        : face == CameraCharacteristics.LENS_FACING_FRONT ? 2 : 0;
                lens.rotation = rot;
                lens.preview = pickSize(map.getOutputSizes(ImageFormat.YUV_420_888), 640 * 480);
                lens.photo = pickSize(map.getOutputSizes(ImageFormat.JPEG), PHOTO_PIXELS);
                lens.flash = Boolean.TRUE.equals(c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
                int[] modes = c.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
                if (modes != null) {
                    for (int m : modes) {
                        if (m == CaptureRequest.CONTROL_AF_MODE_AUTO) lens.autoFocus = true;
                        if (m == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE) lens.continuous = true;
                    }
                }
                Integer regions = c.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AF);
                if (lens.autoFocus && regions != null && regions > 0) {
                    Rect area = c.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
                    if (area != null && !area.isEmpty()) lens.sensor = area;
                }
                try {
                    lens.video = pickVideoSize(map.getOutputSizes(MediaRecorder.class));
                } catch (RuntimeException ignored) {}
                if (lens.face != 0 && lens.preview != null && lens.photo != null) {
                    lenses.add(lens);
                }
            }
        } catch (CameraAccessException e) {
            throw new IOException(e);
        }
        lenses.sort((a, b) -> Integer.compare(a.face, b.face));

        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        try (DataOutputStream out = new DataOutputStream(baos)) {
            out.writeByte(lenses.size());
            for (Lens l : lenses) {
                out.writeByte(l.face);
                out.writeShort(l.rotation);
                out.writeShort(l.preview.getWidth());
                out.writeShort(l.preview.getHeight());
                out.writeShort(l.photo.getWidth());
                out.writeShort(l.photo.getHeight());
                out.writeShort(l.video == null ? 0 : l.video.getWidth());
                out.writeShort(l.video == null ? 0 : l.video.getHeight());
                out.writeByte((l.autoFocus ? 1 : 0) | (l.sensor != null ? 2 : 0) | (l.continuous ? 4 : 0));
            }
        }
        SailfishBridgeHost.writeBridgeFileAtomic(CAMERAS_FILE, baos.toByteArray(), 0644);
    }

    private static int snapDeviceOrientation(int degrees, int prev) {
        int d = degrees % 360;
        if (d < 0) d += 360;
        if (d >= 335 || d <= 25) return 0;
        if (d >= 65 && d <= 115) return 90;
        if (d >= 155 && d <= 205) return 180;
        if (d >= 245 && d <= 295) return 270;
        return prev;
    }

    private void setOrientationTracking(boolean active) {
        synchronized (orientLock) {
            OrientationEventListener l = orientListener;
            if (l == null) return;
            try {
                if (active && !closing && l.canDetectOrientation()) {
                    l.enable();
                } else {
                    l.disable();
                }
            } catch (Throwable ignored) {}
        }
    }

    private int resolveCaptureOrientation(Lens lens, int overrideCw) {
        if (overrideCw == 0 || overrideCw == 90 || overrideCw == 180 || overrideCw == 270) {
            return overrideCw;
        }
        int dev = deviceOrientationDeg;
        if (lens.face == 2) {
            return (lens.rotation - dev + 360) % 360;
        }
        return (lens.rotation + dev) % 360;
    }

    private static Size pickSize(Size[] options, int maxPixels) {
        Size best = null;
        int bestPx = 0;
        if (options != null) {
            for (Size s : options) {
                int w = s.getWidth(), h = s.getHeight();
                if (w > 0 && h > 0 && w <= 65535 && h <= 65535 && ((w | h) & 1) == 0
                        && (long) w * h <= maxPixels && w * h > bestPx) {
                    bestPx = w * h;
                    best = s;
                }
            }
        }
        return best;
    }

    private static Size pickVideoSize(Size[] choices) {
        if (choices == null) return null;
        Size selected = null;
        MediaCodecList codecs = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        for (Size s : choices) {
            int w = s.getWidth(), h = s.getHeight();
            if (w < 640 || w > 1280 || ((w | h) & 1) != 0 || h * 16 != w * 9
                    || (selected != null && w <= selected.getWidth())) continue;
            MediaFormat fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, VIDEO_FPS);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, VIDEO_BITRATE);
            if (codecs.findEncoderForFormat(fmt) != null) selected = s;
        }
        return selected;
    }

    private static void copyYuvPlane(ByteBuffer src, int rowStride, int pixelStride,
                                     int width, int height, byte[] dst, int offset) {
        int start = src.position();
        for (int y = 0; y < height; y++) {
            int row = start + y * rowStride;
            if (pixelStride == 1) {
                src.position(row);
                src.get(dst, offset, width);
                offset += width;
            } else {
                for (int x = 0; x < width; x++) {
                    dst[offset++] = src.get(row + x * pixelStride);
                }
            }
        }
    }

    private static int[] mapFocusRegion(int left, int top, int width, int height,
                                        int pw, int ph, int x, int y) {
        double scale = Math.min((double) width / pw, (double) height / ph);
        int w = Math.max(1, (int) Math.round(pw * scale));
        int h = Math.max(1, (int) Math.round(ph * scale));
        int side = Math.max(1, Math.min(w, h) / 6);
        int dx = Math.min(w - side, Math.max(0, (int) Math.round((w - 1) * (x / 65535.0)) - side / 2));
        int dy = Math.min(h - side, Math.max(0, (int) Math.round((h - 1) * (y / 65535.0)) - side / 2));
        return new int[]{left + (width - w) / 2 + dx, top + (height - h) / 2 + dy, side};
    }

    private static void writeReply(DataOutputStream out, String text) throws IOException {
        byte[] bytes = text.getBytes(StandardCharsets.US_ASCII);
        out.writeInt(bytes.length);
        out.write(bytes);
        out.flush();
    }

    private static void enforceMediaFileMode(Path path, boolean published) throws IOException {
        try {
            StructStat st = Os.lstat(path.toString());
            if (OsConstants.S_ISLNK(st.st_mode)) {
                Os.remove(path.toString());
                throw new IOException("Refusing symlinked media file: " + path);
            }
            if (!published) {
                Os.chmod(path.toString(), 0600);
                return;
            }
            int fileGid = st.st_gid;
            if (fileGid != CONTAINER_DEFAULTUSER_GID) {
                StructStat dirSt = Os.lstat(path.getParent().toString());
                if (dirSt.st_gid == CONTAINER_DEFAULTUSER_GID) {
                    try {
                        Os.chown(path.toString(), -1, CONTAINER_DEFAULTUSER_GID);
                        fileGid = CONTAINER_DEFAULTUSER_GID;
                    } catch (Throwable ignored) {}
                }
            }
            // Strictly 0660 when group is 100000, else 0600 — NEVER 0666.
            Os.chmod(path.toString(), fileGid == CONTAINER_DEFAULTUSER_GID ? 0660 : 0600);
        } catch (ErrnoException e) {
            throw new IOException("chmod failed on media file " + path + ": " + e.getMessage(), e);
        }
    }

    private static Path publishFile(Path temp, String ext) throws IOException {
        LocalDateTime now = LocalDateTime.now();
        for (int i = 0; i < 1000; i++) {
            String name = CAPTURE_TIME.format(now.plusNanos(i * 1_000_000L)) + ext;
            try {
                Path dst = Files.move(temp, temp.resolveSibling(name));
                enforceMediaFileMode(dst, true);
                return dst;
            } catch (FileAlreadyExistsException ignored) {}
        }
        Files.deleteIfExists(temp);
        throw new IOException("No free capture filename");
    }

    private static String saveJpeg(ByteBuffer data) throws IOException {
        ByteBuffer jpeg = data.slice();
        int n = jpeg.remaining();
        if (n < 6 || jpeg.getShort(0) != (short) 0xffd8) throw new IOException("Invalid JPEG");
        ensureMediaDirectories();
        Path dir = new File(MEDIA_ROOT, "Pictures/Camera").toPath();
        Files.createDirectories(dir);
        Path tmp = Files.createTempFile(dir, ".cap-", ".part");
        try {
            enforceMediaFileMode(tmp, false);
            try (FileChannel ch = FileChannel.open(tmp, StandardOpenOption.WRITE)) {
                while (jpeg.hasRemaining()) ch.write(jpeg);
                ch.force(true);
            }
            return publishFile(tmp, ".jpg").getFileName().toString();
        } catch (IOException | RuntimeException e) {
            Files.deleteIfExists(tmp);
            throw e;
        }
    }

    /**
     * Records video into an unlisted 0600 `.part` temporary file and ONLY renames/publishes
     * to `Videos/Camera/<leaf>.mp4` on an explicit clean `finish()` (CMD_VIDEO_STOP + rec.stop()).
     * Any disconnect, pause, or error invokes `close()` which deletes the partial `.part` file.
     */
    private final class RecorderClip implements AutoCloseable {
        final MediaRecorder rec;
        final Path temp;
        Surface surface;
        boolean started, released;
        long durationMs;

        @SuppressWarnings("deprecation")
        RecorderClip(Size size, int rotation, boolean withAudio) throws IOException {
            ensureMediaDirectories();
            Path dir = new File(MEDIA_ROOT, "Videos/Camera").toPath();
            Files.createDirectories(dir);
            temp = Files.createTempFile(dir, ".vid-", ".part");
            rec = Build.VERSION.SDK_INT >= 31 ? new MediaRecorder(context) : new MediaRecorder();
            try {
                enforceMediaFileMode(temp, false);
                if (withAudio) rec.setAudioSource(MediaRecorder.AudioSource.CAMCORDER);
                rec.setVideoSource(MediaRecorder.VideoSource.SURFACE);
                rec.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
                rec.setOutputFile(temp.toFile());
                rec.setVideoSize(size.getWidth(), size.getHeight());
                rec.setVideoFrameRate(VIDEO_FPS);
                rec.setVideoEncodingBitRate(VIDEO_BITRATE);
                rec.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
                if (withAudio) {
                    rec.setAudioSamplingRate(48000);
                    rec.setAudioChannels(2);
                    rec.setAudioEncodingBitRate(128000);
                    rec.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
                }
                rec.setOrientationHint(rotation);
                rec.prepare();
                surface = rec.getSurface();
            } catch (IOException | RuntimeException e) {
                release();
                Files.deleteIfExists(temp);
                throw e;
            }
        }

        void start(Runnable onErr) {
            rec.setOnErrorListener((r, w, e) -> onErr.run());
            rec.start();
            started = true;
        }

        Path finish() throws IOException {
            if (!started || released) {
                Files.deleteIfExists(temp);
                throw new IOException("Not recording");
            }
            started = false;
            try {
                rec.stop();
            } catch (RuntimeException e) {
                release();
                Files.deleteIfExists(temp);
                throw new IOException("MediaRecorder.stop failed: " + e.getMessage(), e);
            } finally {
                release();
            }
            MediaMetadataRetriever mmr = new MediaMetadataRetriever();
            try {
                mmr.setDataSource(temp.toString());
                String d = mmr.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION);
                durationMs = d != null ? Math.max(1, Long.parseLong(d)) : 1000;
            } catch (Throwable t) {
                durationMs = 1000;
            } finally {
                try { mmr.release(); } catch (Throwable ignored) {}
            }
            return publishFile(temp, ".mp4");
        }

        void release() {
            if (released) return;
            released = true;
            try { rec.release(); } catch (RuntimeException ignored) {}
            if (surface != null) {
                try { surface.release(); } catch (RuntimeException ignored) {}
                surface = null;
            }
        }

        @Override
        public void close() {
            if (!released) {
                if (started) {
                    started = false;
                    try { rec.stop(); } catch (Throwable ignored) {}
                }
                release();
            }
            try { Files.deleteIfExists(temp); } catch (IOException ignored) {}
        }
    }

    private static boolean isAuthorizedPeer(LocalSocket sock) {
        try {
            int uid = sock.getPeerCredentials().getUid();
            return uid == 0 || uid == 100000 || uid == Process.myUid();
        } catch (Throwable t) {
            return false;
        }
    }

    private void runOnCamHandlerSync(Runnable task) {
        if (Looper.myLooper() == camHandler.getLooper()) {
            task.run();
            return;
        }
        CountDownLatch latch = new CountDownLatch(1);
        boolean posted = camHandler.post(() -> {
            try {
                task.run();
            } finally {
                latch.countDown();
            }
        });
        if (!posted) {
            // camThread already quit during final bridge shutdown; run directly on caller (worker) thread.
            task.run();
            return;
        }
        try {
            latch.await(4, TimeUnit.SECONDS);
        } catch (InterruptedException ie) {
            Thread.currentThread().interrupt();
        }
    }

    private void serveLoop() {
        while (!closing) {
            LocalSocket sock = null;
            boolean handedOff = false;
            try {
                sock = server.accept();
                if (closing || !isAuthorizedPeer(sock)) {
                    Log.w(TAG, "Rejected unauthorized camera socket peer");
                    continue;
                }
                final LocalSocket candidate = sock;
                handedOff = true;
                try {
                    handshakeWorkers.execute(() -> handleHandshakeAndEnqueue(candidate));
                } catch (RejectedExecutionException ree) {
                    handedOff = false;
                }
            } catch (Exception e) {
                if (!closing) Log.w(TAG, "Camera accept error: " + e.getMessage());
            } finally {
                if (sock != null && !handedOff) {
                    try { sock.close(); } catch (IOException ignored) {}
                }
            }
        }
    }

    private void handleHandshakeAndEnqueue(LocalSocket sock) {
        boolean scheduled = false;
        try {
            sock.setSoTimeout(8000);
            int raw = sock.getInputStream().read();
            if (raw < 0 || closing) return;
            // Reset socket read timeout to infinite (0) after handshake so idle viewfinder never drops at 8s.
            sock.setSoTimeout(0);

            boolean lowPriority = (raw & 0x40) != 0;
            int idx = raw & 0x3f;
            if (idx < 0 || idx >= lenses.size()) return;
            if (context.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
                Log.w(TAG, "CAMERA permission not granted");
                requestAudioPermissionIfNeeded();
                return;
            }
            Stream prev = current;
            if (lowPriority && prev != null && prev.highPriority && prev.active()) {
                // Yield to active native Sailfish camera (jolla-camera / Qt5Multimedia).
                return;
            }
            Log.i(TAG, "SFOS_CAMERA_OPEN index=" + idx + " id=" + lenses.get(idx).id
                    + " prio=" + (lowPriority ? "v4l2" : "native"));
            if (prev != null) prev.stop();
            final Lens lens = lenses.get(idx);
            final Stream stream = new Stream(sock, !lowPriority);
            current = stream;
            worker.execute(() -> {
                try (LocalSocket s = sock) {
                    if (current == stream && !closing) {
                        stream.run(lens);
                    }
                } catch (Exception e) {
                    if (!closing && !stream.isStopped()) {
                        Log.w(TAG, "Camera session ended: " + e.getMessage());
                    }
                } finally {
                    stream.stop();
                    stream.ensureUnclaimedDeviceClosedOnCamHandler();
                    if (current == stream) current = null;
                }
            });
            scheduled = true;
        } catch (Exception e) {
            if (!closing) Log.w(TAG, "Camera handshake error: " + e.getMessage());
        } finally {
            if (!scheduled) {
                try { sock.close(); } catch (IOException ignored) {}
            }
        }
    }

    private final class Stream {
        final LocalSocket socket;
        final boolean highPriority;
        final CompletableFuture<CameraDevice> opened = new CompletableFuture<>();
        final AtomicBoolean deviceClaimed = new AtomicBoolean(false);
        volatile CompletableFuture<CameraCaptureSession> configuring;
        final Semaphore frames = new Semaphore(0), photos = new Semaphore(0);
        final AtomicBoolean stopped = new AtomicBoolean(false);

        Stream(LocalSocket s, boolean highPriority) {
            this.socket = s;
            this.highPriority = highPriority;
        }

        /**
         * Signals stream termination without ever blocking the caller/UI thread on CameraDevice.close().
         * Actual session, recorder, and CameraDevice teardown runs strictly on camHandler.
         */
        void stop() {
            if (!stopped.compareAndSet(false, true)) return;
            opened.cancel(false);
            CompletableFuture<CameraCaptureSession> p = configuring;
            if (p != null) p.cancel(false);
            frames.release();
            photos.release();
            try { socket.shutdownInput(); } catch (IOException ignored) {}
            try { socket.shutdownOutput(); } catch (IOException ignored) {}
        }

        boolean isStopped() {
            return stopped.get();
        }

        boolean active() {
            return !stopped.get() && !closing;
        }

        void ensureUnclaimedDeviceClosedOnCamHandler() {
            if (deviceClaimed.get()) return;
            CameraDevice unclaimed = opened.getNow(null);
            if (unclaimed != null && deviceClaimed.compareAndSet(false, true)) {
                runOnCamHandlerSync(() -> {
                    try { unclaimed.close(); } catch (Throwable ignored) {}
                });
            }
        }

        CameraCaptureSession configure(CameraDevice device, Surface preview, Surface target) throws Exception {
            CompletableFuture<CameraCaptureSession> pending =
                    configuring = new CompletableFuture<>();
            List<OutputConfiguration> outputs = Arrays.asList(
                    new OutputConfiguration(preview), new OutputConfiguration(target));
            try {
                device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                        outputs, camExecutor, new CameraCaptureSession.StateCallback() {
                    @Override public void onConfigured(CameraCaptureSession s) {
                        if (!active() || !pending.complete(s)) {
                            try { s.close(); } catch (Throwable ignored) {}
                        }
                    }
                    @Override public void onConfigureFailed(CameraCaptureSession s) {
                        try { s.close(); } catch (Throwable ignored) {}
                        pending.completeExceptionally(new IOException("Camera configure failed"));
                    }
                }));
                return pending.get(5, TimeUnit.SECONDS);
            } finally {
                pending.cancel(false);
                configuring = null;
            }
        }

        final class Focus extends CameraCaptureSession.CaptureCallback {
            volatile int status = 1;
            MeteringRectangle[] region;
            @Override public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult res) {
                Integer st = res.get(CaptureResult.CONTROL_AF_STATE);
                if (st == null || status != 1) return;
                if (st == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED) status = 2;
                if (st == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED) status = 3;
            }
            void apply(CaptureRequest.Builder b) {
                b.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
                if (region != null) b.set(CaptureRequest.CONTROL_AF_REGIONS, region);
            }
        }

        void run(Lens lens) throws Exception {
            if (!active() || manager == null) return;
            if (highPriority) setOrientationTracking(true);
            CameraDevice device = null;
            ImageReader preview = null;
            ImageReader photo = null;
            CameraCaptureSession activeSession = null;
            RecorderClip clip = null;
            try {
                manager.openCamera(lens.id, camExecutor, new CameraDevice.StateCallback() {
                    @Override public void onOpened(CameraDevice d) {
                        if (!active() || !opened.complete(d)) {
                            try { d.close(); } catch (Throwable ignored) {}
                        }
                    }
                    @Override public void onDisconnected(CameraDevice d) {
                        if (!opened.complete(d)) {
                            try { d.close(); } catch (Throwable ignored) {}
                        }
                        stop();
                    }
                    @Override public void onError(CameraDevice d, int e) {
                        if (!opened.complete(d)) {
                            try { d.close(); } catch (Throwable ignored) {}
                        }
                        stop();
                    }
                });
                device = opened.get(5, TimeUnit.SECONDS);
                deviceClaimed.set(true);
                if (!active()) return;

                int w = lens.preview.getWidth(), h = lens.preview.getHeight();
                preview = ImageReader.newInstance(w, h, ImageFormat.YUV_420_888, 3);
                photo = ImageReader.newInstance(lens.photo.getWidth(), lens.photo.getHeight(), ImageFormat.JPEG, 2);
                preview.setOnImageAvailableListener(r -> { if (frames.availablePermits() == 0) frames.release(); }, camHandler);
                photo.setOnImageAvailableListener(r -> photos.release(), camHandler);

                DataOutputStream out = new DataOutputStream(socket.getOutputStream());
                DataInputStream in = new DataInputStream(socket.getInputStream());
                byte[] yuv = new byte[w * h * 3 / 2];
                int captureOrientationOverride = -1;
                boolean torchOn = false;

                while (active()) {
                    Surface target = clip == null ? photo.getSurface() : clip.surface;
                    activeSession = configure(device, preview.getSurface(), target);
                    try {
                        if (!active()) return;
                        CaptureRequest.Builder rep = device.createCaptureRequest(
                                clip == null ? CameraDevice.TEMPLATE_PREVIEW : CameraDevice.TEMPLATE_RECORD);
                        rep.addTarget(preview.getSurface());
                        if (clip != null) rep.addTarget(target);
                        if (clip == null && lens.continuous) {
                            rep.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
                        }
                        if (lens.flash && torchOn) {
                            rep.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
                        }
                        CaptureRequest normal = rep.build();
                        Focus focus = null;
                        activeSession.setRepeatingRequest(normal, null, camHandler);
                        if (clip != null) {
                            clip.start(this::stop);
                            writeReply(out, "recording");
                        }
                        while (active()) {
                            int cmd = in.read();
                            if (cmd < 0 || !active()) return;
                            if (cmd == 0) {
                                if (!sendPreview(preview, yuv, out, focus)) return;
                            } else if (cmd == 9) {
                                int cw = in.readUnsignedShort();
                                if (cw == 0 || cw == 90 || cw == 180 || cw == 270) {
                                    captureOrientationOverride = cw;
                                } else {
                                    captureOrientationOverride = -1;
                                }
                                writeReply(out, "ok");
                            } else if (cmd == 7 || cmd == 8) {
                                // Dynamic torch toggle works both in still preview and during active video recording!
                                torchOn = (cmd == 7) && lens.flash;
                                if (lens.flash) {
                                    rep.set(CaptureRequest.FLASH_MODE,
                                            torchOn ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
                                    if (clip == null && focus != null) {
                                        focus.apply(rep);
                                        rep.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
                                        activeSession.setRepeatingRequest(rep.build(), focus, camHandler);
                                    } else {
                                        normal = rep.build();
                                        activeSession.setRepeatingRequest(normal, null, camHandler);
                                    }
                                }
                                writeReply(out, torchOn ? "torch" : "off");
                            } else if ((cmd == 5 || cmd == 6) && clip == null && lens.autoFocus) {
                                if (focus != null) {
                                    rep.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
                                    activeSession.capture(rep.build(), null, camHandler);
                                    focus = null;
                                }
                                if (cmd == 6) {
                                    rep.set(CaptureRequest.FLASH_MODE,
                                            (lens.flash && torchOn) ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
                                    normal = rep.build();
                                    activeSession.setRepeatingRequest(normal, null, camHandler);
                                    writeReply(out, "reset");
                                    continue;
                                }
                                int custom = in.readUnsignedByte(), x = in.readUnsignedShort(), y = in.readUnsignedShort();
                                focus = new Focus();
                                rep = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                                rep.addTarget(preview.getSurface());
                                if (lens.flash && torchOn) rep.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
                                if (custom == 1 && lens.sensor != null) {
                                    Rect crop = normal.get(CaptureRequest.SCALER_CROP_REGION);
                                    if (crop == null || crop.isEmpty()) crop = lens.sensor;
                                    int[] box = mapFocusRegion(crop.left, crop.top, crop.width(), crop.height(), w, h, x, y);
                                    focus.region = new MeteringRectangle[]{new MeteringRectangle(box[0], box[1], box[2], box[2], 1000)};
                                }
                                focus.apply(rep);
                                rep.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
                                activeSession.capture(rep.build(), focus, camHandler);
                                rep.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
                                activeSession.setRepeatingRequest(rep.build(), focus, camHandler);
                                writeReply(out, "searching");
                            } else if (cmd == 1 && clip == null) {
                                int jpegOrient = resolveCaptureOrientation(lens, captureOrientationOverride);
                                CaptureRequest.Builder still = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
                                still.addTarget(photo.getSurface());
                                still.set(CaptureRequest.JPEG_ORIENTATION, jpegOrient);
                                if (lens.flash && torchOn) {
                                    still.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
                                }
                                if (focus != null) focus.apply(still);
                                activeSession.capture(still.build(), null, camHandler);
                                try (Image img = nextImage(photo, photos)) {
                                    if (img == null || !active()) return;
                                    String fname = saveJpeg(img.getPlanes()[0].getBuffer());
                                    Log.i(TAG, "SFOS_CAMERA_JPEG=" + fname + " face=" + lens.face
                                            + " orient=" + jpegOrient + " override=" + captureOrientationOverride
                                            + " dev=" + deviceOrientationDeg);
                                    writeReply(out, fname);
                                }
                            } else if ((cmd == 2 || cmd == 4) && clip == null) {
                                if (lens.video == null) {
                                    Log.w(TAG, "Lens " + lens.id + " has no supported H.264 video profile; replying denied");
                                    writeReply(out, "denied");
                                    continue;
                                }
                                boolean hasAudioPerm = context.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                                        == PackageManager.PERMISSION_GRANTED;
                                if (cmd == 2 && !hasAudioPerm) {
                                    Log.w(TAG, "RECORD_AUDIO permission missing for video capture; requesting permission and recording silent");
                                    requestAudioPermissionIfNeeded();
                                }
                                boolean wantAudio = (cmd == 2) && hasAudioPerm;
                                int videoOrient = resolveCaptureOrientation(lens, captureOrientationOverride);
                                try {
                                    clip = new RecorderClip(lens.video, videoOrient, wantAudio);
                                } catch (IOException | RuntimeException recEx) {
                                    Log.w(TAG, "MediaRecorder setup failed: " + recEx.getMessage());
                                    writeReply(out, "denied");
                                    continue;
                                }
                                Log.i(TAG, "SFOS_CAMERA_VIDEO_START face=" + lens.face
                                        + " orient=" + videoOrient + " audio=" + wantAudio
                                        + " override=" + captureOrientationOverride
                                        + " dev=" + deviceOrientationDeg);
                                break;
                            } else if (cmd == 3 && clip != null) {
                                final CameraCaptureSession sessToStop = activeSession;
                                final RecorderClip clipToFinish = clip;
                                clip = null;
                                Path[] publishedOut = new Path[1];
                                IOException[] finishErr = new IOException[1];
                                runOnCamHandlerSync(() -> {
                                    try { sessToStop.stopRepeating(); } catch (Throwable ignored) {}
                                    try {
                                        publishedOut[0] = clipToFinish.finish();
                                    } catch (IOException ioe) {
                                        finishErr[0] = ioe;
                                    }
                                });
                                if (finishErr[0] != null || publishedOut[0] == null) {
                                    Log.w(TAG, "Video finalize failed: "
                                            + (finishErr[0] != null ? finishErr[0].getMessage() : "null"));
                                    return;
                                }
                                writeReply(out, publishedOut[0].getFileName() + " " + clipToFinish.durationMs);
                                break;
                            } else {
                                return;
                            }
                        }
                    } finally {
                        final CameraCaptureSession sessToClose = activeSession;
                        activeSession = null;
                        if (sessToClose != null) {
                            runOnCamHandlerSync(() -> {
                                try { sessToClose.close(); } catch (Throwable ignored) {}
                            });
                        }
                    }
                }
            } finally {
                if (highPriority) setOrientationTracking(false);
                final RecorderClip finalClip = clip;
                final CameraCaptureSession finalSession = activeSession;
                final ImageReader finalPreview = preview;
                final ImageReader finalPhoto = photo;
                final CameraDevice finalDevice = device;
                runOnCamHandlerSync(() -> {
                    if (finalClip != null) {
                        try { finalClip.close(); } catch (Throwable ignored) {}
                    }
                    if (finalSession != null) {
                        try { finalSession.close(); } catch (Throwable ignored) {}
                    }
                    if (finalPreview != null) {
                        try { finalPreview.setOnImageAvailableListener(null, null); } catch (Throwable ignored) {}
                        try { finalPreview.close(); } catch (Throwable ignored) {}
                    }
                    if (finalPhoto != null) {
                        try { finalPhoto.setOnImageAvailableListener(null, null); } catch (Throwable ignored) {}
                        try { finalPhoto.close(); } catch (Throwable ignored) {}
                    }
                    if (finalDevice != null) {
                        try { finalDevice.close(); } catch (Throwable ignored) {}
                    }
                });
            }
        }

        boolean sendPreview(ImageReader preview, byte[] yuv, DataOutputStream out, Focus focus)
                throws IOException, InterruptedException {
            try (Image img = nextImage(preview, frames)) {
                if (img == null || !active()) return false;
                Image.Plane[] planes = img.getPlanes();
                int off = 0;
                for (int i = 0; i < 3; i++) {
                    int pw = preview.getWidth() >> (i == 0 ? 0 : 1);
                    int ph = preview.getHeight() >> (i == 0 ? 0 : 1);
                    copyYuvPlane(planes[i].getBuffer(), planes[i].getRowStride(),
                            planes[i].getPixelStride(), pw, ph, yuv, off);
                    off += pw * ph;
                }
            }
            if (!active()) return false;
            out.writeInt(yuv.length | (focus == null ? 0 : (focus.status << 24)));
            out.write(yuv);
            out.flush();
            return true;
        }

        Image nextImage(ImageReader r, Semaphore sem) throws InterruptedException {
            while (active() && sem.tryAcquire(5, TimeUnit.SECONDS)) {
                Image img = r.acquireLatestImage();
                if (img != null) return img;
            }
            return null;
        }
    }

    public int lensCount() { return lenses.size(); }

    public void pauseStream() {
        Stream s = current;
        if (s != null) s.stop();
    }

    @Override
    public void close() {
        closing = true;
        setOrientationTracking(false);
        pauseStream();
        handshakeWorkers.shutdownNow();
        SailfishBridgeHost.shutdownAndCloseServer(bound, server, SOCK_PATH);
        worker.execute(() -> camHandler.post(camThread::quitSafely));
        worker.shutdown();
    }
}
