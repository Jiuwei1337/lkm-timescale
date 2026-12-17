package com.lkm.uidspeed;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.PixelFormat;
import android.graphics.SurfaceTexture;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.TextureView;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.Toast;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

public class OverlayService extends Service implements TextureView.SurfaceTextureListener {
    private static final String TAG = "UidSpeedOverlay";
    private static final String CHANNEL_ID = "uidspeed_overlay";
    private static final int NOTIF_ID = 1001;

    static {
        System.loadLibrary("uid_speed_imgui");
    }

    public static volatile boolean sRunning = false;
    public static volatile boolean sSurfaceReady = false;
    public static volatile String sLastError = "";

    private WindowManager wm;
    private WindowManager.LayoutParams lp;
    private FrameLayout rootContainer;
    private TextureView textureView;
    private Surface renderSurface;
    private SurfaceTexture activeSurfaceTexture;

    private HandlerThread glThread;
    private Handler glHandler;
    private Handler mainHandler;
    private ExecutorService rootExec;
    private RootBridge root;

    private float density;
    private int screenW;
    private int screenH;
    private int savedPanelW;
    private int savedPanelH;
    private boolean collapsed = false;
    private volatile boolean shuttingDown = false;

    private int cachedUid = 0;
    private String cachedPkg = "";
    private int lastActiveScale = 2000;
    private int pausedUid = 0;
    private boolean processPaused = false;
    private long prevGettime = 0, prevSleep = 0, prevVdso = 0, prevCntvct = 0;
    private long prevTsMs = 0;
    private String lastMsg = "就緒";

    private float downRawX, downRawY;
    private int startLpX, startLpY;
    private int startLpW, startLpH;
    private boolean draggingWindow = false;
    private boolean resizingWindow = false;
    private boolean touchStarted = false;

    private final Runnable telemetryTask = new Runnable() {
        @Override
        public void run() {
            if (shuttingDown) return;
            refreshStatusAsync();
            if (!collapsed) {
                mainHandler.postDelayed(this, 500);
            }
        }
    };

    private void startForegroundCompat() {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            NotificationChannel ch = new NotificationChannel(
                    CHANNEL_ID, "UidSpeed 懸浮窗", NotificationManager.IMPORTANCE_LOW);
            ch.setSound(null, null);
            ch.enableVibration(false);
            nm.createNotificationChannel(ch);
        }
        Notification.Builder nb = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        Notification notif = nb
                .setContentTitle("UidSpeed 懸浮窗運行中")
                .setContentText("點擊面板內「退出」即可卸載並關閉")
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setOngoing(true)
                .build();
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        } else {
            startForeground(NOTIF_ID, notif);
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        sRunning = true;
        sSurfaceReady = false;
        sLastError = "";
        Log.i(TAG, "OverlayService onCreate");
        startForegroundCompat();

        wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        DisplayMetrics dm = getResources().getDisplayMetrics();
        density = dm.density;
        screenW = dm.widthPixels;
        screenH = dm.heightPixels;

        mainHandler = new Handler(Looper.getMainLooper());
        glThread = new HandlerThread("ImGuiGL");
        glThread.start();
        glHandler = new Handler(glThread.getLooper());
        rootExec = Executors.newSingleThreadExecutor();
        root = new RootBridge();

        rootContainer = new FrameLayout(this);
        textureView = new TextureView(this);
        textureView.setOpaque(false);
        textureView.setSurfaceTextureListener(this);
        textureView.setOnTouchListener((v, ev) -> handleTouch(ev));
        rootContainer.addView(textureView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        savedPanelW = defaultPanelWidth();
        savedPanelH = defaultPanelHeight();
        int w = savedPanelW;
        int h = savedPanelH;
        lp = new WindowManager.LayoutParams(
                w, h,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.START;
        lp.x = Math.max(16, (screenW - w) / 2);
        lp.y = Math.max(80, screenH / 7);
        lp.setTitle("UidSpeedOverlay");

        try {
            wm.addView(rootContainer, lp);
            Log.i(TAG, "OverlayService created " + w + "x" + h + " density=" + density);
        } catch (Throwable t) {
            sLastError = t.getClass().getSimpleName() + ": " + t.getMessage();
            sRunning = false;
            Log.e(TAG, "wm.addView failed", t);
            Toast.makeText(this, "建立懸浮窗失敗：" + t.getMessage(), Toast.LENGTH_LONG).show();
            stopSelf();
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String act = intent != null ? intent.getAction() : "null";
        Log.i(TAG, "onStartCommand action=" + act + " collapsed=" + collapsed);
        if (intent != null && "SHOW".equals(intent.getAction())) {
            if (collapsed && rootContainer != null) {
                setCollapsed(false);
            } else {
                glHandler.post(() -> {
                    if (!shuttingDown && renderSurface != null) {
                        nativeRender();
                    }
                });
            }
        }
        return START_NOT_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private int barWidth() {
        return Math.round(132 * density);
    }

    private int barHeight() {
        return Math.round(30 * density);
    }

    private int defaultPanelWidth() {
        return Math.min(screenW - 24, Math.round(292 * density));
    }

    private int defaultPanelHeight() {
        return Math.min(screenH - 96, Math.round(336 * density));
    }

    private int minPanelWidth() {
        return Math.round(220 * density);
    }

    private int minPanelHeight() {
        return Math.round(230 * density);
    }

    private void applyWindowSize(int w, int h) {
        int clampedW = Math.max(80, Math.min(screenW - 8, w));
        int clampedH = Math.max(60, Math.min(screenH - 8, h));
        lp.width = clampedW;
        lp.height = clampedH;
        lp.x = Math.max(0, Math.min(screenW - lp.width, lp.x));
        lp.y = Math.max(0, Math.min(screenH - lp.height, lp.y));
        if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
        if (activeSurfaceTexture != null) activeSurfaceTexture.setDefaultBufferSize(clampedW, clampedH);
    }

    private boolean handleTouch(MotionEvent ev) {
        if (shuttingDown) return true;
        int act = ev.getActionMasked();
        float x = ev.getX();
        float y = ev.getY();
        float rx = ev.getRawX();
        float ry = ev.getRawY();
        float slop = 10f * density;

        if (collapsed) {
            if (act == MotionEvent.ACTION_DOWN) {
                downRawX = rx;
                downRawY = ry;
                startLpX = lp.x;
                startLpY = lp.y;
                draggingWindow = false;
                resizingWindow = false;
            } else if (act == MotionEvent.ACTION_MOVE) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                if (draggingWindow || Math.abs(dx) + Math.abs(dy) > slop) {
                    draggingWindow = true;
                    lp.x = Math.max(0, Math.min(screenW - lp.width, Math.round(startLpX + dx)));
                    lp.y = Math.max(0, Math.min(screenH - lp.height, Math.round(startLpY + dy)));
                    if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
                }
            } else if (act == MotionEvent.ACTION_UP) {
                if (!draggingWindow) {
                    setCollapsed(false);
                }
            }
            return true;
        }

        float headerH = 26f * density;
        float dragZoneMaxX = lp.width - 78f * density;
        float resizeZone = 40f * density;
        if (act == MotionEvent.ACTION_DOWN) {
            downRawX = rx;
            downRawY = ry;
            startLpX = lp.x;
            startLpY = lp.y;
            startLpW = lp.width;
            startLpH = lp.height;
            draggingWindow = false;
            resizingWindow = (x >= lp.width - resizeZone && y >= lp.height - resizeZone);
            if (resizingWindow) {
                touchStarted = false;
                return true;
            }
            touchStarted = (y < headerH && x < dragZoneMaxX);
            if (!touchStarted) {
                forwardTouch(0, x, y);
            }
        } else if (act == MotionEvent.ACTION_MOVE) {
            if (resizingWindow) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                int maxW = Math.max(minPanelWidth(), screenW - lp.x - 8);
                int maxH = Math.max(minPanelHeight(), screenH - lp.y - 8);
                int newW = Math.max(minPanelWidth(), Math.min(maxW, Math.round(startLpW + dx)));
                int newH = Math.max(minPanelHeight(), Math.min(maxH, Math.round(startLpH + dy)));
                if (Math.abs(newW - lp.width) >= 4 || Math.abs(newH - lp.height) >= 4) {
                    savedPanelW = newW;
                    savedPanelH = newH;
                    applyWindowSize(newW, newH);
                    final int fw = lp.width, fh = lp.height;
                    glHandler.post(() -> {
                        if (!shuttingDown) {
                            nativeResize(fw, fh);
                            nativeRender();
                        }
                    });
                }
                return true;
            }
            if (touchStarted) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                if (draggingWindow || Math.abs(dx) + Math.abs(dy) > slop) {
                    draggingWindow = true;
                    lp.x = Math.max(0, Math.min(screenW - lp.width, Math.round(startLpX + dx)));
                    lp.y = Math.max(0, Math.min(screenH - lp.height, Math.round(startLpY + dy)));
                    if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
                }
            } else {
                forwardTouch(2, x, y);
            }
        } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
            if (resizingWindow) {
                resizingWindow = false;
                final int fw = lp.width, fh = lp.height;
                glHandler.post(() -> {
                    if (!shuttingDown) {
                        nativeResize(fw, fh);
                        nativeRender();
                    }
                });
                if (textureView != null) textureView.postInvalidate();
                return true;
            }
            if (touchStarted) {
                if (!draggingWindow && act == MotionEvent.ACTION_UP) {
                    setCollapsed(true);
                }
                touchStarted = false;
            } else {
                forwardTouch(1, x, y);
            }
        }
        return true;
    }

    private void forwardTouch(final int action, final float x, final float y) {
        glHandler.post(() -> {
            nativeTouch(action, x, y);
            nativeRender();
            if (action == 1) {
                nativeRender();
            }
        });
    }

    private void setCollapsed(boolean collapse) {
        if (collapsed == collapse) return;
        if (collapse && !collapsed) {
            savedPanelW = lp.width;
            savedPanelH = lp.height;
        }
        collapsed = collapse;
        final int tw = collapse ? barWidth() : Math.max(minPanelWidth(), savedPanelW);
        final int th = collapse ? barHeight() : Math.max(minPanelHeight(), savedPanelH);
        applyWindowSize(tw, th);
        glHandler.post(() -> {
            if (shuttingDown) return;
            nativeSetCollapsed(collapse);
            nativeResize(lp.width, lp.height);
            nativeRender();
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
        mainHandler.postDelayed(() -> {
            if (shuttingDown) return;
            glHandler.post(() -> {
                if (!shuttingDown) {
                    nativeResize(lp.width, lp.height);
                    nativeRender();
                }
            });
            if (textureView != null) textureView.postInvalidate();
        }, 90);
        mainHandler.removeCallbacks(telemetryTask);
        if (!collapse) {
            refreshStatusAsync();
            mainHandler.postDelayed(telemetryTask, 500);
        }
    }

    private void refreshStatusAsync() {
        rootExec.execute(() -> {
            if (shuttingDown) return;
            RootBridge.Status st = root.readStatus(cachedPkg);
            long now = System.currentTimeMillis();
            double dt = (prevTsMs > 0 && now > prevTsMs) ? (now - prevTsMs) / 1000.0 : 1.0;
            long rGt = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsGettime - prevGettime) / dt)) : 0;
            long rSl = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsSleep - prevSleep) / dt)) : 0;
            long rVd = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsVdso - prevVdso) / dt)) : 0;
            long rVc = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsCntvct - prevCntvct) / dt)) : 0;
            prevGettime = st.hitsGettime;
            prevSleep = st.hitsSleep;
            prevVdso = st.hitsVdso;
            prevCntvct = st.hitsCntvct;
            prevTsMs = now;

            if (st.enabled && st.softOff && st.uid > 1000 && !root.isUidRunning(st.uid)) {
                root.writeProc("off force");
                st = root.readStatus(cachedPkg);
                lastMsg = "目標已退出，自動歸零關閉";
            }

            if (st.uid > 0) cachedUid = st.uid;
            if (st.uid > 0 && st.targetPkg != null && !st.targetPkg.isEmpty()) {
                cachedPkg = st.targetPkg;
            }
            if (st.scaleMilli > 0) lastActiveScale = st.scaleMilli;

            final RootBridge.Status fst = st;
            glHandler.post(() -> {
                if (shuttingDown) return;
                nativeUpdateState(
                        fst.rootOk, fst.lkmLoaded, fst.enabled, fst.softOff, fst.uid, fst.scaleMilli,
                        lastActiveScale, fst.scaleRealtime, fst.scaleSleep, fst.trapCntvct,
                        processPaused, fst.totalJumpMs, rVd, rVc, rGt, rSl,
                        fst.targetPkg, lastMsg);
                nativeRender();
            });
        });
    }

    public void onNativeAction(final String action, final String arg) {
        if ("collapse".equals(action)) {
            mainHandler.post(() -> setCollapsed(true));
            return;
        }
        if ("quit".equals(action)) {
            mainHandler.post(this::quitAll);
            return;
        }
        rootExec.execute(() -> {
            if (shuttingDown) return;
            switch (action) {
                case "retry_root": {
                    boolean ok = root.checkRoot();
                    lastMsg = ok ? "Root 已授權" : "尚未獲得 Root 權限";
                    break;
                }
                case "load_lkm": {
                    RootBridge.CmdResult r = root.loadLkm();
                    lastMsg = (r.exitCode == 0) ? "模組已載入" : ("載入失敗: " + r.output);
                    break;
                }
                case "lock_fg": {
                    RootBridge.FgApp app = root.detectForegroundApp();
                    if (app == null) {
                        lastMsg = "未識別到可鎖定的前台應用";
                    } else {
                        cachedPkg = app.pkg;
                        cachedUid = app.uid;
                        int targetScale = lastActiveScale > 0 ? lastActiveScale : 2000;
                        RootBridge.CmdResult r = root.writeProc("uid " + app.uid + " scale " + targetScale);
                        lastMsg = (r.exitCode == 0) ? ("已鎖定 " + app.pkg) : ("設定失敗: " + r.output);
                    }
                    break;
                }
                case "set_scale": {
                    int milli = parseIntSafe(arg, 1000);
                    if (milli > 0) lastActiveScale = milli;
                    RootBridge.CmdResult r = root.writeProc("scale " + milli);
                    lastMsg = (r.exitCode == 0)
                            ? (milli == 0 ? "已凍結時間 (0x)" : String.format("倍率: %.2fx", milli / 1000.0))
                            : ("設定失敗: 請先鎖定目標");
                    break;
                }
                case "freeze_toggle": {
                    RootBridge.Status cur = root.readStatus(cachedPkg);
                    if (!cur.enabled && cachedUid <= 1000) {
                        lastMsg = "請先點擊「鎖定前台」";
                        break;
                    }
                    if (!cur.enabled && cachedUid > 1000) {
                        root.writeProc("uid " + cachedUid + " scale 0");
                        lastMsg = "已凍結時間 (0x)";
                    } else if (cur.scaleMilli == 0) {
                        int resume = lastActiveScale > 0 ? lastActiveScale : 1000;
                        root.writeProc("scale " + resume);
                        lastMsg = String.format("已解凍恢復 %.2fx", resume / 1000.0);
                    } else {
                        lastActiveScale = cur.scaleMilli;
                        root.writeProc("scale 0");
                        lastMsg = "已凍結時間 (0x)";
                    }
                    break;
                }
                case "jump": {
                    long ms = parseLongSafe(arg, 0);
                    if (ms == 0) {
                        lastMsg = "跳轉秒數為 0，請先點 -10s/+10s";
                        break;
                    }
                    RootBridge.Status cur = root.readStatus(cachedPkg);
                    String jCmd = "jump " + ms + (ms < 0 ? " force" : "");
                    if (!cur.enabled && cachedUid > 1000) {
                        jCmd = "uid " + cachedUid + " " + jCmd;
                    }
                    RootBridge.CmdResult r = root.writeProc(jCmd);
                    String out = r.output != null ? r.output.trim() : "";
                    lastMsg = (r.exitCode == 0)
                            ? ("已跳轉 " + (ms > 0 ? "+" : "") + (ms / 1000.0) + "s")
                            : ("跳轉失敗(" + r.exitCode + "): " + (out.isEmpty() ? "請先鎖定目標 App" : out));
                    break;
                }
                case "set_rt":
                    root.writeProc("realtime " + ("1".equals(arg) ? "1" : "0"));
                    lastMsg = "牆上時間: " + ("1".equals(arg) ? "開" : "關");
                    break;
                case "set_sleep":
                    root.writeProc("sleep " + ("1".equals(arg) ? "1" : "0"));
                    lastMsg = "睡眠縮放: " + ("1".equals(arg) ? "開" : "關");
                    break;
                case "set_vct":
                    root.writeProc("vct " + ("1".equals(arg) ? "1" : "0"));
                    lastMsg = "vDSO/CNTVCT: " + ("1".equals(arg) ? "開" : "關");
                    break;
                case "set_pause": {
                    boolean want = "1".equals(arg);
                    if (cachedUid > 1000) {
                        root.setProcessPaused(cachedUid, want);
                        processPaused = want;
                        pausedUid = want ? cachedUid : 0;
                        lastMsg = want ? ("已掛起 UID " + cachedUid) : "已恢復進程";
                    } else {
                        lastMsg = "無有效目標 UID";
                    }
                    break;
                }
                case "off":
                    if (processPaused && pausedUid > 1000) {
                        root.setProcessPaused(pausedUid, false);
                        processPaused = false;
                        pausedUid = 0;
                    }
                    if (cachedUid <= 1000 || !root.isUidRunning(cachedUid)) {
                        root.writeProc("off force");
                        lastMsg = "已徹底關閉加速 (OFF)";
                    } else {
                        root.writeProc("off");
                        RootBridge.Status after = root.readStatus(cachedPkg);
                        if (after.softOff) {
                            lastMsg = String.format("已平滑回 1.0x (保偏移 %+.1fs 防卡死)", after.monoOffsetMs / 1000.0);
                        } else {
                            lastMsg = "已關閉加速 (OFF)";
                        }
                    }
                    break;
            }
            refreshStatusAsync();
        });
    }

    private void quitAll() {
        if (shuttingDown) return;
        shuttingDown = true;
        mainHandler.removeCallbacks(telemetryTask);
        rootExec.execute(() -> {
            root.safeUnloadAndClose(processPaused ? pausedUid : 0);
            mainHandler.post(() -> {
                stopForeground(STOP_FOREGROUND_REMOVE);
                stopSelf();
                System.exit(0);
            });
        });
    }

    private int parseIntSafe(String s, int def) {
        try { return Integer.parseInt(s); } catch (Throwable t) { return def; }
    }

    private long parseLongSafe(String s, long def) {
        try { return Long.parseLong(s); } catch (Throwable t) { return def; }
    }

    @Override
    public void onSurfaceTextureAvailable(SurfaceTexture surfaceTexture, int width, int height) {
        Log.i(TAG, "onSurfaceTextureAvailable " + width + "x" + height);
        activeSurfaceTexture = surfaceTexture;
        surfaceTexture.setDefaultBufferSize(width, height);
        renderSurface = new Surface(surfaceTexture);
        glHandler.post(() -> {
            nativeInit(renderSurface, width, height, density);
            nativeSetCollapsed(collapsed);
            nativeRender();
            sSurfaceReady = true;
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
        refreshStatusAsync();
        if (!collapsed) {
            mainHandler.postDelayed(telemetryTask, 500);
        }
    }

    @Override
    public void onSurfaceTextureSizeChanged(SurfaceTexture surfaceTexture, int width, int height) {
        Log.i(TAG, "onSurfaceTextureSizeChanged " + width + "x" + height);
        activeSurfaceTexture = surfaceTexture;
        surfaceTexture.setDefaultBufferSize(width, height);
        glHandler.post(() -> {
            nativeResize(width, height);
            nativeRender();
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
    }

    @Override
    public boolean onSurfaceTextureDestroyed(SurfaceTexture surfaceTexture) {
        activeSurfaceTexture = null;
        CountDownLatch latch = new CountDownLatch(1);
        glHandler.post(() -> {
            nativeDestroy();
            latch.countDown();
        });
        try { latch.await(800, TimeUnit.MILLISECONDS); } catch (InterruptedException ignored) {}
        if (renderSurface != null) {
            renderSurface.release();
            renderSurface = null;
        }
        return true;
    }

    @Override
    public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {}

    @Override
    public void onDestroy() {
        Log.i(TAG, "OverlayService onDestroy");
        shuttingDown = true;
        sRunning = false;
        sSurfaceReady = false;
        mainHandler.removeCallbacks(telemetryTask);
        if (rootContainer != null) {
            try { wm.removeViewImmediate(rootContainer); } catch (Throwable ignored) {}
            rootContainer = null;
        }
        textureView = null;
        try { stopForeground(STOP_FOREGROUND_REMOVE); } catch (Throwable ignored) {}
        glThread.quitSafely();
        rootExec.shutdownNow();
        super.onDestroy();
    }

    private native void nativeInit(Surface surface, int width, int height, float density);
    private native void nativeResize(int width, int height);
    private native void nativeSetCollapsed(boolean collapsed);
    private native void nativeTouch(int action, float x, float y);
    private native void nativeUpdateState(
            boolean rootOk, boolean lkmLoaded, boolean enabled, boolean softOff, int uid,
            int scaleMilli, int lastActiveScale, boolean rt, boolean sleep,
            boolean vct, boolean paused, long totalJumpMs,
            long rVdso, long rCntvct, long rGt, long rSleep,
            String pkg, String msg);
    private native void nativeRender();
    private native void nativeDestroy();
}
