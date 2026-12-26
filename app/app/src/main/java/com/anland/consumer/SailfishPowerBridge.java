package com.anland.consumer;

import android.content.BroadcastReceiver;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.database.ContentObserver;
import android.media.AudioManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.WindowManager;

import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

/**
 * Bidirectional Android Battery, Power Save, Screen Brightness, and Media Volume bridge
 * backing Sailfish OS's sfos-power-haptics-bridge over /data/local/Droidspaces/Bridge/power.sock.
 */
public final class SailfishPowerBridge implements AutoCloseable {
    private static final String TAG = "SfosPower";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/power.sock";
    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String ACTION_STREAM_MUTE_CHANGED = "android.media.STREAM_MUTE_CHANGED_ACTION";
    private static final long SELF_WRITE_DEDUP_WINDOW_MS = 1200L;

    /**
     * Callback invoked whenever Sailfish adjusts brightness or brightness sync changes.
     *
     * @param windowBrightness 0.01f..1.0f for manual override, or
     *                         {@link WindowManager.LayoutParams#BRIGHTNESS_OVERRIDE_NONE} (-1f) for automatic.
     * @param percent          1..100 for manual brightness, or -1 when switching back to automatic.
     * @param autoBrightness   true when automatic/adaptive brightness is active.
     */
    public interface BrightnessCallback {
        void onBrightnessChanged(float windowBrightness, int percent, boolean autoBrightness);
    }

    private final Context context;
    private final ContentResolver resolver;
    private final PowerManager powerManager;
    private final AudioManager audioManager;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Object lifecycleLock = new Object();
    private final Object writeLock = new Object();
    private final Object stateLock = new Object();

    private LocalSocket bound;
    private LocalServerSocket server;
    private Thread acceptThread;
    private ContentObserver displayObserver;
    private boolean receiverRegistered;
    private boolean observersRegistered;

    private volatile LocalSocket activeClient;
    private volatile BrightnessCallback brightnessCallback;
    private volatile boolean started;
    private volatile boolean closing;
    private volatile boolean resumed = false;

    // All mutable brightness override & self-write fields below are guarded by stateLock.
    private boolean brightnessSyncEnabled = true;
    private int overrideBrightnessPct = -1;
    private int overrideAutoMode = -1;
    private float lastAppliedWindowBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
    private long lastSelfWriteUptimeMs = 0L;
    private int lastSelfWrittenRawBrightness = -1;
    private int lastSelfWrittenMode = -1;

    private String lastSentPayload;

    private final BroadcastReceiver systemReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context ctx, Intent intent) {
            if (closing) return;
            pushPowerState(false);
        }
    };

    public SailfishPowerBridge(Context ctx) {
        this.context = ctx.getApplicationContext();
        this.resolver = this.context.getContentResolver();
        this.powerManager = this.context.getSystemService(PowerManager.class);
        this.audioManager = this.context.getSystemService(AudioManager.class);
    }

    public void setBrightnessSyncEnabled(boolean enabled) {
        final float wb;
        final int pct;
        final boolean auto;
        boolean needRestore = false;
        synchronized (stateLock) {
            if (this.brightnessSyncEnabled == enabled) return;
            this.brightnessSyncEnabled = enabled;
            if (!enabled) {
                overrideBrightnessPct = -1;
                overrideAutoMode = -1;
                lastAppliedWindowBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                wb = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                pct = readSystemBrightnessPct();
                auto = readAutoBrightness();
                needRestore = true;
            } else {
                wb = lastAppliedWindowBrightness;
                pct = overrideBrightnessPct >= 1 ? overrideBrightnessPct : readSystemBrightnessPct();
                auto = overrideAutoMode >= 0 ? (overrideAutoMode == 1) : readAutoBrightness();
            }
        }
        BrightnessCallback cb = brightnessCallback;
        if (needRestore && cb != null) {
            mainHandler.post(() -> {
                try { cb.onBrightnessChanged(wb, pct, auto); } catch (Throwable ignored) {}
            });
        }
        if (started && !closing) {
            pushPowerState(true);
        }
    }

    public void setBrightnessCallback(BrightnessCallback callback) {
        this.brightnessCallback = callback;
        if (callback == null) return;
        final float wb;
        final int pct;
        final boolean auto;
        synchronized (stateLock) {
            if (!brightnessSyncEnabled || overrideAutoMode == 1 || overrideBrightnessPct < 1) {
                wb = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                pct = readSystemBrightnessPct();
                auto = overrideAutoMode >= 0 ? (overrideAutoMode == 1) : readAutoBrightness();
            } else {
                wb = lastAppliedWindowBrightness;
                pct = overrideBrightnessPct;
                auto = false;
            }
        }
        mainHandler.post(() -> {
            try { callback.onBrightnessChanged(wb, pct, auto); } catch (Throwable ignored) {}
        });
    }

    /** Returns the most recent window brightness override (0.01..1.0f or BRIGHTNESS_OVERRIDE_NONE). */
    public float getCurrentWindowBrightness() {
        synchronized (stateLock) {
            return brightnessSyncEnabled
                    ? lastAppliedWindowBrightness
                    : WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
        }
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

            IntentFilter filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
            filter.addAction(Intent.ACTION_POWER_CONNECTED);
            filter.addAction(Intent.ACTION_POWER_DISCONNECTED);
            filter.addAction(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
            filter.addAction(ACTION_VOLUME_CHANGED);
            filter.addAction(ACTION_STREAM_MUTE_CHANGED);
            try {
                if (Build.VERSION.SDK_INT >= 33) {
                    context.registerReceiver(systemReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
                } else {
                    context.registerReceiver(systemReceiver, filter);
                }
                receiverRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "Power receiver registration failed: " + t.getMessage());
            }

            displayObserver = new ContentObserver(mainHandler) {
                @Override
                public void onChange(boolean selfChange) {
                    int rawSys = readRawSystemBrightness();
                    int rawMode = readRawAutoBrightnessMode();
                    synchronized (stateLock) {
                        long elapsed = SystemClock.uptimeMillis() - lastSelfWriteUptimeMs;
                        if (elapsed >= 0 && elapsed < SELF_WRITE_DEDUP_WINDOW_MS) {
                            boolean sameRaw = (lastSelfWrittenRawBrightness < 0 || rawSys == lastSelfWrittenRawBrightness);
                            boolean sameMode = (lastSelfWrittenMode < 0 || rawMode == lastSelfWrittenMode);
                            if (sameRaw && sameMode) {
                                // Ignore ContentObserver echo triggered by our own Settings.System write.
                                return;
                            }
                        }
                        overrideBrightnessPct = -1;
                        overrideAutoMode = -1;
                        lastAppliedWindowBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                    }
                    // Release manual window override when the user changes Android system brightness directly.
                    BrightnessCallback cb = brightnessCallback;
                    if (cb != null) {
                        final int sysPct = readSystemBrightnessPct();
                        final boolean auto = readAutoBrightness();
                        mainHandler.post(() -> {
                            try {
                                cb.onBrightnessChanged(WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE,
                                        sysPct, auto);
                            } catch (Throwable ignored) {}
                        });
                    }
                    pushPowerState(false);
                }
            };
            try {
                resolver.registerContentObserver(
                        Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS), false, displayObserver);
                resolver.registerContentObserver(
                        Settings.System.getUriFor(Settings.System.SCREEN_BRIGHTNESS_MODE), false, displayObserver);
                observersRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "Display settings observer failed: " + t.getMessage());
            }

            started = true;
            acceptThread = new Thread(this::acceptLoop, "SfosPowerBridge");
            acceptThread.setDaemon(true);
            acceptThread.start();
            Log.i(TAG, "SFOS_POWER_BRIDGE=listening path=" + SOCK_PATH);
        }
    }

    public void setResumed(boolean fg) {
        this.resumed = fg;
        if (fg && started && !closing) {
            pushPowerState(true);
        }
    }

    public void refreshNow() {
        if (started && !closing) {
            pushPowerState(true);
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
                Log.w(TAG, "Rejected unauthorized power bridge peer");
                try { client.close(); } catch (IOException ignored) {}
                continue;
            }
            LocalSocket prev;
            synchronized (writeLock) {
                prev = activeClient;
                activeClient = client;
                lastSentPayload = null;
            }
            if (prev != null) {
                try { prev.shutdownInput(); } catch (IOException ignored) {}
                try { prev.close(); } catch (IOException ignored) {}
            }
            Log.i(TAG, "SFOS_POWER_BRIDGE=client_connected");
            pushPowerState(true);
            Thread reader = new Thread(() -> readClientLoop(client), "SfosPowerClient");
            reader.setDaemon(true);
            reader.start();
        }
    }

    private void readClientLoop(LocalSocket client) {
        try (LocalSocket s = client;
             DataInputStream in = new DataInputStream(s.getInputStream())) {
            while (!closing && activeClient == s) {
                int len = in.readInt();
                if (len <= 0 || len > 65536) break;
                byte[] buf = new byte[len];
                in.readFully(buf);
                handleCommand(new String(buf, StandardCharsets.UTF_8));
            }
        } catch (IOException ignored) {
        } finally {
            synchronized (writeLock) {
                if (activeClient == client) activeClient = null;
            }
            Log.i(TAG, "SFOS_POWER_BRIDGE=client_disconnected");
        }
    }

    private void handleCommand(String raw) {
        try {
            JSONObject msg = new JSONObject(raw);
            String cmd = msg.optString("cmd", "");
            switch (cmd) {
                case "set_brightness": {
                    int pct = Math.max(1, Math.min(100, msg.optInt("pct", 50)));
                    applyBrightnessFromSailfish(pct);
                    break;
                }
                case "set_auto_brightness": {
                    boolean auto = msg.optBoolean("auto", false);
                    applyAutoBrightnessFromSailfish(auto);
                    break;
                }
                case "set_volume": {
                    int pct = Math.max(0, Math.min(100, msg.optInt("pct", 50)));
                    boolean muted = msg.optBoolean("muted", false);
                    applyVolumeFromSailfish(pct, muted);
                    break;
                }
                case "refresh":
                    pushPowerState(true);
                    break;
                default:
                    break;
            }
        } catch (Exception e) {
            Log.w(TAG, "Power command parse error: " + e.getMessage());
        }
    }

    private void applyBrightnessFromSailfish(int pct) {
        final float frac = Math.max(0.01f, pct / 100f);
        final int raw = Math.max(1, Math.min(255, Math.round(pct * 255f / 100f)));
        boolean canWriteSys = false;
        try { canWriteSys = Settings.System.canWrite(context); } catch (Throwable ignored) {}

        synchronized (stateLock) {
            if (!brightnessSyncEnabled) {
                pushPowerState(true);
                return;
            }
            overrideBrightnessPct = pct;
            overrideAutoMode = 0;
            lastAppliedWindowBrightness = frac;
            if (canWriteSys) {
                lastSelfWriteUptimeMs = SystemClock.uptimeMillis();
                lastSelfWrittenRawBrightness = raw;
                lastSelfWrittenMode = Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL;
            }
        }

        BrightnessCallback cb = brightnessCallback;
        if (cb != null) {
            mainHandler.post(() -> {
                try { cb.onBrightnessChanged(frac, pct, false); } catch (Throwable ignored) {}
            });
        }
        if (canWriteSys) {
            try {
                Settings.System.putInt(resolver,
                        Settings.System.SCREEN_BRIGHTNESS_MODE, Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
                Settings.System.putInt(resolver, Settings.System.SCREEN_BRIGHTNESS, raw);
            } catch (Throwable ignored) {}
        }
        Log.i(TAG, "SFOS_BRIGHTNESS_SET pct=" + pct);
        pushPowerState(false);
    }

    private void applyAutoBrightnessFromSailfish(boolean auto) {
        boolean canWriteSys = false;
        try { canWriteSys = Settings.System.canWrite(context); } catch (Throwable ignored) {}

        final float wb;
        final int pct;
        synchronized (stateLock) {
            if (!brightnessSyncEnabled) {
                pushPowerState(true);
                return;
            }
            if (auto) {
                overrideBrightnessPct = -1;
                overrideAutoMode = 1;
                lastAppliedWindowBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                wb = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
                pct = -1;
            } else {
                overrideAutoMode = 0;
                if (overrideBrightnessPct < 1 || lastAppliedWindowBrightness < 0f) {
                    overrideBrightnessPct = readSystemBrightnessPct();
                    lastAppliedWindowBrightness = Math.max(0.01f, overrideBrightnessPct / 100f);
                }
                wb = lastAppliedWindowBrightness;
                pct = overrideBrightnessPct;
            }
            if (canWriteSys) {
                lastSelfWriteUptimeMs = SystemClock.uptimeMillis();
                lastSelfWrittenRawBrightness = readRawSystemBrightness();
                lastSelfWrittenMode = auto
                        ? Settings.System.SCREEN_BRIGHTNESS_MODE_AUTOMATIC
                        : Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL;
            }
        }
        BrightnessCallback cb = brightnessCallback;
        if (cb != null) {
            mainHandler.post(() -> {
                try { cb.onBrightnessChanged(wb, pct, auto); } catch (Throwable ignored) {}
            });
        }
        if (canWriteSys) {
            try {
                Settings.System.putInt(resolver,
                        Settings.System.SCREEN_BRIGHTNESS_MODE,
                        auto ? Settings.System.SCREEN_BRIGHTNESS_MODE_AUTOMATIC
                             : Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
            } catch (Throwable ignored) {}
        }
        Log.i(TAG, "SFOS_AUTOBRIGHTNESS_SET auto=" + auto);
        pushPowerState(false);
    }

    private void applyVolumeFromSailfish(int pct, boolean muted) {
        if (audioManager == null) return;
        try {
            int maxVol = audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            if (maxVol <= 0) return;
            if (muted) {
                audioManager.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_MUTE, 0);
            } else {
                if (audioManager.isStreamMute(AudioManager.STREAM_MUSIC)) {
                    audioManager.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                }
                int target = Math.max(0, Math.min(maxVol, Math.round(pct * maxVol / 100f)));
                if (audioManager.getStreamVolume(AudioManager.STREAM_MUSIC) != target) {
                    audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, target, 0);
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed to apply Sailfish media volume: " + t.getMessage());
        }
    }

    private static int calcPercent(int level, int scale) {
        return (level < 0 || scale <= 0 || level > scale)
                ? -1 : (int) ((100L * level + scale / 2) / scale);
    }

    private int readRawSystemBrightness() {
        try {
            return Settings.System.getInt(resolver, Settings.System.SCREEN_BRIGHTNESS);
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private int readRawAutoBrightnessMode() {
        try {
            return Settings.System.getInt(resolver, Settings.System.SCREEN_BRIGHTNESS_MODE);
        } catch (Throwable ignored) {
            return -1;
        }
    }

    private int readSystemBrightnessPct() {
        int raw = readRawSystemBrightness();
        if (raw >= 0 && raw <= 255) {
            return Math.max(1, calcPercent(raw, 255));
        }
        if (raw > 255 && raw <= 4095) {
            return Math.max(1, Math.min(100, calcPercent(raw, 4095)));
        }
        return 50;
    }

    private boolean readAutoBrightness() {
        return readRawAutoBrightnessMode() == Settings.System.SCREEN_BRIGHTNESS_MODE_AUTOMATIC;
    }

    private int readMediaVolumePct() {
        if (audioManager == null) return 80;
        try {
            int max = audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            if (max <= 0) return 80;
            int cur = audioManager.getStreamVolume(AudioManager.STREAM_MUSIC);
            return Math.max(0, Math.min(100, Math.round(cur * 100f / max)));
        } catch (Throwable ignored) {
            return 80;
        }
    }

    private boolean readMediaMuted() {
        if (audioManager == null) return false;
        try {
            return audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                    || audioManager.getStreamVolume(AudioManager.STREAM_MUSIC) == 0;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private void pushPowerState(boolean force) {
        if (closing) return;
        Intent battery;
        try {
            battery = context.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        } catch (Throwable t) {
            return;
        }
        int level = -1;
        int status = BatteryManager.BATTERY_STATUS_UNKNOWN;
        int plugged = 0;
        boolean low = false;
        double tempC = 25.0;
        int voltageMv = 4000;
        if (battery != null) {
            boolean present = battery.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true);
            if (present) {
                level = calcPercent(
                        battery.getIntExtra(BatteryManager.EXTRA_LEVEL, -1),
                        battery.getIntExtra(BatteryManager.EXTRA_SCALE, 100));
            }
            status = battery.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
            plugged = battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
            low = battery.getBooleanExtra(BatteryManager.EXTRA_BATTERY_LOW, false)
                    || (level >= 0 && level <= 15 && plugged == 0);
            tempC = battery.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 250) / 10.0;
            voltageMv = battery.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 4000);
        }
        boolean powerSave = false;
        try {
            powerSave = powerManager != null && powerManager.isPowerSaveMode();
        } catch (Throwable ignored) {}

        int sysBright = readSystemBrightnessPct();
        boolean sysAuto = readAutoBrightness();
        int brightness;
        boolean autoBrightness;
        synchronized (stateLock) {
            if (!brightnessSyncEnabled) {
                brightness = sysBright;
                autoBrightness = sysAuto;
            } else {
                brightness = overrideBrightnessPct >= 1 ? overrideBrightnessPct : sysBright;
                autoBrightness = overrideAutoMode >= 0 ? (overrideAutoMode != 0) : sysAuto;
            }
        }
        int mediaVol = readMediaVolumePct();
        boolean mediaMuted = readMediaMuted();

        try {
            JSONObject obj = new JSONObject();
            obj.put("evt", "power");
            obj.put("level", level);
            obj.put("status", status);
            obj.put("plugged", plugged);
            obj.put("low", low);
            obj.put("powerSave", powerSave);
            obj.put("tempC", tempC);
            obj.put("voltageMv", voltageMv);
            obj.put("brightness", brightness);
            obj.put("autoBrightness", autoBrightness);
            obj.put("mediaVolume", mediaVol);
            obj.put("mediaMuted", mediaMuted);
            String payloadStr = obj.toString();

            LocalSocket client = activeClient;
            if (client == null || closing) return;
            synchronized (writeLock) {
                if (activeClient != client || closing) return;
                if (!force && payloadStr.equals(lastSentPayload)) return;
                byte[] bytes = payloadStr.getBytes(StandardCharsets.UTF_8);
                DataOutputStream out = new DataOutputStream(client.getOutputStream());
                out.writeInt(bytes.length);
                out.write(bytes);
                out.flush();
                lastSentPayload = payloadStr;
            }
        } catch (Exception ignored) {}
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
            if (observersRegistered && displayObserver != null) {
                try { resolver.unregisterContentObserver(displayObserver); } catch (Throwable ignored) {}
                observersRegistered = false;
            }
            if (receiverRegistered) {
                try { context.unregisterReceiver(systemReceiver); } catch (Throwable ignored) {}
                receiverRegistered = false;
            }
            LocalSocket c;
            synchronized (writeLock) {
                c = activeClient;
                activeClient = null;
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
