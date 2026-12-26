package com.anland.consumer;

import android.content.Context;
import android.media.AudioAttributes;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.VibrationAttributes;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * Android VibratorManager / Vibrator haptics bridge backing Sailfish OS's NGFD
 * (com.nokia.NonGraphicFeedback1.Backend) over /data/local/Droidspaces/Bridge/haptics.sock.
 *
 * Enforces a 45-second maximum duration watchdog on repeating waveforms (repeat >= 0) so a
 * crashed container or daemon can never leave the motor vibrating indefinitely, and cancels
 * active vibration when haptics is disabled, backgrounded, or all clients disconnect.
 */
public final class SailfishHapticsBridge implements AutoCloseable {
    private static final String TAG = "SfosHaptics";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/haptics.sock";
    private static final long MAX_REPEAT_VIBRATION_MS = 45_000L;

    private final Context context;
    private final Vibrator vibrator;
    private final boolean hasVibrator;
    private final boolean hasAmplitude;
    private final Handler watchdogHandler = new Handler(Looper.getMainLooper());
    private final Object lifecycleLock = new Object();
    private final Object vibrateLock = new Object();
    private final Object clientsLock = new Object();
    private final Set<LocalSocket> activeClients = new HashSet<>();

    private LocalSocket bound;
    private LocalServerSocket server;
    private Thread acceptThread;

    private long vibrateSeq = 0L;
    private Runnable pendingWatchdog;

    private volatile boolean started;
    private volatile boolean closing;
    private volatile boolean enabled = true;
    private volatile boolean resumed = false;

    public SailfishHapticsBridge(Context ctx) {
        this.context = ctx.getApplicationContext();
        Vibrator v = null;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                VibratorManager vm = this.context.getSystemService(VibratorManager.class);
                if (vm != null) v = vm.getDefaultVibrator();
            }
            if (v == null) {
                v = this.context.getSystemService(Vibrator.class);
            }
        } catch (Throwable t) {
            Log.w(TAG, "Vibrator lookup failed: " + t.getMessage());
        }
        this.vibrator = v;
        this.hasVibrator = (v != null && v.hasVibrator());
        this.hasAmplitude = (v != null && v.hasAmplitudeControl());
    }

    public void setEnabled(boolean enable) {
        this.enabled = enable;
        if (!enable) {
            cancelVibration();
        }
    }

    public boolean isEnabled() {
        return enabled;
    }

    public void setResumed(boolean fg) {
        boolean prev = this.resumed;
        this.resumed = fg;
        if (prev && !fg) {
            cancelVibration();
        }
    }

    public boolean hasVibrator() {
        return hasVibrator;
    }

    private void cancelVibration() {
        synchronized (vibrateLock) {
            cancelVibrationLocked();
        }
    }

    private void cancelVibrationLocked() {
        vibrateSeq++;
        if (pendingWatchdog != null) {
            watchdogHandler.removeCallbacks(pendingWatchdog);
            pendingWatchdog = null;
        }
        if (hasVibrator && vibrator != null) {
            try { vibrator.cancel(); } catch (Throwable ignored) {}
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

            started = true;
            acceptThread = new Thread(this::acceptLoop, "SfosHapticsBridge");
            acceptThread.setDaemon(true);
            acceptThread.start();
            Log.i(TAG, "SFOS_HAPTICS_BRIDGE=listening hasVibrator=" + hasVibrator
                    + " hasAmp=" + hasAmplitude + " path=" + SOCK_PATH);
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
            LocalSocket client;
            try {
                client = srv.accept();
            } catch (IOException e) {
                break;
            }
            if (closing || !isAuthorizedPeer(client)) {
                Log.w(TAG, "Rejected unauthorized haptics bridge peer");
                try { client.close(); } catch (IOException ignored) {}
                continue;
            }
            synchronized (clientsLock) {
                if (closing || activeClients.size() >= 8) {
                    try { client.close(); } catch (IOException ignored) {}
                    continue;
                }
                activeClients.add(client);
            }
            Log.i(TAG, "SFOS_HAPTICS_BRIDGE=client_connected");
            Thread reader = new Thread(() -> readLoop(client), "SfosHapticsClient");
            reader.setDaemon(true);
            reader.start();
        }
    }

    private void readLoop(LocalSocket client) {
        try (LocalSocket s = client;
             DataInputStream in = new DataInputStream(s.getInputStream())) {
            while (!closing) {
                int len = in.readInt();
                if (len <= 0 || len > 32768) break;
                byte[] buf = new byte[len];
                in.readFully(buf);
                handleCommand(new String(buf, StandardCharsets.UTF_8));
            }
        } catch (IOException ignored) {
        } finally {
            boolean allDisconnected;
            synchronized (clientsLock) {
                activeClients.remove(client);
                allDisconnected = activeClients.isEmpty();
            }
            if (allDisconnected) {
                cancelVibration();
            }
            Log.i(TAG, "SFOS_HAPTICS_BRIDGE=client_disconnected remaining=" + (allDisconnected ? 0 : 1));
        }
    }

    private void handleCommand(String raw) {
        if (!hasVibrator) return;
        try {
            JSONObject msg = new JSONObject(raw);
            String cmd = msg.optString("cmd", "");
            if ("cancel".equals(cmd)) {
                cancelVibration();
                return;
            }
            if (!enabled) return;

            String usage = msg.optString("usage", "touch");
            // Suppress touch/UI haptics while Sailfish is not foregrounded, but allow alarm/ringtone/notification.
            if (!resumed && "touch".equals(usage)) return;

            switch (cmd) {
                case "effect": {
                    String name = msg.optString("name", "click");
                    boolean repeat = msg.optBoolean("repeat", false);
                    VibrationEffect eff = buildNamedEffect(name, repeat);
                    boolean repeating = repeat && isRepeatableNamedEffect(name);
                    if (eff != null) performVibrate(eff, usage, repeating);
                    break;
                }
                case "oneshot": {
                    long dur = Math.max(5L, Math.min(10_000L, msg.optLong("duration_ms", 30L)));
                    int amp = msg.optInt("amplitude", VibrationEffect.DEFAULT_AMPLITUDE);
                    if (amp != VibrationEffect.DEFAULT_AMPLITUDE) {
                        amp = hasAmplitude ? Math.max(1, Math.min(255, amp)) : VibrationEffect.DEFAULT_AMPLITUDE;
                    }
                    performVibrate(VibrationEffect.createOneShot(dur, amp), usage, false);
                    break;
                }
                case "waveform": {
                    JSONArray tArr = msg.optJSONArray("timings");
                    if (tArr == null || tArr.length() == 0 || tArr.length() > 64) break;
                    long[] timings = new long[tArr.length()];
                    for (int i = 0; i < tArr.length(); i++) {
                        timings[i] = Math.max(0L, Math.min(10_000L, tArr.optLong(i, 0L)));
                    }
                    int repeat = msg.optInt("repeat", -1);
                    if (repeat < -1 || repeat >= timings.length) repeat = -1;
                    JSONArray aArr = msg.optJSONArray("amplitudes");
                    VibrationEffect eff;
                    if (hasAmplitude && aArr != null && aArr.length() == timings.length) {
                        int[] amps = new int[timings.length];
                        for (int i = 0; i < amps.length; i++) {
                            int v = aArr.optInt(i, 0);
                            amps[i] = Math.max(0, Math.min(255, v));
                        }
                        eff = VibrationEffect.createWaveform(timings, amps, repeat);
                    } else {
                        eff = VibrationEffect.createWaveform(timings, repeat);
                    }
                    performVibrate(eff, usage, repeat >= 0);
                    break;
                }
                default:
                    break;
            }
        } catch (Throwable t) {
            Log.w(TAG, "Haptics command error: " + t.getMessage());
        }
    }

    private static boolean isRepeatableNamedEffect(String name) {
        return "ringtone".equals(name) || "voip_ringtone".equals(name)
                || "alarm".equals(name) || "clock".equals(name);
    }

    private VibrationEffect buildNamedEffect(String name, boolean repeat) {
        switch (name) {
            case "tick":
            case "touch_weak":
            case "release":
            case "release_weak":
            case "drag_start":
            case "pulldown_highlight":
                return VibrationEffect.createPredefined(VibrationEffect.EFFECT_TICK);

            case "click":
            case "touch":
            case "release_strong":
            case "drag_boundary":
            case "drag_end":
            case "drag_fail":
            case "keyboard_letter":
            case "keyboard_option":
                return VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK);

            case "heavy_click":
            case "touch_strong":
            case "short":
            case "strong":
            case "pulldown_lock":
            case "positive_confirmation":
            case "unlock_device":
                return VibrationEffect.createPredefined(VibrationEffect.EFFECT_HEAVY_CLICK);

            case "double_click":
            case "unlock_failed":
                return VibrationEffect.createPredefined(VibrationEffect.EFFECT_DOUBLE_CLICK);

            case "long":
                return oneShot(280L, 190);

            case "notice":
            case "vibra":
                return waveform(new long[]{0, 90, 100, 90}, new int[]{0, 210, 0, 210}, -1);

            case "message":
            case "sms":
            case "chat":
            case "email":
                return waveform(new long[]{0, 120, 110, 160}, new int[]{0, 220, 0, 240}, -1);

            case "attention":
            case "calendar":
            case "notifier":
                return waveform(new long[]{0, 90, 90, 90, 90, 120}, new int[]{0, 210, 0, 210, 0, 240}, -1);

            case "ringtone":
            case "voip_ringtone":
                return waveform(
                        new long[]{0, 700, 500, 700, 1200},
                        new int[]{0, 230, 0, 230, 0},
                        repeat ? 0 : -1);

            case "alarm":
            case "clock":
                return waveform(
                        new long[]{0, 500, 300, 500, 300, 500, 900},
                        new int[]{0, 255, 0, 255, 0, 255, 0},
                        repeat ? 0 : -1);

            default:
                return VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK);
        }
    }

    private VibrationEffect oneShot(long durationMs, int amplitude) {
        int amp = hasAmplitude ? Math.max(1, Math.min(255, amplitude)) : VibrationEffect.DEFAULT_AMPLITUDE;
        return VibrationEffect.createOneShot(durationMs, amp);
    }

    private VibrationEffect waveform(long[] timings, int[] amplitudes, int repeat) {
        if (hasAmplitude && amplitudes != null && amplitudes.length == timings.length) {
            return VibrationEffect.createWaveform(timings, amplitudes, repeat);
        }
        return VibrationEffect.createWaveform(timings, repeat);
    }

    @SuppressWarnings("deprecation")
    private void performVibrate(VibrationEffect effect, String usage, boolean repeating) {
        if (vibrator == null || effect == null) return;
        synchronized (vibrateLock) {
            final long seq = ++vibrateSeq;
            if (pendingWatchdog != null) {
                watchdogHandler.removeCallbacks(pendingWatchdog);
                pendingWatchdog = null;
            }
            try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    int vaUsage;
                    switch (usage) {
                        case "ringtone":
                        case "alarm":
                        case "notification":
                            vaUsage = VibrationAttributes.USAGE_ALARM;
                            break;
                        default:
                            vaUsage = VibrationAttributes.USAGE_TOUCH;
                            break;
                    }
                    VibrationAttributes attrs = new VibrationAttributes.Builder()
                            .setUsage(vaUsage)
                            .build();
                    vibrator.vibrate(effect, attrs);
                } else {
                    int aaUsage;
                    switch (usage) {
                        case "ringtone":
                        case "alarm":
                        case "notification":
                            aaUsage = AudioAttributes.USAGE_ALARM;
                            break;
                        default:
                            aaUsage = AudioAttributes.USAGE_ASSISTANCE_SONIFICATION;
                            break;
                    }
                    AudioAttributes attrs = new AudioAttributes.Builder()
                            .setUsage(aaUsage)
                            .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION)
                            .build();
                    vibrator.vibrate(effect, attrs);
                }
            } catch (Throwable t) {
                try { vibrator.vibrate(effect); } catch (Throwable ignored) {}
            }
            if (repeating) {
                Runnable wd = () -> {
                    synchronized (vibrateLock) {
                        if (vibrateSeq != seq) return;
                        Log.w(TAG, "SFOS_HAPTICS_WATCHDOG=timeout_45s cancelling stuck repeating waveform");
                        cancelVibrationLocked();
                    }
                };
                pendingWatchdog = wd;
                watchdogHandler.postDelayed(wd, MAX_REPEAT_VIBRATION_MS);
            }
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
            cancelVibration();
            List<LocalSocket> toClose;
            synchronized (clientsLock) {
                toClose = new ArrayList<>(activeClients);
                activeClients.clear();
            }
            for (LocalSocket c : toClose) {
                try { c.shutdownInput(); } catch (IOException ignored) {}
                try { c.close(); } catch (IOException ignored) {}
            }
            SailfishBridgeHost.shutdownAndCloseServer(bound, server, SOCK_PATH);
            server = null;
            bound = null;
        }
    }
}
