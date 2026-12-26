package com.anland.consumer;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.view.Display;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

/**
 * Standalone Sailfish OS Display, Edge-Back Gesture & Overlay Settings Activity.
 *
 * Reachable via launcher icon long-press shortcut (res/xml/shortcuts.xml) as well
 * as from SailfishLauncherActivity and SettingsActivity.
 */
public final class SailfishDisplaySettingsActivity extends Activity {
    private static final int MIN_PCT = SailfishDisplayPolicy.MIN_GESTURE_EXCLUSION_PCT;
    private static final int MAX_PCT = SailfishDisplayPolicy.MAX_GESTURE_EXCLUSION_PCT;
    private static final int STEP_PCT = 5;

    private static final int COLOR_BG = 0xFF0A131C;
    private static final int COLOR_CARD = 0xFF132231;
    private static final int COLOR_CARD_STROKE = 0xFF213B52;
    private static final int COLOR_TEXT_PRIMARY = 0xFFE6F4FF;
    private static final int COLOR_TEXT_SECONDARY = 0xFF8AB6D6;
    private static final int COLOR_ACCENT = 0xFF1FA2DF;
    private static final int COLOR_BTN_SECONDARY = 0xFF1B3347;

    private Switch swFullscreen;
    private Switch swAvoidTop;
    private Switch swAvoidBottom;
    private Switch swSquareCorners;
    private Switch swSyncDconf;
    private Switch swBlockBack;
    private Switch swEdgeSwitcher;
    private Switch swFpsOverlay;
    private Switch swAutoRotate;
    private Switch swHaptics;
    private Switch swBrightnessSync;
    private Switch swClipboardSync;

    private SeekBar gestureBar;
    private TextView gestureLabel;
    private TextView viewportPreview;
    private GesturePreviewView gesturePreview;

    private WindowInsets lastInsets;
    private int gesturePercent = SailfishDisplayPolicy.DEFAULT_GESTURE_EXCLUSION_PCT;
    private boolean updatingControls = false;

    /**
     * Interactive phone silhouette showing the live edge-back exclusion zone (cyan),
     * Android reserved gesture bands (amber), top/bottom safe-area masking, and
     * native FPS HUD indicator. Drag vertically to adjust the exclusion ratio.
     */
    private static final class GesturePreviewView extends View {
        private final Paint frameBg = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint frameStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint activeCanvasPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint bezelMaskPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint cutoutPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint interceptPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint reservePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint fpsBgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint fpsTextPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint labelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint subLabelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF phoneRect = new RectF();
        private final RectF fpsBadgeRect = new RectF();

        private boolean enabled = true;
        private int percent = SailfishDisplayPolicy.DEFAULT_GESTURE_EXCLUSION_PCT;
        private boolean avoidTop = false;
        private boolean avoidBottom = false;
        private boolean fpsOverlay = false;
        private float aspect = 9f / 20f;
        private java.util.function.IntConsumer onDragPercent;

        GesturePreviewView(Context context) {
            super(context);
            float d = context.getResources().getDisplayMetrics().density;
            frameBg.setColor(0xFF0E1B26);
            frameBg.setStyle(Paint.Style.FILL);
            activeCanvasPaint.setColor(0xFF152A3B);
            activeCanvasPaint.setStyle(Paint.Style.FILL);
            bezelMaskPaint.setColor(0xE605090E);
            bezelMaskPaint.setStyle(Paint.Style.FILL);
            cutoutPaint.setColor(0xFF060B10);
            cutoutPaint.setStyle(Paint.Style.FILL);
            frameStroke.setColor(0xFF4A6572);
            frameStroke.setStyle(Paint.Style.STROKE);
            frameStroke.setStrokeWidth(2f * d);
            interceptPaint.setColor(0xFF00B4D8);
            interceptPaint.setStyle(Paint.Style.FILL);
            reservePaint.setColor(0xAAFFB703);
            reservePaint.setStyle(Paint.Style.FILL);
            fpsBgPaint.setColor(0xCC0D2E1D);
            fpsBgPaint.setStyle(Paint.Style.FILL);
            fpsTextPaint.setColor(0xFF5CF29B);
            fpsTextPaint.setTextAlign(Paint.Align.CENTER);
            fpsTextPaint.setTextSize(9f * d);
            fpsTextPaint.setFakeBoldText(true);
            labelPaint.setColor(Color.WHITE);
            labelPaint.setTextAlign(Paint.Align.CENTER);
            labelPaint.setTextSize(12f * d);
            labelPaint.setFakeBoldText(true);
            subLabelPaint.setColor(0xCCDAEAF6);
            subLabelPaint.setTextAlign(Paint.Align.CENTER);
            subLabelPaint.setTextSize(10f * d);
        }

        void setAspect(int w, int h) {
            if (w > 0 && h > 0) {
                int shortSide = Math.min(w, h);
                int longSide = Math.max(w, h);
                aspect = Math.max(0.45f, Math.min(0.66f, (float) shortSide / (float) longSide));
                invalidate();
            }
        }

        void setState(boolean enabled, int percent, boolean avoidTop,
                      boolean avoidBottom, boolean fpsOverlay) {
            this.enabled = enabled;
            this.percent = Math.max(MIN_PCT, Math.min(MAX_PCT, percent));
            this.avoidTop = avoidTop;
            this.avoidBottom = avoidBottom;
            this.fpsOverlay = fpsOverlay;
            invalidate();
        }

        void setOnDragPercent(java.util.function.IntConsumer listener) {
            this.onDragPercent = listener;
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            if (!enabled || onDragPercent == null || phoneRect.isEmpty()) {
                return super.onTouchEvent(e);
            }
            int action = e.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE) {
                if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                float cy = phoneRect.centerY();
                float halfH = Math.max(1f, phoneRect.height() / 2f);
                float dy = Math.abs(e.getY() - cy);
                int pct = Math.round((dy / halfH) * 100f);
                pct = Math.max(MIN_PCT, Math.min(MAX_PCT, ((pct + STEP_PCT / 2) / STEP_PCT) * STEP_PCT));
                if (pct != percent) {
                    percent = pct;
                    onDragPercent.accept(pct);
                    invalidate();
                }
                return true;
            }
            return super.onTouchEvent(e);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float d = getResources().getDisplayMetrics().density;
            float pad = 8f * d;
            float availH = Math.max(1f, getHeight() - pad * 2f);
            float availW = Math.max(1f, getWidth() - pad * 2f);
            float ph = availH;
            float pw = ph * aspect;
            if (pw > availW) {
                pw = availW;
                ph = pw / aspect;
            }
            float left = (getWidth() - pw) / 2f;
            float top = (getHeight() - ph) / 2f;
            phoneRect.set(left, top, left + pw, top + ph);
            float corner = 18f * d;

            canvas.drawRoundRect(phoneRect, corner, corner, frameBg);

            float topMaskH = avoidTop ? ph * 0.09f : 0f;
            float botMaskH = avoidBottom ? ph * 0.08f : 0f;
            canvas.drawRect(left + 2f * d, top + topMaskH + 2f * d,
                    left + pw - 2f * d, top + ph - botMaskH - 2f * d, activeCanvasPaint);
            if (avoidTop) {
                canvas.drawRect(left + 2f * d, top + 2f * d, left + pw - 2f * d, top + topMaskH, bezelMaskPaint);
            }
            if (avoidBottom) {
                canvas.drawRect(left + 2f * d, top + ph - botMaskH, left + pw - 2f * d, top + ph - 2f * d, bezelMaskPaint);
            }

            canvas.drawCircle(phoneRect.centerX(), top + ph * 0.045f, 3.5f * d, cutoutPaint);

            float band = Math.max(6f * d, Math.min(pw, ph) * 0.068f);
            boolean active = enabled && percent > 0;

            canvas.drawRect(left + corner * 0.4f, top, left + pw - corner * 0.4f, top + band * 0.75f, reservePaint);
            canvas.drawRect(left + corner * 0.4f, top + ph - band * 0.75f, left + pw - corner * 0.4f, top + ph, reservePaint);

            if (active) {
                float marginFrac = (100 - percent) / 200f;
                float yStart = top + ph * marginFrac;
                float yEnd = top + ph * (1f - marginFrac);

                if (marginFrac > 0.001f) {
                    canvas.drawRect(left, top + corner * 0.35f, left + band, yStart, reservePaint);
                    canvas.drawRect(left, yEnd, left + band, top + ph - corner * 0.35f, reservePaint);
                    canvas.drawRect(left + pw - band, top + corner * 0.35f, left + pw, yStart, reservePaint);
                    canvas.drawRect(left + pw - band, yEnd, left + pw, top + ph - corner * 0.35f, reservePaint);
                }
                canvas.drawRect(left, yStart, left + band, yEnd, interceptPaint);
                canvas.drawRect(left + pw - band, yStart, left + pw, yEnd, interceptPaint);

                int sideEach = (100 - percent) / 2;
                canvas.drawText(getContext().getString(R.string.sfos_preview_canvas_middle, percent),
                        phoneRect.centerX(), phoneRect.centerY() - 10f * d, labelPaint);
                canvas.drawText(getContext().getString(R.string.sfos_preview_canvas_sub),
                        phoneRect.centerX(), phoneRect.centerY() + 8f * d, subLabelPaint);
                String third = sideEach > 0
                        ? getContext().getString(R.string.sfos_preview_canvas_reserve, sideEach)
                        : getContext().getString(R.string.sfos_preview_canvas_full);
                canvas.drawText(third, phoneRect.centerX(), phoneRect.centerY() + 24f * d, subLabelPaint);
            } else {
                canvas.drawRect(left, top + corner * 0.35f, left + band, top + ph - corner * 0.35f, reservePaint);
                canvas.drawRect(left + pw - band, top + corner * 0.35f, left + pw, top + ph - corner * 0.35f, reservePaint);
                canvas.drawText(getContext().getString(R.string.sfos_preview_canvas_off_title),
                        phoneRect.centerX(), phoneRect.centerY() - 2f * d, labelPaint);
                canvas.drawText(getContext().getString(R.string.sfos_preview_canvas_off_sub),
                        phoneRect.centerX(), phoneRect.centerY() + 16f * d, subLabelPaint);
            }

            if (fpsOverlay) {
                float badgeW = 42f * d;
                float badgeH = 16f * d;
                float bx = left + pw - band - badgeW - 4f * d;
                float by = top + ph - botMaskH - band - badgeH - 4f * d;
                fpsBadgeRect.set(bx, by, bx + badgeW, by + badgeH);
                canvas.drawRoundRect(fpsBadgeRect, 5f * d, 5f * d, fpsBgPaint);
                canvas.drawText("120 FPS", fpsBadgeRect.centerX(), fpsBadgeRect.centerY() + 3f * d, fpsTextPaint);
            }

            canvas.drawRoundRect(phoneRect, corner, corner, frameStroke);
        }
    }

    @Override
    protected void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_DeviceDefault_NoActionBar);
        super.onCreate(state);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        setTitle(R.string.sfos_display_title);

        if (Build.VERSION.SDK_INT < 35) {
            getWindow().setDecorFitsSystemWindows(false);
        }
        getWindow().setStatusBarColor(COLOR_BG);
        getWindow().setNavigationBarColor(COLOR_BG);
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        getWindow().setAttributes(lp);

        SailfishDisplayPolicy initial = state == null ? SailfishDisplayPolicy.load(this) : new SailfishDisplayPolicy(
                state.getString("mode", SailfishDisplayPolicy.MODE_FULLSCREEN_CUTOUT),
                state.getBoolean("squareCorners", false),
                state.getBoolean("syncCutoutDconf", true),
                state.getBoolean("blockBackGesture", true),
                state.getInt("gestureExclusionPct", SailfishDisplayPolicy.DEFAULT_GESTURE_EXCLUSION_PCT),
                state.getBoolean("edgeBackToSwitcher", true),
                state.getBoolean("fpsOverlay", false),
                state.getBoolean("autoRotate", true),
                state.getBoolean("hapticsEnabled", true),
                state.getBoolean("brightnessSync", true),
                state.getBoolean("clipboardSync", true));
        gesturePercent = initial.gestureExclusionPct;

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(COLOR_BG);
        scroll.setFillViewport(true);
        scroll.setOnApplyWindowInsetsListener((v, insets) -> {
            lastInsets = insets;
            android.graphics.Insets safe = insets.getInsetsIgnoringVisibility(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(safe.left, safe.top, safe.right, safe.bottom);
            updatePreview();
            return insets;
        });

        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(dp(16), dp(14), dp(16), dp(24));
        scroll.addView(content);

        TextView title = new TextView(this);
        title.setText(R.string.sfos_display_title);
        title.setTextColor(COLOR_TEXT_PRIMARY);
        title.setTextSize(22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setAccessibilityHeading(true);
        content.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText(R.string.sfos_display_subtitle);
        subtitle.setTextColor(COLOR_TEXT_SECONDARY);
        subtitle.setTextSize(12);
        subtitle.setPadding(0, dp(4), 0, dp(14));
        content.addView(subtitle);

        // Card 1: Display Framing & Safe Area
        LinearLayout cardFraming = makeCard(getString(R.string.sfos_section_framing));
        boolean initialFullscreen = !SailfishDisplayPolicy.MODE_AVOID_BOTH.equals(initial.mode);
        swFullscreen = addSwitch(cardFraming, getString(R.string.sfos_toggle_fullscreen), initialFullscreen);
        swAvoidTop = addSwitch(cardFraming, getString(R.string.sfos_toggle_avoid_top), initial.avoidTop());
        swAvoidBottom = addSwitch(cardFraming, getString(R.string.sfos_toggle_avoid_bottom), initial.avoidBottom());
        swSquareCorners = addSwitch(cardFraming, getString(R.string.sfos_toggle_square_corners), initial.squareCorners);
        swSyncDconf = addSwitch(cardFraming, getString(R.string.sfos_toggle_sync_dconf), initial.syncCutoutDconf);

        viewportPreview = new TextView(this);
        viewportPreview.setTextColor(0xFF7AD6F5);
        viewportPreview.setTextSize(13);
        viewportPreview.setTypeface(Typeface.MONOSPACE);
        viewportPreview.setPadding(0, dp(8), 0, dp(2));
        viewportPreview.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        cardFraming.addView(viewportPreview);
        content.addView(cardFraming, cardParams());

        // Card 2: Edge-Back Gesture & Sailfish Switcher
        LinearLayout cardGestures = makeCard(getString(R.string.sfos_section_gestures));
        swBlockBack = addSwitch(cardGestures, getString(R.string.sfos_toggle_block_back), initial.blockBackGesture);
        swEdgeSwitcher = addSwitch(cardGestures, getString(R.string.sfos_toggle_edge_switcher), initial.edgeBackToSwitcher);

        gestureLabel = new TextView(this);
        gestureLabel.setTextColor(COLOR_TEXT_PRIMARY);
        gestureLabel.setTextSize(13);
        gestureLabel.setPadding(0, dp(8), 0, dp(4));
        cardGestures.addView(gestureLabel);

        gestureBar = new SeekBar(this);
        gestureBar.setMax((MAX_PCT - MIN_PCT) / STEP_PCT);
        gestureBar.setProgress((gesturePercent - MIN_PCT) / STEP_PCT);
        gestureBar.setPadding(dp(4), dp(6), dp(4), dp(8));
        gestureBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                if (updatingControls) return;
                gesturePercent = MIN_PCT + progress * STEP_PCT;
                updatePreview();
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        cardGestures.addView(gestureBar);

        gesturePreview = new GesturePreviewView(this);
        gesturePreview.setOnDragPercent(pct -> {
            gesturePercent = pct;
            updatingControls = true;
            gestureBar.setProgress((pct - MIN_PCT) / STEP_PCT);
            updatingControls = false;
            updatePreview();
        });
        LinearLayout.LayoutParams pvLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(210));
        pvLp.gravity = Gravity.CENTER_HORIZONTAL;
        pvLp.topMargin = dp(4);
        pvLp.bottomMargin = dp(6);
        cardGestures.addView(gesturePreview, pvLp);

        TextView legend = new TextView(this);
        legend.setText(R.string.sfos_gesture_legend);
        legend.setTextColor(COLOR_TEXT_SECONDARY);
        legend.setTextSize(11.5f);
        legend.setLineSpacing(dp(2), 1f);
        cardGestures.addView(legend);
        content.addView(cardGestures, cardParams());

        // Card 3: Lipstick Overlay & Hardware Behavior
        LinearLayout cardSystem = makeCard(getString(R.string.sfos_section_system));
        swFpsOverlay = addSwitch(cardSystem, getString(R.string.sfos_toggle_fps_hud), initial.fpsOverlay);
        TextView fpsHint = new TextView(this);
        fpsHint.setText(R.string.sfos_toggle_fps_hud_desc);
        fpsHint.setTextColor(COLOR_TEXT_SECONDARY);
        fpsHint.setTextSize(11.5f);
        fpsHint.setPadding(0, 0, 0, dp(6));
        cardSystem.addView(fpsHint);
        swAutoRotate = addSwitch(cardSystem, getString(R.string.sfos_toggle_auto_rotate), initial.autoRotate);
        swHaptics = addSwitch(cardSystem, getString(R.string.sfos_toggle_haptics), initial.hapticsEnabled);
        swBrightnessSync = addSwitch(cardSystem, getString(R.string.sfos_toggle_brightness_sync), initial.brightnessSync);
        swClipboardSync = addSwitch(cardSystem, getString(R.string.sfos_toggle_clipboard_sync), initial.clipboardSync);
        content.addView(cardSystem, cardParams());

        // Bottom Buttons Row
        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);

        Button btnReset = makeButton(getString(R.string.sfos_btn_reset), COLOR_BTN_SECONDARY, COLOR_TEXT_PRIMARY);
        btnReset.setOnClickListener(v -> resetDefaults());

        Button btnSave = makeButton(getString(R.string.sfos_btn_save), COLOR_ACCENT, Color.WHITE);
        btnSave.setOnClickListener(v -> saveAndApply());

        LinearLayout.LayoutParams resetLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        resetLp.rightMargin = dp(6);
        LinearLayout.LayoutParams saveLp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.5f);
        saveLp.leftMargin = dp(6);
        btnRow.addView(btnReset, resetLp);
        btnRow.addView(btnSave, saveLp);
        content.addView(btnRow);

        // Listeners
        swFullscreen.setOnCheckedChangeListener((button, checked) -> {
            if (updatingControls) return;
            updatingControls = true;
            if (!checked) {
                swAvoidTop.setChecked(true);
                swAvoidBottom.setChecked(true);
            } else if (swAvoidTop.isChecked() && swAvoidBottom.isChecked()) {
                swAvoidTop.setChecked(false);
                swAvoidBottom.setChecked(false);
            }
            updatingControls = false;
            updatePreview();
        });
        CompoundButton.OnCheckedChangeListener refreshListener = (button, checked) -> {
            if (updatingControls) return;
            if ((button == swAvoidTop || button == swAvoidBottom)
                    && swAvoidTop.isChecked() && swAvoidBottom.isChecked() && swFullscreen.isChecked()) {
                updatingControls = true;
                swFullscreen.setChecked(false);
                updatingControls = false;
            }
            updatePreview();
        };
        swAvoidTop.setOnCheckedChangeListener(refreshListener);
        swAvoidBottom.setOnCheckedChangeListener(refreshListener);
        swSquareCorners.setOnCheckedChangeListener(refreshListener);
        swSyncDconf.setOnCheckedChangeListener(refreshListener);
        swBlockBack.setOnCheckedChangeListener(refreshListener);
        swEdgeSwitcher.setOnCheckedChangeListener(refreshListener);
        swFpsOverlay.setOnCheckedChangeListener(refreshListener);
        swAutoRotate.setOnCheckedChangeListener(refreshListener);
        swHaptics.setOnCheckedChangeListener(refreshListener);
        swBrightnessSync.setOnCheckedChangeListener(refreshListener);
        swClipboardSync.setOnCheckedChangeListener(refreshListener);

        scroll.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or_, ob) -> {
            if (r - l != or_ - ol || b - t != ob - ot) updatePreview();
        });

        setContentView(scroll);
        updatePreview();
    }

    private SailfishDisplayPolicy buildSelection() {
        String mode = SailfishDisplayPolicy.modeFromAvoidFlags(
                swFullscreen.isChecked(), swAvoidTop.isChecked(), swAvoidBottom.isChecked());
        return new SailfishDisplayPolicy(
                mode,
                swSquareCorners.isChecked(),
                swSyncDconf.isChecked(),
                swBlockBack.isChecked(),
                gesturePercent,
                swEdgeSwitcher.isChecked(),
                swFpsOverlay.isChecked(),
                swAutoRotate.isChecked(),
                swHaptics.isChecked(),
                swBrightnessSync.isChecked(),
                swClipboardSync.isChecked());
    }

    private void resetDefaults() {
        updatingControls = true;
        swFullscreen.setChecked(true);
        swAvoidTop.setChecked(false);
        swAvoidBottom.setChecked(false);
        swSquareCorners.setChecked(false);
        swSyncDconf.setChecked(true);
        swBlockBack.setChecked(true);
        swEdgeSwitcher.setChecked(true);
        gesturePercent = SailfishDisplayPolicy.DEFAULT_GESTURE_EXCLUSION_PCT;
        gestureBar.setProgress((gesturePercent - MIN_PCT) / STEP_PCT);
        swFpsOverlay.setChecked(false);
        swAutoRotate.setChecked(true);
        swHaptics.setChecked(true);
        swBrightnessSync.setChecked(true);
        swClipboardSync.setChecked(true);
        updatingControls = false;
        updatePreview();
    }

    /**
     * Computes Sailfish geometry against the physical full-display natural-portrait bounds
     * (width = min, height = max) so opening Display Settings in split-screen or while holding
     * the phone sideways never publishes swapped or half-screen viewport dimensions.
     */
    private SailfishDisplayPolicy.Geometry computeNaturalPortraitGeometry(SailfishDisplayPolicy policy) {
        WindowMetrics maxMetrics = getWindowManager().getMaximumWindowMetrics();
        Rect maxBounds = maxMetrics.getBounds();
        int natW = Math.min(maxBounds.width(), maxBounds.height());
        int natH = Math.max(maxBounds.width(), maxBounds.height());
        Rect portraitDisplay = new Rect(0, 0, natW, natH);
        WindowMetrics curMetrics = getWindowManager().getCurrentWindowMetrics();
        Rect curBounds = curMetrics.getBounds();
        // Use live window insets only when this Activity itself occupies the full portrait display.
        boolean isFullPortrait = curBounds.width() == natW && curBounds.height() == natH;
        WindowInsets wi = (isFullPortrait && lastInsets != null) ? lastInsets : maxMetrics.getWindowInsets();
        return policy.compute(wi, natW, natH, portraitDisplay, portraitDisplay);
    }

    private void updatePreview() {
        SailfishDisplayPolicy policy = buildSelection();
        swAvoidTop.setEnabled(swFullscreen.isChecked());
        swAvoidBottom.setEnabled(swFullscreen.isChecked());
        swEdgeSwitcher.setEnabled(policy.blockBackGesture && policy.gestureExclusionPct > 0);
        gestureBar.setEnabled(policy.blockBackGesture);

        String ratioText;
        if (!policy.blockBackGesture || policy.gestureExclusionPct <= 0) {
            ratioText = getString(R.string.sfos_gesture_ratio_off);
        } else if (policy.gestureExclusionPct >= 100) {
            ratioText = getString(R.string.sfos_gesture_ratio_full);
        } else {
            int side = (100 - policy.gestureExclusionPct) / 2;
            ratioText = getString(R.string.sfos_gesture_ratio_fmt, policy.gestureExclusionPct, side);
        }
        if (!ratioText.contentEquals(gestureLabel.getText())) {
            gestureLabel.setText(ratioText);
        }

        SailfishDisplayPolicy.Geometry g = computeNaturalPortraitGeometry(policy);
        gesturePreview.setAspect(g.viewportW, g.viewportH);
        gesturePreview.setState(policy.blockBackGesture, policy.gestureExclusionPct,
                policy.avoidTop(), policy.avoidBottom(), policy.fpsOverlay);

        String vpText = getString(R.string.sfos_viewport_preview_fmt,
                g.viewportW, g.viewportH, g.pixelRatio, g.mode);
        if (!vpText.contentEquals(viewportPreview.getText())) {
            viewportPreview.setText(vpText);
        }
    }

    private void saveAndApply() {
        SailfishDisplayPolicy prev = SailfishDisplayPolicy.load(this);
        SailfishDisplayPolicy next = buildSelection();
        if (!next.save(this)) {
            Toast.makeText(this, R.string.sfos_save_failed_toast, Toast.LENGTH_SHORT).show();
            return;
        }

        // Propagate live toggles (auto-rotate, haptics, brightness sync) to running bridges immediately.
        SailfishBridgeHost.applyDisplayPolicyToggles(this);

        // Publish canonical natural-portrait display_geometry.env asynchronously.
        SailfishDisplayPolicy.Geometry geom = computeNaturalPortraitGeometry(next);
        int refreshMhz = resolveRefreshMhz();
        SailfishDisplayPolicy.publishGeometryAsync(geom, refreshMhz);

        boolean framingChanged = !next.mode.equals(prev.mode)
                || next.squareCorners != prev.squareCorners
                || next.syncCutoutDconf != prev.syncCutoutDconf;
        Toast.makeText(this,
                framingChanged ? R.string.sfos_saved_restart_toast : R.string.sfos_saved_toast,
                Toast.LENGTH_SHORT).show();
        finish();
    }

    private int resolveRefreshMhz() {
        Display d = getDisplay();
        if (d == null) return 60000;
        Display.Mode cur = d.getMode();
        float best = cur != null ? cur.getRefreshRate() : d.getRefreshRate();
        if (cur != null && d.getSupportedModes() != null) {
            for (Display.Mode m : d.getSupportedModes()) {
                if (m.getPhysicalWidth() == cur.getPhysicalWidth()
                        && m.getPhysicalHeight() == cur.getPhysicalHeight()) {
                    float hz = m.getRefreshRate();
                    if (hz <= 120.5f && hz > best) best = hz;
                }
            }
        }
        return best >= 30f ? Math.round(best * 1000f) : 60000;
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        SailfishDisplayPolicy cur = buildSelection();
        out.putString("mode", cur.mode);
        out.putBoolean("squareCorners", cur.squareCorners);
        out.putBoolean("syncCutoutDconf", cur.syncCutoutDconf);
        out.putBoolean("blockBackGesture", cur.blockBackGesture);
        out.putInt("gestureExclusionPct", cur.gestureExclusionPct);
        out.putBoolean("edgeBackToSwitcher", cur.edgeBackToSwitcher);
        out.putBoolean("fpsOverlay", cur.fpsOverlay);
        out.putBoolean("autoRotate", cur.autoRotate);
        out.putBoolean("hapticsEnabled", cur.hapticsEnabled);
        out.putBoolean("brightnessSync", cur.brightnessSync);
        out.putBoolean("clipboardSync", cur.clipboardSync);
    }

    private LinearLayout makeCard(String headerText) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(14), dp(12), dp(14), dp(12));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(COLOR_CARD);
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), COLOR_CARD_STROKE);
        card.setBackground(bg);

        TextView hdr = new TextView(this);
        hdr.setText(headerText);
        hdr.setTextColor(0xFF7AD6F5);
        hdr.setTextSize(13);
        hdr.setTypeface(Typeface.DEFAULT_BOLD);
        hdr.setPadding(0, 0, 0, dp(6));
        card.addView(hdr);
        return card;
    }

    private Switch addSwitch(LinearLayout parent, String label, boolean checked) {
        Switch sw = new Switch(this);
        sw.setText(label);
        sw.setTextColor(COLOR_TEXT_PRIMARY);
        sw.setTextSize(14.5f);
        sw.setSingleLine(false);
        sw.setMinHeight(dp(44));
        sw.setSwitchPadding(dp(12));
        sw.setChecked(checked);
        parent.addView(sw);
        return sw;
    }

    private Button makeButton(String text, int bgColor, int fgColor) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextColor(fgColor);
        b.setTextSize(14.5f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setMinHeight(dp(48));
        b.setPadding(dp(12), dp(12), dp(12), dp(12));
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(bgColor);
        bg.setCornerRadius(dp(10));
        b.setBackground(bg);
        return b;
    }

    private LinearLayout.LayoutParams cardParams() {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(12);
        return lp;
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
