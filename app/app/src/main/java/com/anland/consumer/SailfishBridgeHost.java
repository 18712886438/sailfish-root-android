package com.anland.consumer;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import java.util.WeakHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Process-wide host bridge supervisor for Sailfish OS hardware passthrough:
 *  - SailfishAudioBridge       (PulseAudio <-> Android AudioTrack/AudioRecord)
 *  - SailfishBluetoothBridge   (org.bluez <-> Android Bluetooth Classic/BLE/GATT/RFCOMM)
 *  - SailfishCameraBridge      (jolla-camera & v4l2loopback <-> Android Camera2/MediaRecorder)
 *  - SailfishLocationBridge    (GeoClue 1 <-> Android LocationManager GPS/Fused/Network)
 *  - SailfishPowerBridge       (UPower/MCE Battery & Brightness + Volume <-> Android)
 *  - SailfishHapticsBridge     (NGFD <-> Android VibratorManager/Vibrator)
 *  - SailfishOrientationBridge (Sensorfw/Lipstick <-> Android OrientationEventListener)
 *
 * All heavy initialization (CameraManager / MediaCodecList probing, file sync, and UNIX
 * socket binds) runs asynchronously on a dedicated single-thread executor, tracking each
 * bridge independently and retrying any unbound bridge once /data/local/Droidspaces/Bridge
 * exists and is writable.
 */
public final class SailfishBridgeHost {
    private static final String TAG = "SfosBridgeHost";
    static final int REQ_HW_PERMS = 9101;

    private static final Object LOCK = new Object();
    private static SailfishBridgeHost sInstance;

    private static final ExecutorService INIT_EXEC = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SfosBridgeHostInit");
        t.setDaemon(true);
        return t;
    });

    private final Context appContext;
    private final AtomicBoolean retryScheduled = new AtomicBoolean(false);
    private final Set<Activity> activeWindows = Collections.newSetFromMap(new WeakHashMap<>());
    private boolean manualForeground = false;

    private volatile SailfishAudioBridge audio;
    private volatile SailfishBluetoothBridge bluetooth;
    private volatile SailfishCameraBridge camera;
    private volatile SailfishLocationBridge location;
    private volatile SailfishPowerBridge power;
    private volatile SailfishHapticsBridge haptics;
    private volatile SailfishOrientationBridge orientation;

    private volatile SailfishPowerBridge.BrightnessCallback pendingBrightnessCallback;
    private volatile Runnable pendingPermissionRequester;

    private SailfishBridgeHost(Context appCtx) {
        this.appContext = appCtx.getApplicationContext();
    }

    /** Ensures the supervisor exists and schedules async initialization / retry of unbound bridges. */
    public static SailfishBridgeHost ensureStarted(Context ctx) {
        if (ctx == null) return sInstance;
        SailfishBridgeHost host;
        synchronized (LOCK) {
            if (sInstance == null) {
                sInstance = new SailfishBridgeHost(ctx.getApplicationContext());
            }
            host = sInstance;
        }
        host.scheduleRetryAndSync();
        return host;
    }

    /**
     * Tracks foreground consumer windows (MainActivity / SecondaryActivity) via a reference-counted
     * set so sensors, GNSS, audio FIFOs, and haptics stay paused (resumed = false) when only
     * SailfishLauncherActivity is open, and stay active while at least one consumer window is visible.
     */
    public static void setWindowActive(Activity window, boolean active) {
        if (window == null) return;
        SailfishBridgeHost host = ensureStarted(window);
        if (host == null) return;
        boolean fgChanged;
        boolean nowFg;
        synchronized (LOCK) {
            boolean prevFg = host.isForegroundLocked();
            if (active) {
                host.activeWindows.add(window);
            } else {
                host.activeWindows.remove(window);
                if (host.activeWindows.isEmpty()) {
                    host.manualForeground = false;
                }
            }
            nowFg = host.isForegroundLocked();
            fgChanged = (prevFg != nowFg);
        }
        if (fgChanged || active) {
            host.scheduleRetryAndSync();
        }
    }

    public static void setForeground(boolean fg) {
        SailfishBridgeHost host;
        synchronized (LOCK) {
            host = sInstance;
            if (host == null) return;
            host.manualForeground = fg;
            if (!fg) {
                host.activeWindows.clear();
            }
        }
        host.scheduleRetryAndSync();
    }

    private boolean isForegroundLocked() {
        return manualForeground || !activeWindows.isEmpty();
    }

    private boolean isForeground() {
        synchronized (LOCK) {
            return isForegroundLocked();
        }
    }

    private void scheduleRetryAndSync() {
        if (retryScheduled.compareAndSet(false, true)) {
            INIT_EXEC.execute(() -> {
                retryScheduled.set(false);
                retryUnboundAndSyncOnWorker();
            });
        } else {
            // Queue one trailing pass in case state changed while worker was mid-flight.
            INIT_EXEC.execute(this::syncBridgeStatesOnWorker);
        }
    }

    private void retryUnboundAndSyncOnWorker() {
        if (audio == null) {
            try {
                audio = new SailfishAudioBridge(appContext);
            } catch (Throwable t) {
                Log.w(TAG, "Audio bridge init failed: " + t.getMessage());
            }
        }

        if (isBridgeDirWritable()) {
            if (bluetooth == null) {
                try {
                    bluetooth = new SailfishBluetoothBridge(appContext);
                } catch (Throwable t) {
                    Log.w(TAG, "Bluetooth bridge init failed: " + t.getMessage());
                    bluetooth = null;
                }
            }
            if (camera == null) {
                try {
                    SailfishCameraBridge cam = new SailfishCameraBridge(appContext);
                    cam.setPermissionRequester(pendingPermissionRequester);
                    camera = cam;
                } catch (Throwable t) {
                    Log.w(TAG, "Camera bridge init failed: " + t.getMessage());
                    camera = null;
                }
            }
            if (location == null) {
                SailfishLocationBridge loc = null;
                try {
                    loc = new SailfishLocationBridge(appContext);
                    loc.setPermissionRequester(pendingPermissionRequester);
                    loc.start();
                    location = loc;
                } catch (Throwable t) {
                    Log.w(TAG, "Location bridge init failed: " + t.getMessage());
                    if (loc != null) try { loc.close(); } catch (Throwable ignored) {}
                    location = null;
                }
            }
            if (power == null) {
                SailfishPowerBridge pwr = null;
                try {
                    pwr = new SailfishPowerBridge(appContext);
                    pwr.setBrightnessSyncEnabled(SailfishDisplayPolicy.isBrightnessSyncEnabled(appContext));
                    pwr.setBrightnessCallback(pendingBrightnessCallback);
                    pwr.start();
                    power = pwr;
                } catch (Throwable t) {
                    Log.w(TAG, "Power bridge init failed: " + t.getMessage());
                    if (pwr != null) try { pwr.close(); } catch (Throwable ignored) {}
                    power = null;
                }
            }
            if (haptics == null) {
                SailfishHapticsBridge hap = null;
                try {
                    hap = new SailfishHapticsBridge(appContext);
                    hap.setEnabled(SailfishDisplayPolicy.isHapticsEnabled(appContext));
                    hap.start();
                    haptics = hap;
                } catch (Throwable t) {
                    Log.w(TAG, "Haptics bridge init failed: " + t.getMessage());
                    if (hap != null) try { hap.close(); } catch (Throwable ignored) {}
                    haptics = null;
                }
            }
            if (orientation == null) {
                SailfishOrientationBridge ori = null;
                try {
                    ori = new SailfishOrientationBridge(appContext);
                    ori.setAutoRotateEnabled(SailfishDisplayPolicy.isAutoRotateEnabled(appContext));
                    ori.start();
                    orientation = ori;
                } catch (Throwable t) {
                    Log.w(TAG, "Orientation bridge init failed: " + t.getMessage());
                    if (ori != null) try { ori.close(); } catch (Throwable ignored) {}
                    orientation = null;
                }
            }
            Log.i(TAG, "SFOS_BRIDGE_HOST=synced audio=" + (audio != null)
                    + " bt=" + (bluetooth != null)
                    + " cam=" + (camera != null ? camera.lensCount() : -1)
                    + " loc=" + (location != null)
                    + " pwr=" + (power != null)
                    + " hap=" + (haptics != null)
                    + " ori=" + (orientation != null));
        }

        syncBridgeStatesOnWorker();
    }

    private void syncBridgeStatesOnWorker() {
        boolean fg = isForeground();
        boolean autoRotate = SailfishDisplayPolicy.isAutoRotateEnabled(appContext);
        boolean hapticsOn = SailfishDisplayPolicy.isHapticsEnabled(appContext);
        boolean brightnessSync = SailfishDisplayPolicy.isBrightnessSyncEnabled(appContext);

        SailfishAudioBridge aud = audio;
        if (aud != null) aud.setResumed(fg);

        SailfishBluetoothBridge bt = bluetooth;
        if (bt != null && fg) bt.sendAdapterAndBondedState();

        SailfishCameraBridge cam = camera;
        if (cam != null) {
            cam.setPermissionRequester(pendingPermissionRequester);
            if (!fg) cam.pauseStream();
        }

        SailfishLocationBridge loc = location;
        if (loc != null) {
            loc.setPermissionRequester(pendingPermissionRequester);
            loc.setResumed(fg);
        }

        SailfishPowerBridge pwr = power;
        if (pwr != null) {
            pwr.setBrightnessSyncEnabled(brightnessSync);
            pwr.setBrightnessCallback(pendingBrightnessCallback);
            pwr.setResumed(fg);
        }

        SailfishHapticsBridge hap = haptics;
        if (hap != null) {
            hap.setEnabled(hapticsOn);
            hap.setResumed(fg);
        }

        SailfishOrientationBridge ori = orientation;
        if (ori != null) {
            ori.setAutoRotateEnabled(autoRotate);
            ori.setResumed(fg);
        }
    }

    public static void applyDisplayPolicyToggles(Context ctx) {
        if (ctx == null) return;
        SailfishBridgeHost host = ensureStarted(ctx);
        if (host == null) return;
        boolean autoRotate = SailfishDisplayPolicy.isAutoRotateEnabled(ctx);
        boolean hapticsOn = SailfishDisplayPolicy.isHapticsEnabled(ctx);
        boolean brightnessSync = SailfishDisplayPolicy.isBrightnessSyncEnabled(ctx);

        SailfishOrientationBridge ori = host.orientation;
        if (ori != null) ori.setAutoRotateEnabled(autoRotate);

        SailfishHapticsBridge hap = host.haptics;
        if (hap != null) hap.setEnabled(hapticsOn);

        SailfishPowerBridge pwr = host.power;
        if (pwr != null) pwr.setBrightnessSyncEnabled(brightnessSync);

        host.scheduleRetryAndSync();
    }

    public static void setBrightnessCallback(SailfishPowerBridge.BrightnessCallback cb) {
        SailfishBridgeHost host;
        synchronized (LOCK) {
            host = sInstance;
        }
        if (host == null) return;
        host.pendingBrightnessCallback = cb;
        SailfishPowerBridge pwr = host.power;
        if (pwr != null) {
            pwr.setBrightnessCallback(cb);
        }
    }

    public static void setLocationPermissionRequester(Runnable requester) {
        SailfishBridgeHost host;
        synchronized (LOCK) {
            host = sInstance;
        }
        if (host == null) return;
        host.pendingPermissionRequester = requester;
        SailfishLocationBridge loc = host.location;
        if (loc != null) loc.setPermissionRequester(requester);
        SailfishCameraBridge cam = host.camera;
        if (cam != null) cam.setPermissionRequester(requester);
    }

    public static void onLocationPermissionResult(boolean granted) {
        SailfishBridgeHost host;
        synchronized (LOCK) {
            host = sInstance;
        }
        if (host != null && host.location != null) {
            host.location.onPermissionResult(granted);
        }
    }

    public static void requestMissingPermissions(Activity activity) {
        if (activity == null) return;
        List<String> req = new ArrayList<>();
        String[] base = {
                Manifest.permission.CAMERA,
                Manifest.permission.RECORD_AUDIO,
                Manifest.permission.ACCESS_FINE_LOCATION,
                Manifest.permission.ACCESS_COARSE_LOCATION
        };
        for (String p : base) {
            if (activity.checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) req.add(p);
        }
        if (Build.VERSION.SDK_INT >= 31) {
            String[] bt = {
                    Manifest.permission.BLUETOOTH_CONNECT,
                    Manifest.permission.BLUETOOTH_SCAN,
                    Manifest.permission.BLUETOOTH_ADVERTISE
            };
            for (String p : bt) {
                if (activity.checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) req.add(p);
            }
        }
        if (!req.isEmpty()) {
            try {
                activity.requestPermissions(req.toArray(new String[0]), REQ_HW_PERMS);
            } catch (Throwable ignored) {}
        }
    }

    // ---- Shared UNIX socket & atomic Bridge file hygiene helpers ----

    static boolean isBridgeDirWritable() {
        File dir = new File(SailfishDisplayPolicy.BRIDGE_DIR);
        if (!dir.exists()) {
            dir.mkdirs();
        }
        try {
            StructStat st = Os.lstat(SailfishDisplayPolicy.BRIDGE_DIR);
            return !OsConstants.S_ISLNK(st.st_mode)
                    && OsConstants.S_ISDIR(st.st_mode)
                    && dir.canWrite();
        } catch (ErrnoException e) {
            return false;
        }
    }

    /**
     * Validates BRIDGE_DIR is a real directory (not a symlink) and removes any stale socket
     * or dangling symlink at {@code sockPath} via {@link Os#lstat} + {@link Os#unlink}.
     */
    static void prepareSocketPath(String sockPath) throws IOException {
        File dir = new File(SailfishDisplayPolicy.BRIDGE_DIR);
        if (!dir.exists()) dir.mkdirs();
        try {
            StructStat dirSt = Os.lstat(SailfishDisplayPolicy.BRIDGE_DIR);
            if (OsConstants.S_ISLNK(dirSt.st_mode)) {
                throw new IOException("Refusing symlinked BRIDGE_DIR: " + SailfishDisplayPolicy.BRIDGE_DIR);
            }
            if (!OsConstants.S_ISDIR(dirSt.st_mode)) {
                throw new IOException("BRIDGE_DIR is not a directory: " + SailfishDisplayPolicy.BRIDGE_DIR);
            }
        } catch (ErrnoException e) {
            throw new IOException("BRIDGE_DIR unavailable: " + e.getMessage(), e);
        }

        try {
            StructStat st = Os.lstat(sockPath);
            if (OsConstants.S_ISDIR(st.st_mode)) {
                if (!new File(sockPath).delete()) {
                    throw new IOException("Cannot remove directory blocking socket path: " + sockPath);
                }
            } else {
                Os.remove(sockPath);
            }
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) {
                throw new IOException("Failed to clean stale socket path " + sockPath + ": " + e.getMessage(), e);
            }
        }
    }

    /** Verifies {@code sockPath} is a socket (not a symlink) and enforces {@link Os#chmod}. */
    static void chmodSocketOrThrow(String sockPath, int mode) throws IOException {
        try {
            StructStat st = Os.lstat(sockPath);
            if (!OsConstants.S_ISSOCK(st.st_mode)) {
                throw new IOException("Bound path is not a UNIX socket: " + sockPath);
            }
            Os.chmod(sockPath, mode);
        } catch (ErrnoException e) {
            Log.e(TAG, "Os.chmod(" + sockPath + ", 0" + Integer.toOctalString(mode) + ") failed: " + e.getMessage());
            throw new IOException("Failed to chmod socket " + sockPath + ": " + e.getMessage(), e);
        }
    }

    /** Shuts down a bound LocalServerSocket cleanly so blocked accept() threads wake immediately. */
    static void shutdownAndCloseServer(LocalSocket bound, LocalServerSocket server, String sockPath) {
        if (bound != null) {
            try {
                FileDescriptor fd = bound.getFileDescriptor();
                if (fd != null && fd.valid()) {
                    Os.shutdown(fd, OsConstants.SHUT_RDWR);
                }
            } catch (Throwable ignored) {}
        }
        if (server != null) {
            try { server.close(); } catch (IOException ignored) {}
        }
        if (bound != null) {
            try { bound.close(); } catch (IOException ignored) {}
        }
        if (sockPath != null) {
            try {
                StructStat st = Os.lstat(sockPath);
                if (OsConstants.S_ISSOCK(st.st_mode) || OsConstants.S_ISLNK(st.st_mode)) {
                    Os.remove(sockPath);
                }
            } catch (Throwable ignored) {}
        }
    }

    /** Writes a file inside BRIDGE_DIR atomically via O_CREAT|O_EXCL temp file + fsync + chmod + rename. */
    static void writeBridgeFileAtomic(String targetPath, byte[] data, int mode) throws IOException {
        if (!isBridgeDirWritable()) {
            throw new IOException("BRIDGE_DIR not writable");
        }
        File dstFile = new File(targetPath);
        File parent = dstFile.getParentFile();
        if (parent == null) throw new IOException("Invalid target path: " + targetPath);
        try {
            StructStat dstSt = Os.lstat(targetPath);
            if (OsConstants.S_ISLNK(dstSt.st_mode)) {
                Os.remove(targetPath);
            }
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) {
                throw new IOException("lstat failed on " + targetPath + ": " + e.getMessage(), e);
            }
        }
        Path tmp = Files.createTempFile(parent.toPath(), "." + dstFile.getName() + ".", ".tmp");
        try {
            try (FileOutputStream fos = new FileOutputStream(tmp.toFile())) {
                fos.write(data);
                fos.getFD().sync();
            }
            try {
                Os.chmod(tmp.toString(), mode);
            } catch (ErrnoException e) {
                throw new IOException("chmod failed on " + tmp + ": " + e.getMessage(), e);
            }
            try {
                Files.move(tmp, dstFile.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
            } catch (Exception moveEx) {
                Files.move(tmp, dstFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            tmp = null;
        } finally {
            if (tmp != null) {
                try { Files.deleteIfExists(tmp); } catch (Exception ignored) {}
            }
        }
    }
}
