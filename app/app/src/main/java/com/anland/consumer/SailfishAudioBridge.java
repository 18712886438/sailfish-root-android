package com.anland.consumer;

import android.Manifest;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.os.Build;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.system.StructStat;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;

/**
 * Bidirectional PulseAudio <-> Android AudioTrack / AudioRecord bridge.
 *
 * Playback:
 *  - Opens /data/local/Droidspaces/Bridge/audio_out.pcm with blocking O_RDONLY on the
 *    playback thread so 0 writers = 0% CPU and 0 logcat lines (no POLLHUP spin loop).
 *  - Wakes cleanly on stop() / setResumed(false) via a wakeup pipe + brief dummy O_WRONLY|O_NONBLOCK
 *    open on the FIFO.
 *  - Uses drift-free pacing when silent, 80ms jitter-safe ring buffer, graceful recovery
 *    on route changes, and full AudioFocus (gain / duck / transient loss / permanent loss).
 *
 * Capture:
 *  - Parks cleanly when backgrounded or unpermitted; when active and Sailfish opens
 *    audio_in.pcm for reading, streams 48 kHz mono S16LE mic frames into the FIFO.
 */
public final class SailfishAudioBridge implements AutoCloseable {
    private static final String TAG = "SfosAudio";
    public static final String OUT_FIFO = SailfishDisplayPolicy.BRIDGE_DIR + "/audio_out.pcm";
    public static final String IN_FIFO  = SailfishDisplayPolicy.BRIDGE_DIR + "/audio_in.pcm";

    private static final int SAMPLE_RATE = 48000;
    private static final int BYTES_PER_FRAME_OUT = 4; // stereo S16LE
    private static final int BYTES_PER_MS_OUT = (SAMPLE_RATE * BYTES_PER_FRAME_OUT) / 1000; // 192
    private static final int NOISE_FLOOR_ABS = 4; // ignore -78 dBFS resampler dither
    private static final long IDLE_RELEASE_MS = 2500L; // keep track warm across ringtone pauses & consecutive UI clicks

    private static final String ACTION_VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String ACTION_STREAM_MUTE_CHANGED = "android.media.STREAM_MUTE_CHANGED_ACTION";

    public interface VolumeListener {
        void onAndroidVolumeChanged(int percent, boolean muted);
    }

    private final Context context;
    private final AudioManager audioManager;
    private final AudioFocusRequest focusRequest;
    private final Object lifecycleLock = new Object();
    private final Object stateLock = new Object();

    private Thread playbackThread;
    private Thread captureThread;
    private FileDescriptor wakeReadFd;
    private FileDescriptor wakeWriteFd;
    private boolean receiverRegistered;

    private volatile boolean running = false;
    private volatile boolean resumed = false;
    private volatile boolean allowBackgroundPlayback = false;
    private volatile boolean openingOutFifo = false;
    private volatile boolean focused = false;
    private volatile boolean pausedByFocus = false;
    private volatile float focusGain = 1.0f;
    private volatile VolumeListener volumeListener;
    private volatile int lastVolPct = -1;
    private volatile boolean lastMuted = false;

    private final BroadcastReceiver audioReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context ctx, Intent intent) {
            if (!running || intent == null) return;
            String action = intent.getAction();
            if (AudioManager.ACTION_AUDIO_BECOMING_NOISY.equals(action)) {
                Log.i(TAG, "SFOS_AUDIO_OUT=becoming_noisy");
            } else {
                notifyVolumeIfChanged();
            }
        }
    };

    public SailfishAudioBridge(Context ctx) {
        this.context = ctx.getApplicationContext();
        this.audioManager = context.getSystemService(AudioManager.class);
        this.focusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                        .build())
                .setAcceptsDelayedFocusGain(true)
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(this::onFocusChange)
                .build();
        start();
    }

    public void start() {
        synchronized (lifecycleLock) {
            if (running) return;
            running = true;

            try {
                FileDescriptor[] pipe = Os.pipe();
                wakeReadFd = pipe[0];
                wakeWriteFd = pipe[1];
                int rFlags = Os.fcntlInt(wakeReadFd, OsConstants.F_GETFL, 0);
                Os.fcntlInt(wakeReadFd, OsConstants.F_SETFL, rFlags | OsConstants.O_NONBLOCK);
                int wFlags = Os.fcntlInt(wakeWriteFd, OsConstants.F_GETFL, 0);
                Os.fcntlInt(wakeWriteFd, OsConstants.F_SETFL, wFlags | OsConstants.O_NONBLOCK);
            } catch (Throwable t) {
                Log.w(TAG, "Wake pipe creation failed: " + t.getMessage());
                wakeReadFd = null;
                wakeWriteFd = null;
            }

            IntentFilter filter = new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY);
            filter.addAction(ACTION_VOLUME_CHANGED);
            filter.addAction(ACTION_STREAM_MUTE_CHANGED);
            try {
                if (Build.VERSION.SDK_INT >= 33) {
                    context.registerReceiver(audioReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
                } else {
                    context.registerReceiver(audioReceiver, filter);
                }
                receiverRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "Audio receiver registration failed: " + t.getMessage());
            }

            playbackThread = new Thread(this::playbackLoop, "SfosAudioOut");
            captureThread = new Thread(this::captureLoop, "SfosAudioIn");
            playbackThread.setDaemon(true);
            captureThread.setDaemon(true);
            playbackThread.start();
            captureThread.start();
        }
    }

    public void stop() {
        close();
    }

    public void setResumed(boolean r) {
        boolean prev;
        synchronized (stateLock) {
            prev = this.resumed;
            this.resumed = r;
            stateLock.notifyAll();
        }
        if (prev != r) {
            wakePlaybackIo();
        }
    }

    public void setBackgroundPlaybackAllowed(boolean allowed) {
        boolean prev;
        synchronized (stateLock) {
            prev = this.allowBackgroundPlayback;
            this.allowBackgroundPlayback = allowed;
            stateLock.notifyAll();
        }
        if (prev != allowed) {
            wakePlaybackIo();
        }
    }

    private void wakePlaybackIo() {
        FileDescriptor wfd = wakeWriteFd;
        if (wfd != null && wfd.valid()) {
            try {
                Os.write(wfd, new byte[]{1}, 0, 1);
            } catch (Throwable ignored) {}
        }
        if (openingOutFifo) {
            // Unblock a thread parked in kernel fifo_open(O_RDONLY) with 0 writers by briefly
            // opening and immediately closing a non-blocking dummy writer fd.
            FileDescriptor dummy = null;
            try {
                dummy = Os.open(OUT_FIFO, OsConstants.O_WRONLY | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW, 0);
            } catch (Throwable ignored) {
            } finally {
                if (dummy != null) {
                    try { Os.close(dummy); } catch (Throwable ignored) {}
                }
            }
        }
    }

    private void drainWakePipe() {
        FileDescriptor rfd = wakeReadFd;
        if (rfd == null || !rfd.valid()) return;
        byte[] scratch = new byte[32];
        while (true) {
            try {
                int n = Os.read(rfd, scratch, 0, scratch.length);
                if (n <= 0) break;
            } catch (Throwable e) {
                break;
            }
        }
    }

    public void setVolumeListener(VolumeListener listener) {
        this.volumeListener = listener;
        if (listener != null) {
            lastVolPct = -1;
            notifyVolumeIfChanged();
        }
    }

    public int getMediaVolumePercent() {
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

    public boolean isMediaMuted() {
        if (audioManager == null) return false;
        try {
            return audioManager.isStreamMute(AudioManager.STREAM_MUSIC)
                    || audioManager.getStreamVolume(AudioManager.STREAM_MUSIC) == 0;
        } catch (Throwable ignored) {
            return false;
        }
    }

    public void setMediaVolumePercent(int pct, boolean muted) {
        if (audioManager == null) return;
        try {
            int max = audioManager.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
            if (max <= 0) return;
            if (muted) {
                audioManager.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_MUTE, 0);
            } else {
                if (audioManager.isStreamMute(AudioManager.STREAM_MUSIC)) {
                    audioManager.adjustStreamVolume(AudioManager.STREAM_MUSIC, AudioManager.ADJUST_UNMUTE, 0);
                }
                int target = Math.max(0, Math.min(max, Math.round(Math.max(0, Math.min(100, pct)) * max / 100f)));
                if (audioManager.getStreamVolume(AudioManager.STREAM_MUSIC) != target) {
                    audioManager.setStreamVolume(AudioManager.STREAM_MUSIC, target, 0);
                }
            }
            notifyVolumeIfChanged();
        } catch (Throwable t) {
            Log.w(TAG, "setMediaVolumePercent failed: " + t.getMessage());
        }
    }

    private void notifyVolumeIfChanged() {
        VolumeListener vl = volumeListener;
        if (vl == null) return;
        int pct = getMediaVolumePercent();
        boolean muted = isMediaMuted();
        if (pct != lastVolPct || muted != lastMuted) {
            lastVolPct = pct;
            lastMuted = muted;
            try { vl.onAndroidVolumeChanged(pct, muted); } catch (Throwable ignored) {}
        }
    }

    private void onFocusChange(int change) {
        switch (change) {
            case AudioManager.AUDIOFOCUS_GAIN:
                focused = true;
                pausedByFocus = false;
                focusGain = 1.0f;
                break;
            case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK:
                focused = true;
                pausedByFocus = false;
                focusGain = 0.25f;
                break;
            case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT:
                focused = false;
                pausedByFocus = true;
                focusGain = 0.0f;
                break;
            case AudioManager.AUDIOFOCUS_LOSS:
            default:
                focused = false;
                pausedByFocus = false;
                focusGain = 0.0f;
                break;
        }
    }

    private boolean isPlaybackAllowed() {
        return resumed || allowBackgroundPlayback;
    }

    private static boolean hasAudibleSignal(byte[] buf, int len) {
        for (int i = 0; i + 1 < len; i += 2) {
            int sample = (short) ((buf[i] & 0xFF) | ((buf[i + 1] & 0xFF) << 8));
            if (sample > NOISE_FLOOR_ABS || sample < -NOISE_FLOOR_ABS) {
                return true;
            }
        }
        return false;
    }

    private static boolean isFifoPath(String path) {
        try {
            StructStat st = Os.lstat(path);
            return OsConstants.S_ISFIFO(st.st_mode);
        } catch (ErrnoException e) {
            return false;
        }
    }

    private AudioTrack createTrack() {
        int minBuf = AudioTrack.getMinBufferSize(
                SAMPLE_RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        // 80ms ring buffer @ 48kHz stereo S16LE (15360B) prevents underruns while staying responsive.
        int bufSize = Math.max(minBuf * 2, 15360);
        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build();
        AudioFormat fmt = new AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(SAMPLE_RATE)
                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                .build();
        try {
            return new AudioTrack.Builder()
                    .setAudioAttributes(attrs)
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(bufSize)
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                    .build();
        } catch (Throwable ignored) {
            return new AudioTrack.Builder()
                    .setAudioAttributes(attrs)
                    .setAudioFormat(fmt)
                    .setBufferSizeInBytes(Math.max(minBuf * 3, 24576))
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .build();
        }
    }

    private static void releaseTrack(AudioTrack track) {
        if (track == null) return;
        try { track.pause(); } catch (Throwable ignored) {}
        try { track.flush(); } catch (Throwable ignored) {}
        try { track.stop(); } catch (Throwable ignored) {}
        try { track.release(); } catch (Throwable ignored) {}
    }

    private void playbackLoop() {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
        } catch (Throwable ignored) {}

        FileDescriptor fd = null;
        AudioTrack track = null;
        boolean focusHeld = false;
        boolean loggedConnected = false;
        float appliedGain = -1f;
        byte[] buf = new byte[3840]; // 20ms @ 48kHz stereo S16LE
        int used = 0;
        long lastSound = 0L;
        long retryTrackAt = 0L;
        long silentNextWake = 0L;

        StructPollfd fifoPfd = new StructPollfd();
        StructPollfd wakePfd = new StructPollfd();
        FileDescriptor rWake = wakeReadFd;
        StructPollfd[] pfds = (rWake != null)
                ? new StructPollfd[]{fifoPfd, wakePfd}
                : new StructPollfd[]{fifoPfd};
        if (rWake != null) {
            wakePfd.fd = rWake;
            wakePfd.events = (short) OsConstants.POLLIN;
        }

        while (running) {
            try {
                if (!isPlaybackAllowed()) {
                    if (track != null) {
                        releaseTrack(track);
                        track = null;
                        appliedGain = -1f;
                    }
                    if (focusHeld && audioManager != null) {
                        try { audioManager.abandonAudioFocusRequest(focusRequest); } catch (Throwable ignored) {}
                        focusHeld = false;
                        focused = false;
                        pausedByFocus = false;
                    }
                    if (fd != null) {
                        try { Os.close(fd); } catch (Throwable ignored) {}
                        fd = null;
                    }
                    used = 0;
                    loggedConnected = false;
                    synchronized (stateLock) {
                        while (running && !isPlaybackAllowed()) {
                            stateLock.wait();
                        }
                    }
                    drainWakePipe();
                    continue;
                }

                if (fd == null) {
                    if (!isFifoPath(OUT_FIFO)) {
                        synchronized (stateLock) {
                            if (running && isPlaybackAllowed()) {
                                stateLock.wait(1500L);
                            }
                        }
                        continue;
                    }
                    // Blocking O_RDONLY open: kernel suspends this thread with 0% CPU and 0 wakeups
                    // until a container writer opens audio_out.pcm (or wakePlaybackIo() opens a dummy writer).
                    openingOutFifo = true;
                    try {
                        fd = Os.open(OUT_FIFO, OsConstants.O_RDONLY | OsConstants.O_NOFOLLOW, 0);
                    } finally {
                        openingOutFifo = false;
                    }
                    if (!running || !isPlaybackAllowed()) {
                        try { Os.close(fd); } catch (Throwable ignored) {}
                        fd = null;
                        continue;
                    }
                    StructStat st = Os.fstat(fd);
                    if (!OsConstants.S_ISFIFO(st.st_mode)) {
                        Os.close(fd);
                        fd = null;
                        synchronized (stateLock) {
                            if (running) stateLock.wait(2000L);
                        }
                        continue;
                    }
                    fifoPfd.fd = fd;
                    fifoPfd.events = (short) OsConstants.POLLIN;
                    used = 0;
                    silentNextWake = 0L;
                    loggedConnected = false;
                }

                // When track or audio focus is warm, poll with 500ms timeout so IDLE_RELEASE_MS
                // cleans up after 2.5s of silence; once released, block indefinitely (-1) at 0% CPU.
                int pollTimeoutMs = (track != null || focusHeld) ? 500 : -1;
                fifoPfd.revents = 0;
                wakePfd.revents = 0;
                int pr;
                try {
                    pr = Os.poll(pfds, pollTimeoutMs);
                } catch (ErrnoException e) {
                    if (e.errno == OsConstants.EINTR) continue;
                    throw e;
                }

                if (rWake != null && (wakePfd.revents & OsConstants.POLLIN) != 0) {
                    drainWakePipe();
                    if (!running || !isPlaybackAllowed()) continue;
                }

                int n = 0;
                if (pr > 0) {
                    if ((fifoPfd.revents & OsConstants.POLLIN) != 0) {
                        try {
                            n = Os.read(fd, buf, used, buf.length - used);
                        } catch (ErrnoException e) {
                            if (e.errno != OsConstants.EAGAIN && e.errno != OsConstants.EINTR) throw e;
                            n = 0;
                        }
                        if (n == 0) {
                            // All writers closed FIFO; close fd and loop back to blocking O_RDONLY open.
                            Os.close(fd);
                            fd = null;
                            used = 0;
                            loggedConnected = false;
                            continue;
                        }
                        if (!loggedConnected) {
                            loggedConnected = true;
                            Log.i(TAG, "SFOS_AUDIO_OUT=connected (" + OUT_FIFO + ")");
                        }
                    } else if ((fifoPfd.revents & (OsConstants.POLLHUP | OsConstants.POLLERR | OsConstants.POLLNVAL)) != 0) {
                        Os.close(fd);
                        fd = null;
                        used = 0;
                        loggedConnected = false;
                        continue;
                    }
                }

                used += n;
                int len = used & ~3;
                long now = SystemClock.elapsedRealtime();
                boolean allowed = isPlaybackAllowed();
                boolean hasSound = len > 0 && hasAudibleSignal(buf, len);
                if (hasSound && allowed) lastSound = now;

                if (!allowed || (now - lastSound > IDLE_RELEASE_MS)) {
                    if (track != null) {
                        releaseTrack(track);
                        track = null;
                        appliedGain = -1f;
                    }
                    if (focusHeld && audioManager != null) {
                        audioManager.abandonAudioFocusRequest(focusRequest);
                        focusHeld = false;
                        focused = false;
                        pausedByFocus = false;
                    }
                }

                if (allowed && hasSound && !focusHeld && audioManager != null) {
                    focusHeld = true;
                    focusGain = 1.0f;
                    int res = audioManager.requestAudioFocus(focusRequest);
                    focused = (res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED);
                    pausedByFocus = (res == AudioManager.AUDIOFOCUS_REQUEST_DELAYED);
                    Log.i(TAG, "SFOS_AUDIO_OUT active focus=" + focused + " res=" + res);
                }

                if (len > 0 && allowed && focusHeld && focused && now >= retryTrackAt && (track != null || hasSound)) {
                    silentNextWake = 0L;
                    if (track == null) {
                        track = createTrack();
                        appliedGain = focusGain;
                        track.setVolume(appliedGain);
                        track.play();
                    } else {
                        if (track.getPlayState() != AudioTrack.PLAYSTATE_PLAYING) {
                            track.play();
                        }
                        float g = focusGain;
                        if (Math.abs(g - appliedGain) > 0.01f) {
                            track.setVolume(g);
                            appliedGain = g;
                        }
                    }
                    int off = 0;
                    boolean failed = false;
                    while (off < len && running) {
                        int w = track.write(buf, off, len - off, AudioTrack.WRITE_BLOCKING);
                        if (w <= 0) {
                            Log.w(TAG, "AudioTrack write error=" + w + "; recreating after route settle");
                            releaseTrack(track);
                            track = null;
                            appliedGain = -1f;
                            retryTrackAt = now + 250L;
                            failed = true;
                            break;
                        }
                        off += w;
                    }
                    if (failed) {
                        used -= len;
                        if (used > 0) System.arraycopy(buf, len, buf, 0, used);
                        continue;
                    }
                } else {
                    if (track != null && !focused) {
                        if (pausedByFocus) {
                            try {
                                if (track.getPlayState() == AudioTrack.PLAYSTATE_PLAYING) track.pause();
                            } catch (Throwable ignored) {}
                        } else {
                            releaseTrack(track);
                            track = null;
                            appliedGain = -1f;
                        }
                    }
                    if (len > 0) {
                        // Drift-free real-time drain pacing so PulseAudio module-pipe-sink never spins CPU.
                        long blockMs = Math.max(4L, len / BYTES_PER_MS_OUT);
                        if (silentNextWake == 0L || silentNextWake < now - 100L) {
                            silentNextWake = now + blockMs;
                        } else {
                            silentNextWake += blockMs;
                        }
                        long sleepMs = silentNextWake - SystemClock.elapsedRealtime();
                        if (sleepMs > 0) Thread.sleep(Math.min(sleepMs, 40L));
                    }
                }

                used -= len;
                if (used > 0) System.arraycopy(buf, len, buf, 0, used);
            } catch (InterruptedException e) {
                break;
            } catch (Throwable t) {
                if (running) Log.w(TAG, "Playback loop retry: " + t.getMessage());
                if (fd != null) {
                    try { Os.close(fd); } catch (Throwable ignored) {}
                    fd = null;
                }
                releaseTrack(track);
                track = null;
                appliedGain = -1f;
                used = 0;
                loggedConnected = false;
                try {
                    synchronized (stateLock) {
                        if (running) stateLock.wait(500L);
                    }
                } catch (InterruptedException ie) {
                    break;
                }
            }
        }

        releaseTrack(track);
        if (focusHeld && audioManager != null) {
            try { audioManager.abandonAudioFocusRequest(focusRequest); } catch (Throwable ignored) {}
        }
        if (fd != null) {
            try { Os.close(fd); } catch (Throwable ignored) {}
        }
    }

    private void captureLoop() {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
        } catch (Throwable ignored) {}

        FileDescriptor fd = null;
        AudioRecord rec = null;
        byte[] buf = new byte[1920]; // 20ms @ 48kHz mono S16LE
        StructPollfd wpfd = new StructPollfd();
        StructPollfd[] wpfds = new StructPollfd[]{wpfd};

        while (running) {
            try {
                if (!resumed || context.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                        != PackageManager.PERMISSION_GRANTED) {
                    if (rec != null) {
                        try { rec.stop(); } catch (Throwable ignored) {}
                        rec.release();
                        rec = null;
                    }
                    if (fd != null) {
                        try { Os.close(fd); } catch (Throwable ignored) {}
                        fd = null;
                    }
                    synchronized (stateLock) {
                        while (running && (!resumed || context.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                                != PackageManager.PERMISSION_GRANTED)) {
                            stateLock.wait(resumed ? 1500L : 0L);
                        }
                    }
                    continue;
                }
                if (fd == null) {
                    if (!isFifoPath(IN_FIFO)) {
                        synchronized (stateLock) {
                            if (running && resumed) stateLock.wait(1500L);
                        }
                        continue;
                    }
                    // O_WRONLY | O_NONBLOCK succeeds ONLY when PulseAudio reader has opened audio_in.pcm.
                    try {
                        fd = Os.open(IN_FIFO, OsConstants.O_WRONLY | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW, 0);
                    } catch (ErrnoException e) {
                        if (e.errno == OsConstants.ENXIO) {
                            synchronized (stateLock) {
                                if (running && resumed) stateLock.wait(400L);
                            }
                            continue;
                        }
                        throw e;
                    }
                    StructStat st = Os.fstat(fd);
                    if (!OsConstants.S_ISFIFO(st.st_mode)) {
                        Os.close(fd);
                        fd = null;
                        synchronized (stateLock) {
                            if (running && resumed) stateLock.wait(2000L);
                        }
                        continue;
                    }
                    wpfd.fd = fd;
                    wpfd.events = (short) OsConstants.POLLOUT;

                    int minBuf = AudioRecord.getMinBufferSize(
                            SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
                    rec = new AudioRecord(MediaRecorder.AudioSource.MIC,
                            SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO,
                            AudioFormat.ENCODING_PCM_16BIT, Math.max(minBuf * 2, 12288));
                    if (rec.getState() != AudioRecord.STATE_INITIALIZED) {
                        rec.release();
                        rec = null;
                        Os.close(fd);
                        fd = null;
                        synchronized (stateLock) {
                            if (running && resumed) stateLock.wait(1000L);
                        }
                        continue;
                    }
                    rec.startRecording();
                    Log.i(TAG, "SFOS_AUDIO_IN=recording");
                }

                int r = rec.read(buf, 0, buf.length);
                if (r > 0) {
                    int off = 0;
                    long deadline = SystemClock.elapsedRealtime() + 40L;
                    while (off < r && running) {
                        try {
                            int w = Os.write(fd, buf, off, r - off);
                            if (w > 0) {
                                off += w;
                            } else {
                                break;
                            }
                        } catch (ErrnoException e) {
                            if (e.errno == OsConstants.EPIPE) {
                                try { rec.stop(); } catch (Throwable ignored) {}
                                rec.release();
                                rec = null;
                                Os.close(fd);
                                fd = null;
                                break;
                            } else if (e.errno == OsConstants.EAGAIN) {
                                long rem = deadline - SystemClock.elapsedRealtime();
                                if (rem <= 0) break; // drop frame rather than overflowing AudioRecord
                                Os.poll(wpfds, (int) rem);
                            } else if (e.errno != OsConstants.EINTR) {
                                throw e;
                            }
                        }
                    }
                }
            } catch (InterruptedException e) {
                break;
            } catch (Throwable t) {
                if (rec != null) {
                    try { rec.stop(); } catch (Throwable ignored) {}
                    rec.release();
                    rec = null;
                }
                if (fd != null) {
                    try { Os.close(fd); } catch (Throwable ignored) {}
                    fd = null;
                }
                try {
                    synchronized (stateLock) {
                        if (running) stateLock.wait(500L);
                    }
                } catch (InterruptedException ie) {
                    break;
                }
            }
        }
        if (rec != null) {
            try { rec.stop(); } catch (Throwable ignored) {}
            rec.release();
        }
        if (fd != null) {
            try { Os.close(fd); } catch (Throwable ignored) {}
        }
    }

    @Override
    public void close() {
        synchronized (lifecycleLock) {
            if (!running) return;
            running = false;
            synchronized (stateLock) {
                stateLock.notifyAll();
            }
            wakePlaybackIo();
            if (receiverRegistered) {
                try { context.unregisterReceiver(audioReceiver); } catch (Throwable ignored) {}
                receiverRegistered = false;
            }
            if (playbackThread != null) {
                playbackThread.interrupt();
                playbackThread = null;
            }
            if (captureThread != null) {
                captureThread.interrupt();
                captureThread = null;
            }
            if (wakeWriteFd != null) {
                try { Os.close(wakeWriteFd); } catch (Throwable ignored) {}
                wakeWriteFd = null;
            }
            if (wakeReadFd != null) {
                try { Os.close(wakeReadFd); } catch (Throwable ignored) {}
                wakeReadFd = null;
            }
        }
    }
}
