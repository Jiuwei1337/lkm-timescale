package com.lkm.uidspeed;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class MainActivity extends Activity {
    private static final int REQ_OVERLAY = 1001;

    private TextView statusText;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService ioExec = Executors.newSingleThreadExecutor();
    private volatile String lastActionNote = "點擊下方按鈕啟動懸浮窗或管理內核模組";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshStatus();
    }

    @Override
    protected void onDestroy() {
        ioExec.shutdownNow();
        super.onDestroy();
    }

    private void buildUi() {
        float d = getResources().getDisplayMetrics().density;
        int pad = Math.round(18 * d);
        int gap = Math.round(12 * d);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#11141B"));

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, Math.round(48 * d), pad, pad);
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("UidSpeed 內核加速控制器");
        title.setTextColor(Color.parseColor("#78D2FF"));
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("GKI 5.10 LKM（vDSO + CNTVCT_EL0 + Syscall）");
        sub.setTextColor(Color.parseColor("#9AA6BD"));
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        LinearLayout.LayoutParams subLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        subLp.bottomMargin = gap;
        root.addView(sub, subLp);

        statusText = new TextView(this);
        statusText.setBackgroundColor(Color.parseColor("#1A202C"));
        statusText.setTextColor(Color.parseColor("#E6EDF7"));
        statusText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        statusText.setPadding(Math.round(14 * d), Math.round(12 * d), Math.round(14 * d), Math.round(12 * d));
        statusText.setText("正在檢測環境...");
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        stLp.bottomMargin = Math.round(16 * d);
        root.addView(statusText, stLp);

        root.addView(makeButton("啟動 / 展開 ImGui 懸浮窗", "#1F6FEB", d, gap, v -> launchOverlay()));
        root.addView(makeButton("一鍵載入內核模組 (/data/1/uid_speed.ko)", "#238636", d, gap, v -> loadLkm()));
        root.addView(makeButton("關閉懸浮窗並卸載模組", "#B62324", d, gap, v -> stopAndUnload()));
        root.addView(makeButton("重新檢測狀態", "#2D3748", d, gap, v -> {
            lastActionNote = "已重新檢測";
            refreshStatus();
        }));

        setContentView(scroll);
    }

    private Button makeButton(String text, String colorHex, float d, int gap, android.view.View.OnClickListener l) {
        Button b = new Button(this);
        b.setText(text);
        b.setTextColor(Color.WHITE);
        b.setBackgroundColor(Color.parseColor(colorHex));
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        b.setGravity(Gravity.CENTER);
        b.setAllCaps(false);
        b.setPadding(Math.round(12 * d), Math.round(14 * d), Math.round(12 * d), Math.round(14 * d));
        b.setOnClickListener(l);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = gap;
        b.setLayoutParams(lp);
        return b;
    }

    private void refreshStatus() {
        final boolean canOverlay = Settings.canDrawOverlays(this);
        final int myUid = android.os.Process.myUid();
        ioExec.execute(() -> {
            RootBridge bridge = new RootBridge();
            RootBridge.Status st = bridge.readStatus("");
            String suErr = bridge.getLastError();
            bridge.closeSu();
            StringBuilder sb = new StringBuilder();
            sb.append("• 懸浮窗權限：").append(canOverlay ? "已授權" : "未授權（點擊啟動會自動跳轉設定）").append("\n");
            String svcState;
            if (OverlayService.sRunning) {
                svcState = OverlayService.sSurfaceReady ? "運行中 (已渲染)" : "運行中 (等待畫面)";
            } else if (!OverlayService.sLastError.isEmpty()) {
                svcState = "啟動失敗 (" + OverlayService.sLastError + ")";
            } else {
                svcState = "未啟動";
            }
            sb.append("• 懸浮窗服務：").append(svcState).append("\n");
            if (st.rootOk) {
                sb.append("• Root (SukiSU, UID ").append(myUid).append(")：已授權\n");
            } else {
                sb.append("• Root (SukiSU, UID ").append(myUid).append(")：未授權（若 SukiSU 裡已開，請重開/刷新 SukiSU 後重新開關本 App");
                if (suErr != null && !suErr.isEmpty()) {
                    sb.append(" | ").append(suErr);
                }
                sb.append("）\n");
            }
            sb.append("• 內核模組 (/proc/uid_speed)：").append(st.lkmLoaded ? "已載入" : "未載入").append("\n");
            if (st.lkmLoaded) {
                sb.append("• 狀態：").append(st.enabled ? ("運作中 UID=" + st.uid + " 倍率=" + (st.scaleMilli / 1000.0) + "x") : "待機 (OFF)").append("\n");
            }
            sb.append("\n提示：").append(lastActionNote);
            final String msg = sb.toString();
            mainHandler.post(() -> statusText.setText(msg));
        });
    }

    private void launchOverlay() {
        if (!Settings.canDrawOverlays(this)) {
            lastActionNote = "請先授予「顯示在其他應用程式上層」權限";
            refreshStatus();
            Intent intent = new Intent(
                    Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + getPackageName()));
            startActivityForResult(intent, REQ_OVERLAY);
            return;
        }
        try {
            Intent svc = new Intent(this, OverlayService.class).setAction("SHOW");
            startForegroundService(svc);
            lastActionNote = "已發送啟動懸浮窗請求，正在檢查渲染狀態...";
            refreshStatus();
            mainHandler.postDelayed(() -> {
                if (isFinishing()) return;
                if (OverlayService.sRunning && OverlayService.sSurfaceReady) {
                    lastActionNote = "懸浮窗已啟動並渲染（可點面板上的「收起」縮成小長條）";
                } else if (!OverlayService.sLastError.isEmpty()) {
                    lastActionNote = "懸浮窗啟動失敗：" + OverlayService.sLastError;
                } else if (OverlayService.sRunning) {
                    lastActionNote = "懸浮窗服務已運行，等待 Surface 建立";
                } else {
                    lastActionNote = "懸浮窗服務未啟動，請檢視通知與懸浮窗權限";
                }
                refreshStatus();
            }, 600);
        } catch (Throwable t) {
            lastActionNote = "啟動失敗：" + t.getClass().getSimpleName() + ": " + t.getMessage();
            refreshStatus();
        }
    }

    private void loadLkm() {
        ioExec.execute(() -> {
            RootBridge bridge = new RootBridge();
            RootBridge.CmdResult r = bridge.loadLkm();
            bridge.closeSu();
            String out = r.output != null ? r.output.trim() : "";
            lastActionNote = (r.exitCode == 0)
                    ? ("載入成功 (exit=" + r.exitCode + (out.isEmpty() ? "" : ", " + out) + ")")
                    : ("載入失敗 (exit=" + r.exitCode + (out.isEmpty() ? "" : ", " + out) + ")");
            mainHandler.post(this::refreshStatus);
        });
    }

    private void stopAndUnload() {
        ioExec.execute(() -> {
            try {
                stopService(new Intent(this, OverlayService.class));
            } catch (Throwable ignored) {}
            RootBridge bridge = new RootBridge();
            RootBridge.CmdResult r = bridge.exec("if [ -e /proc/uid_speed ]; then echo off > /proc/uid_speed; rmmod uid_speed; echo unloaded; else echo not_loaded; fi");
            bridge.closeSu();
            String out = r.output != null ? r.output.trim() : "";
            lastActionNote = "已停止懸浮窗並執行卸載 (exit=" + r.exitCode + (out.isEmpty() ? "" : ", " + out) + ")";
            mainHandler.post(this::refreshStatus);
        });
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_OVERLAY) {
            refreshStatus();
        }
    }
}
