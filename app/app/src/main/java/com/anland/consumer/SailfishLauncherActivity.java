package com.anland.consumer;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.system.Os;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Unified Root Control Center for Sailfish OS 5.2 + Droidspaces + Anland V3
 * + Hardened Zero-Kprobe droidspaces_core.ko.
 */
public class SailfishLauncherActivity extends Activity {
    private static final String PREFS_NAME = "anland_settings";
    private static final String ASSET_CTL = "scripts/sfos-ctl.sh";
    private static final String ASSET_NETD = "scripts/sfos-host-netd.sh";
    private static final String[] SUPPORTED_KMIS = {
            "android12-5.10", "android13-5.10", "android13-5.15", "android14-5.15",
            "android14-6.1", "android15-6.6", "android16-6.12"
    };

    private final ExecutorService bg = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "SfosLauncherBg");
        t.setDaemon(true);
        return t;
    });
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final SuCommand.SuRunner su = new SuCommand.SuRunner(256 * 1024);

    private TextView lkmBadge, lkmDetails;
    private TextView sfosBadge, sfosDetails;
    private TextView consoleView;
    private ScrollView consoleScroll;
    private Button btnPrimary, btnEnter, btnStop, btnLkm, btnBench, btnDisplaySettings, btnSettings;

    private volatile String lastAnlandSock = "";
    private volatile boolean containerRunning = false;
    private volatile boolean busy = false;
    private volatile File extractedKo;
    private volatile File extractedCtl;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();
        SailfishBridgeHost.ensureStarted(this);
        SailfishBridgeHost.requestMissingPermissions(this);
        bg.execute(() -> {
            extractAssets();
            refreshStatusLocked();
        });
    }

    @Override
    protected void onResume() {
        super.onResume();
        SailfishBridgeHost.applyDisplayPolicyToggles(this);
        if (!busy) {
            bg.execute(this::refreshStatusLocked);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == SailfishBridgeHost.REQ_HW_PERMS) {
            boolean loc = checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION)
                    == android.content.pm.PackageManager.PERMISSION_GRANTED
                    || checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION)
                    == android.content.pm.PackageManager.PERMISSION_GRANTED;
            SailfishBridgeHost.onLocationPermissionResult(loc);
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        bg.shutdownNow();
    }

    private void buildUi() {
        getWindow().setStatusBarColor(Color.parseColor("#0A131C"));
        getWindow().setNavigationBarColor(Color.parseColor("#0A131C"));

        ScrollView rootScroll = new ScrollView(this);
        rootScroll.setBackgroundColor(Color.parseColor("#0A131C"));
        rootScroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(18), dp(42), dp(18), dp(24));
        rootScroll.addView(root);

        // Header
        TextView title = new TextView(this);
        title.setText(R.string.sfos_launcher_title);
        title.setTextColor(Color.parseColor("#E6F4FF"));
        title.setTextSize(22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText(R.string.sfos_launcher_subtitle);
        subtitle.setTextColor(Color.parseColor("#7FA6C4"));
        subtitle.setTextSize(12);
        subtitle.setPadding(0, dp(4), 0, dp(16));
        root.addView(subtitle);

        // Card 1: Kernel Module
        LinearLayout card1 = makeCard();
        LinearLayout hdr1 = makeCardHeader(getString(R.string.sfos_launcher_lkm_header));
        lkmBadge = makeBadge(getString(R.string.sfos_launcher_badge_checking), "#34495E");
        hdr1.addView(lkmBadge);
        card1.addView(hdr1);
        lkmDetails = makeDetailText(getString(R.string.sfos_launcher_lkm_checking_detail));
        card1.addView(lkmDetails);
        root.addView(card1, marginBottom(12));

        // Card 2: Sailfish OS Container
        LinearLayout card2 = makeCard();
        LinearLayout hdr2 = makeCardHeader(getString(R.string.sfos_launcher_sfos_header));
        sfosBadge = makeBadge(getString(R.string.sfos_launcher_badge_checking), "#34495E");
        hdr2.addView(sfosBadge);
        card2.addView(hdr2);
        sfosDetails = makeDetailText(getString(R.string.sfos_launcher_sfos_checking_detail));
        card2.addView(sfosDetails);
        root.addView(card2, marginBottom(16));

        // Primary Action Button
        btnPrimary = makeButton(getString(R.string.sfos_launcher_btn_start_enter), "#1FA2DF", Color.WHITE, true);
        btnPrimary.setOnClickListener(v -> {
            String curSock = lastAnlandSock;
            if (containerRunning && curSock != null && !curSock.isEmpty()) {
                launchSailfishDisplay(curSock);
                return;
            }
            runAction(getString(R.string.sfos_launcher_act_booting), () -> {
                File ctl = extractedCtl;
                File ko = extractedKo;
                if (ctl == null || ko == null) extractAssets();
                ctl = extractedCtl;
                ko = extractedKo;
                String ds = getApplicationInfo().nativeLibraryDir + "/libdroidspaces.so";
                String cmd = "sh " + shQuote(ctl.getAbsolutePath()) + " start "
                        + shQuote(ds) + " " + shQuote(ko.getAbsolutePath());
                SuCommand.CommandResult res = su.run(cmd, 60_000);
                appendLog("$ sfos-ctl start\n" + combineOut(res));
                // Bridge directory now exists with app_gid write permission; bind any unbound bridges!
                SailfishBridgeHost.ensureStarted(SailfishLauncherActivity.this);
                refreshStatusLocked();
                String sock = lastAnlandSock;
                if (sock == null || sock.isEmpty()) {
                    for (String line : res.stdout.split("\n")) {
                        if (line.startsWith("ANLAND_SOCK=")) {
                            sock = line.substring("ANLAND_SOCK=".length()).trim();
                        }
                    }
                }
                if (sock != null && !sock.isEmpty()) {
                    final String targetSock = sock;
                    ui.post(() -> launchSailfishDisplay(targetSock));
                } else {
                    ui.post(() -> Toast.makeText(this,
                            R.string.sfos_launcher_toast_sock_not_ready, Toast.LENGTH_LONG).show());
                }
            });
        });
        root.addView(btnPrimary, marginBottom(10));

        // Secondary Action Row 1
        LinearLayout row1 = new LinearLayout(this);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        btnEnter = makeButton(getString(R.string.sfos_launcher_btn_enter_display),
                "#1E3A52", Color.parseColor("#E6F4FF"), false);
        btnEnter.setOnClickListener(v -> {
            String curSock = lastAnlandSock;
            if (curSock != null && !curSock.isEmpty()) {
                launchSailfishDisplay(curSock);
            } else {
                Toast.makeText(this, R.string.sfos_launcher_toast_not_running, Toast.LENGTH_SHORT).show();
            }
        });
        btnStop = makeButton(getString(R.string.sfos_launcher_btn_stop),
                "#4B2328", Color.parseColor("#FFCDD2"), false);
        btnStop.setOnClickListener(v -> runAction(getString(R.string.sfos_launcher_act_stopping), () -> {
            File ctl = extractedCtl;
            if (ctl == null) extractAssets();
            ctl = extractedCtl;
            String ds = getApplicationInfo().nativeLibraryDir + "/libdroidspaces.so";
            SuCommand.CommandResult res = su.run("sh " + shQuote(ctl.getAbsolutePath())
                    + " stop " + shQuote(ds), 30_000);
            appendLog("$ sfos-ctl stop\n" + combineOut(res));
            refreshStatusLocked();
        }));
        row1.addView(btnEnter, weightLp(1, 0, dp(6)));
        row1.addView(btnStop, weightLp(1, dp(6), 0));
        root.addView(row1, marginBottom(8));

        // Secondary Action Row 2
        LinearLayout row2 = new LinearLayout(this);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        btnLkm = makeButton(getString(R.string.sfos_launcher_btn_load_lkm),
                "#173245", Color.parseColor("#CBE9FF"), false);
        btnLkm.setOnClickListener(v -> runAction(getString(R.string.sfos_launcher_act_loading_lkm), () -> {
            File ctl = extractedCtl;
            File ko = extractedKo;
            if (ctl == null || ko == null) extractAssets();
            ctl = extractedCtl;
            ko = extractedKo;
            String ds = getApplicationInfo().nativeLibraryDir + "/libdroidspaces.so";
            SuCommand.CommandResult r1 = su.run("sh " + shQuote(ctl.getAbsolutePath())
                    + " load-lkm " + shQuote(ko.getAbsolutePath()) + " hardened", 20_000);
            SuCommand.CommandResult r2 = su.run("sh " + shQuote(ctl.getAbsolutePath())
                    + " check " + shQuote(ds), 20_000);
            appendLog("$ load-lkm\n" + combineOut(r1) + "\n$ droidspaces check\n" + combineOut(r2));
            refreshStatusLocked();
        }));
        btnBench = makeButton(getString(R.string.sfos_launcher_btn_self_test),
                "#173245", Color.parseColor("#CBE9FF"), false);
        btnBench.setOnClickListener(v -> runAction(getString(R.string.sfos_launcher_act_running_bench), () -> {
            File ctl = extractedCtl;
            if (ctl == null) extractAssets();
            ctl = extractedCtl;
            String bench = getApplicationInfo().nativeLibraryDir + "/liblkmbench.so";
            SuCommand.CommandResult res = su.run("sh " + shQuote(ctl.getAbsolutePath())
                    + " bench " + shQuote(bench), 45_000);
            appendLog("$ lkm_test\n" + combineOut(res));
            refreshStatusLocked();
        }));
        btnDisplaySettings = makeButton(getString(R.string.sfos_launcher_btn_display_settings),
                "#1B435E", Color.parseColor("#E6F4FF"), false);
        btnDisplaySettings.setOnClickListener(v ->
                startActivity(new Intent(this, SailfishDisplaySettingsActivity.class)));
        btnSettings = makeButton(getString(R.string.sfos_launcher_btn_anland_prefs),
                "#173245", Color.parseColor("#CBE9FF"), false);
        btnSettings.setOnClickListener(v -> startActivity(new Intent(this, SettingsActivity.class)));

        row2.addView(btnLkm, weightLp(1, 0, dp(4)));
        row2.addView(btnBench, weightLp(1, dp(4), 0));
        root.addView(row2, marginBottom(8));

        // Secondary Action Row 3
        LinearLayout row3 = new LinearLayout(this);
        row3.setOrientation(LinearLayout.HORIZONTAL);
        row3.addView(btnDisplaySettings, weightLp(1, 0, dp(6)));
        row3.addView(btnSettings, weightLp(1, dp(6), 0));
        root.addView(row3, marginBottom(14));

        // Console Card
        LinearLayout consoleCard = makeCard();
        TextView logHdr = new TextView(this);
        logHdr.setText(R.string.sfos_launcher_console_header);
        logHdr.setTextColor(Color.parseColor("#8AB6D6"));
        logHdr.setTextSize(12);
        logHdr.setTypeface(Typeface.DEFAULT_BOLD);
        logHdr.setPadding(0, 0, 0, dp(6));
        consoleCard.addView(logHdr);

        consoleScroll = new ScrollView(this);
        consoleScroll.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(220)));
        consoleView = new TextView(this);
        consoleView.setTextColor(Color.parseColor("#A9E5BB"));
        consoleView.setTextSize(11);
        consoleView.setTypeface(Typeface.MONOSPACE);
        consoleView.setText(R.string.sfos_launcher_console_ready);
        consoleScroll.addView(consoleView);
        consoleCard.addView(consoleScroll);
        root.addView(consoleCard);

        setContentView(rootScroll);
    }

    private void launchSailfishDisplay(String sockPath) {
        SailfishBridgeHost.ensureStarted(this);
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        SharedPreferences.Editor ed = prefs.edit()
                .putString("socket_path", sockPath)
                .putString("screen_orientation", "portrait");
        if (!prefs.contains("use_hud_overlay")) {
            ed.putBoolean("use_hud_overlay", false);
        }
        if (!prefs.contains(MainActivity.KEY_TOUCHPAD_MODE)) {
            ed.putBoolean(MainActivity.KEY_TOUCHPAD_MODE, false);
        }
        if (!prefs.contains("use_root")) {
            ed.putBoolean("use_root", true);
        }
        ed.apply();
        Intent intent = new Intent(this, MainActivity.class);
        intent.putExtra(MainActivity.EXTRA_SOCKET_PATH, sockPath);
        intent.putExtra(MainActivity.EXTRA_WINDOW_NAME, "Sailfish OS 5.2");
        startActivity(intent);
    }

    private void runAction(String statusMsg, Runnable work) {
        if (busy) return;
        setBusy(true, statusMsg);
        bg.execute(() -> {
            try {
                work.run();
            } catch (Throwable t) {
                appendLog("ERROR: " + t.getMessage());
            } finally {
                ui.post(() -> setBusy(false, null));
            }
        });
    }

    private void setBusy(boolean b, String msg) {
        busy = b;
        btnPrimary.setEnabled(!b);
        String sock = lastAnlandSock;
        btnEnter.setEnabled(!b && containerRunning && sock != null && !sock.isEmpty());
        btnStop.setEnabled(!b);
        btnLkm.setEnabled(!b);
        btnBench.setEnabled(!b);
        if (msg != null) appendLog("• " + msg);
    }

    private static String detectHostKmi() {
        String krel = "";
        try {
            krel = Os.uname().release;
        } catch (Throwable ignored) {
        }
        if (krel == null) krel = "";
        for (String tag : SUPPORTED_KMIS) {
            int dash = tag.indexOf('-');
            String andVer = tag.substring(0, dash);
            String kVer = tag.substring(dash + 1);
            if (krel.contains("-" + tag) || (krel.contains(kVer) && krel.contains(andVer))) {
                return tag;
            }
        }
        if (krel.startsWith("6.6.")) return "android15-6.6";
        if (krel.startsWith("6.1.")) return "android14-6.1";
        if (krel.startsWith("6.12.")) return "android16-6.12";
        if (krel.startsWith("5.15.")) return "android14-5.15";
        if (krel.startsWith("5.10.")) return "android13-5.10";
        return "android14-6.1";
    }

    private synchronized void extractAssets() {
        File dir = new File(getFilesDir(), "runtime");
        dir.mkdirs();
        String kmi = detectHostKmi();
        String koName = "droidspaces_core-" + kmi + ".ko";
        String v4l2Name = "v4l2loopback-" + kmi + ".ko";
        File koFile = new File(dir, koName);
        File ctlFile = new File(dir, "sfos-ctl.sh");
        File extractedV4l2 = new File(dir, v4l2Name);
        File extractedNetd = new File(dir, "sfos-host-netd.sh");
        copyAssetAtomic("ko/" + koName, koFile, false);
        copyAssetAtomic("ko/" + v4l2Name, extractedV4l2, false);
        copyAssetAtomic(ASSET_CTL, ctlFile, true);
        copyAssetAtomic(ASSET_NETD, extractedNetd, true);
        extractedKo = koFile;
        extractedCtl = ctlFile;
    }

    /**
     * Atomically extracts an APK asset via a unique `.tmp` file + renameTo/move so an active
     * root `/bin/sh` process executing `sfos-ctl.sh` is never truncated in-place on recreation.
     */
    private void copyAssetAtomic(String assetPath, File dst, boolean executable) {
        File tmp = null;
        try {
            byte[] assetBytes;
            try (InputStream in = getAssets().open(assetPath);
                 ByteArrayOutputStream baos = new ByteArrayOutputStream()) {
                byte[] buf = new byte[16384];
                int n;
                while ((n = in.read(buf)) > 0) baos.write(buf, 0, n);
                assetBytes = baos.toByteArray();
            }
            if (dst.isFile() && dst.length() == assetBytes.length) {
                try {
                    byte[] existing = Files.readAllBytes(dst.toPath());
                    if (Arrays.equals(existing, assetBytes)) {
                        if (executable && !dst.canExecute()) {
                            dst.setExecutable(true, false);
                        }
                        return;
                    }
                } catch (Exception ignored) {}
            }
            File parent = dst.getParentFile();
            if (parent != null && !parent.exists()) parent.mkdirs();
            tmp = File.createTempFile("." + dst.getName() + ".", ".tmp", parent);
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(assetBytes);
                out.getFD().sync();
            }
            tmp.setReadable(true, !executable);
            if (executable) {
                tmp.setExecutable(true, false);
            }
            if (!tmp.renameTo(dst)) {
                Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            tmp = null;
        } catch (Exception e) {
            appendLog("Asset extract note (" + assetPath + "): " + e.getMessage());
        } finally {
            if (tmp != null) {
                try { tmp.delete(); } catch (Throwable ignored) {}
            }
        }
    }

    private static boolean isCommandSuccess(SuCommand.CommandResult res) {
        return res != null && !res.unavailable && !res.timedOut && !res.truncated && res.exitCode == 0;
    }

    private void refreshStatusLocked() {
        File ctl = extractedCtl;
        if (ctl == null || !ctl.exists()) return;
        SuCommand.CommandResult res = su.run("sh " + shQuote(ctl.getAbsolutePath()) + " status", 10_000);
        // Evaluate SuCommand status by exit code rather than failing on benign su stderr warnings.
        if (!isCommandSuccess(res)) {
            ui.post(() -> {
                setBadge(lkmBadge, getString(R.string.sfos_launcher_badge_no_root), "#C0392B");
                lkmDetails.setText(R.string.sfos_launcher_no_root_detail);
                setBadge(sfosBadge, getString(R.string.sfos_launcher_badge_unavailable), "#7F8C8D");
                sfosDetails.setText(combineOut(res));
            });
            return;
        }
        try {
            String jsonLine = res.stdout.trim();
            int idx = jsonLine.lastIndexOf('{');
            if (idx > 0) jsonLine = jsonLine.substring(idx);
            JSONObject obj = new JSONObject(jsonLine);
            final String kernel = obj.optString("kernel", "unknown");
            final boolean loaded = obj.optBoolean("lkm_loaded", false);
            final int sct = obj.optInt("sct_hooks", 0);
            final int inl = obj.optInt("inline_hooks", 0);
            final int kp = obj.optInt("kprobe_hooks", 0);
            final boolean rootfs = obj.optBoolean("rootfs_ready", false);
            final boolean running = obj.optBoolean("container_running", false);
            final String pid = obj.optString("container_pid", "");
            final boolean bridge = obj.optBoolean("bridge_running", false);
            final boolean lipstick = obj.optBoolean("lipstick_running", false);
            final String gpuTier = obj.optString("gpu_tier", "Adreno Turnip / GPU_DMABUF");
            final String asock = obj.optString("anland_sock", "");

            containerRunning = running;
            lastAnlandSock = asock;
            if (running) {
                SailfishBridgeHost.ensureStarted(this);
            }

            ui.post(() -> {
                if (loaded) {
                    setBadge(lkmBadge, getString(R.string.sfos_launcher_badge_lkm_active), "#1E8449");
                    lkmDetails.setText(getString(R.string.sfos_launcher_lkm_active_fmt,
                            kernel, sct, inl, kp));
                } else {
                    setBadge(lkmBadge, getString(R.string.sfos_launcher_badge_lkm_not_loaded), "#B9770E");
                    lkmDetails.setText(getString(R.string.sfos_launcher_lkm_unloaded_fmt, kernel));
                }

                if (running) {
                    setBadge(sfosBadge,
                            getString(lipstick
                                    ? R.string.sfos_launcher_badge_running_lipstick
                                    : R.string.sfos_launcher_badge_booting),
                            lipstick ? "#1E8449" : "#2471A3");
                    String stateUp = getString(R.string.sfos_launcher_state_up);
                    String stateStarting = getString(R.string.sfos_launcher_state_starting);
                    String statePending = getString(R.string.sfos_launcher_state_pending);
                    sfosDetails.setText(getString(R.string.sfos_launcher_sfos_running_fmt,
                            pid,
                            bridge ? stateUp : stateStarting,
                            lipstick ? stateUp : stateStarting,
                            gpuTier,
                            asock.isEmpty() ? statePending : asock));
                } else {
                    setBadge(sfosBadge,
                            getString(rootfs
                                    ? R.string.sfos_launcher_badge_stopped
                                    : R.string.sfos_launcher_badge_no_rootfs),
                            rootfs ? "#566573" : "#C0392B");
                    sfosDetails.setText(rootfs
                            ? R.string.sfos_launcher_sfos_ready_detail
                            : R.string.sfos_launcher_sfos_missing_detail);
                }
                btnEnter.setEnabled(!busy && running && !asock.isEmpty());
                btnPrimary.setText(running && !asock.isEmpty()
                        ? R.string.sfos_launcher_btn_enter_fullscreen
                        : R.string.sfos_launcher_btn_start_enter);
            });
        } catch (Exception e) {
            appendLog("Status parse error: " + e.getMessage() + "\n" + res.stdout);
        }
    }

    private void appendLog(String text) {
        ui.post(() -> {
            String cur = consoleView.getText().toString();
            if (cur.length() > 16000) cur = cur.substring(cur.length() - 8000);
            consoleView.setText(cur + text.trim() + "\n");
            consoleScroll.post(() -> consoleScroll.fullScroll(View.FOCUS_DOWN));
        });
    }

    private static String combineOut(SuCommand.CommandResult r) {
        StringBuilder sb = new StringBuilder();
        if (r.stdout != null && !r.stdout.trim().isEmpty()) sb.append(r.stdout.trim());
        if (r.stderr != null && !r.stderr.trim().isEmpty()) {
            if (sb.length() > 0) sb.append('\n');
            sb.append(r.stderr.trim());
        }
        return sb.toString();
    }

    private static String shQuote(String s) {
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }

    private LinearLayout makeCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(14), dp(12), dp(14), dp(12));
        GradientDrawable bgd = new GradientDrawable();
        bgd.setColor(Color.parseColor("#132231"));
        bgd.setCornerRadius(dp(12));
        bgd.setStroke(dp(1), Color.parseColor("#213B52"));
        card.setBackground(bgd);
        return card;
    }

    private LinearLayout makeCardHeader(String title) {
        LinearLayout hdr = new LinearLayout(this);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setGravity(Gravity.CENTER_VERTICAL);
        TextView tv = new TextView(this);
        tv.setText(title);
        tv.setTextColor(Color.parseColor("#DCEEFF"));
        tv.setTextSize(14);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        hdr.addView(tv, lp);
        return hdr;
    }

    private TextView makeBadge(String text, String colorHex) {
        TextView tv = new TextView(this);
        tv.setTextSize(10);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setTextColor(Color.WHITE);
        tv.setPadding(dp(8), dp(3), dp(8), dp(3));
        setBadge(tv, text, colorHex);
        return tv;
    }

    private void setBadge(TextView tv, String text, String colorHex) {
        tv.setText(text);
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(Color.parseColor(colorHex));
        gd.setCornerRadius(dp(10));
        tv.setBackground(gd);
    }

    private TextView makeDetailText(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(Color.parseColor("#9AB8D0"));
        tv.setTextSize(12);
        tv.setPadding(0, dp(8), 0, 0);
        tv.setLineSpacing(dp(2), 1f);
        return tv;
    }

    private Button makeButton(String text, String bgHex, int fg, boolean large) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextColor(fg);
        b.setTextSize(large ? 15 : 12);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setPadding(dp(10), dp(large ? 14 : 10), dp(10), dp(large ? 14 : 10));
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(Color.parseColor(bgHex));
        gd.setCornerRadius(dp(10));
        b.setBackground(gd);
        return b;
    }

    private LinearLayout.LayoutParams marginBottom(int dpVal) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(dpVal);
        return lp;
    }

    private LinearLayout.LayoutParams weightLp(float w, int left, int right) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, w);
        lp.leftMargin = left;
        lp.rightMargin = right;
        return lp;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
