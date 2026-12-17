#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"
#include "imgui_impl_opengl3.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "UidSpeedImGui", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "UidSpeedImGui", __VA_ARGS__)

struct UiState {
    bool rootOk = false;
    bool lkmLoaded = false;
    bool enabled = false;
    bool softOff = false;
    int uid = 0;
    int scaleMilli = 1000;
    int lastActiveScale = 2000;
    bool rt = false;
    bool sleep = true;
    bool vct = true;
    bool paused = false;
    long long totalJumpMs = 0;
    long long rVdso = 0;
    long long rCntvct = 0;
    long long rGt = 0;
    long long rSleep = 0;
    std::string pkg;
    std::string msg = "初始化中...";

    bool collapsed = false;
    float sliderSpeed = 2.0f;
    int customJumpSec = 60;
    bool sliderDragging = false;
};

static JavaVM *g_jvm = nullptr;
static jobject g_serviceObj = nullptr;
static jmethodID g_onActionMid = nullptr;

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLConfig g_eglCfg = nullptr;
static ANativeWindow *g_win = nullptr;
static ImGuiContext *g_imguiCtx = nullptr;
static int g_width = 0;
static int g_height = 0;
static float g_density = 3.0f;
static bool g_loggedFirstFrame = false;
static UiState g_ui;

static void sendAction(const char *action, const char *arg = "") {
    if (!g_jvm || !g_serviceObj || !g_onActionMid) return;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (g_jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_jvm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    jstring jAct = env->NewStringUTF(action);
    jstring jArg = env->NewStringUTF(arg ? arg : "");
    env->CallVoidMethod(g_serviceObj, g_onActionMid, jAct, jArg);
    env->DeleteLocalRef(jAct);
    env->DeleteLocalRef(jArg);
    if (attached) g_jvm->DetachCurrentThread();
}

static void applyTheme() {
    ImGui::StyleColorsLight();
    ImGuiStyle &st = ImGui::GetStyle();
    float s = g_density / 2.5f;
    st.WindowRounding = 7.0f * s;
    st.FrameRounding = 5.0f * s;
    st.GrabRounding = 5.0f * s;
    st.WindowBorderSize = 1.5f;
    st.FrameBorderSize = 1.0f;
    st.WindowPadding = ImVec2(8.0f * s, 7.0f * s);
    st.FramePadding = ImVec2(6.0f * s, 5.0f * s);
    st.ItemSpacing = ImVec2(6.0f * s, 5.0f * s);
    st.GrabMinSize = 16.0f * s;
    st.ScrollbarSize = 8.0f * s;

    ImVec4 *c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.96f, 0.97f, 0.99f, 0.84f);
    c[ImGuiCol_Border]           = ImVec4(0.62f, 0.68f, 0.78f, 0.90f);
    c[ImGuiCol_Text]             = ImVec4(0.10f, 0.12f, 0.16f, 1.00f);
    c[ImGuiCol_TextDisabled]     = ImVec4(0.42f, 0.46f, 0.54f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.86f, 0.89f, 0.94f, 0.92f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.78f, 0.84f, 0.93f, 0.96f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.70f, 0.79f, 0.92f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.85f, 0.89f, 0.95f, 0.95f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.75f, 0.83f, 0.95f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.55f, 0.72f, 0.94f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.10f, 0.45f, 0.85f, 1.00f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.16f, 0.52f, 0.90f, 1.00f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.08f, 0.40f, 0.80f, 1.00f);
    c[ImGuiCol_Separator]        = ImVec4(0.72f, 0.76f, 0.84f, 0.85f);
}

static void loadFonts() {
    ImGuiIO &io = ImGui::GetIO();
    float fontPx = std::max(24.0f, std::min(38.0f, 12.5f * g_density));
    const char *candidates[] = {
        "/system/fonts/SysSans-Hant-Regular.ttf",
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/Roboto-Regular.ttf",
    };
    bool loaded = false;
    for (const char *path : candidates) {
        FILE *f = fopen(path, "rb");
        if (f) {
            fclose(f);
            ImFontConfig cfg;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            ImFont *font = io.Fonts->AddFontFromFileTTF(path, fontPx, &cfg, nullptr);
            if (font) {
                LOGI("Loaded font %s px=%.1f", path, fontPx);
                loaded = true;
                break;
            }
        }
    }
    if (!loaded) {
        io.Fonts->AddFontDefault();
    }
}

static void destroyEgl() {
    if (g_imguiCtx) {
        ImGui::SetCurrentContext(g_imguiCtx);
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext(g_imguiCtx);
        g_imguiCtx = nullptr;
    }
    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
        eglTerminate(g_dpy);
    }
    g_dpy = EGL_NO_DISPLAY;
    g_ctx = EGL_NO_CONTEXT;
    g_surf = EGL_NO_SURFACE;
    g_eglCfg = nullptr;
    if (g_win) {
        ANativeWindow_release(g_win);
        g_win = nullptr;
    }
    g_loggedFirstFrame = false;
}

static void syncEglSurfaceSize(EGLint &outW, EGLint &outH) {
    outW = g_width;
    outH = g_height;
    if (g_dpy == EGL_NO_DISPLAY || g_surf == EGL_NO_SURFACE) return;
    EGLint surfW = 0, surfH = 0;
    eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &surfW);
    eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &surfH);
    if (g_width > 0 && g_height > 0 && g_win != nullptr && g_eglCfg != nullptr &&
        (surfW != g_width || surfH != g_height)) {
        ANativeWindow_setBuffersGeometry(g_win, g_width, g_height, WINDOW_FORMAT_RGBA_8888);
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(g_dpy, g_surf);
        g_surf = eglCreateWindowSurface(g_dpy, g_eglCfg, g_win, nullptr);
        if (g_surf == EGL_NO_SURFACE || !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
            LOGE("EGL surface recreate failed err=0x%x", eglGetError());
            g_surf = EGL_NO_SURFACE;
            return;
        }
        eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &surfW);
        eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &surfH);
        LOGI("EGL surface resized to %dx%d (req %dx%d)", surfW, surfH, g_width, g_height);
    }
    if (surfW > 0 && surfH > 0) {
        outW = surfW;
        outH = surfH;
    }
}

static void renderCollapsedPill() {
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);

    float s = g_density / 2.5f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.8f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9.0f * s, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.96f, 0.97f, 0.99f, 0.86f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.50f, 0.62f, 0.80f, 0.95f));

    ImGui::Begin("##bar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);

    ImGui::SetWindowFontScale(0.85f);

    char badge[32];
    ImVec4 badgeCol(0.35f, 0.40f, 0.48f, 1.0f);
    if (!g_ui.rootOk) {
        std::snprintf(badge, sizeof(badge), "NO ROOT");
        badgeCol = ImVec4(0.78f, 0.16f, 0.16f, 1.0f);
    } else if (g_ui.paused) {
        std::snprintf(badge, sizeof(badge), "暫停");
        badgeCol = ImVec4(0.78f, 0.36f, 0.06f, 1.0f);
    } else if (!g_ui.lkmLoaded) {
        std::snprintf(badge, sizeof(badge), "未載入");
        badgeCol = ImVec4(0.42f, 0.46f, 0.54f, 1.0f);
    } else if (!g_ui.enabled) {
        std::snprintf(badge, sizeof(badge), "OFF");
        badgeCol = ImVec4(0.42f, 0.46f, 0.54f, 1.0f);
    } else if (g_ui.softOff) {
        std::snprintf(badge, sizeof(badge), "1x 保");
        badgeCol = ImVec4(0.10f, 0.45f, 0.72f, 1.0f);
    } else if (g_ui.scaleMilli == 0) {
        std::snprintf(badge, sizeof(badge), "凍結 0x");
        badgeCol = ImVec4(0.08f, 0.38f, 0.78f, 1.0f);
    } else {
        std::snprintf(badge, sizeof(badge), "%.2gx", g_ui.scaleMilli / 1000.0f);
        badgeCol = ImVec4(0.08f, 0.50f, 0.24f, 1.0f);
    }

    float lineH = ImGui::GetTextLineHeight();
    float cy = std::max(0.0f, (io.DisplaySize.y - lineH) * 0.5f);
    ImGui::SetCursorPos(ImVec2(9.0f * s, cy));
    ImGui::TextColored(ImVec4(0.10f, 0.36f, 0.72f, 1.0f), "> UidSpeed");

    ImVec2 bsz = ImGui::CalcTextSize(badge);
    float rx = std::max(ImGui::GetCursorPosX() + 6.0f, io.DisplaySize.x - 9.0f * s - bsz.x);
    ImGui::SetCursorPos(ImVec2(rx, cy));
    ImGui::TextColored(badgeCol, "%s", badge);

    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

static void renderExpandedPanel() {
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);

    ImGui::Begin("##panel", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

    // Header row (tap bar to collapse, drag to move, "退出" on right)
    const ImGuiStyle &style = ImGui::GetStyle();
    float barH = ImGui::GetFrameHeight() + style.WindowPadding.y * 1.4f;
    ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(0, 0), ImVec2(io.DisplaySize.x, barH),
            IM_COL32(218, 229, 245, 220));
    ImGui::TextColored(ImVec4(0.08f, 0.38f, 0.76f, 1.0f), "v UidSpeed LKM");
    float wQuit = ImGui::CalcTextSize("退出").x + style.FramePadding.x * 2.8f;
    float rightX = io.DisplaySize.x - style.WindowPadding.x;
    float quitX = std::max(ImGui::GetCursorPosX() + 8.0f, rightX - wQuit);
    ImGui::SameLine(quitX);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.82f, 0.22f, 0.24f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("退出", ImVec2(wQuit, 0))) {
        sendAction("quit");
    }
    ImGui::PopStyleColor(2);
    ImGui::Separator();

    // Root gate
    if (!g_ui.rootOk) {
        ImGui::TextColored(ImVec4(0.78f, 0.16f, 0.16f, 1.0f),
                           "需要 Root：請在 SukiSU 管理器授權\n包名 com.lkm.uidspeed");
        if (ImGui::Button("重試檢測 Root", ImVec2(-1, 0))) {
            sendAction("retry_root");
        }
        ImGui::End();
        return;
    }

    // LKM load & target row
    if (!g_ui.lkmLoaded) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.56f, 0.34f, 0.96f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("一鍵載入 /data/1/uid_speed.ko", ImVec2(-1, 0))) {
            sendAction("load_lkm");
        }
        ImGui::PopStyleColor(2);
        ImGui::TextDisabled("%s", g_ui.msg.c_str());
        ImGui::End();
        return;
    }

    if (g_ui.uid > 0) {
        const char *p = g_ui.pkg.empty() ? "UID" : g_ui.pkg.c_str();
        ImGui::Text("目標: %s (%d)", p, g_ui.uid);
    } else {
        ImGui::TextDisabled("目標: 尚未鎖定");
    }

    float halfW = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.48f, 0.84f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("鎖定前台 App", ImVec2(halfW, 0))) {
        sendAction("lock_fg");
    }
    ImGui::PopStyleColor(2);
    ImGui::SameLine();
    const char *offLbl = (g_ui.enabled && g_ui.softOff) ? "原速保偏移 (1x)" : "關閉加速 (OFF)";
    if (g_ui.enabled && g_ui.softOff) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.56f, 0.72f, 0.96f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    }
    if (ImGui::Button(offLbl, ImVec2(halfW, 0))) {
        sendAction("off");
    }
    if (g_ui.enabled && g_ui.softOff) ImGui::PopStyleColor(2);

    // Freeze toggle button
    bool frozen = (g_ui.enabled && g_ui.scaleMilli == 0);
    if (frozen) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.46f, 0.82f, 0.96f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.86f, 0.95f, 0.96f));
    }
    char freezeLbl[64];
    if (frozen) {
        std::snprintf(freezeLbl, sizeof(freezeLbl), "解凍恢復 (%.2fx)",
                      (g_ui.lastActiveScale > 0 ? g_ui.lastActiveScale : 1000) / 1000.0f);
    } else {
        std::snprintf(freezeLbl, sizeof(freezeLbl), "凍結時間 (0x 靜止)");
    }
    if (ImGui::Button(freezeLbl, ImVec2(-1, 0))) {
        sendAction("freeze_toggle");
    }
    ImGui::PopStyleColor(frozen ? 2 : 1);

    // Presets 2x4
    static const int presets[] = {250, 500, 1000, 2000, 4000, 8000, 15000, 30000};
    static const char *labels[] = {"0.25x", "0.5x", "1.0x", "2.0x", "4.0x", "8.0x", "15x", "30x"};
    float cellW = (ImGui::GetContentRegionAvail().x - 3.0f * style.ItemSpacing.x) * 0.25f;
    for (int i = 0; i < 8; i++) {
        if (i % 4 != 0) ImGui::SameLine();
        bool active = g_ui.enabled && g_ui.scaleMilli == presets[i];
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.56f, 0.34f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::Button(labels[i], ImVec2(cellW, 0))) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d", presets[i]);
            g_ui.sliderSpeed = presets[i] / 1000.0f;
            sendAction("set_scale", buf);
        }
        if (active) ImGui::PopStyleColor(2);
    }

    // Continuous slider
    float stepW = std::max(ImGui::CalcTextSize("-0.5").x, ImGui::CalcTextSize("+0.5").x) + style.FramePadding.x * 2.2f;
    float sliderW = std::max(80.0f, ImGui::GetContentRegionAvail().x - 2.0f * stepW - 2.0f * style.ItemSpacing.x);
    ImGui::SetNextItemWidth(sliderW);
    if (ImGui::SliderFloat("##spd", &g_ui.sliderSpeed, 0.1f, 50.0f, "%.2fx")) {
        g_ui.sliderDragging = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        g_ui.sliderDragging = false;
        int m = std::max(100, std::min(50000, (int)std::lround(g_ui.sliderSpeed * 1000.0f)));
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", m);
        sendAction("set_scale", buf);
    }
    ImGui::SameLine();
    if (ImGui::Button("-0.5", ImVec2(stepW, 0))) {
        int base = g_ui.scaleMilli > 0 ? g_ui.scaleMilli : 1000;
        int m = std::max(100, base - 500);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", m);
        sendAction("set_scale", buf);
    }
    ImGui::SameLine();
    if (ImGui::Button("+0.5", ImVec2(stepW, 0))) {
        int base = g_ui.scaleMilli > 0 ? g_ui.scaleMilli : 1000;
        int m = std::min(100000, base + 500);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", m);
        sendAction("set_scale", buf);
    }

    ImGui::Separator();
    // Time Jump
    ImGui::Text("時間跳轉 (累計: %+.1fs)", g_ui.totalJumpMs / 1000.0);
    static const long long jumpMs[] = {10000, 60000, 600000, 3600000, 86400000};
    static const char *jumpLbl[] = {"+10s##j10", "+1m##j60", "+10m##j600", "+1h##j3600", "+1d##j86400"};
    float jW = (ImGui::GetContentRegionAvail().x - 4.0f * style.ItemSpacing.x) * 0.2f;
    for (int i = 0; i < 5; i++) {
        if (i > 0) ImGui::SameLine();
        if (ImGui::Button(jumpLbl[i], ImVec2(jW, 0))) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%lld", jumpMs[i]);
            sendAction("jump", buf);
        }
    }

    float jStepW = std::max(ImGui::CalcTextSize("-10s").x, ImGui::CalcTextSize("+10s").x) + style.FramePadding.x * 2.2f;
    if (ImGui::Button("-10s##step", ImVec2(jStepW, 0))) g_ui.customJumpSec = std::max(-86400, g_ui.customJumpSec - 10);
    ImGui::SameLine();
    if (ImGui::Button("+10s##step", ImVec2(jStepW, 0))) g_ui.customJumpSec = std::min(86400, g_ui.customJumpSec + 10);
    ImGui::SameLine();
    char customBtn[48];
    std::snprintf(customBtn, sizeof(customBtn), "自訂跳轉 %+ds##custom", g_ui.customJumpSec);
    if (ImGui::Button(customBtn, ImVec2(-1, 0))) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", (long long)g_ui.customJumpSec * 1000LL);
        sendAction("jump", buf);
    }

    ImGui::Separator();
    // 2x2 Toggles
    float col2X = ImGui::GetCursorStartPos().x + ImGui::GetContentRegionAvail().x * 0.54f;
    bool rt = g_ui.rt;
    if (ImGui::Checkbox("牆上時間 (REALTIME)", &rt)) {
        sendAction("set_rt", rt ? "1" : "0");
    }
    ImGui::SameLine(col2X);
    bool slp = g_ui.sleep;
    if (ImGui::Checkbox("睡眠縮放", &slp)) {
        sendAction("set_sleep", slp ? "1" : "0");
    }

    bool vct = g_ui.vct;
    if (ImGui::Checkbox("vDSO / CNTVCT", &vct)) {
        sendAction("set_vct", vct ? "1" : "0");
    }
    ImGui::SameLine(col2X);
    bool psd = g_ui.paused;
    if (ImGui::Checkbox("掛起進程", &psd)) {
        sendAction("set_pause", psd ? "1" : "0");
    }

    ImGui::Separator();
    ImGui::Text("攔截/s: vDSO %lld | VCT %lld | Sys %lld | Slp %lld",
                g_ui.rVdso, g_ui.rCntvct, g_ui.rGt, g_ui.rSleep);
    ImGui::TextColored(ImVec4(0.08f, 0.46f, 0.22f, 1.0f), "%s", g_ui.msg.c_str());

    ImGui::End();

    // Visible bottom-right resize corner grip for Light theme
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    float gsz = 24.0f * (g_density / 2.5f);
    ImVec2 br(io.DisplaySize.x - 2.0f, io.DisplaySize.y - 2.0f);
    fg->AddTriangleFilled(ImVec2(br.x - gsz, br.y), br, ImVec2(br.x, br.y - gsz),
                          IM_COL32(150, 170, 200, 140));
    ImU32 gripCol = IM_COL32(45, 100, 175, 220);
    float d0 = 4.0f * (g_density / 2.5f);
    for (int i = 0; i < 3; i++) {
        float off = d0 + i * 6.0f * (g_density / 2.5f);
        fg->AddLine(ImVec2(br.x - off, br.y), ImVec2(br.x, br.y - off), gripCol, 2.2f);
    }
}

extern "C" jint JNI_OnLoad(JavaVM *vm, void *) {
    g_jvm = vm;
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeInit(JNIEnv *env, jobject thiz,
                                                jobject surface, jint width,
                                                jint height, jfloat density) {
    destroyEgl();

    if (g_serviceObj) env->DeleteGlobalRef(g_serviceObj);
    g_serviceObj = env->NewGlobalRef(thiz);
    jclass cls = env->GetObjectClass(thiz);
    g_onActionMid = env->GetMethodID(cls, "onNativeAction", "(Ljava/lang/String;Ljava/lang/String;)V");

    g_width = width;
    g_height = height;
    g_density = density > 0.5f ? density : 3.0f;
    g_win = ANativeWindow_fromSurface(env, surface);
    if (!g_win) {
        LOGE("ANativeWindow_fromSurface failed");
        return;
    }

    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, nullptr, nullptr)) {
        LOGE("eglInitialize failed err=0x%x", eglGetError());
        return;
    }

    const EGLint cfgAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint numCfg = 0;
    if (!eglChooseConfig(g_dpy, cfgAttribs, &cfg, 1, &numCfg) || numCfg == 0) {
        LOGE("eglChooseConfig failed numCfg=%d err=0x%x", numCfg, eglGetError());
        return;
    }

    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_eglCfg = cfg;
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctxAttribs);
    g_surf = eglCreateWindowSurface(g_dpy, cfg, g_win, nullptr);
    if (g_ctx == EGL_NO_CONTEXT || g_surf == EGL_NO_SURFACE ||
        !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        LOGE("EGL setup failed ctx=%p surf=%p err=0x%x", g_ctx, g_surf, eglGetError());
        return;
    }

    IMGUI_CHECKVERSION();
    g_imguiCtx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2((float)g_width, (float)g_height);
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);

    applyTheme();
    loadFonts();
    ImGui_ImplOpenGL3_Init("#version 300 es");
    LOGI("EGL+ImGui initialized %dx%d", g_width, g_height);
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeResize(JNIEnv *, jobject, jint width, jint height) {
    g_width = width;
    g_height = height;
    if (g_imguiCtx) {
        ImGui::SetCurrentContext(g_imguiCtx);
        ImGui::GetIO().DisplaySize = ImVec2((float)width, (float)height);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeSetCollapsed(JNIEnv *, jobject, jboolean collapsed) {
    g_ui.collapsed = (collapsed == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeTouch(JNIEnv *, jobject, jint action, jfloat x, jfloat y) {
    if (!g_imguiCtx) return;
    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO &io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (action == 0) {
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, true);
    } else if (action == 2) {
        io.AddMousePosEvent(x, y);
    } else {
        io.AddMouseButtonEvent(0, false);
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeUpdateState(
        JNIEnv *env, jobject,
        jboolean rootOk, jboolean lkmLoaded, jboolean enabled, jboolean softOff, jint uid,
        jint scaleMilli, jint lastActiveScale, jboolean rt, jboolean sleep,
        jboolean vct, jboolean paused, jlong totalJumpMs,
        jlong rVdso, jlong rCntvct, jlong rGt, jlong rSleep,
        jstring jPkg, jstring jMsg) {
    g_ui.rootOk = rootOk == JNI_TRUE;
    g_ui.lkmLoaded = lkmLoaded == JNI_TRUE;
    g_ui.enabled = enabled == JNI_TRUE;
    g_ui.softOff = softOff == JNI_TRUE;
    g_ui.uid = uid;
    g_ui.scaleMilli = scaleMilli;
    g_ui.lastActiveScale = lastActiveScale;
    g_ui.rt = rt == JNI_TRUE;
    g_ui.sleep = sleep == JNI_TRUE;
    g_ui.vct = vct == JNI_TRUE;
    g_ui.paused = paused == JNI_TRUE;
    g_ui.totalJumpMs = totalJumpMs;
    g_ui.rVdso = rVdso;
    g_ui.rCntvct = rCntvct;
    g_ui.rGt = rGt;
    g_ui.rSleep = rSleep;
    if (!g_ui.sliderDragging && scaleMilli > 0) {
        g_ui.sliderSpeed = scaleMilli / 1000.0f;
    }

    if (jPkg) {
        const char *s = env->GetStringUTFChars(jPkg, nullptr);
        g_ui.pkg = s ? s : "";
        if (s) env->ReleaseStringUTFChars(jPkg, s);
    }
    if (jMsg) {
        const char *s = env->GetStringUTFChars(jMsg, nullptr);
        g_ui.msg = s ? s : "";
        if (s) env->ReleaseStringUTFChars(jMsg, s);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeRender(JNIEnv *, jobject) {
    if (g_dpy == EGL_NO_DISPLAY || g_surf == EGL_NO_SURFACE || !g_imguiCtx) return;
    eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx);
    EGLint rw = g_width, rh = g_height;
    syncEglSurfaceSize(rw, rh);
    if (g_surf == EGL_NO_SURFACE || rw <= 0 || rh <= 0) return;

    ImGui::SetCurrentContext(g_imguiCtx);

    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)rw, (float)rh);
    io.DeltaTime = 1.0f / 60.0f;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    if (g_ui.collapsed) renderCollapsedPill();
    else renderExpandedPanel();

    ImGui::Render();
    glViewport(0, 0, rw, rh);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    if (!g_loggedFirstFrame && rw > 4 && rh > 4) {
        unsigned char px[4] = {0, 0, 0, 0};
        glReadPixels(rw / 2, rh / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        LOGI("FirstFrame %dx%d centerRGBA=(%u,%u,%u,%u) glErr=0x%x",
             rw, rh, px[0], px[1], px[2], px[3], glGetError());
        g_loggedFirstFrame = true;
    }
    eglSwapBuffers(g_dpy, g_surf);
}

extern "C" JNIEXPORT void JNICALL
Java_com_lkm_uidspeed_OverlayService_nativeDestroy(JNIEnv *env, jobject) {
    destroyEgl();
    if (g_serviceObj) {
        env->DeleteGlobalRef(g_serviceObj);
        g_serviceObj = nullptr;
    }
    g_onActionMid = nullptr;
}
