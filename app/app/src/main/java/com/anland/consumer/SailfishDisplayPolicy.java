package com.anland.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Insets;
import android.graphics.Point;
import android.graphics.Rect;
import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;
import android.view.DisplayCutout;
import android.view.RoundedCorner;
import android.view.View;
import android.view.WindowInsets;

import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Display cutout, rounded-corner, safe-area framing, edge-back Switcher gesture,
 * native Lipstick FPS overlay, auto-rotation, haptics, brightness sync, and clipboard
 * sync policy for Sailfish OS over Anland V3.
 *
 * Modes:
 *  - fullscreen_cutout: full edge-to-edge OLED canvas; injects real DisplayCutout &
 *    RoundedCorner matrices into Sailfish Silica dconf (/desktop/sailfish/silica/cutouts
 *    and /desktop/sailfish/silica/rounded_corners).
 *  - avoid_top: black bezel below top cutout/status bar; suppresses top cutout/corners.
 *  - avoid_bottom: black bezel above gesture bar/bottom corners.
 *  - avoid_both: clean sharp-corner rectangle avoiding both top cutout and bottom bar.
 *  - square_corners (optional modifier): insets active edges by corner radius so
 *    no pixel is ever clipped by curved screen corners.
 */
public final class SailfishDisplayPolicy {
    private static final String TAG = "SfosDisplay";
    public static final String PREFS_NAME = "anland_settings";
    public static final String BRIDGE_DIR = "/data/local/Droidspaces/Bridge";
    public static final String GEOMETRY_FILE = BRIDGE_DIR + "/display_geometry.env";

    public static final String KEY_DISPLAY_MODE = "sfos_display_mode";
    public static final String KEY_SQUARE_CORNERS = "sfos_square_corners";
    public static final String KEY_SYNC_CUTOUT_DCONF = "sfos_sync_cutout_dconf";
    public static final String KEY_BLOCK_BACK_GESTURE = "sfos_block_back_gesture";
    public static final String KEY_GESTURE_EXCLUSION_PCT = "sfos_gesture_exclusion_pct";
    public static final String KEY_EDGE_BACK_TO_SWITCHER = "sfos_edge_back_to_switcher";
    public static final String KEY_FPS_OVERLAY = "sfos_fps_overlay";
    public static final String KEY_AUTO_ROTATE = "sfos_auto_rotate";
    public static final String KEY_HAPTICS_ENABLED = "sfos_haptics_enabled";
    public static final String KEY_BRIGHTNESS_SYNC = "sfos_brightness_sync";
    public static final String KEY_CLIPBOARD_SYNC = "sfos_clipboard_sync";

    public static final String MODE_FULLSCREEN_CUTOUT = "fullscreen_cutout";
    public static final String MODE_AVOID_TOP = "avoid_top";
    public static final String MODE_AVOID_BOTTOM = "avoid_bottom";
    public static final String MODE_AVOID_BOTH = "avoid_both";

    public static final int DEFAULT_GESTURE_EXCLUSION_PCT = 80;
    public static final int MIN_GESTURE_EXCLUSION_PCT = 0;
    public static final int MAX_GESTURE_EXCLUSION_PCT = 100;

    /** Linux evdev keycodes recognized by sfos-anland-bridge to trigger Sailfish Switcher. */
    public static final int EVDEV_KEY_SWITCHER_LEFT = 172;  // KEY_HOMEPAGE
    public static final int EVDEV_KEY_SWITCHER_RIGHT = 204; // KEY_DASHBOARD

    private static final Object PUBLISH_LOCK = new Object();
    private static final AtomicReference<PendingPublish> PENDING_PUBLISH = new AtomicReference<>();
    private static final ExecutorService PUBLISH_EXEC = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SfosGeoPublish");
        t.setDaemon(true);
        return t;
    });

    private static final class PendingPublish {
        final Geometry geometry;
        final int refreshMhz;

        PendingPublish(Geometry geometry, int refreshMhz) {
            this.geometry = geometry;
            this.refreshMhz = refreshMhz;
        }
    }

    public final String mode;
    public final boolean squareCorners;
    public final boolean syncCutoutDconf;
    public final boolean blockBackGesture;
    public final int gestureExclusionPct;
    public final boolean edgeBackToSwitcher;
    public final boolean fpsOverlay;
    public final boolean autoRotate;
    public final boolean hapticsEnabled;
    public final boolean brightnessSync;
    public final boolean clipboardSync;

    public SailfishDisplayPolicy(String mode, boolean squareCorners,
                                 boolean syncCutoutDconf, boolean blockBackGesture,
                                 int gestureExclusionPct) {
        this(mode, squareCorners, syncCutoutDconf, blockBackGesture,
                gestureExclusionPct, true, false, true, true, true, true);
    }

    public SailfishDisplayPolicy(String mode, boolean squareCorners,
                                 boolean syncCutoutDconf, boolean blockBackGesture,
                                 int gestureExclusionPct, boolean edgeBackToSwitcher,
                                 boolean fpsOverlay, boolean autoRotate,
                                 boolean hapticsEnabled) {
        this(mode, squareCorners, syncCutoutDconf, blockBackGesture,
                gestureExclusionPct, edgeBackToSwitcher, fpsOverlay,
                autoRotate, hapticsEnabled, true, true);
    }

    public SailfishDisplayPolicy(String mode, boolean squareCorners,
                                 boolean syncCutoutDconf, boolean blockBackGesture,
                                 int gestureExclusionPct, boolean edgeBackToSwitcher,
                                 boolean fpsOverlay, boolean autoRotate,
                                 boolean hapticsEnabled, boolean brightnessSync,
                                 boolean clipboardSync) {
        this.mode = isValidMode(mode) ? mode : MODE_FULLSCREEN_CUTOUT;
        this.squareCorners = squareCorners;
        this.syncCutoutDconf = syncCutoutDconf;
        this.blockBackGesture = blockBackGesture;
        this.gestureExclusionPct = Math.max(MIN_GESTURE_EXCLUSION_PCT,
                Math.min(MAX_GESTURE_EXCLUSION_PCT, gestureExclusionPct));
        this.edgeBackToSwitcher = edgeBackToSwitcher;
        this.fpsOverlay = fpsOverlay;
        this.autoRotate = autoRotate;
        this.hapticsEnabled = hapticsEnabled;
        this.brightnessSync = brightnessSync;
        this.clipboardSync = clipboardSync;
    }

    private static boolean isValidMode(String m) {
        return MODE_FULLSCREEN_CUTOUT.equals(m)
                || MODE_AVOID_TOP.equals(m)
                || MODE_AVOID_BOTTOM.equals(m)
                || MODE_AVOID_BOTH.equals(m);
    }

    public static String modeFromAvoidFlags(boolean fullscreen, boolean avoidTop, boolean avoidBottom) {
        if (!fullscreen || (avoidTop && avoidBottom)) {
            return MODE_AVOID_BOTH;
        }
        if (avoidTop) {
            return MODE_AVOID_TOP;
        }
        if (avoidBottom) {
            return MODE_AVOID_BOTTOM;
        }
        return MODE_FULLSCREEN_CUTOUT;
    }

    public static SailfishDisplayPolicy load(Context ctx) {
        SharedPreferences p = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        return new SailfishDisplayPolicy(
                p.getString(KEY_DISPLAY_MODE, MODE_FULLSCREEN_CUTOUT),
                p.getBoolean(KEY_SQUARE_CORNERS, false),
                p.getBoolean(KEY_SYNC_CUTOUT_DCONF, true),
                p.getBoolean(KEY_BLOCK_BACK_GESTURE, true),
                p.getInt(KEY_GESTURE_EXCLUSION_PCT, DEFAULT_GESTURE_EXCLUSION_PCT),
                p.getBoolean(KEY_EDGE_BACK_TO_SWITCHER, true),
                p.getBoolean(KEY_FPS_OVERLAY, false),
                p.getBoolean(KEY_AUTO_ROTATE, true),
                p.getBoolean(KEY_HAPTICS_ENABLED, true),
                p.getBoolean(KEY_BRIGHTNESS_SYNC, true),
                p.getBoolean(KEY_CLIPBOARD_SYNC, true));
    }

    /** Persists preferences asynchronously off the UI thread (.apply()) to avoid fsync ANRs. */
    public boolean save(Context ctx) {
        if (ctx == null) return false;
        ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putString(KEY_DISPLAY_MODE, mode)
                .putBoolean(KEY_SQUARE_CORNERS, squareCorners)
                .putBoolean(KEY_SYNC_CUTOUT_DCONF, syncCutoutDconf)
                .putBoolean(KEY_BLOCK_BACK_GESTURE, blockBackGesture)
                .putInt(KEY_GESTURE_EXCLUSION_PCT, gestureExclusionPct)
                .putBoolean(KEY_EDGE_BACK_TO_SWITCHER, edgeBackToSwitcher)
                .putBoolean(KEY_FPS_OVERLAY, fpsOverlay)
                .putBoolean(KEY_AUTO_ROTATE, autoRotate)
                .putBoolean(KEY_HAPTICS_ENABLED, hapticsEnabled)
                .putBoolean(KEY_BRIGHTNESS_SYNC, brightnessSync)
                .putBoolean(KEY_CLIPBOARD_SYNC, clipboardSync)
                .apply();
        return true;
    }

    public static boolean isFpsOverlayEnabled(Context ctx) {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_FPS_OVERLAY, false);
    }

    public static boolean isAutoRotateEnabled(Context ctx) {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_AUTO_ROTATE, true);
    }

    public static boolean isHapticsEnabled(Context ctx) {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_HAPTICS_ENABLED, true);
    }

    public static boolean isBrightnessSyncEnabled(Context ctx) {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_BRIGHTNESS_SYNC, true);
    }

    public static boolean isClipboardSyncEnabled(Context ctx) {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_CLIPBOARD_SYNC, true);
    }

    public boolean avoidTop() {
        return MODE_AVOID_TOP.equals(mode) || MODE_AVOID_BOTH.equals(mode);
    }

    public boolean avoidBottom() {
        return MODE_AVOID_BOTTOM.equals(mode) || MODE_AVOID_BOTH.equals(mode);
    }

    public boolean isFullscreenEdgeToEdge() {
        return MODE_FULLSCREEN_CUTOUT.equals(mode);
    }

    /**
     * Returns true if an Android edge-back gesture at vertical coordinate {@code touchY}
     * (in pixels within a window of height {@code screenHeight}) falls inside the configured
     * Sailfish exclusion zone and should be intercepted as Sailfish Switcher instead of exiting.
     *
     * Pass {@code touchY < 0} when the OEM back callback does not report touch coordinates.
     */
    public boolean shouldInterceptBackAtY(float touchY, int screenHeight) {
        if (!blockBackGesture || gestureExclusionPct <= 0 || screenHeight <= 0) {
            return false;
        }
        if (gestureExclusionPct >= 100) {
            return true;
        }
        if (touchY < 0f) {
            return gestureExclusionPct >= 50;
        }
        float margin = (100 - gestureExclusionPct) / 200f;
        float yStart = screenHeight * margin;
        float yEnd = screenHeight * (1f - margin);
        return touchY >= yStart && touchY <= yEnd;
    }

    /**
     * Triggers Sailfish Lipstick's Home Switcher via sfos-anland-bridge's synthetic edge-swipe.
     * Returns true if the event was dispatched over Anland.
     */
    public static boolean triggerSwitcher(Native nativeHandle) {
        return triggerSwitcher(nativeHandle, false);
    }

    /**
     * Triggers Sailfish Lipstick's Home Switcher from either the left or right screen edge.
     */
    public static boolean triggerSwitcher(Native nativeHandle, boolean fromRightEdge) {
        if (nativeHandle == null) return false;
        int key = fromRightEdge ? EVDEV_KEY_SWITCHER_RIGHT : EVDEV_KEY_SWITCHER_LEFT;
        nativeHandle.sendKey(0, key); // INPUT_ACTION_DOWN
        nativeHandle.sendKey(1, key); // INPUT_ACTION_UP
        Log.i(TAG, "SFOS_BACK_SWITCHER edge=" + (fromRightEdge ? "right" : "left"));
        return true;
    }

    public static final class Geometry {
        public final int left, top, right, bottom;
        public final int viewportW, viewportH;
        public final String cutoutsDconf;        // "[[x, y, w, h], ...]" or ""
        public final String roundedCornersDconf; // "[[cx, cy, r], ...]" or ""
        public final double pixelRatio;
        public final String sizeCategory;        // "medium" (phone) or "large" (tablet)
        public final String mode;
        public final boolean fpsOverlay;
        public final boolean autoRotate;
        public final boolean hapticsEnabled;

        Geometry(int left, int top, int right, int bottom,
                 int viewportW, int viewportH,
                 String cutoutsDconf, String roundedCornersDconf,
                 double pixelRatio, String sizeCategory, String mode,
                 boolean fpsOverlay, boolean autoRotate, boolean hapticsEnabled) {
            this.left = left;
            this.top = top;
            this.right = right;
            this.bottom = bottom;
            // Canonicalize Sailfish physical viewport dimensions to natural portrait
            // (width = min(w, h), height = max(w, h)) so Lipstick never restarts on rotation.
            this.viewportW = Math.min(viewportW, viewportH);
            this.viewportH = Math.max(viewportW, viewportH);
            this.cutoutsDconf = cutoutsDconf;
            this.roundedCornersDconf = roundedCornersDconf;
            this.pixelRatio = pixelRatio;
            this.sizeCategory = sizeCategory;
            this.mode = mode;
            this.fpsOverlay = fpsOverlay;
            this.autoRotate = autoRotate;
            this.hapticsEnabled = hapticsEnabled;
        }

        public String signature() {
            return left + "," + top + "," + right + "," + bottom + "|"
                    + viewportW + "x" + viewportH + "|"
                    + cutoutsDconf + "|" + roundedCornersDconf + "|"
                    + String.format(Locale.ROOT, "%.2f", pixelRatio) + "|"
                    + sizeCategory + "|" + mode
                    + "|fps=" + (fpsOverlay ? 1 : 0)
                    + "|rot=" + (autoRotate ? 1 : 0)
                    + "|hap=" + (hapticsEnabled ? 1 : 0);
        }
    }

    public Geometry compute(WindowInsets insets, int rootW, int rootH) {
        return compute(insets, rootW, rootH, null, null);
    }

    /**
     * Computes safe-area margins, natural-portrait Sailfish viewport dimensions, and
     * cutout/corner dconf matrices intersected against the actual window bounds on screen.
     */
    public Geometry compute(WindowInsets insets, int rootW, int rootH,
                            Rect windowBoundsOnDisplay, Rect displayBounds) {
        if (insets == null || rootW <= 0 || rootH <= 0) {
            int safeW = Math.max(0, rootW);
            int safeH = Math.max(0, rootH);
            int natW = Math.min(safeW, safeH);
            int natH = Math.max(safeW, safeH);
            double r = computePixelRatio(natW, natH);
            return new Geometry(0, 0, 0, 0, natW, natH,
                    "", "", r, computeSizeCategory(natW, natH, r), mode,
                    fpsOverlay, autoRotate, hapticsEnabled);
        }

        Rect winRect = (windowBoundsOnDisplay != null && !windowBoundsOnDisplay.isEmpty())
                ? new Rect(windowBoundsOnDisplay)
                : new Rect(0, 0, rootW, rootH);
        Rect dispRect = (displayBounds != null && !displayBounds.isEmpty())
                ? new Rect(displayBounds)
                : new Rect(winRect);

        // Verify which window edges actually touch physical display edges (excludes split-screen dividers).
        boolean winAtLeft = winRect.left <= dispRect.left + 2;
        boolean winAtTop = winRect.top <= dispRect.top + 2;
        boolean winAtRight = winRect.right >= dispRect.right - 2;
        boolean winAtBottom = winRect.bottom >= dispRect.bottom - 2;

        Insets sysBars = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars());
        Insets cutoutInsets = insets.getInsetsIgnoringVisibility(WindowInsets.Type.displayCutout());
        Insets gestures = insets.getInsetsIgnoringVisibility(WindowInsets.Type.mandatorySystemGestures());

        int rTL = 0, rTR = 0, rBL = 0, rBR = 0;
        if (Build.VERSION.SDK_INT >= 31) {
            rTL = (winAtLeft && winAtTop) ? cornerRadius(insets, RoundedCorner.POSITION_TOP_LEFT) : 0;
            rTR = (winAtRight && winAtTop) ? cornerRadius(insets, RoundedCorner.POSITION_TOP_RIGHT) : 0;
            rBL = (winAtLeft && winAtBottom) ? cornerRadius(insets, RoundedCorner.POSITION_BOTTOM_LEFT) : 0;
            rBR = (winAtRight && winAtBottom) ? cornerRadius(insets, RoundedCorner.POSITION_BOTTOM_RIGHT) : 0;
        }

        boolean isLandscapeWindow = rootW > rootH;

        int topAvoid = avoidTop() ? Math.max(sysBars.top, cutoutInsets.top) : 0;
        int topCorner = (!isLandscapeWindow && squareCorners) ? Math.max(rTL, rTR) : 0;
        int padTop = Math.max(topAvoid, topCorner);

        int botAvoid = avoidBottom()
                ? Math.max(Math.max(sysBars.bottom, cutoutInsets.bottom), gestures.bottom)
                : 0;
        int botCorner = (!isLandscapeWindow && squareCorners) ? Math.max(rBL, rBR) : 0;
        int padBottom = Math.max(botAvoid, botCorner);

        // Separate physical camera cutout insets (controlled by avoidTop) from landscape
        // 3-button navigation bar insets (controlled by avoidBottom), and apply corner insets
        // on left/right when the window itself is in landscape orientation.
        int leftNavOnly = Math.max(0, sysBars.left - cutoutInsets.left);
        int rightNavOnly = Math.max(0, sysBars.right - cutoutInsets.right);
        int leftAvoid = (avoidTop() ? cutoutInsets.left : 0) + (avoidBottom() ? leftNavOnly : 0);
        int rightAvoid = (avoidTop() ? cutoutInsets.right : 0) + (avoidBottom() ? rightNavOnly : 0);
        int leftCorner = (isLandscapeWindow && squareCorners) ? Math.max(rTL, rBL) : 0;
        int rightCorner = (isLandscapeWindow && squareCorners) ? Math.max(rTR, rBR) : 0;
        int padLeft = Math.max(leftAvoid, leftCorner);
        int padRight = Math.max(rightAvoid, rightCorner);

        // Keep viewport sane (even dimensions help Wayland/EGL/NEON stride alignment).
        padLeft = Math.max(0, Math.min(padLeft, rootW / 4)) & ~1;
        padRight = Math.max(0, Math.min(padRight, rootW / 4)) & ~1;
        padTop = Math.max(0, Math.min(padTop, rootH / 4)) & ~1;
        padBottom = Math.max(0, Math.min(padBottom, rootH / 4)) & ~1;

        Rect bounds = new Rect(padLeft, padTop, rootW - padRight, rootH - padBottom);
        Rect screenViewport = new Rect(
                winRect.left + bounds.left,
                winRect.top + bounds.top,
                winRect.left + bounds.right,
                winRect.top + bounds.bottom);

        int rawVpW = Math.max(2, bounds.width());
        int rawVpH = Math.max(2, bounds.height());
        int vpW = Math.min(rawVpW, rawVpH);
        int vpH = Math.max(rawVpW, rawVpH);

        String cutouts = "";
        String corners = "";

        if (syncCutoutDconf) {
            DisplayCutout dc = insets.getDisplayCutout();
            if (dc != null) {
                List<String> rects = new ArrayList<>();
                for (Rect rect : dc.getBoundingRects()) {
                    Rect clipped = new Rect(rect);
                    if (clipped.intersect(bounds) && clipped.width() > 0 && clipped.height() > 0) {
                        Rect onScreen = new Rect(
                                winRect.left + clipped.left,
                                winRect.top + clipped.top,
                                winRect.left + clipped.right,
                                winRect.top + clipped.bottom);
                        if (Rect.intersects(onScreen, dispRect)) {
                            rects.add("[" + (clipped.left - bounds.left) + ", "
                                    + (clipped.top - bounds.top) + ", "
                                    + clipped.width() + ", "
                                    + clipped.height() + "]");
                        }
                    }
                }
                if (!rects.isEmpty()) {
                    cutouts = "[" + String.join(", ", rects) + "]";
                }
            }

            if (Build.VERSION.SDK_INT >= 31) {
                int[] positions = {
                        RoundedCorner.POSITION_TOP_LEFT,
                        RoundedCorner.POSITION_TOP_RIGHT,
                        RoundedCorner.POSITION_BOTTOM_LEFT,
                        RoundedCorner.POSITION_BOTTOM_RIGHT
                };
                int[] radii = {rTL, rTR, rBL, rBR};
                boolean[] atPhysicalCorner = {
                        screenViewport.left <= dispRect.left + 2 && screenViewport.top <= dispRect.top + 2,
                        screenViewport.right >= dispRect.right - 2 && screenViewport.top <= dispRect.top + 2,
                        screenViewport.left <= dispRect.left + 2 && screenViewport.bottom >= dispRect.bottom - 2,
                        screenViewport.right >= dispRect.right - 2 && screenViewport.bottom >= dispRect.bottom - 2
                };
                List<String> list = new ArrayList<>();
                for (int i = 0; i < 4; i++) {
                    if (!atPhysicalCorner[i] || radii[i] <= 0) continue;
                    RoundedCorner rc = insets.getRoundedCorner(positions[i]);
                    if (rc == null) continue;
                    int r = radii[i];
                    Point center = rc.getCenter();
                    if (center != null) {
                        Rect cornerBox = new Rect(center.x - r, center.y - r, center.x + r, center.y + r);
                        if (!Rect.intersects(cornerBox, bounds)) continue;
                    }
                    int cx = (i == 1 || i == 3) ? -r : r;
                    int cy = (i == 2 || i == 3) ? -r : r;
                    list.add("[" + cx + ", " + cy + ", " + r + "]");
                }
                if (!list.isEmpty()) {
                    corners = "[" + String.join(", ", list) + "]";
                }
            }
        }

        double ratio = computePixelRatio(vpW, vpH);
        String sizeCat = computeSizeCategory(vpW, vpH, ratio);
        return new Geometry(padLeft, padTop, padRight, padBottom, vpW, vpH,
                cutouts, corners, ratio, sizeCat, mode,
                fpsOverlay, autoRotate, hapticsEnabled);
    }

    private static String computeSizeCategory(int w, int h, double ratio) {
        if (w <= 0 || h <= 0 || ratio <= 0) return "medium";
        double shortLogical = Math.min(w, h) / ratio;
        return shortLogical >= 700.0 ? "large" : "medium";
    }

    private static int cornerRadius(WindowInsets insets, int position) {
        if (Build.VERSION.SDK_INT < 31) return 0;
        RoundedCorner rc = insets.getRoundedCorner(position);
        return rc != null ? Math.max(0, rc.getRadius()) : 0;
    }

    private static double computePixelRatio(int w, int h) {
        if (w <= 0 || h <= 0) return 2.25;
        int shortSide = Math.min(w, h);
        int longSide = Math.max(w, h);
        double raw = Math.min(shortSide / 540.0, longSide / 1150.0);
        int quarters = Math.max(4, Math.min(12, (int) Math.round(raw * 4.0)));
        return quarters / 4.0;
    }

    public void applyGestureExclusion(View root, int width, int height) {
        if (Build.VERSION.SDK_INT < 29 || root == null || width <= 0 || height <= 0) return;
        if (!blockBackGesture || gestureExclusionPct <= 0) {
            root.setSystemGestureExclusionRects(Collections.emptyList());
            Log.i(TAG, "SFOS_GESTURE_EXCLUSION=off");
            return;
        }
        float d = root.getResources().getDisplayMetrics().density;
        int edgeW = Math.min(Math.min(width, height) / 4, Math.round(48 * d));
        float margin = (100 - gestureExclusionPct) / 200f;
        int yStart = Math.round(height * margin);
        int yEnd = Math.round(height * (1f - margin));
        List<Rect> rects = new ArrayList<>(2);
        rects.add(new Rect(0, yStart, edgeW, yEnd));
        rects.add(new Rect(Math.max(0, width - edgeW), yStart, width, yEnd));
        root.setSystemGestureExclusionRects(rects);
        Log.i(TAG, "SFOS_GESTURE_EXCLUSION=on pct=" + gestureExclusionPct
                + " edge=" + edgeW + " y=" + yStart + ".." + yEnd + "/" + height);
    }

    /** Coalesces and publishes geometry asynchronously on a dedicated single-thread executor. */
    public static void publishGeometryAsync(Geometry g, int refreshMhz) {
        if (g == null) return;
        PendingPublish prev = PENDING_PUBLISH.getAndSet(new PendingPublish(g, refreshMhz));
        if (prev == null) {
            PUBLISH_EXEC.execute(() -> {
                while (true) {
                    PendingPublish next = PENDING_PUBLISH.getAndSet(null);
                    if (next == null) break;
                    publishGeometry(next.geometry, next.refreshMhz);
                }
            });
        }
    }

    public static void publishGeometry(Geometry g) {
        publishGeometry(g, 60000);
    }

    public static void publishGeometry(Geometry g, int refreshMhz) {
        if (g == null) return;
        int hzMhz = (refreshMhz >= 30000 && refreshMhz <= 240000) ? refreshMhz : 60000;
        // Enforce natural-portrait canonicalization (width = min, height = max) on disk
        // so rotating the host phone never swaps SFOS_VIEWPORT_W / SFOS_VIEWPORT_H.
        int canonW = Math.min(g.viewportW, g.viewportH);
        int canonH = Math.max(g.viewportW, g.viewportH);
        double ratio = computePixelRatio(canonW, canonH);
        String sizeCat = computeSizeCategory(canonW, canonH, ratio);
        String payload = String.format(Locale.ROOT,
                "SFOS_DISPLAY_MODE=%s\n"
                        + "SFOS_VIEWPORT_W=%d\n"
                        + "SFOS_VIEWPORT_H=%d\n"
                        + "SFOS_PAD_LEFT=%d\n"
                        + "SFOS_PAD_TOP=%d\n"
                        + "SFOS_PAD_RIGHT=%d\n"
                        + "SFOS_PAD_BOTTOM=%d\n"
                        + "SFOS_PIXEL_RATIO=%.2f\n"
                        + "SFOS_SIZE_CATEGORY='%s'\n"
                        + "SFOS_REFRESH_MHZ=%d\n"
                        + "SFOS_CUTOUTS='%s'\n"
                        + "SFOS_ROUNDED_CORNERS='%s'\n"
                        + "SFOS_FPS_OVERLAY=%d\n"
                        + "SFOS_AUTO_ROTATE=%d\n"
                        + "SFOS_HAPTICS_ENABLED=%d\n",
                g.mode, canonW, canonH,
                g.left, g.top, g.right, g.bottom,
                ratio, sizeCat, hzMhz,
                g.cutoutsDconf, g.roundedCornersDconf,
                g.fpsOverlay ? 1 : 0,
                g.autoRotate ? 1 : 0,
                g.hapticsEnabled ? 1 : 0);
        synchronized (PUBLISH_LOCK) {
            Path tmp = null;
            try {
                File dir = new File(BRIDGE_DIR);
                if (!dir.exists()) dir.mkdirs();
                StructStat dirSt = Os.lstat(BRIDGE_DIR);
                if (OsConstants.S_ISLNK(dirSt.st_mode) || !OsConstants.S_ISDIR(dirSt.st_mode) || !dir.canWrite()) {
                    return;
                }
                try {
                    StructStat dstSt = Os.lstat(GEOMETRY_FILE);
                    if (OsConstants.S_ISLNK(dstSt.st_mode)) {
                        Os.remove(GEOMETRY_FILE);
                    }
                } catch (ErrnoException e) {
                    if (e.errno != OsConstants.ENOENT) throw e;
                }
                tmp = Files.createTempFile(dir.toPath(), ".display_geometry.", ".tmp");
                try (FileOutputStream fos = new FileOutputStream(tmp.toFile())) {
                    fos.write(payload.getBytes(StandardCharsets.UTF_8));
                    fos.getFD().sync();
                }
                Os.chmod(tmp.toString(), 0640);
                Path dst = new File(GEOMETRY_FILE).toPath();
                try {
                    Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
                } catch (Exception moveEx) {
                    Files.move(tmp, dst, StandardCopyOption.REPLACE_EXISTING);
                }
                tmp = null;
                Log.i(TAG, "Published geometry: " + g.signature());
            } catch (Exception e) {
                Log.w(TAG, "Failed to write " + GEOMETRY_FILE + ": " + e.getMessage());
            } finally {
                if (tmp != null) {
                    try { Files.deleteIfExists(tmp); } catch (Exception ignored) {}
                }
            }
        }
    }
}
