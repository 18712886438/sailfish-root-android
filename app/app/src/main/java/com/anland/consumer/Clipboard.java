package com.anland.consumer;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.nio.charset.StandardCharsets;

/**
 * Bridges the Android system clipboard with the remote compositor.
 *
 * An instance is handed to {@code Native.nativeStart} as the callback target, so
 * the native event thread invokes {@link #nativeSetClipboardText} and
 * {@link #nativeClipTransport} directly on it (resolved by name via JNI) — those
 * two names and signatures must stay in sync with {@code jni/native_consumer.c}.
 */
public final class Clipboard implements AutoCloseable {
    private static final String TAG = "AnlandClipboard";

    interface Host {
        boolean canReadHostClipboard();
        boolean canWriteHostClipboard();
    }

    private final ClipboardManager manager;
    private final Native mNative;
    private final Host host;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ClipboardManager.OnPrimaryClipChangedListener listener = this::pushClipboard;

    // JNI updates the epoch before posting work. Clipboard state lives on the main thread.
    private volatile long transportEpoch;
    private volatile boolean syncEnabled = true;
    private volatile boolean closed = false;
    private long appliedEpoch;
    private String lastSentClip;
    private boolean listening;

    Clipboard(Context context, Native n) {
        this(context, n, null);
    }

    Clipboard(Context context, Native n, Host host) {
        this.manager = context.getSystemService(ClipboardManager.class);
        this.mNative = n;
        this.host = host;
    }

    public void setSyncEnabled(boolean enabled) {
        this.syncEnabled = enabled;
        handler.post(() -> {
            if (closed) return;
            boolean active = enabled && isCurrentTransport(transportEpoch);
            setListening(active);
            if (active && canReadHost()) {
                pushClipboard();
            }
        });
    }

    public boolean isSyncEnabled() {
        return syncEnabled;
    }

    private boolean canReadHost() {
        return !closed && syncEnabled && (host == null || host.canReadHostClipboard());
    }

    private boolean canWriteHost() {
        return !closed && syncEnabled && (host == null || host.canWriteHostClipboard());
    }

    public void nativeSetClipboardText(long epoch, byte[] utf8) {
        handler.post(() -> {
            if (closed || manager == null || !canWriteHost() || !isCurrentTransport(epoch))
                return;
            String text = new String(utf8, StandardCharsets.UTF_8);
            if (text.equals(lastSentClip))
                return;
            String previous = lastSentClip;
            lastSentClip = text; // Suppress the listener echo.
            try {
                manager.setPrimaryClip(ClipData.newPlainText("anland", text));
            } catch (RuntimeException e) {
                lastSentClip = previous;
                Log.w(TAG, "Could not set system clipboard", e);
            }
        });
    }

    public void nativeClipTransport(long epoch) {
        if (closed) return;
        transportEpoch = epoch;
        handler.post(() -> {
            if (closed || epoch != transportEpoch)
                return;
            appliedEpoch = epoch;
            lastSentClip = null;
            boolean active = syncEnabled && isCurrentTransport(epoch);
            setListening(active);
            if (active && canReadHost())
                pushClipboard();
        });
    }

    private boolean isCurrentTransport(long epoch) {
        return !closed && epoch != 0 && epoch == transportEpoch && epoch == appliedEpoch
                && epoch == mNative.activeTransportEpoch();
    }

    private void setListening(boolean enable) {
        if (manager == null || listening == enable)
            return;
        try {
            if (enable) {
                manager.addPrimaryClipChangedListener(listener);
            } else {
                manager.removePrimaryClipChangedListener(listener);
            }
            listening = enable;
        } catch (RuntimeException e) {
            Log.w(TAG, "Could not update system clipboard listener", e);
        }
    }

    public void pushClipboard() {
        long epoch = transportEpoch;
        if (closed || manager == null || !canReadHost() || !isCurrentTransport(epoch))
            return;
        String clipText;
        try {
            ClipData clip = manager.getPrimaryClip();
            if (clip == null || clip.getItemCount() == 0)
                return;
            CharSequence text = clip.getItemAt(0).getText();
            if (text == null)
                return;
            clipText = text.toString();
        } catch (RuntimeException e) {
            Log.w(TAG, "Could not read system clipboard", e);
            return;
        }
        if (!clipText.equals(lastSentClip)
                && mNative.sendClipboard(epoch, clipText.getBytes(StandardCharsets.UTF_8)))
            lastSentClip = clipText;
    }

    @Override
    public void close() {
        closed = true;
        transportEpoch = 0;
        handler.removeCallbacksAndMessages(null);
        if (Looper.myLooper() == Looper.getMainLooper()) {
            appliedEpoch = 0;
            setListening(false);
        } else {
            handler.post(() -> {
                appliedEpoch = 0;
                setListening(false);
            });
        }
    }
}
