package com.anland.consumer;

import android.content.ContentResolver;
import android.content.Context;
import android.database.ContentObserver;
import android.hardware.SensorManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.OrientationEventListener;

import java.io.IOException;

/**
 * Bridges Android physical orientation (OrientationEventListener with 180ms debounce &
 * +/-25 deg hysteresis) and the Android system auto-rotation setting
 * (Settings.System.ACCELEROMETER_ROTATION) to Sailfish OS's sfos-orientation-bridge
 * over /data/local/Droidspaces/Bridge/orientation.sock.
 *
 * Wire format: 1 byte per state update:
 *   bits 0..3: Qt::ScreenOrientation
 *              (1=Portrait, 2=Landscape, 4=InvertedPortrait, 8=InvertedLandscape)
 *   bit  7:    1 when auto-rotation is enabled, 0 when locked.
 */
public final class SailfishOrientationBridge implements AutoCloseable {
    private static final String TAG = "SfosOrient";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/orientation.sock";

    public static final int QT_PORTRAIT = 1;
    public static final int QT_LANDSCAPE = 2;
    public static final int QT_INVERTED_PORTRAIT = 4;
    public static final int QT_INVERTED_LANDSCAPE = 8;
    public static final int FLAG_AUTO_ROTATE = 0x80;
    private static final long DEBOUNCE_MS = 180L;

    private final Context context;
    private final ContentResolver resolver;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Object lifecycleLock = new Object();
    private final Object stateLock = new Object();

    private LocalSocket bound;
    private LocalServerSocket server;
    private Thread acceptThread;
    private OrientationEventListener sensorListener;
    private ContentObserver settingObserver;
    private boolean observerRegistered;

    private LocalSocket activeClient;
    private volatile boolean started;
    private volatile boolean closing;
    private volatile boolean resumed = false;
    private volatile boolean appAutoRotateEnabled = true;
    private volatile boolean systemAutoRotateEnabled;

    private int currentOrient = QT_PORTRAIT;
    private int pendingOrient = QT_PORTRAIT;
    private long pendingSinceMs;
    private int lastSentByte = -1;

    public SailfishOrientationBridge(Context ctx) {
        this.context = ctx.getApplicationContext();
        this.resolver = this.context.getContentResolver();
    }

    public void start() throws IOException {
        synchronized (lifecycleLock) {
            if (started && !closing) return;
            closing = false;

            SailfishBridgeHost.prepareSocketPath(SOCK_PATH);
            LocalSocket ls = new LocalSocket();
            try {
                ls.bind(new LocalSocketAddress(SOCK_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
                SailfishBridgeHost.chmodSocketOrThrow(SOCK_PATH, 0600);
                server = new LocalServerSocket(ls.getFileDescriptor());
                bound = ls;
            } catch (IOException e) {
                try { ls.close(); } catch (IOException ignored) {}
                throw e;
            }

            systemAutoRotateEnabled = readSystemAutoRotate();
            synchronized (stateLock) {
                currentOrient = QT_PORTRAIT;
                pendingOrient = QT_PORTRAIT;
                pendingSinceMs = 0L;
                lastSentByte = -1;
            }

            sensorListener = new OrientationEventListener(context, SensorManager.SENSOR_DELAY_NORMAL) {
                @Override
                public void onOrientationChanged(int degrees) {
                    if (closing || !isEffectiveAutoRotate() || degrees == ORIENTATION_UNKNOWN) return;
                    boolean shouldPush = false;
                    synchronized (stateLock) {
                        int mapped = mapDegreesWithHysteresis(degrees, currentOrient);
                        if (mapped == currentOrient) {
                            pendingOrient = currentOrient;
                            pendingSinceMs = 0L;
                            return;
                        }
                        long now = SystemClock.uptimeMillis();
                        if (mapped != pendingOrient) {
                            pendingOrient = mapped;
                            pendingSinceMs = now;
                            return;
                        }
                        if (now - pendingSinceMs >= DEBOUNCE_MS) {
                            currentOrient = mapped;
                            pendingSinceMs = 0L;
                            shouldPush = true;
                        }
                    }
                    if (shouldPush) {
                        pushState(false);
                    }
                }
            };

            settingObserver = new ContentObserver(mainHandler) {
                @Override
                public void onChange(boolean selfChange) {
                    refreshSettingAndSensor();
                }
            };
            try {
                resolver.registerContentObserver(
                        Settings.System.getUriFor(Settings.System.ACCELEROMETER_ROTATION),
                        false, settingObserver);
                observerRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "Failed to watch ACCELEROMETER_ROTATION: " + t.getMessage());
            }

            started = true;
            mainHandler.post(this::refreshSettingAndSensor);

            acceptThread = new Thread(this::acceptLoop, "SfosOrientBridge");
            acceptThread.setDaemon(true);
            acceptThread.start();
            Log.i(TAG, "SFOS_ORIENT_BRIDGE=listening auto=" + (isEffectiveAutoRotate() ? 1 : 0)
                    + " path=" + SOCK_PATH);
        }
    }

    public void setResumed(boolean active) {
        if (resumed == active) return;
        resumed = active;
        if (started && !closing) {
            mainHandler.post(this::refreshSettingAndSensor);
        }
    }

    /** App-level Display Settings toggle; effective auto-rotate requires both this and Android's setting. */
    public void setAutoRotateEnabled(boolean enabled) {
        if (appAutoRotateEnabled == enabled) return;
        appAutoRotateEnabled = enabled;
        if (started && !closing) {
            mainHandler.post(this::refreshSettingAndSensor);
        }
    }

    public boolean isEffectiveAutoRotate() {
        return appAutoRotateEnabled && systemAutoRotateEnabled;
    }

    private boolean readSystemAutoRotate() {
        try {
            return Settings.System.getInt(resolver, Settings.System.ACCELEROMETER_ROTATION, 0) != 0;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Maps Android OrientationEventListener clockwise angle (0..359) to Qt::ScreenOrientation:
     *   0 deg   (top up)    -> Portrait (1)
     *   270 deg (right up, 90 CCW standard landscape) -> Landscape (2)
     *   90 deg  (left up,  90 CW  reverse landscape)  -> InvertedLandscape (8)
     *   180 deg (top down)  -> InvertedPortrait (4)
     * Uses +/-25 deg hysteresis zones around 45/135/225/315 to prevent jitter.
     */
    static int mapDegreesWithHysteresis(int degrees, int prev) {
        int d = degrees % 360;
        if (d < 0) d += 360;
        if (d >= 335 || d <= 25) return QT_PORTRAIT;
        if (d >= 245 && d <= 295) return QT_LANDSCAPE;
        if (d >= 65 && d <= 115) return QT_INVERTED_LANDSCAPE;
        if (d >= 155 && d <= 205) return QT_INVERTED_PORTRAIT;
        return prev;
    }

    private void refreshSettingAndSensor() {
        if (closing || !started) return;
        boolean sysEnabled = readSystemAutoRotate();
        boolean prevEffective = isEffectiveAutoRotate();
        systemAutoRotateEnabled = sysEnabled;
        boolean nowEffective = isEffectiveAutoRotate();
        boolean changed = (nowEffective != prevEffective);

        if (!nowEffective) {
            synchronized (stateLock) {
                currentOrient = QT_PORTRAIT;
                pendingOrient = QT_PORTRAIT;
                pendingSinceMs = 0L;
            }
        }
        OrientationEventListener sl = sensorListener;
        if (sl != null) {
            try {
                if (resumed && nowEffective && sl.canDetectOrientation()) {
                    sl.enable();
                } else {
                    sl.disable();
                }
            } catch (Throwable ignored) {}
        }
        if (changed) {
            Log.i(TAG, "SFOS_ORIENT_AUTO=" + (nowEffective ? 1 : 0));
        }
        pushState(changed);
    }

    private void pushState(boolean force) {
        boolean auto = isEffectiveAutoRotate();
        synchronized (stateLock) {
            int orient = auto ? currentOrient : QT_PORTRAIT;
            int wire = (auto ? FLAG_AUTO_ROTATE : 0) | (orient & 0x0F);
            if (!force && wire == lastSentByte) return;
            LocalSocket client = activeClient;
            if (client == null || closing) return;
            try {
                client.getOutputStream().write(wire);
                client.getOutputStream().flush();
                lastSentByte = wire;
            } catch (IOException ignored) {
                activeClient = null;
                lastSentByte = -1;
            }
        }
    }

    private boolean isAuthorizedPeer(LocalSocket client) {
        try {
            int uid = client.getPeerCredentials().getUid();
            return uid == 0 || uid == Process.myUid();
        } catch (Throwable t) {
            return false;
        }
    }

    private void acceptLoop() {
        while (!closing) {
            LocalServerSocket srv = server;
            if (srv == null) break;
            final LocalSocket client;
            try {
                client = srv.accept();
            } catch (IOException e) {
                break;
            }
            if (closing || !isAuthorizedPeer(client)) {
                Log.w(TAG, "Rejected unauthorized orientation bridge peer");
                try { client.close(); } catch (IOException ignored) {}
                continue;
            }
            LocalSocket prev;
            synchronized (stateLock) {
                prev = activeClient;
                activeClient = client;
                lastSentByte = -1;
            }
            if (prev != null) {
                try { prev.shutdownInput(); } catch (IOException ignored) {}
                try { prev.close(); } catch (IOException ignored) {}
            }
            Log.i(TAG, "SFOS_ORIENT_BRIDGE=client_connected");
            pushState(true);
            Thread waiter = new Thread(() -> waitClientDisconnect(client), "SfosOrientClient");
            waiter.setDaemon(true);
            waiter.start();
        }
    }

    private void waitClientDisconnect(LocalSocket client) {
        try (LocalSocket s = client) {
            while (!closing && s.getInputStream().read() >= 0) {
                // Drain/wait until peer closes socket.
            }
        } catch (IOException ignored) {
        } finally {
            synchronized (stateLock) {
                if (activeClient == client) {
                    activeClient = null;
                    lastSentByte = -1;
                }
            }
            Log.i(TAG, "SFOS_ORIENT_BRIDGE=client_disconnected");
        }
    }

    public void stop() {
        close();
    }

    @Override
    public void close() {
        synchronized (lifecycleLock) {
            if (closing && !started) return;
            closing = true;
            started = false;
            final OrientationEventListener sl = sensorListener;
            final ContentObserver obs = settingObserver;
            final boolean hadObs = observerRegistered;
            sensorListener = null;
            settingObserver = null;
            observerRegistered = false;
            mainHandler.post(() -> {
                if (sl != null) {
                    try { sl.disable(); } catch (Throwable ignored) {}
                }
                if (hadObs && obs != null) {
                    try { resolver.unregisterContentObserver(obs); } catch (Throwable ignored) {}
                }
            });
            LocalSocket c;
            synchronized (stateLock) {
                c = activeClient;
                activeClient = null;
                lastSentByte = -1;
            }
            if (c != null) {
                try { c.shutdownInput(); } catch (IOException ignored) {}
                try { c.close(); } catch (IOException ignored) {}
            }
            SailfishBridgeHost.shutdownAndCloseServer(bound, server, SOCK_PATH);
            server = null;
            bound = null;
        }
    }
}
