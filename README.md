# lkm-timescale (`uid_speed.ko`)

GKI 5.10 (`android12-5.10`) 按 UID 完整內核時間虛擬化模組與原生 Dear ImGui 懸浮窗控制端。

- **實測目標設備**：RMX3708 (`5.10.246-android12-9-o-g931a7e2ba585`, `LTO_CLANG_FULL` + `CFI_CLANG` + `MODVERSIONS`)
- **核心能力**：支援 syscall、`[vdso]`、裸 `CNTVCT_EL0` 同步縮放／軟凍結／瞬間跳轉，具備系統執行緒時間軸隔離與安全 `soft_off`（正向偏移關閉時自動切至 `1.0x` 保偏移防 `MessageQueue` 卡死）。

## 檔案結構

| 檔案 / 目錄 | 說明 |
| --- | --- |
| `uid_speed.c` | 階段 3.5 LKM 核心模組原始碼（per-UID 時間、睡眠、vDSO 與 `CNTVCT_EL0` 虛擬化） |
| `Makefile` | GKI 5.10 模組編譯腳本（預設 `KDIR=/opt/ddk/kdir/android12-5.10`） |
| `uid_speed_ctl.sh` | 手機端 Root 控制腳本（自動判斷目標存活使用 `soft_off` 或 `off force`） |
| `overlay-src/` | 原生 Dear ImGui + EGL/GLES3 懸浮窗 APK 完整原始碼（`com.lkm.uidspeed`，含 `build_apk.sh`） |
| `phone-shortcuts/` | 6 支零參數一鍵捷徑（搭配 MT 管理器等工具以 Root 直接執行） |
| `test_clock.c` | 64 位元 syscall / `[vdso]` / 裸 `cntvct_el0` / 凍結 / 跳轉 / 睡眠開關測試程式 |
| `test_32.c` | 32 位元 `armeabi-v7a` `[vdso]` + `TIMER_ABSTIME` 測試程式 |

> 預編譯好的 `uid_speed.ko` 與 `UidSpeedOverlay.apk` 請從 GitHub **Releases** 下載，不納入原始碼版本歷史。

### `phone-shortcuts/` 一鍵捷徑清單

- `01_load_ui.sh`：自動載入 `uid_speed.ko` 並打開 UidSpeed 控台與懸浮窗
- `02_fg_2x.sh`：自動載入並鎖定當前前台 App 跑 `2.0x`
- `03_fg_4x.sh`：自動載入並鎖定當前前台 App 跑 `4.0x`
- `04_freeze_0x.sh`：凍結目標時間（`scale 0`）
- `05_jump_60s.sh`：瞬間快進 +60 秒（`jump 60000`）
- `06_unload.sh`：停用、卸載 `uid_speed` 並停止 `com.lkm.uidspeed`

## 編譯方式

### 1. 編譯內核模組 (`uid_speed.ko`)

需要對應目標裝置的 GKI 5.10 核心標頭／建置環境（Clang + LLVM）：

```bash
make KDIR=/path/to/android12-5.10
```

### 2. 編譯懸浮窗 APK (`UidSpeedOverlay.apk`)

需要 Android NDK、Android SDK（Build-Tools 34 / Platform 34）、JDK 與 Dear ImGui 原始碼，路徑可透過環境變數覆寫：

```bash
NDK_DIR=/opt/android-ndk \
SDK_DIR=/opt/android-sdk \
IMGUI_DIR=/opt/imgui \
bash overlay-src/build_apk.sh
```

編譯完成後會輸出 `UidSpeedOverlay.apk` 至專案根目錄（可用 `OUT_DIR` 覆寫輸出路徑）。

## 懸浮窗使用說明（無常駐、按需打開）

### 首次使用前

1. **懸浮窗權限**：前往手機 **設定 → 應用程式 → 應用程式管理 → UidSpeed → 顯示在其他應用程式上層（懸浮窗）** 手動開啟（或關掉重開一次）。在 ColorOS 16 上僅透過 `adb shell appops` 預授權可能仍會因系統懸浮窗開關未觸發導致視窗隱藏（`mAppOpVisibility=false`）。
2. **Root 授權**：打開 **SukiSU 管理器 → 超級用戶**，為 `UidSpeed`（`com.lkm.uidspeed`）授予 Root 權限。以固定簽名金鑰覆蓋安裝（`adb install -r`）時 UID 不會變動；若重裝導致舊 UID 殘留，在管理器內重新整理並重切開關即可。

### 介面操作

點桌面圖示 `UidSpeed` 啟動懸浮窗：
- **一鍵載入**：載入 `/data/1/uid_speed.ko`，切至目標 App 後點「鎖定前台 App」。
- **凍結時間 (0x)**：軟凍結時間軸（所有讀時間靜止，同時維持睡眠原速防 ANR），再點一次恢復原倍率。
- **倍率預設與滑桿**：支援 `0.25x`–`30x` 預設鍵、連續滑桿（`0.1x`–`50x`）及 `-0.5` / `+0.5` 微調。
- **時間跳轉**：`+10s`、`+1m`、`+10m`、`+1h`、`+1d` 一鍵快進及自訂秒數跳轉（同步推進 `[vdso]`、syscall 與 `CNTVCT_EL0`）。
- **即時開關**：`牆上時間 (REALTIME)`、`睡眠縮放`、`vDSO / CNTVCT`、`掛起進程 (SIGSTOP)`。
- **即時攔截速率**：每秒顯示 `vDSO / VCT / Sys / Slp` 命中率，可區分「時間驅動」與「VSync／伺服器驅動」。
- **收起／展開與退出**：輕點頂部標題列（`v UidSpeed LKM`）收起為半透明橫條，再點展開；長按拖曳可移動位置。點「退出」會自動恢復掛起進程、執行 `off force`、`rmmod uid_speed` 並完全結束程式。

## `uid_speed_ctl.sh` 指令參考

將檔案推送至 `/data/1/` 後以 Root 執行：

```bash
sh /data/1/uid_speed_ctl.sh load                 # 載入模組
sh /data/1/uid_speed_ctl.sh fg 4.0 [rt]          # 鎖定當前前台 App 並開啟 4.0x
sh /data/1/uid_speed_ctl.sh on <包名|UID> 4.0    # 指定包名或 UID（可選 rt / novct / nosleep）
sh /data/1/uid_speed_ctl.sh freeze               # 軟凍結 (scale 0)
sh /data/1/uid_speed_ctl.sh scale 1.0            # 平滑回復 1.0x（不倒流）
sh /data/1/uid_speed_ctl.sh jump 60000           # 瞬間快進 +60 秒（倒退需加 force）
sh /data/1/uid_speed_ctl.sh sleep 0|1            # 獨立開關睡眠縮放
sh /data/1/uid_speed_ctl.sh vct 0|1              # 獨立開關 vDSO / CNTVCT 攔截
sh /data/1/uid_speed_ctl.sh rt 0|1               # 獨立開關牆上時間 (REALTIME)
sh /data/1/uid_speed_ctl.sh unload               # 停用並免重啟卸載 uid_speed
```

## RMX3708 實測驗證記錄（2026-12-16）

- **軟凍結 (`scale 0`)**：`[vdso]` mono 變化 `0.00 ms`、裸 `cntvct_el0` 變化 `0.00 ms`，同時 `nanosleep(200ms)` 正常運作無 ANR 卡死。
- **時間跳轉 (`jump 60000` + `realtime=1`)**：`[vdso]` mono 跳 `60050.80 ms`、`[vdso]` gtod 跳 `60050.82 ms`、裸 `cntvct_el0` 跳 `60050.83 ms`，三軸同步。
- **獨立睡眠開關 (`scale 4000 sleep 0`)**：`[vdso]` mono 走 `4.0x`（`2000.89 ms / 500.09 ms`），`nanosleep(400ms)` 維持原速 `406.15 ms`（App 感知 `1600.49 ms`）。
- **32 位元 `[vdso]`（階段 3.3）**：`test_32` 在 `0.25x` 下虛擬單調耗時 `200.52 ms`、實測真實耗時 `869 ms`；在 `4.0x` 下實測真實耗時 `101 ms`；在 `0x` 凍結 + `jump 60000` 下 `dm=0.00 ms` 且 `wall_ms=256 ms` 無卡死。實測 `armeabi` App 連續切換 `0.25x` / `4.0x` 無 ANR（`hits_vdso=103758`, `hits_gettime=96452`）。
- **64 位元 SurfaceView 實機驗證（階段 3.4）**：`scale 4000 realtime 1` 邊互動連續運行 12 秒以上，影格穩定推進；切至 `0.25x` 持續繪製無卡死（`hits_vdso=84856`, `hits_sys_skip=25877`）。
- **安全 `soft_off` 與退出自動歸零（階段 3.5 + v1.6）**：`jump +95,060s` 後點 `OFF` 自動轉入 `soft_off=1 scale_milli=1000` 保偏移防卡死；目標進程退出後懸浮窗 2 秒內自動觸發 `off force` 徹底歸零。

## 免責聲明與授權

本專案僅供 Linux / Android 核心研究與除錯測試用途。載入未簽章或第三方內核模組具有造成系統不穩或重啟的風險，使用前請自行評估並承擔責任。

本專案以 **GNU General Public License v2.0 (GPL-2.0)** 授權釋出（與核心模組內 `MODULE_LICENSE("GPL")` 一致）。