#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
    #define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>

#include "ImGuiManager.hpp"
#include "../ui/StudioUI.hpp"
#include "../ui/StudioState.hpp"
#include "../ui/Localization.hpp"
#include "../capture/CaptureScheduler.hpp"
#include "../capture/Recorder.hpp"

#include <imgui.h>
#include <backends/imgui_impl_win32.h>
#include <backends/imgui_impl_opengl3.h>

#include <Geode/loader/Log.hpp>
#include <Geode/loader/Mod.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <utility>

#ifndef USER_DEFAULT_SCREEN_DPI
    #define USER_DEFAULT_SCREEN_DPI 96
#endif

#ifndef GL_BGRA
    #define GL_BGRA 0x80E1
#endif

#ifndef GL_RGBA
    #define GL_RGBA 0x1908
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {
    double nowMs() {
        using namespace std::chrono;
        return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
    }

    HWND     g_hwnd        = nullptr;
    WNDPROC  g_origWndProc = nullptr;

    struct EnumData { DWORD pid; HWND found; };
    BOOL CALLBACK enumProc(HWND hwnd, LPARAM lparam) {
        auto* data = reinterpret_cast<EnumData*>(lparam);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == data->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
            char title[256] = {0};
            GetWindowTextA(hwnd, title, sizeof(title));
            if (title[0] != '\0') { data->found = hwnd; return FALSE; }
        }
        return TRUE;
    }
    HWND findGameWindow() {
        EnumData data{ GetCurrentProcessId(), nullptr };
        EnumWindows(enumProc, reinterpret_cast<LPARAM>(&data));
        return data.found;
    }

    bool isGles2OrAngle() {
        const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        return glVersion && (std::strstr(glVersion, "OpenGL ES 2") || std::strstr(glVersion, "ANGLE"));
    }

    // DPI is constant per window — cache it once.
    static UINT g_cachedDpi = 0;
    static HWND g_cachedDpiHwnd = nullptr;
    UINT getCachedDpi(HWND hwnd) {
        if (g_cachedDpiHwnd == hwnd && g_cachedDpi != 0) return g_cachedDpi;
        auto user32 = GetModuleHandleW(L"user32.dll");
        auto fn = user32 ? reinterpret_cast<UINT(WINAPI*)(HWND)>(GetProcAddress(user32, "GetDpiForWindow")) : nullptr;
        g_cachedDpi = fn ? fn(hwnd) : USER_DEFAULT_SCREEN_DPI;
        g_cachedDpiHwnd = hwnd;
        return g_cachedDpi;
    }

    LRESULT CALLBACK wndProcHook(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto& mgr = ImGuiManager::get();
        if (msg == WM_KEYDOWN && wParam == VK_F8 && !(lParam & 0x40000000)) {
            mgr.toggleVisible();
            return 0;
        }
        // F11 only while the studio is open; it must never steal fullscreen
        // toggles from gameplay or from other overlays.
        if (msg == WM_KEYDOWN && wParam == VK_F11 && !(lParam & 0x40000000) && mgr.isVisible()) {
            auto& st = studioState();
            st.fullscreen = !st.fullscreen;
            st.resetLayout = true;
            return 0;
        }
        if (mgr.isVisible()) {
            // Keep the OS cursor visible over the studio even if GD hid it.
            if (msg == WM_SETCURSOR) {
                SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW));
                return TRUE;
            }
            if (mgr.isInitialized()) ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            switch (msg) {
                case WM_MOUSEMOVE:
                case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
                case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
                case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
                case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
                case WM_MOUSEWHEEL:  case WM_MOUSEHWHEEL:
                case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
                case WM_SYSKEYDOWN: case WM_SYSKEYUP:
                    return 0;
                default: break;
            }
        }
        return CallWindowProcW(g_origWndProc, hwnd, msg, wParam, lParam);
    }
}

ImGuiManager& ImGuiManager::get() {
    static ImGuiManager inst;
    return inst;
}

ImGuiManager::~ImGuiManager() {
    unhookWindowProc();
    shutdownImGui();
    if (m_logoTex != 0) {
        glDeleteTextures(1, &m_logoTex);
        m_logoTex = 0;
    }
    if (m_gameTex != 0) {
        glDeleteTextures(1, &m_gameTex);
        m_gameTex = 0;
    }
}

void ImGuiManager::shutdownImGui() {
    if (m_glBackend) { ImGui_ImplOpenGL3_Shutdown(); m_glBackend = false; }
    if (m_win32Backend) { ImGui_ImplWin32_Shutdown(); m_win32Backend = false; }
    if (m_contextCreated) { ImGui::DestroyContext(); m_contextCreated = false; }
    m_initialized = false;
}

void ImGuiManager::unhookWindowProc() {
    if (g_hwnd && g_origWndProc) {
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        g_origWndProc = nullptr;
    }
}

void ImGuiManager::ensureLogoTexture() {
    if (m_logoTex != 0) return;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInit = SUCCEEDED(hrCo);

    auto loadPng = [&](const std::wstring& file) -> bool {
        IWICImagingFactory* factory = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* conv = nullptr;

        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) return false;

        hr = factory->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad, &decoder);
        if (FAILED(hr) || !decoder) { factory->Release(); return false; }

        hr = decoder->GetFrame(0, &frame);
        if (FAILED(hr) || !frame) { decoder->Release(); factory->Release(); return false; }

        hr = factory->CreateFormatConverter(&conv);
        if (FAILED(hr) || !conv) { frame->Release(); decoder->Release(); factory->Release(); return false; }

        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                              nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) {
            conv->Release(); frame->Release(); decoder->Release(); factory->Release();
            return false;
        }

        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        if (w == 0 || h == 0) {
            conv->Release(); frame->Release(); decoder->Release(); factory->Release();
            return false;
        }

        std::vector<unsigned char> pixels((size_t)w * (size_t)h * 4);
        hr = conv->CopyPixels(nullptr, w * 4, (UINT)pixels.size(), pixels.data());
        if (FAILED(hr)) {
            conv->Release(); frame->Release(); decoder->Release(); factory->Release();
            return false;
        }

        glGenTextures(1, &m_logoTex);
        glBindTexture(GL_TEXTURE_2D, m_logoTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        m_logoW = (int)w;
        m_logoH = (int)h;

        conv->Release();
        frame->Release();
        decoder->Release();
        factory->Release();
        return m_logoTex != 0;
    };

    auto tryFile = [&](const std::filesystem::path& p) -> bool {
        std::error_code ec;
        return std::filesystem::exists(p, ec) && loadPng(p.wstring());
    };

    // The logo ships in the mod's resources folder. No hard-coded install paths.
    std::filesystem::path modDir(geode::Mod::get()->getResourcesDir().native());
    if (!tryFile(modDir / "logo.png"))
        geode::log::warn("GDSR: resources/logo.png not found, using text header");

    if (comInit) CoUninitialize();
}

// ---- Minimal capture init (NO ImGui, NO context creation) ----
// Called on the first frame to set up glReadPixels without any ImGui overhead.
void ImGuiManager::ensureCaptureReady() {
    if (m_captureReady) return;
    g_hwnd = findGameWindow();
    m_hwnd = g_hwnd;
    if (!g_hwnd) return;

    // Detect GL pixel format (BGRA vs RGBA) — one-time GL probe.
    // Internal texture format is always GL_RGBA regardless of memory layout;
    // GL_BGRA as internal format is not valid in core GL 3.x and produces a
    // black texture on some drivers (observed on ANGLE D3D11 in certain configs).
    m_glReadFormat = GL_BGRA; m_glTexFormat = GL_BGRA;
    m_pixbufIsBGRA = true;

    auto tryFmt = [&](unsigned int fmt) -> bool {
        unsigned char tmp[4] = {};
        GLint prev = 4; glGetIntegerv(GL_PACK_ALIGNMENT, &prev);
        (void)glGetError();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, 1, 1, fmt, GL_UNSIGNED_BYTE, tmp);
        glPixelStorei(GL_PACK_ALIGNMENT, prev);
        return glGetError() == GL_NO_ERROR;
    };
    if (!tryFmt(GL_BGRA)) {
        if (tryFmt(GL_RGBA)) { m_glReadFormat = GL_RGBA; m_glTexFormat = GL_RGBA; m_pixbufIsBGRA = false; }
    }

    m_captureReady = true;
    geode::log::info("GDSR-Next: capture-ready (hwnd={}, fmt={})", (void*)g_hwnd, m_pixbufIsBGRA ? "BGRA" : "RGBA");
}

// ---- Full ImGui init (only when user opens the studio) ----
void ImGuiManager::lazyInit() {
    ensureCaptureReady();
    if (!g_hwnd) return;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    m_contextCreated = true;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    loadSettings();
    loadFonts();
    ensureLogoTexture();
    applyTheme();

    if (!ImGui_ImplWin32_Init(g_hwnd)) {
        geode::log::error("GDSR-Next: ImGui_ImplWin32_Init failed");
        shutdownImGui();
        return;
    }
    m_win32Backend = true;
    const char* glslVersion = isGles2OrAngle() ? "#version 100" : "#version 130";
    if (!ImGui_ImplOpenGL3_Init(glslVersion)) {
        geode::log::error("GDSR-Next: ImGui_ImplOpenGL3_Init failed");
        shutdownImGui();
        return;
    }
    m_glBackend = true;

    m_initialized = true;
    geode::log::info("GDSR-Next: ImGui initialized (hwnd={})", (void*)g_hwnd);
}

// ---- Settings / Fonts / Theme (unchanged) ----
void ImGuiManager::loadSettings() {
    auto* mod = geode::Mod::get();
    auto& st = studioState();
    st.theme      = static_cast<Theme>(mod->getSavedValue<int>("theme", (int)Theme::Dark));
    st.language   = mod->getSavedValue<int>("language", 0);
    st.fontFamily = mod->getSavedValue<int>("font-family", 0);
    st.fontSize   = (float)mod->getSavedValue<double>("font-size", 16.0);
    st.videoEncoder = static_cast<VideoEncoder>(mod->getSavedValue<int>("video-encoder", (int)VideoEncoder::X264));
    st.rateControl  = static_cast<RateControl>(mod->getSavedValue<int>("rate-control", (int)RateControl::CQP));
    st.perfProfile  = static_cast<PerfProfile>(mod->getSavedValue<int>("perf-profile", (int)PerfProfile::Balanced));
    st.previewFps    = mod->getSavedValue<int>("preview-fps", 30);
    st.previewMaxDim = mod->getSavedValue<int>("preview-maxdim", 1280);
    st.quality      = mod->getSavedValue<int>("rec-quality", 23);
    st.bitrateKbps  = mod->getSavedValue<int>("rec-bitrate", 12000);
    st.recFps       = mod->getSavedValue<int>("rec-fps", 60);
    st.outWidth     = mod->getSavedValue<int>("out-width", 0);
    st.outHeight    = mod->getSavedValue<int>("out-height", 0);
    st.outputDir    = mod->getSavedValue<std::string>("output-dir", "");
    st.ffmpegPath   = mod->getSavedValue<std::string>("ffmpeg-path", "");
    st.threadedCapture   = mod->getSavedValue<bool>("threaded-capture", true);
    st.borrowFpsFromGame = mod->getSavedValue<bool>("borrow-fps", true);
    st.captureThrottleMs = mod->getSavedValue<int>("capture-throttle-ms", 4);
    st.audioDesktopEnabled = mod->getSavedValue<bool>("audio-desktop-enabled", true);
    st.audioMicEnabled     = mod->getSavedValue<bool>("audio-mic-enabled", false);
    st.audioDesktopMuted   = mod->getSavedValue<bool>("audio-desktop-muted", false);
    st.audioMicMuted       = mod->getSavedValue<bool>("audio-mic-muted", false);
    st.audioDesktopVol     = std::clamp((float)mod->getSavedValue<double>("audio-desktop-vol", 1.0), 0.0f, 3.0f);
    st.audioMicVol         = std::clamp((float)mod->getSavedValue<double>("audio-mic-vol", 1.0), 0.0f, 3.0f);
    st.audioBitrateKbps    = mod->getSavedValue<int>("audio-bitrate", 192);
    st.audioSyncMs         = std::clamp(mod->getSavedValue<int>("audio-sync-ms", 0), -2000, 2000);
    st.desktopDeviceId     = mod->getSavedValue<std::string>("audio-desktop-id", "");
    st.micDeviceId         = mod->getSavedValue<std::string>("audio-mic-id", "");
    if (st.perfProfile != PerfProfile::Custom) applyPerfProfile(st, st.perfProfile);
    st.themeDirty = true; st.fontDirty = true;
}
void ImGuiManager::saveSettings() {
    auto* mod = geode::Mod::get();
    auto& st = studioState();
    mod->setSavedValue<int>("theme", (int)st.theme);
    mod->setSavedValue<int>("language", st.language);
    mod->setSavedValue<int>("font-family", st.fontFamily);
    mod->setSavedValue<double>("font-size", (double)st.fontSize);
    mod->setSavedValue<int>("video-encoder", (int)st.videoEncoder);
    mod->setSavedValue<int>("rate-control", (int)st.rateControl);
    mod->setSavedValue<int>("perf-profile", (int)st.perfProfile);
    mod->setSavedValue<int>("preview-fps", st.previewFps);
    mod->setSavedValue<int>("preview-maxdim", st.previewMaxDim);
    mod->setSavedValue<int>("rec-quality", st.quality);
    mod->setSavedValue<int>("rec-bitrate", st.bitrateKbps);
    mod->setSavedValue<int>("rec-fps", st.recFps);
    mod->setSavedValue<int>("out-width", st.outWidth);
    mod->setSavedValue<int>("out-height", st.outHeight);
    mod->setSavedValue<std::string>("output-dir", st.outputDir);
    mod->setSavedValue<std::string>("ffmpeg-path", st.ffmpegPath);
    mod->setSavedValue<bool>("threaded-capture", st.threadedCapture);
    mod->setSavedValue<bool>("borrow-fps", st.borrowFpsFromGame);
    mod->setSavedValue<int>("capture-throttle-ms", st.captureThrottleMs);
    mod->setSavedValue<bool>("audio-desktop-enabled", st.audioDesktopEnabled);
    mod->setSavedValue<bool>("audio-mic-enabled", st.audioMicEnabled);
    mod->setSavedValue<bool>("audio-desktop-muted", st.audioDesktopMuted);
    mod->setSavedValue<bool>("audio-mic-muted", st.audioMicMuted);
    mod->setSavedValue<double>("audio-desktop-vol", (double)st.audioDesktopVol);
    mod->setSavedValue<double>("audio-mic-vol", (double)st.audioMicVol);
    mod->setSavedValue<int>("audio-bitrate", st.audioBitrateKbps);
    mod->setSavedValue<int>("audio-sync-ms", st.audioSyncMs);
    mod->setSavedValue<std::string>("audio-desktop-id", st.desktopDeviceId);
    mod->setSavedValue<std::string>("audio-mic-id", st.micDeviceId);
    st.savePending = false;
}
void ImGuiManager::loadFonts() {
    auto& io = ImGui::GetIO();
    auto& st = studioState();
    static const char* kPaths[] = { "C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\tahoma.ttf",
                                     "C:\\Windows\\Fonts\\arial.ttf", "C:\\Windows\\Fonts\\consola.ttf", nullptr };
    int fam = st.fontFamily;
    if (fam < 0 || fam > 4) fam = 0;
    st.fontSize = std::clamp(st.fontSize, 11.0f, 28.0f);

    // Build the atlas at one fixed base size. ImGui 1.92 renders fonts
    // dynamically, and PushFont(font, st.fontSize) scales from this atlas — so
    // dragging the font-size slider no longer rebuilds the whole glyph atlas.
    constexpr float kBaseFontPx = 16.0f;

    io.Fonts->Clear();

    ImFontConfig cfg;
    cfg.SizePixels = kBaseFontPx;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;

    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
    builder.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
    builder.AddRanges(io.Fonts->GetGlyphRangesVietnamese());
    ImVector<ImWchar> ranges;
    builder.BuildRanges(&ranges);

    m_font = kPaths[fam] ? io.Fonts->AddFontFromFileTTF(kPaths[fam], kBaseFontPx, &cfg, ranges.Data) : nullptr;
    if (!m_font) m_font = io.Fonts->AddFontDefault(&cfg);

    // Merge ALL available CJK system fonts so each contributes its own glyphs
    // (e.g. MS Gothic for Japanese Kanji+Kana, Malgun Gothic for Korean Hangul).
    static const char* cjkFontCandidates[] = {
        "C:\\Windows\\Fonts\\msyh.ttc",            // Microsoft YaHei (Chinese Simplified)
        "C:\\Windows\\Fonts\\msgothic.ttc",        // MS Gothic (Japanese)
        "C:\\Windows\\Fonts\\malgun.ttf",          // Malgun Gothic (Korean)
        "C:\\Windows\\Fonts\\simsun.ttc",          // SimSun (Chinese)
        "C:\\Windows\\Fonts\\yugothm.ttc",         // Yu Gothic (Japanese)
        "C:\\Windows\\Fonts\\gulim.ttc",           // Gulim (Korean)
        "C:\\Windows\\Fonts\\mingliub.ttc",        // MingLiU (Chinese Traditional)
        nullptr,
    };
    for (const char** cf = cjkFontCandidates; *cf; ++cf) {
        if (GetFileAttributesA(*cf) != INVALID_FILE_ATTRIBUTES) {
            ImFontConfig mergeCfg;
            mergeCfg.MergeMode = true;
            mergeCfg.SizePixels = kBaseFontPx;
            mergeCfg.OversampleH = 1;
            mergeCfg.OversampleV = 1;
            mergeCfg.PixelSnapH = true;

            ImFontGlyphRangesBuilder cjkBuilder;
            cjkBuilder.AddRanges(io.Fonts->GetGlyphRangesJapanese());
            cjkBuilder.AddRanges(io.Fonts->GetGlyphRangesKorean());
            cjkBuilder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
            ImVector<ImWchar> cjkRanges;
            cjkBuilder.BuildRanges(&cjkRanges);

            io.Fonts->AddFontFromFileTTF(*cf, kBaseFontPx, &mergeCfg, cjkRanges.Data);
        }
    }

    st.fontDirty = false;
}
void ImGuiManager::applyTheme() {
    auto& st = studioState();
    if (st.theme == Theme::Light) ImGui::StyleColorsLight(); else ImGui::StyleColorsDark();

    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 6.0f;
    s.ChildRounding = 4.0f;
    s.FrameRounding = 5.0f;
    s.GrabRounding = 4.0f;
    s.TabRounding = 5.0f;
    s.ScrollbarRounding = 4.0f;
    s.WindowBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.WindowPadding = {8.0f, 8.0f};
    s.FramePadding = {9.0f, 5.0f};
    s.ItemSpacing = {8.0f, 6.0f};
    s.ItemInnerSpacing = {6.0f, 5.0f};
    s.DockingSeparatorSize = 2.0f;

    auto accent = ImVec4(0.18f, 0.47f, 0.87f, 1.0f);
    auto accentHover = ImVec4(0.25f, 0.56f, 0.98f, 1.0f);
    auto accentDim = ImVec4(0.18f, 0.47f, 0.87f, 0.62f);
    ImVec4* c = s.Colors;
    if (st.theme == Theme::Dark) {
        c[ImGuiCol_WindowBg] = {0.12f, 0.13f, 0.15f, 1.0f};
        c[ImGuiCol_ChildBg] = {0.10f, 0.11f, 0.13f, 1.0f};
        c[ImGuiCol_PopupBg] = {0.10f, 0.11f, 0.13f, 0.98f};
        c[ImGuiCol_FrameBg] = {0.16f, 0.17f, 0.20f, 1.0f};
        c[ImGuiCol_FrameBgHovered] = {0.20f, 0.22f, 0.26f, 1.0f};
        c[ImGuiCol_FrameBgActive] = {0.24f, 0.27f, 0.32f, 1.0f};
        c[ImGuiCol_TitleBg] = {0.10f, 0.11f, 0.13f, 1.0f};
        c[ImGuiCol_TitleBgActive] = {0.13f, 0.15f, 0.18f, 1.0f};
        c[ImGuiCol_Button] = {0.20f, 0.22f, 0.25f, 1.0f};
        c[ImGuiCol_ButtonHovered] = {0.26f, 0.29f, 0.34f, 1.0f};
        c[ImGuiCol_ButtonActive] = accent;
        c[ImGuiCol_Border] = {0.28f, 0.31f, 0.36f, 0.75f};
        c[ImGuiCol_Separator] = {0.28f, 0.31f, 0.36f, 0.75f};
        c[ImGuiCol_Tab] = c[ImGuiCol_TabUnfocused] = {0.12f, 0.13f, 0.15f, 1.0f};
        c[ImGuiCol_TabActive] = {0.16f, 0.30f, 0.50f, 1.0f};
    }
    c[ImGuiCol_Header] = accentDim;
    c[ImGuiCol_HeaderHovered] = accentHover;
    c[ImGuiCol_HeaderActive] = accent;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accentHover;
    c[ImGuiCol_TabHovered] = accentHover;
    st.themeDirty = false;
}


bool ImGuiManager::captureBackbuffer(bool needPixels) {
    // The live GL viewport is the authoritative drawable size. Never request more
    // than it (a stale-too-large cache drove the nvoglv64 glReadPixels OOB crash);
    // clamp the cache down to it, and adopt it when the cache is unset.
    int vw = m_vpW, vh = m_vpH;
    GLint vp[4] = {0,0,0,0}; glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] > 0 && vp[3] > 0) {
        if (vw <= 0 || vw > vp[2]) vw = vp[2];
        if (vh <= 0 || vh > vp[3]) vh = vp[3];
        m_vpX = 0; m_vpY = 0; m_vpW = vw; m_vpH = vh;
    }
    if (vw <= 0 || vh <= 0) return false;
    if (!needPixels && !m_visible) return false;
    m_gameW = vw; m_gameH = vh;

    auto& scheduler = gdr::CaptureScheduler::get();
    double ts = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!scheduler.captureNow(m_vpX, m_vpY, vw, vh, ts)) return false;

    gdr::RawFrame frame;
    if (!scheduler.pollFrame(frame)) return false;

    m_gameW = frame.width;
    m_gameH = frame.height;
    m_pixbuf = std::move(frame.pixels);
    return m_pixbuf && !m_pixbuf->empty();
}

void ImGuiManager::applyCursorVisibility(bool visible) {
    // Force the OS cursor visible while the studio is open, then restore the
    // previous state when it closes. Tracking the one forced show/hide keeps the
    // ShowCursor reference count balanced (it is not a boolean).
    if (visible) {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        bool wasVisible = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
        if (!wasVisible) {
            ShowCursor(TRUE);
            m_cursorForced = true;
        }
        SetCursor(LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW));
    } else if (m_cursorForced) {
        ShowCursor(FALSE);
        m_cursorForced = false;
    }
}

void ImGuiManager::captureSize(int vpW, int vpH, int& outW, int& outH, bool forceRecord) const {
    auto& st = studioState();
    bool recording = forceRecord || Recorder::get().isRecording();
    if (recording) {
        outW = vpW; outH = vpH;
        return;
    }
    int cap = st.previewMaxDim;
    if (cap <= 0 || (vpW <= cap && vpH <= cap)) { outW = vpW; outH = vpH; return; }
    if (vpW >= vpH) { outW = cap; outH = (int)((long long)vpH * cap / vpW); }
    else            { outH = cap; outW = (int)((long long)vpW * cap / vpH); }
    if (outW < 2) outW = 2; if (outH < 2) outH = 2;
}

void ImGuiManager::uploadPreviewTexture() {
    if (!m_pixbuf || m_pixbuf->empty() || m_gameW <= 0 || m_gameH <= 0) return;
    if (m_pixbuf->size() < (size_t)m_gameW * (size_t)m_gameH * 4) return;  // sanity

    // The on-screen preview is a small thumbnail. While recording, m_gameW/m_gameH
    // are the FULL record resolution (720p/1080p), so swizzling + uploading the
    // whole frame here piled multi-MB of CPU+GL work onto the (already heaviest)
    // capture swap -> bimodal frame time -> FPS swing. Decimate with an integer
    // stride to a small preview (~480px longest side): nearest-neighbour, no alloc,
    // cuts cost by stride^2. m_gameW/m_gameH (the values submitFrame validates) are
    // NOT touched; the UI samples the texture 0..1 so aspect stays correct.
    const int kPreviewCap = 480;
    int step = 1;
    while ((m_gameW / step) > kPreviewCap || (m_gameH / step) > kPreviewCap) ++step;
    const int pw = m_gameW / step;
    const int ph = m_gameH / step;
    if (pw <= 0 || ph <= 0) return;

    GLint prevTex = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    const size_t bytes = (size_t)pw * (size_t)ph * 4;
    if (m_previewScratch.size() != bytes) m_previewScratch.resize(bytes);

    const unsigned char* src = m_pixbuf->data();
    unsigned char* dst = m_previewScratch.data();
    const size_t srcRow = (size_t)m_gameW * 4;
    const bool bgra = m_pixbufIsBGRA;
    for (int y = 0; y < ph; ++y) {
        const unsigned char* sr = src + (size_t)(y * step) * srcRow;
        unsigned char* dr = dst + (size_t)y * pw * 4;
        for (int x = 0; x < pw; ++x) {
            const unsigned char* s = sr + (size_t)(x * step) * 4;
            if (bgra) { dr[0] = s[2]; dr[1] = s[1]; dr[2] = s[0]; }
            else      { dr[0] = s[0]; dr[1] = s[1]; dr[2] = s[2]; }
            dr[3] = 255;
            dr += 4;
        }
    }

    if (m_gameTex == 0) {
        glGenTextures(1, &m_gameTex);
        glBindTexture(GL_TEXTURE_2D, m_gameTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        glBindTexture(GL_TEXTURE_2D, m_gameTex);
    }
    // GL_RGBA internal + external (avoids ANGLE BGRA upload quirks); scratch is the
    // decimated RGBA preview built above.
    if (pw != m_texW || ph != m_texH) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, m_previewScratch.data());
        m_texW = pw; m_texH = ph;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, pw, ph,
                        GL_RGBA, GL_UNSIGNED_BYTE, m_previewScratch.data());
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
}

void ImGuiManager::plannedRecordSize(int& w, int& h) const {
    int vw = m_vpW, vh = m_vpH;
    if (vw <= 0 || vh <= 0) { GLint vp[4] = {0,0,0,0}; glGetIntegerv(GL_VIEWPORT, vp); vw = vp[2]; vh = vp[3]; }
    if (vw <= 0 || vh <= 0) { w = 1280; h = 720; return; }
    captureSize(vw, vh, w, h, true);
}

// ======================================================================
// MAIN FRAME — called from swapBuffers hook
// ======================================================================
void ImGuiManager::renderFrame(int fbW, int fbH) {
    Recorder::get().tick();
    bool recording = Recorder::get().isRecording();
    bool wasRecording = m_wasRecording;
    m_wasRecording = recording;

    // Cursor visibility follows show/hide transitions, including the window's
    // own close button (which flips m_visible directly).
    if (m_visible != m_prevVisible) {
        applyCursorVisibility(m_visible);
        m_prevVisible = m_visible;
    }

    // Reset the capture clock when a new recording session starts, otherwise
    // (now - 0) / interval = millions of due frames -> the first frame repeats
    // hundreds of times and the video looks stuck.
    if (recording && !wasRecording) {
        using namespace std::chrono;
        m_lastRecordCaptureMs = (double)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    // ---- ABSOLUTE EARLY-OUT: nothing to do at all ----
    // When idle (no recording, UI hidden) do ZERO work: no GL, no Win32, no ImGui.
    if (!recording && !m_visible) return;

    // ---- First frame: minimal capture init (NO ImGui) ----
    // Ensure capture + window proc are set up on the VERY FIRST frame, way before
    // the user presses any keys, so F8 can always be intercepted.
    if (!m_captureReady) {
        ensureCaptureReady();
        if (!m_captureReady) return;
        if (!g_origWndProc && g_hwnd) {
            g_origWndProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC,
                    reinterpret_cast<LONG_PTR>(&wndProcHook)));
        }
    }

    // ---- Update viewport cache (only on resize) ----
    if (fbW != m_lastFbW || fbH != m_lastFbH) {
        m_lastFbW = fbW; m_lastFbH = fbH;
        // The real GL drawable is the viewport, NOT getFrameSize() (logical points
        // that can exceed the drawable and overrun glReadPixels -> the nvoglv64
        // crash). Never inflate to fbW/fbH; use them only as a last-resort fallback.
        GLint vp[4] = {0,0,0,0}; glGetIntegerv(GL_VIEWPORT, vp);
        if (vp[2] > 0 && vp[3] > 0) {
            m_vpX = 0; m_vpY = 0; m_vpW = vp[2]; m_vpH = vp[3];
        } else if ((m_vpW <= 0 || m_vpH <= 0) && fbW > 0 && fbH > 0) {
            m_vpX = 0; m_vpY = 0; m_vpW = fbW; m_vpH = fbH;
        }
    }

    // ---- Preview: capture BEFORE ImGui renders ----
    // On ANGLE, ImGui's D3D11 calls corrupt the render target state, making
    // acquireBackbuffer() return null after ImGui draws. Capture the clean game
    // frame first so the preview texture is always valid.
    if (!recording && m_visible) {
        auto& st = studioState();
        int pf = st.previewFps > 0 ? std::min(st.previewFps, 30) : 30;
        double now = nowMs();
        if (now - m_lastCaptureMs >= 1000.0 / pf) {
            m_lastCaptureMs = now;
            if (captureBackbuffer(true) && m_pixbuf && !m_pixbuf->empty())
                uploadPreviewTexture();
        }
    }

    // ---- Recording: capture when the fps timer fires ----
    if (recording) {
        auto& st = studioState();
        double now = nowMs();
        int rf = (st.recFps > 0) ? st.recFps : 30; if (rf < 1) rf = 1; if (rf > 300) rf = 300;
        double interval = 1000.0 / rf;

        int dueFrames = 0;
        while (now - m_lastRecordCaptureMs >= interval && dueFrames < 300) {
            m_lastRecordCaptureMs += interval;
            ++dueFrames;
        }
        // After a big stall (alt-tab, load spike) the backlog can exceed the cap;
        // snap to now so the record clock doesn't lag wall-time forever.
        if (dueFrames >= 300) m_lastRecordCaptureMs = now;

        if (dueFrames > 0) {
            // Capture swap: do ONLY capture + submit. The preview swizzle+upload is
            // deliberately NOT run here — stacking it on the heaviest swap is what
            // made frame time bimodal (the FPS swing). It runs on a later idle swap.
            if (captureBackbuffer(true) && m_pixbuf && !m_pixbuf->empty()) {
                int w = m_gameW, h = m_gameH;
                Recorder::get().submitFrame(std::move(m_pixbuf), w, h, dueFrames);
                m_pixbuf.reset();
            }
        } else if (m_visible && now - m_lastPreviewMs >= 1000.0 / 12.0) {
            // Idle swap (no capture due): refresh the small preview at ~12fps off the
            // capture swaps. captureBackbuffer re-fills m_pixbuf cheaply (the pipeline
            // repeats last-good), then we upload the decimated thumbnail.
            m_lastPreviewMs = now;
            if (captureBackbuffer(true) && m_pixbuf && !m_pixbuf->empty())
                uploadPreviewTexture();
        }
    } else if (wasRecording) {
        gdr::CaptureScheduler::get().endRecording();
    }

    // ---- Studio not visible → skip all ImGui ----
    if (!m_visible) return;

    // ---- Studio is visible: ensure ImGui is initialized ----
    if (!m_initialized) {
        lazyInit();
        if (!m_initialized) return;
    }

    auto& st = studioState();
    if (st.fontDirty) loadFonts();
    if (st.themeDirty) applyTheme();

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    ImGui::PushFont(m_font, st.fontSize);
    StudioUI::draw(&m_visible);
    ImGui::PopFont();
    if (st.savePending) saveSettings();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}
