package com.anland.consumer;

import android.Manifest;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.net.Credentials;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * On-demand Android LocationManager (GPS + FUSED + NETWORK) bridge backing Sailfish OS's
 * org.freedesktop.Geoclue.Master D-Bus service (/usr/local/bin/sfos-geoclue-bridge) over
 * /data/local/Droidspaces/Bridge/location.sock.
 *
 * Security & threading:
 *  - Authorizes root (uid 0), host app (myUid), or container sfos-geoclue-bridge running
 *    via `sg privileged` (uid == 100000 && gid != 100000), blocking unprivileged 100000:100000 apps.
 *  - Reads client commands on bounded per-client worker threads with setSoTimeout so a slow
 *    or hung client can never stall acceptLoop.
 */
public final class SailfishLocationBridge implements AutoCloseable {
    private static final String TAG = "SfosLocation";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/location.sock";
    public static final String STATE_FILE = SailfishDisplayPolicy.BRIDGE_DIR + "/location_state.txt";
    private static final int CONTAINER_DEFAULTUSER_UID = 100000;
    private static final int CLIENT_IO_TIMEOUT_MS = 5000;

    private final Context context;
    private final LocationManager locManager;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Object lifecycleLock = new Object();
    private final Object writeLock = new Object();
    private final Object stateLock = new Object();
    private final Object fileLock = new Object();

    private LocalSocket bound;
    private LocalServerSocket server;
    private HandlerThread looperThread;
    private Handler locHandler;
    private Thread acceptThread;
    private ExecutorService clientWorkers;
    private boolean receiverRegistered;

    private volatile LocalSocket activeClient;
    private volatile boolean started;
    private volatile boolean closing;
    private volatile boolean resumed = false;
    private volatile Runnable permissionRequester;

    private boolean wantTracking;
    private boolean registered;
    private long minTimeMs = 1000L;
    private long lastGpsTimeMs;
    private float lastGpsAcc = Float.MAX_VALUE;
    private boolean loggedFirstFix;
    private long lastPermRequestMs;

    private final LocationListener listener = new LocationListener() {
        @Override
        public void onLocationChanged(Location loc) {
            if (!closing && loc != null) handleLocation(loc);
        }

        @Override
        public void onProviderEnabled(String provider) {
            if (!closing) {
                publishLocationStateFile();
                sendState();
            }
        }

        @Override
        public void onProviderDisabled(String provider) {
            if (!closing) {
                publishLocationStateFile();
                sendState();
            }
        }

        @SuppressWarnings("deprecation")
        @Override
        public void onStatusChanged(String provider, int status, Bundle extras) {}
    };

    private final BroadcastReceiver providerReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context ctx, Intent intent) {
            if (closing) return;
            publishLocationStateFile();
            sendState();
            synchronized (stateLock) {
                Handler h = locHandler;
                if (!closing && wantTracking && resumed && hasLocationPerm() && h != null) {
                    h.post(SailfishLocationBridge.this::resubscribeOnHandler);
                }
            }
        }
    };

    public SailfishLocationBridge(Context ctx) {
        this.context = ctx.getApplicationContext();
        this.locManager = context.getSystemService(LocationManager.class);
    }

    /** Optional hook invoked on the main UI thread when Sailfish requests GPS while permission is missing. */
    public void setPermissionRequester(Runnable requester) {
        this.permissionRequester = requester;
    }

    public void start() throws IOException {
        synchronized (lifecycleLock) {
            if (started && !closing) return;
            closing = false;

            SailfishBridgeHost.prepareSocketPath(SOCK_PATH);

            looperThread = new HandlerThread("SfosLocLooper");
            looperThread.start();
            locHandler = new Handler(looperThread.getLooper());

            LocalSocket ls = new LocalSocket();
            try {
                ls.bind(new LocalSocketAddress(SOCK_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
                SailfishBridgeHost.chmodSocketOrThrow(SOCK_PATH, 0666);
                server = new LocalServerSocket(ls.getFileDescriptor());
                bound = ls;
            } catch (IOException e) {
                try { ls.close(); } catch (IOException ignored) {}
                looperThread.quitSafely();
                looperThread = null;
                locHandler = null;
                throw e;
            }

            clientWorkers = new ThreadPoolExecutor(
                    0, 2, 30L, TimeUnit.SECONDS,
                    new SynchronousQueue<>(),
                    r -> {
                        Thread t = new Thread(r, "SfosLocClient");
                        t.setDaemon(true);
                        return t;
                    });

            IntentFilter filter = new IntentFilter(LocationManager.PROVIDERS_CHANGED_ACTION);
            filter.addAction(LocationManager.MODE_CHANGED_ACTION);
            try {
                if (Build.VERSION.SDK_INT >= 33) {
                    context.registerReceiver(providerReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
                } else {
                    context.registerReceiver(providerReceiver, filter);
                }
                receiverRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "Provider receiver registration failed: " + t.getMessage());
            }

            started = true;
            publishLocationStateFile();

            acceptThread = new Thread(this::acceptLoop, "SfosLocBridge");
            acceptThread.setDaemon(true);
            acceptThread.start();
            Log.i(TAG, "SFOS_LOC_BRIDGE=listening path=" + SOCK_PATH);
        }
    }

    public void setResumed(boolean active) {
        if (this.resumed == active) return;
        this.resumed = active;
        if (!started || closing) return;
        if (active) {
            publishLocationStateFile();
            sendState();
            synchronized (stateLock) {
                Handler h = locHandler;
                if (!closing && wantTracking && !registered && hasLocationPerm() && h != null) {
                    h.post(this::resubscribeOnHandler);
                }
            }
        } else {
            Handler h;
            synchronized (stateLock) {
                registered = false;
                h = locHandler;
            }
            if (h != null) {
                h.post(() -> {
                    synchronized (stateLock) {
                        if (locManager != null && (!resumed || !wantTracking || closing)) {
                            try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
                            registered = false;
                        }
                    }
                    Log.i(TAG, "SFOS_LOC_PROVIDERS=paused_background");
                });
            }
        }
    }

    public void onPermissionResult(boolean granted) {
        if (!started || closing) return;
        publishLocationStateFile();
        sendState();
        if (granted) {
            synchronized (stateLock) {
                Handler h = locHandler;
                if (!closing && wantTracking && resumed && h != null) {
                    h.post(this::resubscribeOnHandler);
                }
            }
        }
    }

    public void refreshState() {
        if (!started || closing) return;
        publishLocationStateFile();
        sendState();
    }

    private boolean hasLocationPerm() {
        return context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
                || context.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean isLocationEnabled() {
        if (locManager == null) return false;
        try {
            return locManager.isLocationEnabled();
        } catch (Throwable t) {
            return true;
        }
    }

    private void publishLocationStateFile() {
        String payload = "GPS_ENABLED=" + (isLocationEnabled() ? "1" : "0") + "\n"
                + "GPS_PERM=" + (hasLocationPerm() ? "1" : "0") + "\n";
        synchronized (fileLock) {
            try {
                SailfishBridgeHost.writeBridgeFileAtomic(
                        STATE_FILE, payload.getBytes(StandardCharsets.UTF_8), 0644);
            } catch (Throwable ignored) {}
        }
    }

    private boolean isAuthorizedPeer(LocalSocket client) {
        try {
            Credentials cred = client.getPeerCredentials();
            int uid = cred.getUid();
            int gid = cred.getGid();
            return uid == 0
                    || uid == Process.myUid()
                    || (uid == CONTAINER_DEFAULTUSER_UID && gid != CONTAINER_DEFAULTUSER_UID);
        } catch (Throwable t) {
            return false;
        }
    }

    private void sendState() {
        try {
            JSONObject obj = new JSONObject();
            obj.put("evt", "state");
            obj.put("enabled", isLocationEnabled());
            obj.put("hasPerm", hasLocationPerm());
            sendJson(obj);
        } catch (Exception ignored) {}
    }

    private void sendJson(JSONObject obj) {
        LocalSocket client = activeClient;
        if (client == null || closing) return;
        byte[] payload = obj.toString().getBytes(StandardCharsets.UTF_8);
        synchronized (writeLock) {
            if (activeClient != client || closing) return;
            try {
                DataOutputStream out = new DataOutputStream(client.getOutputStream());
                out.writeInt(payload.length);
                out.write(payload);
                out.flush();
            } catch (IOException ignored) {}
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
                Log.w(TAG, "Rejected unauthorized location bridge peer");
                try { client.close(); } catch (IOException ignored) {}
                continue;
            }
            LocalSocket prev;
            synchronized (writeLock) {
                prev = activeClient;
                activeClient = client;
            }
            if (prev != null) {
                try { prev.shutdownInput(); } catch (IOException ignored) {}
                try { prev.close(); } catch (IOException ignored) {}
            }
            ExecutorService pool = clientWorkers;
            if (pool == null || closing) {
                synchronized (writeLock) {
                    if (activeClient == client) activeClient = null;
                }
                try { client.close(); } catch (IOException ignored) {}
                break;
            }
            try {
                pool.execute(() -> handleClient(client));
            } catch (RejectedExecutionException ree) {
                Log.w(TAG, "Location client worker pool saturated; dropping connection");
                synchronized (writeLock) {
                    if (activeClient == client) activeClient = null;
                }
                try { client.close(); } catch (IOException ignored) {}
            }
        }
    }

    private void handleClient(LocalSocket client) {
        Log.i(TAG, "SFOS_LOC_BRIDGE=client_connected");
        try (LocalSocket s = client) {
            // Keep setSoTimeout(0) while idle waiting for the first byte of a frame so
            // Android LocalSocket never throws EAGAIN ("Try again") on persistent idle
            // sfos-geoclue-bridge connections; apply CLIENT_IO_TIMEOUT_MS strictly across
            // the remaining frame header + body once the first byte of a frame arrives.
            s.setSoTimeout(0);
            sendState();
            InputStream rawIn = s.getInputStream();
            DataInputStream in = new DataInputStream(rawIn);
            while (!closing && activeClient == s) {
                int b0 = rawIn.read();
                if (b0 < 0) break;
                s.setSoTimeout(CLIENT_IO_TIMEOUT_MS);
                byte[] buf;
                try {
                    int b1 = rawIn.read();
                    int b2 = rawIn.read();
                    int b3 = rawIn.read();
                    if ((b1 | b2 | b3) < 0) break;
                    int len = ((b0 & 0xff) << 24)
                            | ((b1 & 0xff) << 16)
                            | ((b2 & 0xff) << 8)
                            | (b3 & 0xff);
                    if (len <= 0 || len > 65536) break;
                    buf = new byte[len];
                    in.readFully(buf);
                } finally {
                    if (!closing) {
                        try { s.setSoTimeout(0); } catch (IOException ignored) {}
                    }
                }
                handleCommand(new String(buf, StandardCharsets.UTF_8));
            }
        } catch (IOException ignored) {
        } finally {
            boolean wasActive = false;
            synchronized (writeLock) {
                if (activeClient == client) {
                    activeClient = null;
                    wasActive = true;
                }
            }
            if (wasActive) {
                stopTracking();
            }
            Log.i(TAG, "SFOS_LOC_BRIDGE=client_disconnected");
        }
    }

    private void handleCommand(String raw) {
        try {
            JSONObject msg = new JSONObject(raw);
            String cmd = msg.optString("cmd", "");
            switch (cmd) {
                case "start":
                    startTracking(msg.optLong("interval_ms", minTimeMs));
                    break;
                case "stop":
                    stopTracking();
                    break;
                case "interval": {
                    long iv = clampInterval(msg.optLong("ms", 1000L));
                    synchronized (stateLock) {
                        if (iv != minTimeMs) {
                            minTimeMs = iv;
                            Handler h = locHandler;
                            if (!closing && wantTracking && registered && resumed && hasLocationPerm() && h != null) {
                                h.post(this::resubscribeOnHandler);
                            }
                        }
                    }
                    break;
                }
                case "refresh":
                    publishLocationStateFile();
                    sendState();
                    break;
                default:
                    break;
            }
        } catch (Exception e) {
            Log.w(TAG, "Location command parse error: " + e.getMessage());
        }
    }

    private static long clampInterval(long ms) {
        if (ms < 500L) return 500L;
        if (ms > 60000L) return 60000L;
        return ms;
    }

    private void startTracking(long intervalMs) {
        boolean shouldRequestPerm = false;
        synchronized (stateLock) {
            if (closing) return;
            wantTracking = true;
            minTimeMs = clampInterval(intervalMs);
            if (!hasLocationPerm()) {
                long now = SystemClock.uptimeMillis();
                if (now - lastPermRequestMs > 10_000L) {
                    lastPermRequestMs = now;
                    shouldRequestPerm = true;
                }
            }
        }
        if (!hasLocationPerm()) {
            if (shouldRequestPerm) {
                final Runnable req = permissionRequester;
                if (req != null) {
                    Log.i(TAG, "SFOS_LOC_PERM=requesting");
                    mainHandler.post(() -> {
                        try { req.run(); } catch (Throwable ignored) {}
                    });
                }
            }
            sendState();
            return;
        }
        if (!resumed) {
            sendState();
            return;
        }
        synchronized (stateLock) {
            Handler h = locHandler;
            if (!closing && h != null) {
                h.post(this::resubscribeOnHandler);
            }
        }
    }

    private void stopTracking() {
        Handler h;
        synchronized (stateLock) {
            wantTracking = false;
            registered = false;
            h = locHandler;
        }
        if (h != null) {
            h.post(() -> {
                synchronized (stateLock) {
                    if (locManager != null && (!wantTracking || closing)) {
                        try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
                        registered = false;
                    }
                }
                Log.i(TAG, "SFOS_LOC_PROVIDERS=stopped");
            });
        }
    }

    private void resubscribeOnHandler() {
        Location bestLast = null;
        int subCount = 0;
        long interval;
        synchronized (stateLock) {
            if (closing || locManager == null || looperThread == null) return;
            if (!wantTracking || !resumed || !hasLocationPerm()) return;
            interval = minTimeMs;
            try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}

            bestLast = pickBestLastKnown();

            List<String> allProviders;
            try {
                allProviders = locManager.getAllProviders();
            } catch (Throwable t) {
                registered = false;
                return;
            }

            String[] preferred = Build.VERSION.SDK_INT >= 31
                    ? new String[]{LocationManager.GPS_PROVIDER, LocationManager.FUSED_PROVIDER, LocationManager.NETWORK_PROVIDER}
                    : new String[]{LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
            for (String provider : preferred) {
                if (closing) break;
                if (allProviders == null || !allProviders.contains(provider)) continue;
                try {
                    locManager.requestLocationUpdates(provider, interval, 0f, listener, looperThread.getLooper());
                    subCount++;
                } catch (RuntimeException e) {
                    Log.w(TAG, "Provider unavailable (" + provider + "): " + e.getMessage());
                }
            }
            if (closing) {
                try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
                registered = false;
                return;
            }
            registered = subCount > 0;
        }
        if (bestLast != null) {
            handleLocation(bestLast);
        }
        Log.i(TAG, "SFOS_LOC_PROVIDERS=subscribed count=" + subCount + " interval=" + interval + "ms");
        sendState();
    }

    private Location pickBestLastKnown() {
        if (locManager == null || !hasLocationPerm()) return null;
        String[] providers = Build.VERSION.SDK_INT >= 31
                ? new String[]{LocationManager.FUSED_PROVIDER, LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER}
                : new String[]{LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
        Location best = null;
        long nowMs = System.currentTimeMillis();
        for (String p : providers) {
            Location loc;
            try { loc = locManager.getLastKnownLocation(p); }
            catch (RuntimeException e) { continue; }
            if (loc == null) continue;
            long ageMs = Math.abs(nowMs - loc.getTime());
            if (ageMs > 24L * 3600L * 1000L && loc.getTime() > 0) continue;
            if (best == null) {
                best = loc;
            } else {
                long bestAge = Math.abs(nowMs - best.getTime());
                if (ageMs + 120_000L < bestAge) {
                    best = loc;
                } else if (Math.abs(ageMs - bestAge) <= 120_000L && loc.hasAccuracy() && best.hasAccuracy()
                        && loc.getAccuracy() < best.getAccuracy()) {
                    best = loc;
                }
            }
        }
        return best;
    }

    private void handleLocation(Location loc) {
        if (loc == null) return;
        double lat = loc.getLatitude();
        double lon = loc.getLongitude();
        if (Double.isNaN(lat) || Double.isNaN(lon)) return;

        String prov = loc.getProvider() != null ? loc.getProvider() : "";
        boolean isGps = LocationManager.GPS_PROVIDER.equals(prov);
        long monoNow = SystemClock.uptimeMillis();
        if (isGps) {
            lastGpsTimeMs = monoNow;
            lastGpsAcc = loc.hasAccuracy() ? loc.getAccuracy() : 15f;
        } else if (LocationManager.NETWORK_PROVIDER.equals(prov)) {
            if (lastGpsTimeMs > 0 && (monoNow - lastGpsTimeMs) < 10_000L && lastGpsAcc <= 35f
                    && (!loc.hasAccuracy() || loc.getAccuracy() > 60f)) {
                return;
            }
        }

        long timeSec = loc.getTime() / 1000L;
        if (timeSec <= 0) timeSec = System.currentTimeMillis() / 1000L;
        boolean hasAlt = loc.hasAltitude();
        boolean hasAcc = loc.hasAccuracy();
        boolean hasVAcc = Build.VERSION.SDK_INT >= 26 && loc.hasVerticalAccuracy();
        boolean hasSpeed = loc.hasSpeed();
        boolean hasBearing = loc.hasBearing();
        boolean satellite = isGps || (hasAcc && loc.getAccuracy() <= 25f);

        try {
            JSONObject obj = new JSONObject();
            obj.put("evt", "fix");
            obj.put("lat", lat);
            obj.put("lon", lon);
            obj.put("hasAlt", hasAlt);
            if (hasAlt) obj.put("alt", loc.getAltitude());
            obj.put("hasAcc", hasAcc);
            if (hasAcc) obj.put("hAcc", (double) loc.getAccuracy());
            obj.put("hasVAcc", hasVAcc);
            if (hasVAcc) obj.put("vAcc", (double) loc.getVerticalAccuracyMeters());
            obj.put("hasSpeed", hasSpeed);
            if (hasSpeed) obj.put("speedMps", (double) loc.getSpeed());
            obj.put("hasBearing", hasBearing);
            if (hasBearing) obj.put("bearing", (double) loc.getBearing());
            obj.put("timeSec", timeSec);
            obj.put("satellite", satellite);
            sendJson(obj);
            if (!loggedFirstFix) {
                loggedFirstFix = true;
                Log.i(TAG, "SFOS_LOC_FIX=1 provider=" + prov
                        + " acc=" + (hasAcc ? Math.round(loc.getAccuracy()) : -1) + "m");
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
            Handler h;
            HandlerThread ht;
            synchronized (stateLock) {
                closing = true;
                started = false;
                wantTracking = false;
                registered = false;
                h = locHandler;
                ht = looperThread;
                locHandler = null;
                looperThread = null;
                if (h != null) {
                    h.removeCallbacksAndMessages(null);
                }
                if (locManager != null) {
                    try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
                }
            }
            if (receiverRegistered) {
                try { context.unregisterReceiver(providerReceiver); } catch (Throwable ignored) {}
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
            if (clientWorkers != null) {
                clientWorkers.shutdownNow();
                clientWorkers = null;
            }
            SailfishBridgeHost.shutdownAndCloseServer(bound, server, SOCK_PATH);
            server = null;
            bound = null;
            if (ht != null) {
                ht.quitSafely();
            }
        }
    }
}
