package com.anland.consumer;

import android.Manifest;
import android.bluetooth.BluetoothA2dp;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattServer;
import android.bluetooth.BluetoothGattServerCallback;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothHeadset;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothServerSocket;
import android.bluetooth.BluetoothSocket;
import android.bluetooth.le.AdvertiseCallback;
import android.bluetooth.le.AdvertiseData;
import android.bluetooth.le.AdvertiseSettings;
import android.bluetooth.le.BluetoothLeAdvertiser;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.ParcelUuid;
import android.os.Process;
import android.provider.Settings;
import android.system.Os;
import android.system.OsConstants;
import android.util.Base64;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Full Android Bluetooth Classic + BLE + GATT + RFCOMM bridge backing Sailfish OS's
 * org.bluez D-Bus service (/usr/local/bin/sfos-bluez-bridge) over /data/local/Droidspaces/Bridge/bt-bridge.sock.
 */
public final class SailfishBluetoothBridge implements AutoCloseable {
    private static final String TAG = "SfosBlueZ";
    public static final String SOCK_PATH = SailfishDisplayPolicy.BRIDGE_DIR + "/bt-bridge.sock";

    private final Context context;
    private final BluetoothManager btManager;
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private volatile LocalSocket activeClient;
    private final Object writeLock = new Object();
    private volatile boolean closing;

    private final Map<String, AdvertiseCallback> activeAdvs = new ConcurrentHashMap<>();
    private final Map<String, byte[]> gattCharValues = new ConcurrentHashMap<>();
    private final Map<String, List<BluetoothGattService>> gattAppServices = new ConcurrentHashMap<>();
    private final Object gattServerLock = new Object();
    private BluetoothGattServer gattServer;
    private volatile int pendingGattAddId = -1;
    private final java.util.ArrayDeque<BluetoothGattService> pendingGattQueue = new java.util.ArrayDeque<>();

    private final Object scanLock = new Object();
    private ScanCallback activeScanCallback;
    private Set<String> scanFilterUuids = new HashSet<>();
    private final Map<String, Long> scanThrottle = new ConcurrentHashMap<>();

    private static final java.lang.reflect.Method sIsConnectedMethod;
    static {
        java.lang.reflect.Method m = null;
        try {
            m = BluetoothDevice.class.getMethod("isConnected");
        } catch (Throwable ignored) {}
        sIsConnectedMethod = m;
    }

    private static final class GattOp {
        final int reqId;
        final boolean isWrite;
        final BluetoothGattCharacteristic ch;
        final byte[] data;
        GattOp(int reqId, boolean isWrite, BluetoothGattCharacteristic ch, byte[] data) {
            this.reqId = reqId;
            this.isWrite = isWrite;
            this.ch = ch;
            this.data = data;
        }
    }

    private static final class GattClientState {
        BluetoothGatt gatt;
        volatile int connectReqId = -1;
        volatile boolean connected = false;
        GattOp inflightOp;
        final java.util.ArrayDeque<GattOp> opQueue = new java.util.ArrayDeque<>();
    }
    private final Map<String, GattClientState> gattClients = new ConcurrentHashMap<>();

    private static final class RfcommListener {
        final String uuid;
        final BluetoothServerSocket serverSocket;
        volatile boolean stopped;
        RfcommListener(String uuid, BluetoothServerSocket ss) { this.uuid = uuid; this.serverSocket = ss; }
    }
    private final Map<String, RfcommListener> rfcommListeners = new ConcurrentHashMap<>();
    private final List<BluetoothSocket> activeRfcommSockets = new CopyOnWriteArrayList<>();

    private final BroadcastReceiver btReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context ctx, Intent intent) {
            if (closing || intent == null) return;
            String action = intent.getAction();
            if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                BluetoothDevice dev = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
                short rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, (short) -65);
                if (dev != null) emitClassicFound(dev, rssi);
            } else {
                sendAdapterAndBondedState();
            }
        }
    };

    public SailfishBluetoothBridge(Context ctx) throws IOException {
        this.context = ctx.getApplicationContext();
        this.btManager = context.getSystemService(BluetoothManager.class);
        SailfishBridgeHost.prepareSocketPath(SOCK_PATH);
        try {
            bound.bind(new LocalSocketAddress(SOCK_PATH, LocalSocketAddress.Namespace.FILESYSTEM));
            SailfishBridgeHost.chmodSocketOrThrow(SOCK_PATH, 0600);
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            try { bound.close(); } catch (IOException ignored) {}
            throw e;
        }
        IntentFilter filter = new IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED);
        filter.addAction(BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        filter.addAction(BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED);
        filter.addAction(BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_FOUND);
        if (Build.VERSION.SDK_INT >= 33) {
            context.registerReceiver(btReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
            context.registerReceiver(btReceiver, filter);
        }
        Thread t = new Thread(this::acceptLoop, "SfosBTBridge");
        t.setDaemon(true);
        t.start();
        Log.i(TAG, "SFOS_BT_BRIDGE=listening path=" + SOCK_PATH);
    }

    private BluetoothAdapter adapter() {
        return btManager != null ? btManager.getAdapter() : null;
    }

    private boolean hasPerm(String perm) {
        return context.checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED;
    }

    private String checkPerms(boolean needConnect, boolean needScan, boolean needAdvertise) {
        if (Build.VERSION.SDK_INT >= 31) {
            List<String> missing = new ArrayList<>();
            if (needConnect && !hasPerm(Manifest.permission.BLUETOOTH_CONNECT))
                missing.add("BLUETOOTH_CONNECT");
            if (needScan && !hasPerm(Manifest.permission.BLUETOOTH_SCAN))
                missing.add("BLUETOOTH_SCAN");
            if (needAdvertise && !hasPerm(Manifest.permission.BLUETOOTH_ADVERTISE))
                missing.add("BLUETOOTH_ADVERTISE");
            if (!missing.isEmpty()) return "Missing Android Bluetooth permissions: " + missing;
        }
        return null;
    }

    private String resolveAdapterAddress(BluetoothAdapter ad) {
        try {
            String sec = Settings.Secure.getString(context.getContentResolver(), "bluetooth_address");
            if (sec != null && BluetoothAdapter.checkBluetoothAddress(sec.toUpperCase(Locale.ROOT)))
                return sec.toUpperCase(Locale.ROOT);
        } catch (Throwable ignored) {}
        try {
            if (ad != null) {
                String a = ad.getAddress();
                if (a != null && BluetoothAdapter.checkBluetoothAddress(a.toUpperCase(Locale.ROOT)))
                    return a.toUpperCase(Locale.ROOT);
            }
        } catch (Throwable ignored) {}
        return "02:00:00:00:00:00";
    }

    private String resolveAdapterName(BluetoothAdapter ad) {
        try {
            if (ad != null && (Build.VERSION.SDK_INT < 31 || hasPerm(Manifest.permission.BLUETOOTH_CONNECT))) {
                String n = ad.getName();
                if (n != null && !n.isEmpty()) return n;
            }
        } catch (Throwable ignored) {}
        return Build.MODEL != null && !Build.MODEL.isEmpty() ? Build.MODEL : "Sailfish Android";
    }

    public void sendAdapterAndBondedState() {
        BluetoothAdapter ad = adapter();
        boolean powered = false;
        try { powered = ad != null && ad.isEnabled(); } catch (Throwable ignored) {}
        boolean hasLe = context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE);
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "adapter");
            obj.put("present", ad != null);
            obj.put("address", resolveAdapterAddress(ad));
            obj.put("name", resolveAdapterName(ad));
            obj.put("powered", powered);
            obj.put("le", hasLe);

            JSONArray bondedArr = new JSONArray();
            if (ad != null && powered && (Build.VERSION.SDK_INT < 31 || hasPerm(Manifest.permission.BLUETOOTH_CONNECT))) {
                Set<String> connectedAddrs = new HashSet<>();
                if (hasLe && btManager != null) {
                    for (int prof : new int[]{BluetoothProfile.GATT, BluetoothProfile.GATT_SERVER}) {
                        try {
                            for (BluetoothDevice d : btManager.getConnectedDevices(prof))
                                connectedAddrs.add(d.getAddress().toUpperCase(Locale.ROOT));
                        } catch (Throwable ignored) {}
                    }
                }
                try {
                    Set<BluetoothDevice> bonded = ad.getBondedDevices();
                    if (bonded != null) {
                        for (BluetoothDevice d : bonded) {
                            String mac = d.getAddress();
                            if (mac == null || !BluetoothAdapter.checkBluetoothAddress(mac)) continue;
                            String name = Build.VERSION.SDK_INT >= 30 ? d.getAlias() : d.getName();
                            if (name == null || name.isEmpty()) name = d.getName();
                            if (name == null || name.isEmpty()) name = mac;
                            BluetoothClass bc = d.getBluetoothClass();
                            int devClass = bc != null ? bc.getDeviceClass() : 0;
                            boolean isConn = connectedAddrs.contains(mac.toUpperCase(Locale.ROOT));
                            if (!isConn && sIsConnectedMethod != null) {
                                try {
                                    isConn = Boolean.TRUE.equals(sIsConnectedMethod.invoke(d));
                                } catch (Throwable ignored) {}
                            }
                            JSONObject dj = new JSONObject();
                            dj.put("addr", mac.toUpperCase(Locale.ROOT));
                            dj.put("name", name);
                            dj.put("cls", devClass);
                            dj.put("connected", isConn);
                            bondedArr.put(dj);
                        }
                    }
                } catch (Throwable ignored) {}
            }
            obj.put("bonded", bondedArr);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    private void emitClassicFound(BluetoothDevice dev, int rssi) {
        try {
            String addr = dev.getAddress();
            if (addr == null || !BluetoothAdapter.checkBluetoothAddress(addr)) return;
            String name = "";
            int devClass = 0;
            if (Build.VERSION.SDK_INT < 31 || hasPerm(Manifest.permission.BLUETOOTH_CONNECT)) {
                String n = dev.getName();
                if (n != null) name = n;
                BluetoothClass bc = dev.getBluetoothClass();
                if (bc != null) devClass = bc.getDeviceClass();
            }
            JSONObject msg = new JSONObject();
            msg.put("type", "scan");
            msg.put("addr", addr.toUpperCase(Locale.ROOT));
            msg.put("name", name);
            msg.put("cls", devClass);
            msg.put("rssi", rssi);
            msg.put("serviceData", new JSONObject());
            sendMessage(msg, null);
        } catch (Exception ignored) {}
    }

    private void sendMessage(JSONObject obj, FileDescriptor fd) {
        LocalSocket client = activeClient;
        if (client == null || closing) return;
        byte[] payload = obj.toString().getBytes(StandardCharsets.UTF_8);
        byte[] packet = new byte[4 + payload.length];
        packet[0] = (byte) ((payload.length >>> 24) & 0xff);
        packet[1] = (byte) ((payload.length >>> 16) & 0xff);
        packet[2] = (byte) ((payload.length >>> 8) & 0xff);
        packet[3] = (byte) (payload.length & 0xff);
        System.arraycopy(payload, 0, packet, 4, payload.length);
        synchronized (writeLock) {
            if (activeClient != client || closing) return;
            try {
                if (fd != null) client.setFileDescriptorsForSend(new FileDescriptor[]{fd});
                OutputStream out = client.getOutputStream();
                out.write(packet);
                out.flush();
            } catch (IOException e) {
                if (!closing) Log.w(TAG, "BT bridge write error: " + e.getMessage());
            } finally {
                if (fd != null) {
                    try { client.setFileDescriptorsForSend(null); } catch (Throwable ignored) {}
                }
            }
        }
    }

    private void sendReply(int id, boolean ok, String error, String b64Data) {
        if (id < 0) return;
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "reply");
            obj.put("id", id);
            obj.put("ok", ok);
            if (error != null && !error.isEmpty()) obj.put("error", error);
            if (b64Data != null) obj.put("data", b64Data);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    private boolean isAuthorizedPeer(LocalSocket client) {
        try {
            int uid = client.getPeerCredentials().getUid();
            return uid == 0 || uid == Process.myUid();
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Releases all active Bluetooth radio resources (BLE scan, Classic inquiry, advertisements,
     * GATT server/clients, and RFCOMM listeners/sockets) when the container client disconnects.
     */
    private void teardownClientSession() {
        handleScanStop();
        for (String k : new ArrayList<>(activeAdvs.keySet())) {
            handleAdvStop(k);
        }
        for (String k : new ArrayList<>(gattAppServices.keySet())) {
            handleGattServerClear(k);
        }
        synchronized (gattServerLock) {
            pendingGattAddId = -1;
            pendingGattQueue.clear();
            gattCharValues.clear();
            if (gattServer != null) {
                try { gattServer.close(); } catch (Throwable ignored) {}
                gattServer = null;
            }
        }
        for (String a : new ArrayList<>(gattClients.keySet())) {
            handleGattDisconnect(a);
        }
        for (String u : new ArrayList<>(rfcommListeners.keySet())) {
            handleRfcommUnlisten(u);
        }
        for (BluetoothSocket s : new ArrayList<>(activeRfcommSockets)) {
            try { s.close(); } catch (IOException ignored) {}
        }
        activeRfcommSockets.clear();
    }

    private void acceptLoop() {
        while (!closing) {
            try {
                final LocalSocket client = server.accept();
                if (closing || !isAuthorizedPeer(client)) {
                    Log.w(TAG, "Rejected unauthorized BT bridge peer");
                    try { client.close(); } catch (IOException ignored) {}
                    continue;
                }
                LocalSocket prev;
                synchronized (writeLock) {
                    prev = activeClient;
                    activeClient = null;
                }
                if (prev != null) {
                    try { prev.shutdownInput(); } catch (IOException ignored) {}
                    try { prev.close(); } catch (IOException ignored) {}
                    teardownClientSession();
                }
                synchronized (writeLock) {
                    activeClient = client;
                }
                Log.i(TAG, "SFOS_BT_BRIDGE=client_connected");
                Thread reader = new Thread(() -> handleClient(client), "SfosBTClient");
                reader.setDaemon(true);
                reader.start();
            } catch (IOException e) {
                if (!closing) Log.w(TAG, "BT accept: " + e.getMessage());
            }
        }
    }

    private void handleClient(LocalSocket client) {
        try {
            sendAdapterAndBondedState();
            readLoop(client);
        } finally {
            boolean wasActive = false;
            synchronized (writeLock) {
                if (activeClient == client) {
                    activeClient = null;
                    wasActive = true;
                }
            }
            if (wasActive) {
                teardownClientSession();
            }
            try { client.close(); } catch (IOException ignored) {}
            Log.i(TAG, "SFOS_BT_BRIDGE=client_disconnected");
        }
    }

    private void readLoop(LocalSocket client) {
        try {
            DataInputStream in = new DataInputStream(client.getInputStream());
            while (!closing && activeClient == client) {
                int len = in.readInt();
                if (len <= 0 || len > 512 * 1024) break;
                byte[] buf = new byte[len];
                in.readFully(buf);
                JSONObject req = new JSONObject(new String(buf, StandardCharsets.UTF_8));
                handleCommand(req);
            }
        } catch (Exception e) {
            if (!closing) Log.i(TAG, "BT bridge disconnected: " + e.getMessage());
        }
    }

    private void handleCommand(JSONObject req) {
        String cmd = req.optString("cmd", "");
        int id = req.optInt("id", -1);
        try {
            switch (cmd) {
                case "refresh":
                    sendAdapterAndBondedState();
                    sendReply(id, true, null, null);
                    break;
                case "adv_start":
                    handleAdvStart(id, req);
                    break;
                case "adv_stop":
                    handleAdvStop(req.optString("key", ""));
                    break;
                case "gatt_srv_set":
                    handleGattServerSet(id, req);
                    break;
                case "gatt_srv_clear":
                    handleGattServerClear(req.optString("key", ""));
                    break;
                case "scan_start":
                    handleScanStart(id, req);
                    break;
                case "scan_stop":
                    handleScanStop();
                    break;
                case "pair":
                    handlePair(id, req.optString("addr", ""));
                    break;
                case "gatt_connect":
                    handleGattConnect(id, req.optString("addr", ""));
                    break;
                case "gatt_disconnect":
                    handleGattDisconnect(req.optString("addr", ""));
                    break;
                case "gatt_read":
                    handleGattRead(id, req.optString("addr", ""),
                            req.optString("svc", ""), req.optString("chr", ""));
                    break;
                case "gatt_write":
                    handleGattWrite(id, req.optString("addr", ""),
                            req.optString("svc", ""), req.optString("chr", ""),
                            req.optString("data", ""));
                    break;
                case "rfcomm_listen":
                    handleRfcommListen(id, req.optString("uuid", ""),
                            req.optString("name", "Sailfish"), isInsecureRfcommRequested(req));
                    break;
                case "rfcomm_unlisten":
                    handleRfcommUnlisten(req.optString("uuid", ""));
                    break;
                case "rfcomm_connect":
                    handleRfcommConnect(id, req.optString("addr", ""),
                            req.optString("uuid", ""), isInsecureRfcommRequested(req));
                    break;
                default:
                    sendReply(id, false, "Unknown BT command: " + cmd, null);
                    break;
            }
        } catch (Throwable t) {
            Log.w(TAG, "BT cmd err cmd=" + cmd + " err=" + t);
            sendReply(id, false, t.getMessage() != null ? t.getMessage() : t.getClass().getSimpleName(), null);
        }
    }

    private static boolean isInsecureRfcommRequested(JSONObject req) {
        if (req.has("insecure")) {
            return req.optBoolean("insecure", false);
        }
        if (req.has("secure")) {
            return !req.optBoolean("secure", true);
        }
        return false;
    }

    private void handlePair(int id, String rawAddr) {
        String err = checkPerms(true, false, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        if (ad == null || !BluetoothAdapter.checkBluetoothAddress(addr)) {
            sendReply(id, false, "Invalid BT address", null);
            return;
        }
        try {
            BluetoothDevice dev = ad.getRemoteDevice(addr);
            boolean ok = dev.createBond();
            sendReply(id, ok, ok ? null : "createBond rejected", null);
        } catch (SecurityException se) {
            sendReply(id, false, "Bluetooth pair permission denied", null);
        }
    }

    private void handleAdvStart(int id, JSONObject req) {
        String err = checkPerms(false, false, true);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth disabled", null); return; }
        BluetoothLeAdvertiser advertiser = ad.getBluetoothLeAdvertiser();
        if (advertiser == null) { sendReply(id, false, "BLE advertising unsupported", null); return; }

        String key = req.optString("key", "default");
        handleAdvStop(key);
        AdvertiseSettings settings = new AdvertiseSettings.Builder()
                .setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_LOW_LATENCY)
                .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_HIGH)
                .setConnectable(req.optBoolean("connectable", true))
                .setTimeout(0)
                .build();
        AdvertiseData.Builder data = new AdvertiseData.Builder()
                .setIncludeDeviceName(false).setIncludeTxPowerLevel(false);
        JSONObject sd = req.optJSONObject("serviceData");
        if (sd != null) {
            for (Iterator<String> it = sd.keys(); it.hasNext(); ) {
                String u = it.next();
                data.addServiceData(ParcelUuid.fromString(u),
                        Base64.decode(sd.optString(u, ""), Base64.DEFAULT));
            }
        }
        JSONArray su = req.optJSONArray("serviceUuids");
        if (su != null) {
            for (int i = 0; i < su.length(); i++)
                data.addServiceUuid(ParcelUuid.fromString(su.optString(i)));
        }
        AdvertiseCallback cb = new AdvertiseCallback() {
            @Override public void onStartSuccess(AdvertiseSettings s) { sendReply(id, true, null, null); }
            @Override public void onStartFailure(int code) {
                activeAdvs.remove(key, this);
                sendReply(id, false, "BLE advertise failed: " + code, null);
            }
        };
        activeAdvs.put(key, cb);
        try { advertiser.startAdvertising(settings, data.build(), cb); }
        catch (SecurityException se) {
            activeAdvs.remove(key, cb);
            sendReply(id, false, "Advertise permission denied", null);
        }
    }

    private void handleAdvStop(String key) {
        AdvertiseCallback cb = activeAdvs.remove(key);
        if (cb == null) return;
        try {
            BluetoothAdapter ad = adapter();
            BluetoothLeAdvertiser adv = ad != null ? ad.getBluetoothLeAdvertiser() : null;
            if (adv != null) adv.stopAdvertising(cb);
        } catch (Throwable ignored) {}
    }

    private final BluetoothGattServerCallback gattServerCallback = new BluetoothGattServerCallback() {
        @Override public void onServiceAdded(int status, BluetoothGattService service) {
            int reqId = -1;
            boolean done = false;
            synchronized (gattServerLock) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    reqId = pendingGattAddId; pendingGattAddId = -1; pendingGattQueue.clear(); done = true;
                } else if (!pendingGattQueue.isEmpty() && gattServer != null) {
                    BluetoothGattService next = pendingGattQueue.poll();
                    if (!gattServer.addService(next)) {
                        reqId = pendingGattAddId; pendingGattAddId = -1; pendingGattQueue.clear();
                        done = true; status = BluetoothGatt.GATT_FAILURE;
                    }
                } else {
                    reqId = pendingGattAddId; pendingGattAddId = -1; done = true;
                }
            }
            if (done && reqId >= 0) {
                sendReply(reqId, status == BluetoothGatt.GATT_SUCCESS,
                        status == BluetoothGatt.GATT_SUCCESS ? null : ("GATT addService failed: " + status), null);
            }
        }

        @Override public void onCharacteristicReadRequest(BluetoothDevice device, int requestId, int offset,
                                                          BluetoothGattCharacteristic ch) {
            BluetoothGattServer srv;
            synchronized (gattServerLock) { srv = gattServer; }
            if (srv == null) return;
            String su = ch.getService() != null ? ch.getService().getUuid().toString().toLowerCase(Locale.ROOT) : "";
            String cu = ch.getUuid().toString().toLowerCase(Locale.ROOT);
            byte[] val = gattCharValues.get(su + "|" + cu);
            try {
                if (val == null) srv.sendResponse(device, requestId, BluetoothGatt.GATT_FAILURE, offset, null);
                else if (offset < 0 || offset > val.length)
                    srv.sendResponse(device, requestId, BluetoothGatt.GATT_INVALID_OFFSET, offset, null);
                else srv.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset,
                        Arrays.copyOfRange(val, offset, val.length));
            } catch (SecurityException ignored) {}
        }

        @Override public void onCharacteristicWriteRequest(BluetoothDevice device, int requestId,
                                                           BluetoothGattCharacteristic ch,
                                                           boolean preparedWrite, boolean responseNeeded,
                                                           int offset, byte[] value) {
            BluetoothGattServer srv;
            synchronized (gattServerLock) { srv = gattServer; }
            if (srv == null) return;
            String su = ch.getService() != null ? ch.getService().getUuid().toString().toLowerCase(Locale.ROOT) : "";
            String cu = ch.getUuid().toString().toLowerCase(Locale.ROOT);
            if (offset == 0 && value != null) {
                gattCharValues.put(su + "|" + cu, value.clone());
            }
            if (responseNeeded) {
                try {
                    srv.sendResponse(device, requestId,
                            offset == 0 ? BluetoothGatt.GATT_SUCCESS : BluetoothGatt.GATT_INVALID_OFFSET,
                            offset, value);
                } catch (SecurityException ignored) {}
            }
        }
    };

    private void handleGattServerSet(int id, JSONObject req) {
        String err = checkPerms(true, false, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        if (btManager == null) { sendReply(id, false, "BluetoothManager unavailable", null); return; }
        String key = req.optString("key", "default");
        handleGattServerClear(key);
        JSONArray svcs = req.optJSONArray("services");
        if (svcs == null || svcs.length() == 0) { sendReply(id, true, null, null); return; }
        List<BluetoothGattService> added = new ArrayList<>();
        synchronized (gattServerLock) {
            if (gattServer == null) {
                try { gattServer = btManager.openGattServer(context, gattServerCallback); }
                catch (SecurityException se) { sendReply(id, false, "GATT permission denied", null); return; }
            }
            if (gattServer == null) { sendReply(id, false, "openGattServer failed", null); return; }
            pendingGattAddId = id;
            pendingGattQueue.clear();
            for (int i = 0; i < svcs.length(); i++) {
                JSONObject sObj = svcs.optJSONObject(i);
                if (sObj == null) continue;
                String su = sObj.optString("uuid", "").toLowerCase(Locale.ROOT);
                BluetoothGattService svc = new BluetoothGattService(UUID.fromString(su),
                        sObj.optBoolean("primary", true)
                                ? BluetoothGattService.SERVICE_TYPE_PRIMARY
                                : BluetoothGattService.SERVICE_TYPE_SECONDARY);
                JSONArray chars = sObj.optJSONArray("chars");
                if (chars != null) {
                    for (int j = 0; j < chars.length(); j++) {
                        JSONObject cObj = chars.optJSONObject(j);
                        if (cObj == null) continue;
                        String cu = cObj.optString("uuid", "").toLowerCase(Locale.ROOT);
                        byte[] val = Base64.decode(cObj.optString("value", ""), Base64.DEFAULT);
                        gattCharValues.put(su + "|" + cu, val);
                        BluetoothGattCharacteristic ch = new BluetoothGattCharacteristic(
                                UUID.fromString(cu),
                                BluetoothGattCharacteristic.PROPERTY_READ
                                        | BluetoothGattCharacteristic.PROPERTY_WRITE
                                        | BluetoothGattCharacteristic.PROPERTY_WRITE_NO_RESPONSE,
                                BluetoothGattCharacteristic.PERMISSION_READ
                                        | BluetoothGattCharacteristic.PERMISSION_WRITE);
                        ch.setValue(val);
                        svc.addCharacteristic(ch);
                    }
                }
                added.add(svc);
                pendingGattQueue.add(svc);
            }
            gattAppServices.put(key, added);
            BluetoothGattService first = pendingGattQueue.poll();
            if (first == null || !gattServer.addService(first)) {
                pendingGattAddId = -1; pendingGattQueue.clear();
                sendReply(id, false, "addService rejected", null);
            }
        }
    }

    private void handleGattServerClear(String key) {
        List<BluetoothGattService> prev = gattAppServices.remove(key);
        if (prev == null) return;
        synchronized (gattServerLock) {
            if (gattServer != null) {
                for (BluetoothGattService s : prev) {
                    String su = s.getUuid().toString().toLowerCase(Locale.ROOT);
                    for (BluetoothGattCharacteristic c : s.getCharacteristics())
                        gattCharValues.remove(su + "|" + c.getUuid().toString().toLowerCase(Locale.ROOT));
                    try { gattServer.removeService(s); } catch (Throwable ignored) {}
                }
                if (gattAppServices.isEmpty()) {
                    try { gattServer.close(); } catch (Throwable ignored) {}
                    gattServer = null;
                }
            }
        }
    }

    private void handleScanStart(int id, JSONObject req) {
        String err = checkPerms(false, true, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth disabled", null); return; }

        handleScanStop();
        Set<String> uuids = new HashSet<>();
        JSONArray arr = req.optJSONArray("uuids");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                String u = arr.optString(i, "").toLowerCase(Locale.ROOT);
                if (!u.isEmpty()) uuids.add(u);
            }
        }

        if (uuids.isEmpty()) {
            try { ad.startDiscovery(); } catch (Throwable ignored) {}
        }

        BluetoothLeScanner scanner = ad.getBluetoothLeScanner();
        if (scanner != null) {
            ScanCallback cb = new ScanCallback() {
                @Override public void onScanResult(int callbackType, ScanResult result) { emitBleScanResult(result); }
                @Override public void onBatchScanResults(List<ScanResult> results) {
                    for (ScanResult r : results) emitBleScanResult(r);
                }
                @Override public void onScanFailed(int errorCode) {
                    Log.w(TAG, "SFOS_BT_SCAN=failed code=" + errorCode);
                }
            };
            synchronized (scanLock) {
                scanFilterUuids = uuids;
                activeScanCallback = cb;
                scanThrottle.clear();
            }
            ScanSettings settings = new ScanSettings.Builder()
                    .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                    .setReportDelay(0)
                    .build();
            try { scanner.startScan(null, settings, cb); }
            catch (SecurityException se) {
                synchronized (scanLock) { activeScanCallback = null; }
                sendReply(id, false, "BLE scan permission denied", null);
                return;
            }
        }
        Log.i(TAG, "SFOS_BT_SCAN=started filters=" + uuids.size());
        sendReply(id, true, null, null);
    }

    private void emitBleScanResult(ScanResult result) {
        if (result == null || result.getDevice() == null || result.getScanRecord() == null) return;
        String addr = result.getDevice().getAddress();
        if (addr == null || addr.isEmpty()) return;
        Set<String> filter;
        synchronized (scanLock) { filter = scanFilterUuids; }

        JSONObject sdJson = new JSONObject();
        Map<ParcelUuid, byte[]> sdMap = result.getScanRecord().getServiceData();
        int matched = 0;
        int hash = 17;
        if (sdMap != null) {
            for (Map.Entry<ParcelUuid, byte[]> e : sdMap.entrySet()) {
                if (e.getKey() == null || e.getValue() == null) continue;
                String u = e.getKey().getUuid().toString().toLowerCase(Locale.ROOT);
                if (!filter.isEmpty() && !filter.contains(u)) continue;
                try {
                    sdJson.put(u, Base64.encodeToString(e.getValue(), Base64.NO_WRAP));
                    hash = 31 * hash + u.hashCode() + Arrays.hashCode(e.getValue());
                    matched++;
                } catch (Exception ignored) {}
            }
        }
        if (!filter.isEmpty() && matched == 0) return;

        String name = result.getScanRecord().getDeviceName();
        if (name == null) {
            try {
                if (Build.VERSION.SDK_INT < 31 || hasPerm(Manifest.permission.BLUETOOTH_CONNECT))
                    name = result.getDevice().getName();
            } catch (Throwable ignored) {}
        }
        if ((name == null || name.isEmpty()) && matched == 0 && result.getRssi() < -75) return;

        String throttleKey = addr + "|" + hash;
        long now = System.currentTimeMillis();
        Long prev = scanThrottle.get(throttleKey);
        if (prev != null && now - prev < 3000L) return;
        scanThrottle.put(throttleKey, now);
        if (scanThrottle.size() > 256) scanThrottle.clear();

        try {
            JSONObject msg = new JSONObject();
            msg.put("type", "scan");
            msg.put("addr", addr.toUpperCase(Locale.ROOT));
            msg.put("name", name != null ? name : "");
            msg.put("rssi", result.getRssi());
            msg.put("serviceData", sdJson);
            sendMessage(msg, null);
        } catch (Exception ignored) {}
    }

    private void handleScanStop() {
        ScanCallback cb;
        synchronized (scanLock) {
            cb = activeScanCallback;
            activeScanCallback = null;
            scanThrottle.clear();
        }
        try {
            BluetoothAdapter ad = adapter();
            if (ad != null) {
                try { if (ad.isDiscovering()) ad.cancelDiscovery(); } catch (Throwable ignored) {}
                BluetoothLeScanner scanner = ad.getBluetoothLeScanner();
                if (cb != null && scanner != null) scanner.stopScan(cb);
            }
        } catch (Throwable ignored) {}
    }

    private void handleGattConnect(int id, String rawAddr) {
        String err = checkPerms(true, false, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        if (ad == null || !BluetoothAdapter.checkBluetoothAddress(addr)) {
            sendReply(id, false, "Invalid BLE address", null);
            return;
        }
        handleGattDisconnect(addr);
        GattClientState st = new GattClientState();
        st.connectReqId = id;
        gattClients.put(addr, st);
        BluetoothGattCallback cb = new BluetoothGattCallback() {
            @Override public void onConnectionStateChange(BluetoothGatt gatt, int status, int newState) {
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    st.connected = true;
                    try { if (!gatt.requestMtu(512)) gatt.discoverServices(); }
                    catch (SecurityException se) { failConnect("GATT permission denied"); }
                } else {
                    st.connected = false;
                    gattClients.remove(addr, st);
                    try { gatt.close(); } catch (Throwable ignored) {}
                    if (st.connectReqId >= 0) { int rid = st.connectReqId; st.connectReqId = -1; sendReply(rid, false, "GATT connect failed: " + status, null); }
                    failAllGattOps(st, "GATT disconnected");
                    sendGattConnEvent(addr, false, null);
                }
            }
            @Override public void onMtuChanged(BluetoothGatt gatt, int mtu, int status) {
                try { gatt.discoverServices(); } catch (SecurityException se) { failConnect("GATT permission denied"); }
            }
            @Override public void onServicesDiscovered(BluetoothGatt gatt, int status) {
                if (status != BluetoothGatt.GATT_SUCCESS) { failConnect("discoverServices failed: " + status); return; }
                JSONArray svcs = new JSONArray();
                for (BluetoothGattService svc : gatt.getServices()) {
                    try {
                        JSONObject sObj = new JSONObject();
                        sObj.put("uuid", svc.getUuid().toString().toLowerCase(Locale.ROOT));
                        JSONArray chrs = new JSONArray();
                        for (BluetoothGattCharacteristic ch : svc.getCharacteristics())
                            chrs.put(ch.getUuid().toString().toLowerCase(Locale.ROOT));
                        sObj.put("chars", chrs);
                        svcs.put(sObj);
                    } catch (Exception ignored) {}
                }
                sendGattConnEvent(addr, true, svcs);
                int rid = st.connectReqId; st.connectReqId = -1;
                sendReply(rid, true, null, null);
            }
            @SuppressWarnings("deprecation")
            @Override public void onCharacteristicRead(BluetoothGatt gatt, BluetoothGattCharacteristic ch, int status) {
                if (Build.VERSION.SDK_INT >= 33) return;
                deliverRead(status, ch.getValue());
            }
            @Override public void onCharacteristicRead(BluetoothGatt gatt, BluetoothGattCharacteristic ch, byte[] value, int status) {
                deliverRead(status, value);
            }
            @Override public void onCharacteristicWrite(BluetoothGatt gatt, BluetoothGattCharacteristic ch, int status) {
                int rid = completeInflightGattOp(st, true);
                if (rid >= 0) {
                    sendReply(rid, status == BluetoothGatt.GATT_SUCCESS,
                            status == BluetoothGatt.GATT_SUCCESS ? null : ("GATT write failed: " + status), null);
                }
            }
            private void deliverRead(int status, byte[] val) {
                int rid = completeInflightGattOp(st, false);
                if (rid >= 0) {
                    if (status == BluetoothGatt.GATT_SUCCESS && val != null)
                        sendReply(rid, true, null, Base64.encodeToString(val, Base64.NO_WRAP));
                    else sendReply(rid, false, "GATT read failed: " + status, null);
                }
            }
            private void failConnect(String e) {
                int rid = st.connectReqId; st.connectReqId = -1; sendReply(rid, false, e, null);
            }
        };
        try {
            st.gatt = ad.getRemoteDevice(addr).connectGatt(context, false, cb, BluetoothDevice.TRANSPORT_LE);
            if (st.gatt == null) { gattClients.remove(addr, st); sendReply(id, false, "connectGatt null", null); }
        } catch (SecurityException se) {
            gattClients.remove(addr, st);
            sendReply(id, false, "GATT connect permission denied", null);
        }
    }

    private void sendGattConnEvent(String addr, boolean connected, JSONArray svcs) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "gatt_conn");
            obj.put("addr", addr);
            obj.put("connected", connected);
            if (svcs != null) obj.put("services", svcs);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    @SuppressWarnings("deprecation")
    private void pumpNextGattOp(GattClientState st) {
        while (true) {
            GattOp next;
            synchronized (st) {
                if (st.inflightOp != null || !st.connected || st.gatt == null) return;
                next = st.opQueue.poll();
                if (next == null) return;
                st.inflightOp = next;
            }
            boolean started = false;
            String errMsg = next.isWrite ? "writeCharacteristic rejected" : "readCharacteristic rejected";
            try {
                if (next.isWrite) {
                    if (Build.VERSION.SDK_INT >= 33) {
                        started = st.gatt.writeCharacteristic(
                                next.ch, next.data, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) == 0;
                    } else {
                        next.ch.setValue(next.data);
                        started = st.gatt.writeCharacteristic(next.ch);
                    }
                } else {
                    started = st.gatt.readCharacteristic(next.ch);
                }
            } catch (SecurityException se) {
                errMsg = "GATT permission denied";
            }
            if (started) return;
            synchronized (st) {
                if (st.inflightOp == next) st.inflightOp = null;
            }
            sendReply(next.reqId, false, errMsg, null);
        }
    }

    private int completeInflightGattOp(GattClientState st, boolean expectWrite) {
        int rid = -1;
        synchronized (st) {
            if (st.inflightOp != null && st.inflightOp.isWrite == expectWrite) {
                rid = st.inflightOp.reqId;
                st.inflightOp = null;
            }
        }
        pumpNextGattOp(st);
        return rid;
    }

    private void failAllGattOps(GattClientState st, String reason) {
        List<GattOp> failed = new ArrayList<>();
        synchronized (st) {
            if (st.inflightOp != null) { failed.add(st.inflightOp); st.inflightOp = null; }
            while (!st.opQueue.isEmpty()) failed.add(st.opQueue.poll());
        }
        for (GattOp op : failed) sendReply(op.reqId, false, reason, null);
    }

    private void handleGattRead(int id, String rawAddr, String svcUuid, String chrUuid) {
        GattClientState st = gattClients.get(rawAddr.toUpperCase(Locale.ROOT));
        if (st == null || st.gatt == null || !st.connected) { sendReply(id, false, "GATT not connected", null); return; }
        BluetoothGattService svc = st.gatt.getService(UUID.fromString(svcUuid));
        BluetoothGattCharacteristic ch = svc != null ? svc.getCharacteristic(UUID.fromString(chrUuid)) : null;
        if (ch == null) { sendReply(id, false, "Characteristic not found", null); return; }
        synchronized (st) {
            st.opQueue.add(new GattOp(id, false, ch, null));
        }
        pumpNextGattOp(st);
    }

    private void handleGattWrite(int id, String rawAddr, String svcUuid, String chrUuid, String b64) {
        GattClientState st = gattClients.get(rawAddr.toUpperCase(Locale.ROOT));
        if (st == null || st.gatt == null || !st.connected) { sendReply(id, false, "GATT not connected", null); return; }
        BluetoothGattService svc = st.gatt.getService(UUID.fromString(svcUuid));
        BluetoothGattCharacteristic ch = svc != null ? svc.getCharacteristic(UUID.fromString(chrUuid)) : null;
        if (ch == null) { sendReply(id, false, "Characteristic not found", null); return; }
        byte[] data = Base64.decode(b64, Base64.DEFAULT);
        synchronized (st) {
            st.opQueue.add(new GattOp(id, true, ch, data));
        }
        pumpNextGattOp(st);
    }

    private void handleGattDisconnect(String rawAddr) {
        GattClientState st = gattClients.remove(rawAddr.toUpperCase(Locale.ROOT));
        if (st == null || st.gatt == null) return;
        st.connected = false;
        if (st.connectReqId >= 0) {
            int rid = st.connectReqId;
            st.connectReqId = -1;
            sendReply(rid, false, "GATT disconnected", null);
        }
        failAllGattOps(st, "GATT disconnected");
        try { st.gatt.disconnect(); } catch (Throwable ignored) {}
        try { st.gatt.close(); } catch (Throwable ignored) {}
    }

    private void handleRfcommListen(int id, String uuidStr, String name, boolean insecure) {
        String err = checkPerms(true, false, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth disabled", null); return; }
        String key = uuidStr.toLowerCase(Locale.ROOT);
        handleRfcommUnlisten(key);
        try {
            String svcName = name.isEmpty() ? "Sailfish" : name;
            UUID parsedUuid = UUID.fromString(key);
            BluetoothServerSocket ss = insecure
                    ? ad.listenUsingInsecureRfcommWithServiceRecord(svcName, parsedUuid)
                    : ad.listenUsingRfcommWithServiceRecord(svcName, parsedUuid);
            RfcommListener l = new RfcommListener(key, ss);
            rfcommListeners.put(key, l);
            Thread t = new Thread(() -> {
                while (!closing && !l.stopped) {
                    try {
                        BluetoothSocket sock = ss.accept();
                        String remote = sock.getRemoteDevice() != null ? sock.getRemoteDevice().getAddress() : "00:00:00:00:00:00";
                        bridgeRfcommSocket(sock, key, remote.toUpperCase(Locale.ROOT), -1);
                    } catch (IOException e) { break; }
                }
            }, "SfosRFCOMM");
            t.setDaemon(true);
            t.start();
            sendReply(id, true, null, null);
        } catch (Exception e) {
            sendReply(id, false, "RFCOMM listen failed: " + e.getMessage(), null);
        }
    }

    private void handleRfcommUnlisten(String uuidStr) {
        RfcommListener l = rfcommListeners.remove(uuidStr.toLowerCase(Locale.ROOT));
        if (l == null) return;
        l.stopped = true;
        try { l.serverSocket.close(); } catch (IOException ignored) {}
    }

    private void handleRfcommConnect(int id, String rawAddr, String uuidStr, boolean insecure) {
        String err = checkPerms(true, false, false);
        if (err != null) { sendReply(id, false, err, null); return; }
        BluetoothAdapter ad = adapter();
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        String uuid = uuidStr.toLowerCase(Locale.ROOT);
        if (ad == null || !BluetoothAdapter.checkBluetoothAddress(addr)) {
            sendReply(id, false, "Invalid BT MAC", null);
            return;
        }
        Thread t = new Thread(() -> {
            BluetoothSocket sock = null;
            try {
                BluetoothDevice dev = ad.getRemoteDevice(addr);
                UUID parsedUuid = UUID.fromString(uuid);
                sock = insecure
                        ? dev.createInsecureRfcommSocketToServiceRecord(parsedUuid)
                        : dev.createRfcommSocketToServiceRecord(parsedUuid);
                sock.connect();
                bridgeRfcommSocket(sock, uuid, addr, id);
            } catch (Exception e) {
                if (sock != null) try { sock.close(); } catch (IOException ignored) {}
                sendReply(id, false, "RFCOMM connect failed: " + e.getMessage(), null);
            }
        }, "SfosRFCOMMConn");
        t.setDaemon(true);
        t.start();
    }

    private void bridgeRfcommSocket(BluetoothSocket btSock, String uuid, String remoteAddr, int reqId) {
        FileDescriptor hostFd = new FileDescriptor();
        FileDescriptor peerFd = new FileDescriptor();
        try { Os.socketpair(OsConstants.AF_UNIX, OsConstants.SOCK_STREAM, 0, hostFd, peerFd); }
        catch (Exception e) {
            try { btSock.close(); } catch (IOException ignored) {}
            if (reqId >= 0) sendReply(reqId, false, "socketpair failed", null);
            return;
        }
        activeRfcommSockets.add(btSock);
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", reqId >= 0 ? "rfcomm_out" : "rfcomm_in");
            if (reqId >= 0) { obj.put("id", reqId); obj.put("ok", true); }
            obj.put("uuid", uuid);
            obj.put("addr", remoteAddr);
            sendMessage(obj, peerFd);
        } catch (Exception e) {
            try { Os.close(peerFd); } catch (Exception ignored) {}
            try { Os.close(hostFd); } catch (Exception ignored) {}
            try { btSock.close(); } catch (IOException ignored) {}
            activeRfcommSockets.remove(btSock);
            return;
        }
        try { Os.close(peerFd); } catch (Exception ignored) {}
        final AtomicBoolean cleaned = new AtomicBoolean(false);
        Runnable cleanup = () -> {
            if (!cleaned.compareAndSet(false, true)) return;
            activeRfcommSockets.remove(btSock);
            try { btSock.close(); } catch (IOException ignored) {}
            try { Os.close(hostFd); } catch (Exception ignored) {}
        };
        Thread rx = new Thread(() -> {
            byte[] buf = new byte[16384];
            try (InputStream in = btSock.getInputStream(); FileOutputStream out = new FileOutputStream(hostFd)) {
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            } catch (IOException ignored) {} finally { cleanup.run(); }
        }, "SfosBTRx");
        Thread tx = new Thread(() -> {
            byte[] buf = new byte[16384];
            try (FileInputStream in = new FileInputStream(hostFd); OutputStream out = btSock.getOutputStream()) {
                for (int n; (n = in.read(buf)) > 0; ) { out.write(buf, 0, n); out.flush(); }
            } catch (IOException ignored) {} finally { cleanup.run(); }
        }, "SfosBTTx");
        rx.setDaemon(true); tx.setDaemon(true);
        rx.start(); tx.start();
    }

    @Override
    public void close() {
        closing = true;
        try { context.unregisterReceiver(btReceiver); } catch (Throwable ignored) {}
        teardownClientSession();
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
    }
}
