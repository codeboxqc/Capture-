#include "RecordingEngine.h"
#include "RecordingPipeline.h"
#include "GPUDetector.h"
#include "VirtualDisplayManager.h"
#include "region.h"
#include "USB.h"
#include <filesystem>
#include <windows.h>
#include <shellapi.h>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <mutex>
#include <thread>
#include <atomic>

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")


extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);


extern void EnableLargePages();
extern std::string GetUserDataFolderPath();

std::string g_iniFilePath;
std::shared_ptr<IRecordingEngine> g_engine;
std::mutex g_engineMutex;
RecordingSettings g_settings;
std::vector<ExtendedGPUInfo> g_availableGPUs;
std::atomic<bool> g_recording{ false };
bool g_showSettings = true;
PerformanceMetrics g_metrics;
std::string g_statusMessage = "Ready";
std::mutex g_statusMutex;
// Forward declarations of utility functions
std::string GetDefaultVideoFolderPath();
std::string GetDefaultPicturesFolderPath();
char g_outputPath[512] = ""; // Will be initialized in main()
float g_ramBufferSizeGB = 4.0f;
float g_bitrateMbps = 50.0f;

// New time recording variables
int g_recordingMode = 0; // 0 = Duration, 1 = Schedule
int g_durationHours = 0;
int g_durationMinutes = 0; // Default 0 minutes
int g_durationSeconds = 0;
int g_startHour = 7; // Default 7:00
int g_startMinute = 0;
int g_stopHour = 8; // Default 8:00
int g_stopMinute = 0;
std::chrono::system_clock::time_point g_recordingStartTime;
std::chrono::system_clock::time_point g_scheduledStopTime;
char g_currentTimerDisplay[64] = "00:00:00";
bool g_scheduleActive = false;

// === NEW: Quality Presets ===
// 0=True Lossless (QP 0), 1=Visually Lossless (CQP 15), 2=Near-Lossless (CQP 19), 3=Balanced (CQP 23)
int g_qualityPreset = 1;

// === WYSIWYG Perfect-Quality Recording Options ===
int g_colorRangeSelection = 0;   // 0 = Full (0-255, Rec.709 PC), 1 = Limited (16-235, Rec.709 Video)
int g_chromaSelection = 1;       // 0 = 4:4:4 Full Chroma (Pro Editors/VLC), 1 = 4:2:0 Standard (Universal WMP/Movies & TV)
int g_containerSelection = 0;    // 0 = Crash-Safe MKV + Auto-Remux MP4, 1 = MKV Only, 2 = MP4 Direct
bool g_keepOriginalMkv = false;  // Default false so only 1 final .mp4 file is kept after crash-safe remux
bool g_constantFrameRate = true;
bool g_captureSystemAudio = true;
bool g_captureMicrophone = false;
bool g_separateAudioTracks = true;
int g_selectedMicIndex = 0;      // 0 = System Default Mic, 1..N = Specific Mic (index - 1)
bool g_excludeRecorderWindow = true;

#ifndef WDA_NONE
#define WDA_NONE 0x00000000
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// === NEW: Mouse Cursor & Click Options ===
bool g_showMouseCursor = true;
bool g_highlightCursor = true;
bool g_showClickAnimation = true;
float g_cursorHighlightRadius = 30.0f;
ImVec4 g_cursorHighlightColor = ImVec4(1.0f, 1.0f, 0.0f, 0.3f);  // Yellow transparent
ImVec4 g_clickAnimationColor = ImVec4(1.0f, 0.3f, 0.3f, 0.6f);   // Red for click

// === NEW: Hotkey IDs ===
#define HOTKEY_START_STOP  1
#define HOTKEY_SCREENSHOT  2
#define HOTKEY_PAUSE       3

// === NEW: Global HWND for hotkeys ===
HWND g_mainHwnd = nullptr;

// === NEW: Click animation state ===
std::atomic<bool> g_leftClickActive{ false };
std::atomic<bool> g_rightClickActive{ false };
std::chrono::steady_clock::time_point g_lastClickTime;
POINT g_lastClickPos = { 0, 0 };

// === NEW: Hotkey trigger flags ===
std::atomic<bool> g_hotkeyStartStop{ false };
std::atomic<bool> g_hotkeyScreenshot{ false };
std::atomic<bool> g_displayConfigChanged{ false };
int g_captureBackendSelection = 0; // 0=Auto, 1=DXGI, 2=WGC, 3=GDI

ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

#define WM_TRAYICON (WM_USER + 1)
NOTIFYICONDATAW g_nid = {};

void AddTrayIcon(HWND hWnd) {
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_nid.hWnd = hWnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIcon(GetModuleHandle(NULL), MAKEINTRESOURCE(107)); // IDI_CAPTURE
    lstrcpyW(g_nid.szTip, L"Recording Engine");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void RemoveTrayIcon() {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
}

void UpdateRecordingIndicatorState(HWND hWnd, bool isRecording) {
    if (hWnd) {
        SetWindowTextW(hWnd, isRecording ? L"[REC] GPU Open Source Capture - Screen Recording Active" : L"GPU Open Source Capture");
    }
    if (g_nid.hWnd) {
        lstrcpyW(g_nid.szTip, isRecording ? L"[REC] Open Source Capture - Recording Active" : L"Open Source Capture - Ready");
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();

const char* GetEncoderName(EncoderType type) {
    switch (type) {
    case EncoderType::NVIDIA_NVENC: return "NVIDIA NVENC (Hardware)";
    case EncoderType::AMD_AMF: return "AMD AMF VCE (Hardware)";
    case EncoderType::INTEL_QSV: return "Intel Quick Sync (Hardware)";
    default: return "Software / Unknown";
    }
}

std::string WStringToString(const std::wstring& wstr) {
    if (wstr.empty()) return std::string();
    int size_needed = WideCharToMultiByte(CP_UTF8, 0, &wstr[0], (int)wstr.size(), NULL, 0, NULL, NULL);
    std::string str(size_needed, 0);
    WideCharToMultiByte(CP_UTF8, 0, &wstr[0], (int)wstr.size(), &str[0], size_needed, NULL, NULL);
    return str;
}

// Open folder in Windows Explorer
void OpenOutputFolder() {
    std::filesystem::path folderPath;
    
    // If the input box is empty or invalid, fallback to the default video folder
    if (strlen(g_outputPath) == 0) {
        folderPath = std::filesystem::path(GetDefaultVideoFolderPath());
    } else {
        std::filesystem::path outputPath(g_outputPath);
        folderPath = outputPath.parent_path();
        
        // If the calculated parent path is empty, fallback to the default video folder
        if (folderPath.empty()) {
            folderPath = std::filesystem::path(GetDefaultVideoFolderPath());
        }
    }

    // Create folder if it doesn't exist
    if (!std::filesystem::exists(folderPath)) {
        try {
            std::filesystem::create_directories(folderPath);
        } catch (...) {
            // Ignore if creation fails
        }
    }

    // Open folder in Explorer
    ShellExecuteW(nullptr, L"open", folderPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Generate unique filename with auto-increment if file (or its .mkv/.mp4 sibling) already exists
std::string GetUniqueFilename(const std::string& basePath) {
    std::filesystem::path path(basePath);
    std::filesystem::path parent = path.parent_path();
    std::string stem = path.stem().string();
    std::string ext = path.extension().string();

    auto siblingConflictExists = [&](const std::filesystem::path& candidate) {
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) return true;
        std::filesystem::path mkvSib = candidate;
        mkvSib.replace_extension(".mkv");
        if (std::filesystem::exists(mkvSib, ec)) return true;
        std::filesystem::path mp4Sib = candidate;
        mp4Sib.replace_extension(".mp4");
        if (std::filesystem::exists(mp4Sib, ec)) return true;
        return false;
    };

    if (!siblingConflictExists(path)) {
        return basePath;  // Neither .mkv nor .mp4 exists, use as-is
    }

    // Remove existing number suffix if present (e.g., "capture_001" -> "capture")
    size_t underscorePos = stem.rfind('_');
    std::string baseStem = stem;
    if (underscorePos != std::string::npos) {
        std::string suffix = stem.substr(underscorePos + 1);
        bool isNumber = !suffix.empty() && std::all_of(suffix.begin(), suffix.end(), ::isdigit);
        if (isNumber) {
            baseStem = stem.substr(0, underscorePos);
        }
    }

    // Find next available number across both .mkv and .mp4
    int counter = 1;
    std::filesystem::path newPath;
    do {
        char numStr[16];
        snprintf(numStr, sizeof(numStr), "_%03d", counter);
        newPath = parent / (baseStem + numStr + ext);
        counter++;
    } while (siblingConflictExists(newPath) && counter < 9999);

    return newPath.string();
}

// Modern Black & Red Theme Setup
void SetupModernDarkRedTheme() {
    ImGuiStyle& style = ImGui::GetStyle();
    ImVec4* colors = style.Colors;

    // Main Colors - Deep Black with Red Accents
    ImVec4 bgDark = ImVec4(0.06f, 0.06f, 0.06f, 1.00f);        // Near black background
    ImVec4 bgMedium = ImVec4(0.10f, 0.10f, 0.10f, 1.00f);      // Slightly lighter panels
    ImVec4 bgLight = ImVec4(0.14f, 0.14f, 0.14f, 1.00f);       // Borders/frames
    ImVec4 redPrimary = ImVec4(0.90f, 0.15f, 0.15f, 1.00f);    // Primary red
    ImVec4 redHover = ImVec4(1.00f, 0.25f, 0.25f, 1.00f);      // Hover red
    ImVec4 redActive = ImVec4(0.70f, 0.10f, 0.10f, 1.00f);     // Active/pressed red
    ImVec4 redDark = ImVec4(0.50f, 0.08f, 0.08f, 1.00f);       // Dark red for headers
    ImVec4 textWhite = ImVec4(0.95f, 0.95f, 0.95f, 1.00f);     // Primary text
    ImVec4 textDim = ImVec4(0.60f, 0.60f, 0.60f, 1.00f);       // Dimmed text
    ImVec4 textRed = ImVec4(1.00f, 0.40f, 0.40f, 1.00f);       // Red text accent

    // Backgrounds
    colors[ImGuiCol_WindowBg] = bgDark;
    colors[ImGuiCol_ChildBg] = bgDark;
    colors[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.08f, 0.08f, 0.98f);
    colors[ImGuiCol_MenuBarBg] = bgMedium;

    // Borders
    colors[ImGuiCol_Border] = ImVec4(0.25f, 0.08f, 0.08f, 0.60f);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

    // Style improvements (rounding)
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 4.0f;

    // Text
    colors[ImGuiCol_Text] = textWhite;
    colors[ImGuiCol_TextDisabled] = textDim;

    // Headers (Tab bars, collapsing headers)
    colors[ImGuiCol_Header] = redDark;
    colors[ImGuiCol_HeaderHovered] = redPrimary;
    colors[ImGuiCol_HeaderActive] = redActive;

    // Buttons
    colors[ImGuiCol_Button] = redPrimary;
    colors[ImGuiCol_ButtonHovered] = redHover;
    colors[ImGuiCol_ButtonActive] = redActive;

    // Frame backgrounds (input fields, sliders, etc.)
    colors[ImGuiCol_FrameBg] = bgLight;
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.08f, 0.08f, 1.00f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.25f, 0.10f, 0.10f, 1.00f);

    // Tabs
    colors[ImGuiCol_Tab] = ImVec4(0.15f, 0.05f, 0.05f, 1.00f);
    colors[ImGuiCol_TabHovered] = redPrimary;
#if defined(IMGUI_VERSION_NUM) && IMGUI_VERSION_NUM >= 19090
    colors[ImGuiCol_TabSelected] = redPrimary;
    colors[ImGuiCol_TabDimmed] = ImVec4(0.12f, 0.04f, 0.04f, 1.00f);
    colors[ImGuiCol_TabDimmedSelected] = redDark;
#else
    colors[ImGuiCol_TabActive] = redPrimary;
    colors[ImGuiCol_TabUnfocused] = ImVec4(0.12f, 0.04f, 0.04f, 1.00f);
    colors[ImGuiCol_TabUnfocusedActive] = redDark;
#endif

    // Title bar
    colors[ImGuiCol_TitleBg] = bgDark;
    colors[ImGuiCol_TitleBgActive] = ImVec4(0.12f, 0.04f, 0.04f, 1.00f);
    colors[ImGuiCol_TitleBgCollapsed] = bgDark;

    // Scrollbar
    colors[ImGuiCol_ScrollbarBg] = bgDark;
    colors[ImGuiCol_ScrollbarGrab] = redDark;
    colors[ImGuiCol_ScrollbarGrabHovered] = redPrimary;
    colors[ImGuiCol_ScrollbarGrabActive] = redHover;

    // Checkmark & Slider
    colors[ImGuiCol_CheckMark] = redHover;
    colors[ImGuiCol_SliderGrab] = redPrimary;
    colors[ImGuiCol_SliderGrabActive] = redHover;

    // Resize grip
    colors[ImGuiCol_ResizeGrip] = redDark;
    colors[ImGuiCol_ResizeGripHovered] = redPrimary;
    colors[ImGuiCol_ResizeGripActive] = redHover;

    // Separator
    colors[ImGuiCol_Separator] = ImVec4(0.30f, 0.10f, 0.10f, 0.80f);
    colors[ImGuiCol_SeparatorHovered] = redPrimary;
    colors[ImGuiCol_SeparatorActive] = redHover;

    // Plot lines and histograms
    colors[ImGuiCol_PlotLines] = textRed;
    colors[ImGuiCol_PlotLinesHovered] = redHover;
    colors[ImGuiCol_PlotHistogram] = redPrimary;
    colors[ImGuiCol_PlotHistogramHovered] = redHover;

    // Table
    colors[ImGuiCol_TableHeaderBg] = redDark;
    colors[ImGuiCol_TableBorderStrong] = ImVec4(0.30f, 0.10f, 0.10f, 1.00f);
    colors[ImGuiCol_TableBorderLight] = ImVec4(0.20f, 0.08f, 0.08f, 1.00f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(0.10f, 0.04f, 0.04f, 0.40f);

    // Nav highlight
    colors[ImGuiCol_NavHighlight] = redPrimary;
    colors[ImGuiCol_NavWindowingHighlight] = redHover;
    colors[ImGuiCol_NavWindowingDimBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.60f);

    // Modal dim
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.70f);

    // Text selection
    colors[ImGuiCol_TextSelectedBg] = ImVec4(0.50f, 0.15f, 0.15f, 0.60f);

    // Drag/Drop
    colors[ImGuiCol_DragDropTarget] = redHover;

    // ============ Modern Style Settings - Extra Rounded ============
    style.WindowRounding = 12.0f;
    style.ChildRounding = 10.0f;
    style.FrameRounding = 8.0f;
    style.PopupRounding = 10.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding = 8.0f;
    style.TabRounding = 10.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.PopupBorderSize = 1.0f;
    style.TabBorderSize = 0.0f;

    // Compact padding for smaller window
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(6.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.IndentSpacing = 18.0f;
    style.ScrollbarSize = 12.0f;
    style.GrabMinSize = 10.0f;

    style.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    style.ButtonTextAlign = ImVec2(0.5f, 0.5f);
    style.SelectableTextAlign = ImVec2(0.0f, 0.5f);

    style.AntiAliasedLines = true;
    style.AntiAliasedFill = true;
}

class RecordingApp {
public:
    int Run(HINSTANCE hInstance, int nCmdShow) {
        EnableLargePages();

        if (!CreateMainWindow(hInstance, nCmdShow)) return 1;
        if (!CreateDeviceD3D(m_hWnd)) {
            CleanupDeviceD3D();
            return 1;
        }

        if (!SetupImGui()) {
            Cleanup();
            return 1;
        }

        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            g_engine = CreateRecordingEngine();
            g_engine->SetStatusCallback([](const std::string& msg) {
                std::lock_guard<std::mutex> lock(g_statusMutex);
                g_statusMessage = msg;
                });
            g_engine->SetErrorCallback([](const std::string& msg) {
                std::lock_guard<std::mutex> lock(g_statusMutex);
                g_statusMessage = "ERROR: " + msg;
                });

            if (!g_engine->Initialize()) {
                g_engine.reset();
                Cleanup();
                return 1;
            }
        }

        DetectGPUs();
        DetectDisplays();
        DetectUSBDevices();
        DetectMicrophones();

        // === NEW: Register Global Hotkeys ===
        g_mainHwnd = m_hWnd;
        ApplyWindowCaptureAffinity(m_hWnd, g_excludeRecorderWindow);
        AddTrayIcon(m_hWnd);

        if (!RegisterHotKey(m_hWnd, HOTKEY_START_STOP, 0, VK_F9)) {
            spdlog::warn("Failed to register F9 hotkey for Start/Stop");
        }
        if (!RegisterHotKey(m_hWnd, HOTKEY_SCREENSHOT, 0, VK_F10)) {
            spdlog::warn("Failed to register F10 hotkey for Screenshot");
        }
        spdlog::info("Hotkeys registered: F9=Start/Stop, F10=Screenshot");

        ShowWindow(m_hWnd, nCmdShow);
        UpdateWindow(m_hWnd);

        MSG msg = {};
        while (msg.message != WM_QUIT) {
            if (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
                continue;
            }
            RenderFrame();
        }

        Cleanup();
        return 0;
    }

private:
    int m_currentResolution = 2; // Default 4K
    int m_currentFps = 1;        // Default 60 FPS (0=Match Display Hz, 1=60, 2=30, 3=120, 4=144, 5=240)
    int m_currentCodec = 1;      // Default HEVC

    int m_selectedGPU = 0;
    int m_selectedDisplay = 0;
    int m_selectedUSBDevice = -1;
    int m_selectedUSBMode = 0;
    int m_durationMinutes = 0;   // Auto-stop limit (kept for backward compatibility)

    std::vector<DisplayInfo> m_displayList;
    std::vector<USBDeviceInfo> m_usbDeviceList;
    std::vector<USBCaptureDevice> m_mfUsbDevices;
    std::vector<MicrophoneDeviceInfo> m_micDeviceList;
    std::vector<std::string> m_displayNames;
    std::vector<std::string> m_usbDeviceNames;
    std::vector<std::string> m_micDeviceNames;

    // === Small Live USB3 Preview State (Hardware Tab) ===
    bool m_enableUsbLivePreview = true;
    bool m_hardwareTabActive = false;
    std::atomic<bool> m_usbScreenshotBusy{ false };
    std::unique_ptr<SimpleUSBCapture> m_usbPreviewCapture;
    int m_activePreviewUsbDevice = -1;
    int m_activePreviewUsbMode = -1;
    std::chrono::steady_clock::time_point m_nextPreviewRetryTime{};
    ComPtr<ID3D11Texture2D> m_previewDisplayTex;
    ComPtr<ID3D11ShaderResourceView> m_previewDisplaySRV;
    uint32_t m_previewTexW = 0;
    uint32_t m_previewTexH = 0;
    uint64_t m_lastRecPreviewSeq = 0;
    bool m_previewHasSignal = false;
    uint64_t m_previewFrameCounter = 0;
    std::string m_previewModeSummary;

    VirtualDisplayManager m_displayManager; 
    HWND m_hWnd = nullptr;

    static void ApplyWindowCaptureAffinity(HWND hwnd, bool excludeFromCapture) {
        if (!hwnd) return;
        SetWindowDisplayAffinity(hwnd, excludeFromCapture ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    }

    bool CreateMainWindow(HINSTANCE hInstance, int nCmdShow) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"RecordingEngine", nullptr };
        ::RegisterClassExW(&wc);
        m_hWnd = ::CreateWindowW(wc.lpszClassName, L"GPU Open Source Capture", WS_OVERLAPPEDWINDOW, 100, 80, 880, 760, nullptr, nullptr, wc.hInstance, nullptr);
        return m_hWnd != nullptr;
    }

    bool SetupImGui() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();

        // Apply modern black & red theme
        SetupModernDarkRedTheme();

        // Load a nicer font (optional - uses default if not available)
        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->AddFontDefault();
        
        // Save imgui.ini to UserDataFolder so the exe directory remains read-only
        g_iniFilePath = GetUserDataFolderPath() + "\\imgui.ini";
        io.IniFilename = g_iniFilePath.c_str();

        ImGui_ImplWin32_Init(m_hWnd);
        ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);
        return true;
    }

    void DetectGPUs() {
        try {
            GPUDetector detector;
            g_availableGPUs = detector.DetectGPUs();
            if (!g_availableGPUs.empty()) {
                if (m_selectedGPU >= static_cast<int>(g_availableGPUs.size())) {
                    m_selectedGPU = 0;
                }
            }
        }
        catch (const std::exception& e) { spdlog::error("GPU detection failed: {}", e.what()); }
    }

    void DetectDisplays() {
        m_displayList.clear();
        m_displayNames.clear();
        if (!m_displayManager.Initialize()) return;
        size_t displayCount = m_displayManager.GetDisplayCount();
        for (size_t i = 0; i < displayCount; i++) {
            const auto& displayInfo = m_displayManager.GetDisplayInfo(i);
            m_displayList.push_back(displayInfo);
            std::string displayName = displayInfo.deviceName + " (" + std::to_string(displayInfo.width) + "x" + std::to_string(displayInfo.height) + "@" + std::to_string(displayInfo.refreshRate) + "Hz, DPI " + std::to_string(static_cast<int>(displayInfo.dpiScale * 100.0f + 0.5f)) + "%)";
            if (displayInfo.isHdrActive) displayName += " [HDR]";
            if (displayInfo.isPrimary) displayName += " [Primary]";
            m_displayNames.push_back(displayName);
        }
        if (!m_displayList.empty() && (m_selectedDisplay < 0 || m_selectedDisplay >= static_cast<int>(m_displayList.size()))) {
            m_selectedDisplay = static_cast<int>(m_displayManager.GetPrimaryDisplayIndex());
        }
    }

    void StopUSBPreview() {
        if (m_usbPreviewCapture) {
            m_usbPreviewCapture->Stop();
            m_usbPreviewCapture.reset();
        }
        m_activePreviewUsbDevice = -1;
        m_activePreviewUsbMode = -1;
        m_previewHasSignal = false;
    }

    bool EnsurePreviewDisplayTexture(uint32_t width, uint32_t height) {
        if (!g_pd3dDevice || width == 0 || height == 0) return false;
        if (m_previewDisplayTex && m_previewDisplaySRV && m_previewTexW == width && m_previewTexH == height) {
            return true;
        }

        m_previewDisplaySRV.Reset();
        m_previewDisplayTex.Reset();

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(g_pd3dDevice->CreateTexture2D(&desc, nullptr, &m_previewDisplayTex)) || !m_previewDisplayTex) {
            return false;
        }
        if (FAILED(g_pd3dDevice->CreateShaderResourceView(m_previewDisplayTex.Get(), nullptr, &m_previewDisplaySRV)) || !m_previewDisplaySRV) {
            m_previewDisplayTex.Reset();
            return false;
        }
        m_previewTexW = width;
        m_previewTexH = height;
        return true;
    }

    void UpdateUSBPreviewLifecycle() {
        const bool windowMinimized = (m_hWnd && IsIconic(m_hWnd));
        const bool wantPreview = m_hardwareTabActive &&
                                 m_enableUsbLivePreview &&
                                 !windowMinimized &&
                                 !m_usbScreenshotBusy.load() &&
                                 (m_selectedUSBDevice >= 0) &&
                                 (m_selectedUSBDevice < static_cast<int>(m_mfUsbDevices.size()));

        // Tell recording engine whether UI wants recording-time preview snapshots
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            if (g_engine) {
                g_engine->SetPreviewEnabled(g_recording && wantPreview);
            }
        }

        if (!wantPreview) {
            StopUSBPreview();
            return;
        }

        // Case A: Recording is currently active -> pull downscaled live preview frames from RecordingPipeline
        if (g_recording) {
            StopUSBPreview(); // Never open a 2nd IMFSourceReader while recording owns the USB3 device!
            std::vector<uint8_t> bgra;
            uint32_t w = 0, h = 0;
            bool gotRecPreview = false;
            {
                std::lock_guard<std::mutex> lock(g_engineMutex);
                if (g_engine) {
                    gotRecPreview = g_engine->GetLatestPreviewFrame(bgra, w, h, m_lastRecPreviewSeq);
                }
            }
            if (gotRecPreview && !bgra.empty() && EnsurePreviewDisplayTexture(w, h)) {
                ComPtr<ID3D10Multithread> mt;
                if (SUCCEEDED(g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&mt))) && mt) mt->Enter();
                g_pd3dDeviceContext->UpdateSubresource(m_previewDisplayTex.Get(), 0, nullptr, bgra.data(), w * 4, 0);
                if (mt) mt->Leave();
                m_previewHasSignal = true;
                m_previewFrameCounter++;
                m_previewModeSummary = "LIVE RECORDING FEED";
            }
            return;
        }

        // Case B: Idle in Hardware tab -> run dedicated low-overhead USB3 live preview on g_pd3dDevice
        if (!m_usbPreviewCapture ||
            m_activePreviewUsbDevice != m_selectedUSBDevice ||
            m_activePreviewUsbMode != m_selectedUSBMode) {

            auto now = std::chrono::steady_clock::now();
            if (!m_usbPreviewCapture &&
                m_activePreviewUsbDevice == m_selectedUSBDevice &&
                m_activePreviewUsbMode == m_selectedUSBMode &&
                now < m_nextPreviewRetryTime) {
                return;
            }

            StopUSBPreview();
            auto previewCap = std::make_unique<SimpleUSBCapture>();
            ComPtr<ID3D11Device> uiDevice = g_pd3dDevice;
            if (previewCap->Initialize(m_selectedUSBDevice, uiDevice, m_selectedUSBMode) &&
                previewCap->Start(8)) {
                char buf[96];
                snprintf(buf, sizeof(buf), "%ux%u @ %u FPS [%s]",
                    previewCap->GetWidth(), previewCap->GetHeight(),
                    previewCap->GetFPS(), previewCap->GetFormatName().c_str());
                m_previewModeSummary = buf;
                m_usbPreviewCapture = std::move(previewCap);
                m_activePreviewUsbDevice = m_selectedUSBDevice;
                m_activePreviewUsbMode = m_selectedUSBMode;
            } else {
                m_previewModeSummary = "Device busy or unavailable (retrying...)";
                m_activePreviewUsbDevice = m_selectedUSBDevice;
                m_activePreviewUsbMode = m_selectedUSBMode;
                m_nextPreviewRetryTime = now + std::chrono::milliseconds(1500);
                return;
            }
        }

        if (m_usbPreviewCapture) {
            m_previewHasSignal = m_usbPreviewCapture->HasSignal();
            m_previewFrameCounter = m_usbPreviewCapture->GetFrameCount();

            USBFrame latest;
            if (m_usbPreviewCapture->GetLatestFrame(latest) && latest.texture) {
                D3D11_TEXTURE2D_DESC srcDesc = {};
                latest.texture->GetDesc(&srcDesc);
                if (EnsurePreviewDisplayTexture(srcDesc.Width, srcDesc.Height)) {
                    ComPtr<ID3D10Multithread> mt;
                    if (SUCCEEDED(g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&mt))) && mt) mt->Enter();
                    g_pd3dDeviceContext->CopyResource(m_previewDisplayTex.Get(), latest.texture.Get());
                    if (mt) mt->Leave();
                }
                m_usbPreviewCapture->ReturnTexture(latest.texture);
            }
        }
    }

    void DetectUSBDevices() {
        StopUSBPreview();

        // Single clean Media Foundation pass so we never double-open/shutdown UVC USB3 hardware back-to-back!
        m_usbDeviceList.clear();
        m_usbDeviceNames.clear();
        m_mfUsbDevices = SimpleUSBCapture::EnumerateDevices();

        for (const auto& mf : m_mfUsbDevices) {
            USBDeviceInfo info;
            info.deviceName = mf.name;
            info.vendorId = mf.vendorId;
            info.productId = mf.productId;
            info.isVideoCapture = true;
            info.maxWidth = mf.width;
            info.maxHeight = mf.height;
            info.maxFps = mf.fps;

            std::string lower = mf.name;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (USBDeviceDetector::IsKnownCaptureCardVendor(mf.vendorId) ||
                lower.find("usb3") != std::string::npos ||
                lower.find("usb 3") != std::string::npos ||
                lower.find("capture") != std::string::npos ||
                lower.find("hdmi") != std::string::npos ||
                lower.find("elgato") != std::string::npos ||
                lower.find("magewell") != std::string::npos ||
                lower.find("avermedia") != std::string::npos) {
                info.deviceType = "USB3 / HDMI Capture";
            } else if (lower.find("cam") != std::string::npos) {
                info.deviceType = "Camera / Webcam";
            } else {
                info.deviceType = "Video Capture";
            }

            char labelBuf[196];
            snprintf(labelBuf, sizeof(labelBuf), "%s [%s - %ux%u@%u %s]",
                info.deviceName.c_str(), info.deviceType.c_str(),
                mf.width, mf.height, mf.fps, mf.activeFormat.c_str());

            m_usbDeviceList.push_back(info);
            m_usbDeviceNames.push_back(labelBuf);
        }

        if (m_selectedUSBDevice >= static_cast<int>(m_usbDeviceNames.size())) {
            m_selectedUSBDevice = -1;
            m_selectedUSBMode = 0;
        } else if (m_selectedUSBDevice >= 0) {
            const auto& modes = m_mfUsbDevices[m_selectedUSBDevice].modes;
            if (m_selectedUSBMode < 0 || m_selectedUSBMode >= static_cast<int>(modes.size())) {
                m_selectedUSBMode = 0;
            }
        }
    }

    void DetectMicrophones() {
        m_micDeviceList = AudioCapture::EnumerateMicrophones();
        m_micDeviceNames.clear();
        m_micDeviceNames.push_back("System Default Microphone (48 kHz Auto)");
        for (const auto& mic : m_micDeviceList) {
            std::string label = mic.name;
            if (mic.isDefault) label += " [Default]";
            m_micDeviceNames.push_back(label);
        }
        if (g_selectedMicIndex < 0 || g_selectedMicIndex >= static_cast<int>(m_micDeviceNames.size())) {
            g_selectedMicIndex = 0;
        }
    }

    uint32_t GetEffectiveSelectedFps() const {
        uint32_t displayHz = 60;
        if (m_selectedDisplay >= 0 && m_selectedDisplay < static_cast<int>(m_displayList.size())) {
            if (m_displayList[m_selectedDisplay].refreshRate > 0) {
                displayHz = m_displayList[m_selectedDisplay].refreshRate;
            }
        }
        switch (m_currentFps) {
        case 0: return displayHz;
        case 1: return 60;
        case 2: return 30;
        case 3: return 120;
        case 4: return 144;
        case 5: return 240;
        default: return 60;
        }
    }

    void UpdateTimerDisplay() {
        if (!g_recording) {
            strcpy_s(g_currentTimerDisplay, "00:00:00");
            return;
        }

        auto now = std::chrono::system_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_recordingStartTime).count();
        
        long long displayTime = elapsed;
        
        // If duration based and duration is set
        if (g_recordingMode == 0) {
            long long totalDuration = (g_durationHours * 3600LL) + (g_durationMinutes * 60LL) + g_durationSeconds;
            if (totalDuration > 0) {
                // Countdown
                displayTime = totalDuration - elapsed;
                if (displayTime <= 0) {
                    displayTime = 0;
                    // Trigger stop when countdown reaches zero
                    if (g_recording) {
                        StopRecording();
                        std::lock_guard<std::mutex> statusLock(g_statusMutex);
                        g_statusMessage = "Ready";
                        
                        // Reset duration variables back to zero
                        g_durationHours = 0;
                        g_durationMinutes = 0;
                        g_durationSeconds = 0;
                    }
                }
            }
        }

        int hours = static_cast<int>(displayTime / 3600);
        int minutes = static_cast<int>((displayTime % 3600) / 60);
        int seconds = static_cast<int>(displayTime % 60);

        snprintf(g_currentTimerDisplay, sizeof(g_currentTimerDisplay), "%02d:%02d:%02d", hours, minutes, seconds);
    }

    bool CheckScheduledTime() {
        if (!g_scheduleActive) return true;

        auto now = std::chrono::system_clock::now();
        auto now_time_t = std::chrono::system_clock::to_time_t(now);
        struct tm local_now;
        localtime_s(&local_now, &now_time_t);

        int currentMinutesSinceMidnight = local_now.tm_hour * 60 + local_now.tm_min;

        // Check if current time is between start and stop
        bool shouldBeRecording = (currentMinutesSinceMidnight >= (g_startHour * 60 + g_startMinute) &&
            currentMinutesSinceMidnight < (g_stopHour * 60 + g_stopMinute));

        if (shouldBeRecording && !g_recording) {
            // Auto-start recording
            StartRecording();
        }
        else if (!shouldBeRecording && g_recording) {
            // Auto-stop recording
            StopRecording();
        }

        return shouldBeRecording;
    }

    void RenderFrame() {
        // === NEW: Handle hotkey triggers ===
        if (g_hotkeyStartStop.exchange(false)) {
            if (g_recording) {
                StopRecording();
            }
            else {
                StartRecording();
            }
        }
        if (g_hotkeyScreenshot.exchange(false)) {
            TakeScreenshot();
        }
        if (g_displayConfigChanged.exchange(false)) {
            spdlog::info("Display configuration change detected; refreshing display and GPU lists");
            DetectGPUs();
            DetectDisplays();
        }

        // Automatically sync UI if the backend engine auto-stopped due to the time limit
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            if (g_engine) {
                g_metrics = g_engine->GetMetrics();
                if (g_recording && !g_engine->IsRecording()) {
                    g_recording = false;
                    UpdateRecordingIndicatorState(g_mainHwnd, false);
                }
            }
        }

        // Check for scheduled recording
        if (g_recordingMode == 1) {
            CheckScheduledTime();
        }

        // Update timer display
        UpdateTimerDisplay();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // MAKE IT A SINGLE APPLICATION WINDOW
        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

        // Thread-safe access to status message
        std::string statusMsg;
        {
            std::lock_guard<std::mutex> lock(g_statusMutex);
            statusMsg = g_statusMessage;
        }

        if (ImGui::Begin("Recording Engine Control Panel", nullptr, windowFlags)) {

            // ============ MODERN HEADER ============
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.3f, 0.3f, 1.0f));
            ImGui::SetWindowFontScale(1.3f);
            ImGui::Text("OSC");
            ImGui::SetWindowFontScale(1.0f);
            ImGui::PopStyleColor();

           // ImGui::SameLine(ImGui::GetWindowWidth() - 150);
           // ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.6f, 1.0f, 1.0f));
           //if (ImGui::Button("Open source github")) {
            //    ShellExecuteA(nullptr, "open", "https://github.com/codeboxqc/Capture-", nullptr, nullptr, SW_SHOWNORMAL);
            //}
           // ImGui::PopStyleColor();

            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.5f, 0.1f, 0.1f, 0.8f));
            ImGui::Separator();
            ImGui::PopStyleColor();
            ImGui::Spacing();

            if (ImGui::BeginTabBar("MainTabs", ImGuiTabBarFlags_None)) {

                // --- TAB 1: RECORDING CONTROLS ---
                if (ImGui::BeginTabItem("  Recording  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Status Section
                    ImGui::PushStyleColor(ImGuiCol_Text, g_recording ? ImVec4(1.0f, 0.3f, 0.3f, 1.0f) : ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text(g_recording ? "RECORDING" : "READY");
                    ImGui::PopStyleColor();

                    ImGui::SameLine();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                    ImGui::Text("  |  %s", statusMsg.c_str());
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Timer Display - Large and prominent
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::SetWindowFontScale(2.0f);
                    ImGui::Text("%s", g_currentTimerDisplay);
                    ImGui::SetWindowFontScale(1.0f);
                    ImGui::PopStyleColor();

                    // System time
                    auto now = std::chrono::system_clock::now();
                    auto now_time_t = std::chrono::system_clock::to_time_t(now);
                    struct tm local_now;
                    localtime_s(&local_now, &now_time_t);
                    char timeStr[9];
                    strftime(timeStr, sizeof(timeStr), "%H:%M:%S", &local_now);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("System: %s", timeStr);
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Large Start/Stop Button
                    ImVec2 buttonSize(180, 40);
                    if (!g_recording) {
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.65f, 0.15f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.75f, 0.20f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.55f, 0.10f, 1.0f));
                        if (ImGui::Button("START RECORDING", buttonSize)) { StartRecording(); }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("* Start capturing immediately (recorder UI stays visible & excluded from capture).\n* Shortcut: F9");
                        }
                        ImGui::PopStyleColor(3);
                    }
                    else {
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.15f, 0.15f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.0f, 0.25f, 0.25f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.65f, 0.10f, 0.10f, 1.0f));
                        if (ImGui::Button("STOP RECORDING", buttonSize)) { StopRecording(); }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("* Stop the current recording and save.\n* Shortcut: F9");
                        }
                        ImGui::PopStyleColor(3);
                    }

                    ImGui::SameLine();

                    // Screenshot Button
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.85f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.25f, 1.0f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.10f, 0.65f, 1.0f));
                    if (ImGui::Button("TAKE SCREENSHOT", ImVec2(180, 40))) {
                        TakeScreenshot();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("* Take a high-quality screenshot.\n* Saved to output folder.\n* Shortcut: F10");
                    }
                    ImGui::PopStyleColor(3);

                    ImGui::Spacing();
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // Recording Mode Section
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("RECORDING MODE");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    const char* modes[] = { "Duration Based", "Schedule Based" };
                    ImGui::SetNextItemWidth(200);
                    ImGui::Combo("##Mode", &g_recordingMode, modes, IM_ARRAYSIZE(modes));

                    ImGui::Spacing();

                    if (g_recordingMode == 0) {
                        // Duration-based recording
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
                        ImGui::Text("Set Duration:");
                        ImGui::PopStyleColor();

                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Hours##dur", &g_durationHours);
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Min##dur", &g_durationMinutes);
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Sec##dur", &g_durationSeconds);

                        m_durationMinutes = g_durationHours * 60 + g_durationMinutes;

                        if (g_durationHours < 0) g_durationHours = 0;
                        if (g_durationMinutes < 0) g_durationMinutes = 0;
                        if (g_durationMinutes > 59) g_durationMinutes = 59;
                        if (g_durationSeconds < 0) g_durationSeconds = 0;
                        if (g_durationSeconds > 59) g_durationSeconds = 59;
                    }
                    else {
                        // Schedule-based recording
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
                        ImGui::Text("Start Time:");
                        ImGui::PopStyleColor();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Hour##start", &g_startHour);
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Min##start", &g_startMinute);

                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
                        ImGui::Text("Stop Time:");
                        ImGui::PopStyleColor();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Hour##stop", &g_stopHour);
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(80);
                        ImGui::InputInt("Min##stop", &g_stopMinute);

                        // Validate inputs
                        if (g_startHour < 0) g_startHour = 0;
                        if (g_startHour > 23) g_startHour = 23;
                        if (g_startMinute < 0) g_startMinute = 0;
                        if (g_startMinute > 59) g_startMinute = 59;
                        if (g_stopHour < 0) g_stopHour = 0;
                        if (g_stopHour > 23) g_stopHour = 23;
                        if (g_stopMinute < 0) g_stopMinute = 0;
                        if (g_stopMinute > 59) g_stopMinute = 59;

                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, g_scheduleActive ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                        ImGui::Text("Schedule: %s", g_scheduleActive ? "ACTIVE" : "INACTIVE");
                        ImGui::PopStyleColor();

                        ImGui::SameLine();
                        if (ImGui::Button(g_scheduleActive ? "Deactivate" : "Activate", ImVec2(100, 0))) {
                            g_scheduleActive = !g_scheduleActive;
                        }
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip(g_scheduleActive ? "* Turn off scheduled recording." : "* Turn on scheduled recording based on start/stop time.");
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // Region Capture
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("REGION CAPTURE");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::Checkbox("Enable Region Capture", &g_settings.captureRegion);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Restrict capture to a specific screen area.\n* Saves processing power.");
                    if (g_settings.captureRegion) {
                        ImGui::SameLine();
                        if (ImGui::Button("Select Region", ImVec2(120, 0))) {
                            CaptureRegion r = RegionSelector::SelectRegion();
                            if (r.isValid) {
                                g_settings.regionX = r.x;
                                g_settings.regionY = r.y;
                                g_settings.regionWidth = r.width;
                                g_settings.regionHeight = r.height;
                            }
                        }
                        ImGui::Text("Selected Region: %d, %d - %d x %d", g_settings.regionX, g_settings.regionY, g_settings.regionWidth, g_settings.regionHeight);
                    }

// Output Settings
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("OUTPUT");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    // Output path with Open Folder button
                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 110);
                    ImGui::InputText("##OutputPath", g_outputPath, sizeof(g_outputPath));
                    ImGui::SameLine();
                    if (ImGui::Button("Open Folder", ImVec2(100, 0))) {
                        OpenOutputFolder();
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Open the directory where recordings are saved.");

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === Clean 48 kHz Multi-Track Audio Options ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("AUDIO & MULTI-TRACK (48 kHz LOCKED)");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::Checkbox("System Audio (48 kHz Loopback)", &g_captureSystemAudio);
                    ImGui::SameLine(270);
                    ImGui::Checkbox("Microphone (48 kHz Sync)", &g_captureMicrophone);

                    if (g_captureMicrophone) {
                        ImGui::SetNextItemWidth(380);
                        if (ImGui::BeginCombo("Mic Device", m_micDeviceNames.empty() ? "Default Microphone" : m_micDeviceNames[g_selectedMicIndex].c_str())) {
                            for (int i = 0; i < static_cast<int>(m_micDeviceNames.size()); ++i) {
                                bool selected = (g_selectedMicIndex == i);
                                if (ImGui::Selectable(m_micDeviceNames[i].c_str(), selected)) {
                                    g_selectedMicIndex = i;
                                }
                                if (selected) ImGui::SetItemDefaultFocus();
                            }
                            ImGui::EndCombo();
                        }
                    }

                    if (g_captureSystemAudio && g_captureMicrophone) {
                        ImGui::Checkbox("Separate Multi-Track Audio (Track 1: Master Mix, Track 2: System, Track 3: Mic)", &g_separateAudioTracks);
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("* Track 1 plays both System + Mic in standard video players.\n* Tracks 2 & 3 give isolated System and Microphone stems in video editors!");
                        }
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === Mouse Cursor & Stealth Window Options ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("CURSOR & WINDOW VISIBILITY");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::Checkbox("Show Mouse Cursor", &g_showMouseCursor);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Capture the system mouse cursor 1:1 in the recording.");
                    ImGui::SameLine(270);
                    if (ImGui::Checkbox("Hide Recorder UI from Capture", &g_excludeRecorderWindow)) {
                        ApplyWindowCaptureAffinity(m_hWnd, g_excludeRecorderWindow);
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Excludes this control panel window from screen recordings & screenshots (WYSIWYG clean desktop).");

                    ImGui::Checkbox("Highlight Cursor (Yellow Circle)", &g_highlightCursor);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Draw a prominent circle around the cursor for presentations.");
                    ImGui::SameLine(270);
                    ImGui::Checkbox("Show Click Animation", &g_showClickAnimation);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Animate cursor clicks to visually indicate mouse inputs.");

                    ImGui::EndTabItem();
                }

                // --- TAB 2: ENCODING SETTINGS ---
                if (ImGui::BeginTabItem("  Encoding  ")) {
                    ImGui::Spacing();

                    // === 1. WYSIWYG CQP / CRF Quality Preset ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("QUALITY PRESET (CQP / CRF)");
                    ImGui::PopStyleColor();
                    const char* qualityPresets[] = {
                        "True Lossless (QP 0 - Bit-Exact Pixel Perfect)",
                        "Visually Lossless (CQP/CRF 15 - Indistinguishable, Recommended)",
                        "Near-Lossless (CQP/CRF 19 - Crisp Quality, Compact File)",
                        "Balanced High (CQP/CRF 23 - Small File Size)"
                    };
                    ImGui::SetNextItemWidth(460);
                    if (ImGui::Combo("##Quality", &g_qualityPreset, qualityPresets, IM_ARRAYSIZE(qualityPresets))) {
                        switch (g_qualityPreset) {
                        case 0: SetStatus("True Lossless (QP 0): Mathematical pixel perfection, largest files"); break;
                        case 1: SetStatus("Visually Lossless (CQP 15): Indistinguishable from live screen"); break;
                        case 2: SetStatus("Near-Lossless (CQP 19): Razor-sharp quality with compact file size"); break;
                        case 3: SetStatus("Balanced (CQP 23): High efficiency for long recordings"); break;
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("* Uses Constant Quantization Parameter (CQP/CRF) instead of CBR:\n  never wastes bitrate on static frames and never starves fast motion.");
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === 2. Resolution & 1:1 DPI Scaling Check ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("NATIVE 1:1 RESOLUTION & SCALING");
                    ImGui::PopStyleColor();

                    std::string resolutionText = "Auto-detect from source";
                    const DisplayInfo* activeDisp = nullptr;
                    if (m_selectedUSBDevice >= 0 && m_selectedUSBDevice < (int)m_mfUsbDevices.size()) {
                        const auto& usb = m_mfUsbDevices[m_selectedUSBDevice];
                        uint32_t uw = usb.width, uh = usb.height, ufps = usb.fps;
                        std::string ufmt = usb.activeFormat;
                        if (m_selectedUSBMode >= 0 && m_selectedUSBMode < static_cast<int>(usb.modes.size())) {
                            uw = usb.modes[m_selectedUSBMode].width;
                            uh = usb.modes[m_selectedUSBMode].height;
                            ufps = usb.modes[m_selectedUSBMode].fps;
                            ufmt = usb.modes[m_selectedUSBMode].formatName;
                        }
                        char buf[128];
                        snprintf(buf, sizeof(buf), "USB3 1:1 Native: %ux%u @ %u FPS [%s]", uw, uh, ufps, ufmt.c_str());
                        resolutionText = buf;
                    }
                    else if (m_selectedDisplay >= 0 && m_selectedDisplay < (int)m_displayList.size()) {
                        activeDisp = &m_displayList[m_selectedDisplay];
                        char buf[128];
                        snprintf(buf, sizeof(buf), "1:1 Physical Pixels: %ux%u @ %uHz (OS Scale: %d%%)",
                            activeDisp->width, activeDisp->height, activeDisp->refreshRate,
                            static_cast<int>(activeDisp->dpiScale * 100.0f + 0.5f));
                        resolutionText = buf;
                    }

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text("%s", resolutionText.c_str());
                    ImGui::PopStyleColor();

                    if (activeDisp) {
                        if (activeDisp->isIntegerDpiScale) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.85f, 0.5f, 1.0f));
                            ImGui::Text("Sharpness Check: Integer OS scaling (%d%%) - zero fractional UI scaling blur.",
                                static_cast<int>(activeDisp->dpiScale * 100.0f + 0.5f));
                            ImGui::PopStyleColor();
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                            ImGui::TextWrapped("Tip: Windows display scaling is %d%% (fractional). Capture records exact physical pixels, or set Windows scaling to 100%%/200%% for sharpest app text.",
                                static_cast<int>(activeDisp->dpiScale * 100.0f + 0.5f));
                            ImGui::PopStyleColor();
                        }
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === 3. Color Accuracy (Rec. 709, Full Range 0-255, 4:4:4 Chroma, HDR Calibration) ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("COLOR ACCURACY & CHROMA (REC. 709)");
                    ImGui::PopStyleColor();

                    const char* colorRanges[] = {
                        "Full Color Range (0-255, Rec. 709) - True PC Contrast, No Gray Blacks",
                        "Limited Color Range (16-235, Rec. 709) - Broadcast / Legacy TV"
                    };
                    ImGui::SetNextItemWidth(460);
                    ImGui::Combo("Color Range", &g_colorRangeSelection, colorRanges, IM_ARRAYSIZE(colorRanges));

                    const char* chromaModes[] = {
                        "4:4:4 Full Chroma (Pro Editors / VLC - Crisp Colored IDE Text)",
                        "4:2:0 Standard Chroma (Recommended - Plays in Windows Media Player & All Apps)"
                    };
                    ImGui::SetNextItemWidth(460);
                    ImGui::Combo("Chroma Format", &g_chromaSelection, chromaModes, IM_ARRAYSIZE(chromaModes));
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("* 4:2:0 plays natively in Windows Media Player, Movies & TV, browsers, and editors.\n* 4:4:4 preserves uncompressed RGB text chroma for VLC / DaVinci Resolve / Premiere.");
                    }

                    if (activeDisp && activeDisp->isHdrActive) {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                        ImGui::TextWrapped("HDR Desktop Detected (SDR White: %.0f nits): Auto-calibrating scRGB -> sRGB Rec.709. For purest native SDR capture, turn off Windows HDR while recording.",
                            activeDisp->sdrWhiteNits);
                        ImGui::PopStyleColor();
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === 4. Smooth Motion, Cadence & Codec ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("FRAME RATE, CFR SYNC & CODEC");
                    ImGui::PopStyleColor();

                    const char* frameRates[] = {
                        "Match Display Refresh Rate (1:1 Native Hz)",
                        "60 FPS (Recommended Smooth UI & Video)",
                        "30 FPS (Tutorials & Static Presentations)",
                        "120 FPS (High Refresh)",
                        "144 FPS",
                        "240 FPS"
                    };
                    ImGui::SetNextItemWidth(340);
                    ImGui::Combo("Frame Rate", &m_currentFps, frameRates, IM_ARRAYSIZE(frameRates));
                    ImGui::SameLine();
                    ImGui::Checkbox("Constant Frame Rate (CFR)", &g_constantFrameRate);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("* Locks video frames to an exact sub-millisecond CFR grid so audio never drifts in editors.");
                    }

                    if (activeDisp && activeDisp->refreshRate > 0) {
                        uint32_t targetFps = GetEffectiveSelectedFps();
                        uint32_t hz = activeDisp->refreshRate;
                        if (hz >= targetFps && (hz % targetFps == 0)) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.85f, 0.5f, 1.0f));
                            ImGui::Text("Motion Cadence: %uHz display is an exact %ux multiple of %u FPS (tear-free pacing).",
                                hz, hz / targetFps, targetFps);
                            ImGui::PopStyleColor();
                        } else if (hz < targetFps) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                            ImGui::Text("Note: %u FPS exceeds display %uHz; will auto-cap to %u FPS.", targetFps, hz, hz);
                            ImGui::PopStyleColor();
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                            ImGui::TextWrapped("Cadence Tip: Display is %uHz while recording %u FPS. Select 'Match Display Refresh Rate' or set monitor to 60Hz/120Hz for even frame cadence.",
                                hz, targetFps);
                            ImGui::PopStyleColor();
                        }
                    }

                    const char* codecs[] = { "H.264 (AVC)", "H.265 (HEVC - Recommended)", "AV1" };
                    ImGui::SetNextItemWidth(340);
                    ImGui::Combo("Video Codec", &m_currentCodec, codecs, IM_ARRAYSIZE(codecs));

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // === 5. Container Crash-Safety & Lossless MP4 Remux ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("CONTAINER & CRASH-SAFE REMUX");
                    ImGui::PopStyleColor();

                    const char* containers[] = {
                        "Record Crash-Safe .MKV -> Auto-Remux to .MP4 (Instant, Zero Quality Loss)",
                        "MKV Only (.mkv - Crash-Safe Matroska)",
                        "MP4 Direct (.mp4)"
                    };
                    ImGui::SetNextItemWidth(460);
                    ImGui::Combo("Container", &g_containerSelection, containers, IM_ARRAYSIZE(containers));
                    if (g_containerSelection == 0) {
                        ImGui::Checkbox("Keep original .mkv backup after creating .mp4", &g_keepOriginalMkv);
                    }

                    ImGui::Spacing();
                    ImGui::SetNextItemWidth(300);
                    ImGui::SliderFloat("RAM Frame Buffer", &g_ramBufferSizeGB, 1.0f, 16.0f, "%.1f GB");

                    ImGui::EndTabItem();
                }

                // --- TAB 3: MOUSE & CURSOR (Advanced Settings) ---
                if (ImGui::BeginTabItem("  Cursor  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    if (g_highlightCursor) {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("HIGHLIGHT SETTINGS");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();

                        ImGui::SetNextItemWidth(200);
                        ImGui::SliderFloat("Highlight Radius", &g_cursorHighlightRadius, 10.0f, 100.0f, "%.0f px");

                        ImGui::ColorEdit4("Highlight Color", (float*)&g_cursorHighlightColor, ImGuiColorEditFlags_AlphaBar);
                    }

                    if (g_showClickAnimation) {
                        ImGui::Spacing();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("CLICK ANIMATION");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();

                        ImGui::ColorEdit4("Click Color", (float*)&g_clickAnimationColor, ImGuiColorEditFlags_AlphaBar);
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                    ImGui::TextWrapped("Note: Cursor highlight and click animations are rendered in the recorded video when enabled.");
                    ImGui::PopStyleColor();

                    ImGui::EndTabItem();
                }





                // --- TAB 4: HARDWARE SELECTION ---
                bool hardwareTabOpen = ImGui::BeginTabItem("  Hardware  ");
                m_hardwareTabActive = hardwareTabOpen;
                if (hardwareTabOpen) {
                    ImGui::Spacing();

                    // GPU Selection
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("GPU SELECTION");
                    ImGui::PopStyleColor();
                    ImGui::SameLine(ImGui::GetWindowWidth() - 160);
                    if (ImGui::Button("Refresh Hardware", ImVec2(140, 0))) {
                        StopUSBPreview();
                        DetectGPUs();
                        DetectDisplays();
                        DetectUSBDevices();
                        DetectMicrophones();
                    }

                    if (ImGui::BeginListBox("##GPUs", ImVec2(-1, 52))) {
                        for (size_t i = 0; i < g_availableGPUs.size(); i++) {
                            const bool isSelected = (m_selectedGPU == (int)i);
                            std::string gpuLabel = WStringToString(g_availableGPUs[i].name) + " (Score: " + std::to_string((int)g_availableGPUs[i].performanceScore) + ")";
                            if (ImGui::Selectable(gpuLabel.c_str(), isSelected)) m_selectedGPU = static_cast<int>(i);
                        }
                        ImGui::EndListBox();
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // Display Selection
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("DISPLAY SELECTION");
                    ImGui::PopStyleColor();
                    if (m_selectedUSBDevice >= 0) {
                        ImGui::SameLine();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                        ImGui::Text("(USB3 Capture active below - click a display to switch back)");
                        ImGui::PopStyleColor();
                    }

                    if (ImGui::BeginListBox("##Displays", ImVec2(-1, 52))) {
                        for (size_t i = 0; i < m_displayNames.size(); i++) {
                            const bool isSelected = (m_selectedUSBDevice < 0) && (m_selectedDisplay == (int)i);
                            if (ImGui::Selectable(m_displayNames[i].c_str(), isSelected)) {
                                m_selectedDisplay = static_cast<int>(i);
                                if (m_selectedUSBDevice >= 0) {
                                    m_selectedUSBDevice = -1;
                                    StopUSBPreview();
                                }
                            }
                        }
                        ImGui::EndListBox();
                    }

                    const char* captureApis[] = {
                        "Auto (Recommended: DXGI -> WGC -> GDI Fallback)",
                        "DXGI Desktop Duplication (Hardware Zero-Copy)",
                        "Windows.Graphics.Capture (Store & Hybrid GPU Compatible)",
                        "Win32 GDI BitBlt (Universal Software Fallback)"
                    };
                    ImGui::SetNextItemWidth(380);
                    ImGui::Combo("Screen API", &g_captureBackendSelection, captureApis, IM_ARRAYSIZE(captureApis));

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // USB Device Selection + Small Live Preview!
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("USB3 / HDMI CAPTURE DEVICES");
                    ImGui::PopStyleColor();
                    if (m_selectedUSBDevice >= 0) {
                        ImGui::SameLine();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.95f, 0.4f, 1.0f));
                        ImGui::Text("[ACTIVE RECORDING SOURCE]");
                        ImGui::PopStyleColor();
                    }

                    if (!m_usbDeviceNames.empty()) {
                        if (ImGui::BeginListBox("##USBDevices", ImVec2(-1, 52))) {
                            for (size_t i = 0; i < m_usbDeviceNames.size(); i++) {
                                const bool isSelected = (m_selectedUSBDevice == (int)i);
                                if (ImGui::Selectable(m_usbDeviceNames[i].c_str(), isSelected)) {
                                    if (m_selectedUSBDevice != static_cast<int>(i)) {
                                        m_selectedUSBDevice = static_cast<int>(i);
                                        m_selectedUSBMode = 0; // Reset to best 16:9 60fps mode for newly selected device
                                        m_previewDisplaySRV.Reset();
                                        m_previewDisplayTex.Reset();
                                        m_previewTexW = 0;
                                        m_previewTexH = 0;
                                        m_nextPreviewRetryTime = {};
                                    }
                                }
                            }
                            ImGui::EndListBox();
                        }

                        // === SMALL LIVE PREVIEW & USB MODE PICKER WHEN HARDWARE IS SELECTED ===
                        if (m_selectedUSBDevice >= 0 && m_selectedUSBDevice < static_cast<int>(m_mfUsbDevices.size())) {
                            const auto& selectedUsb = m_mfUsbDevices[m_selectedUSBDevice];

                            ImGui::Spacing();
                            const float previewBoxW = 272.0f;
                            const float previewBoxH = 153.0f; // 16:9 compact monitor preview

                            ImGui::BeginGroup();
                            {
                                ImVec4 borderCol = m_previewHasSignal
                                    ? ImVec4(0.20f, 0.85f, 0.35f, 0.90f)
                                    : ImVec4(0.85f, 0.55f, 0.15f, 0.80f);
                                ImGui::PushStyleColor(ImGuiCol_Border, borderCol);
                                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.03f, 0.03f, 0.03f, 1.0f));
                                ImGui::BeginChild("##UsbLivePreviewBox", ImVec2(previewBoxW, previewBoxH), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

                                if (m_enableUsbLivePreview && m_previewDisplaySRV && m_previewTexW > 0 && m_previewTexH > 0) {
                                    float availW = ImGui::GetContentRegionAvail().x;
                                    float availH = ImGui::GetContentRegionAvail().y;
                                    float srcAspect = static_cast<float>(m_previewTexW) / static_cast<float>(m_previewTexH);
                                    float drawW = availW;
                                    float drawH = drawW / srcAspect;
                                    if (drawH > availH) {
                                        drawH = availH;
                                        drawW = drawH * srcAspect;
                                    }
                                    ImVec2 curPos = ImGui::GetCursorPos();
                                    ImGui::SetCursorPos(ImVec2(curPos.x + (availW - drawW) * 0.5f, curPos.y + (availH - drawH) * 0.5f));
                                    ImGui::Image((ImTextureID)(intptr_t)m_previewDisplaySRV.Get(), ImVec2(drawW, drawH));
                                } else {
                                    const char* msg = !m_enableUsbLivePreview
                                        ? "Live Preview Paused"
                                        : "Waiting for USB3 / HDMI Signal...";
                                    ImVec2 textSz = ImGui::CalcTextSize(msg);
                                    ImGui::SetCursorPos(ImVec2(
                                        std::max(8.0f, (previewBoxW - textSz.x) * 0.5f),
                                        std::max(8.0f, (previewBoxH - textSz.y) * 0.5f)));
                                    ImGui::TextDisabled("%s", msg);
                                }

                                ImGui::EndChild();
                                ImGui::PopStyleColor(2);
                            }
                            ImGui::EndGroup();

                            ImGui::SameLine(0.0f, 14.0f);

                            // Right-hand controls next to the small Live Preview
                            ImGui::BeginGroup();
                            {
                                if (!m_enableUsbLivePreview) {
                                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
                                    ImGui::Text("Preview Paused");
                                    ImGui::PopStyleColor();
                                } else if (m_previewHasSignal) {
                                    ImGui::PushStyleColor(ImGuiCol_Text, g_recording ? ImVec4(1.0f, 0.35f, 0.35f, 1.0f) : ImVec4(0.3f, 0.95f, 0.4f, 1.0f));
                                    ImGui::Text(g_recording ? "REC LIVE: %s" : "LIVE SIGNAL: %s", m_previewModeSummary.c_str());
                                    ImGui::PopStyleColor();
                                } else {
                                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.25f, 1.0f));
                                    ImGui::Text("Connecting / Check HDMI Input (%s)",
                                        m_previewModeSummary.empty() ? "Initializing..." : m_previewModeSummary.c_str());
                                    ImGui::PopStyleColor();
                                }

                                // USB3 Resolution / FPS / Format Mode Selector
                                if (!selectedUsb.modes.empty()) {
                                    if (m_selectedUSBMode < 0 || m_selectedUSBMode >= static_cast<int>(selectedUsb.modes.size())) {
                                        m_selectedUSBMode = 0;
                                    }
                                    ImGui::Text("USB3 Format / Resolution:");
                                    ImGui::SetNextItemWidth(std::min(340.0f, ImGui::GetContentRegionAvail().x));
                                    if (ImGui::BeginCombo("##UsbVideoMode", selectedUsb.modes[m_selectedUSBMode].description.c_str())) {
                                        for (int m = 0; m < static_cast<int>(selectedUsb.modes.size()); ++m) {
                                            bool isSel = (m_selectedUSBMode == m);
                                            std::string modeLabel = selectedUsb.modes[m].description;
                                            if (m == 0) modeLabel += " (Recommended)";
                                            if (ImGui::Selectable(modeLabel.c_str(), isSel)) {
                                                if (m_selectedUSBMode != m) {
                                                    m_selectedUSBMode = m;
                                                    m_nextPreviewRetryTime = {};
                                                }
                                            }
                                            if (isSel) ImGui::SetItemDefaultFocus();
                                        }
                                        ImGui::EndCombo();
                                    }
                                }

                                ImGui::Spacing();
                                ImGui::Checkbox("Enable Live Preview", &m_enableUsbLivePreview);
                                ImGui::SameLine();
                                if (ImGui::Button("Use Display Instead", ImVec2(150, 0))) {
                                    m_selectedUSBDevice = -1;
                                    StopUSBPreview();
                                }
                            }
                            ImGui::EndGroup();
                        }
                    }
                    else {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("No USB capture devices detected (connect USB3 capture card and click Refresh Hardware)");
                        ImGui::PopStyleColor();
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // Camera Options (Compact at bottom of Hardware tab)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("NETWORK CAMERA STREAM (IP / RTSP URL)");
                    ImGui::PopStyleColor();

                    static char cameraUrl[256] = "";
                    static bool initCameraUrl = true;
                    if (initCameraUrl) {
                        strncpy_s(cameraUrl, g_settings.cameraUrl.c_str(), sizeof(cameraUrl) - 1);
                        initCameraUrl = false;
                    }

                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    if (ImGui::InputTextWithHint("##CameraUrl", "Optional: rtsp://admin:12345@192.168.1.100:554/stream (overrides USB/Display)", cameraUrl, IM_ARRAYSIZE(cameraUrl))) {
                        g_settings.cameraUrl = cameraUrl;
                    }

                    ImGui::EndTabItem();
                }

                

                // --- TAB 4: DIAGNOSTICS ---
                if (ImGui::BeginTabItem("  Diagnostics  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    // System Memory
                    MEMORYSTATUSEX memInfo;
                    memInfo.dwLength = sizeof(MEMORYSTATUSEX);
                    GlobalMemoryStatusEx(&memInfo);
                    float totalSysRAM = (float)memInfo.ullTotalPhys / (1024.0f * 1024.0f * 1024.0f);
                    float availSysRAM = (float)memInfo.ullAvailPhys / (1024.0f * 1024.0f * 1024.0f);
                    float usedPercent = (totalSysRAM - availSysRAM) / totalSysRAM;

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("SYSTEM MEMORY");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    // Memory bar
                    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.9f, 0.2f, 0.2f, 1.0f));
                    ImGui::ProgressBar(usedPercent, ImVec2(300, 20), "");
                    ImGui::PopStyleColor();
                    ImGui::SameLine();
                    ImGui::Text("%.1f / %.1f GB", totalSysRAM - availSysRAM, totalSysRAM);

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // GPU Info
                    if (!g_availableGPUs.empty()) {
                        auto& gpu = g_availableGPUs[m_selectedGPU];
                        float dedicatedVRAM = (float)gpu.dedicatedVideoMemory / (1024.0f * 1024.0f * 1024.0f);
                        float sharedVRAM = (float)gpu.sharedSystemMemory / (1024.0f * 1024.0f * 1024.0f);

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("SELECTED GPU");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();

                        ImGui::Text("Name: %s", WStringToString(gpu.name).c_str());
                        ImGui::Text("Encoder: %s", GetEncoderName(gpu.encoderType));
                        ImGui::Text("Dedicated VRAM: %.2f GB", dedicatedVRAM);
                        ImGui::Text("Shared Memory: %.2f GB", sharedVRAM);

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("CODEC SUPPORT");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();

                        // H.264
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsH264Encode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("H.264  Enc: %s", gpu.capabilities.supportsH264Encode ? "YES" : "NO");
                        ImGui::PopStyleColor();
                        ImGui::SameLine(150);
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsH264Decode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("Dec: %s", gpu.capabilities.supportsH264Decode ? "YES" : "NO");
                        ImGui::PopStyleColor();

                        // H.265
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsH265Encode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("H.265  Enc: %s", gpu.capabilities.supportsH265Encode ? "YES" : "NO");
                        ImGui::PopStyleColor();
                        ImGui::SameLine(150);
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsH265Decode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("Dec: %s", gpu.capabilities.supportsH265Decode ? "YES" : "NO");
                        ImGui::PopStyleColor();

                        // AV1
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsAV1Encode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("AV1    Enc: %s", gpu.capabilities.supportsAV1Encode ? "YES" : "NO");
                        ImGui::PopStyleColor();
                        ImGui::SameLine(150);
                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsAV1Decode ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("Dec: %s", gpu.capabilities.supportsAV1Decode ? "YES" : "NO");
                        ImGui::PopStyleColor();

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("CAPABILITIES");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, gpu.capabilities.supportsHDR ? ImVec4(0.3f, 0.9f, 0.3f, 1.0f) : ImVec4(0.6f, 0.3f, 0.3f, 1.0f));
                        ImGui::Text("HDR Support: %s", gpu.capabilities.supportsHDR ? "YES" : "NO");
                        ImGui::PopStyleColor();
                        ImGui::Text("Driver Version: %s", gpu.driverVersion.empty() ? "Standard WDDM" : gpu.driverVersion.c_str());
                        ImGui::Text("Connected Outputs: %u", gpu.connectedOutputs);
                        ImGui::Text("Max Framerate: %u FPS", gpu.capabilities.maxFramerate);
                        ImGui::Text("Max Resolution: %u px", gpu.capabilities.maxEncodedResolution);

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("ACTIVE WYSIWYG CAPTURE & ENCODER PIPELINE");
                        ImGui::PopStyleColor();
                        ImGui::Text("Capture Backend: %s", g_metrics.activeCaptureBackend.c_str());
                        ImGui::Text("Video Encoder: %s  |  Format: %s", g_metrics.activeEncoderName.c_str(), g_metrics.activePixelFormat.c_str());
                        ImGui::Text("Color Space: %s  |  Audio Tracks: %u (48 kHz)", g_metrics.activeColorRange.c_str(), g_metrics.activeAudioTracks);
                        ImGui::Text("Encoded Frames: %u  |  Dropped: %u  |  Written: %.2f MB (%.1f FPS)",
                            g_metrics.encodedFrames, g_metrics.droppedFrames,
                            static_cast<double>(g_metrics.totalBytesWritten) / (1024.0 * 1024.0),
                            g_metrics.encodeFPS);
                        if (!g_metrics.lastRemuxedMp4Path.empty()) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.9f, 0.4f, 1.0f));
                            ImGui::Text("Last Lossless MP4 Remux: %s", g_metrics.lastRemuxedMp4Path.c_str());
                            ImGui::PopStyleColor();
                        }
                    }

                    ImGui::EndTabItem();
                }

                // --- TAB 6: HOTKEYS ---
                if (ImGui::BeginTabItem("  Hotkeys  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("GLOBAL HOTKEYS");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text("F9");
                    ImGui::PopStyleColor();
                    ImGui::SameLine(80);
                    ImGui::Text("Start / Stop Recording");

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text("F10");
                    ImGui::PopStyleColor();
                    ImGui::SameLine(80);
                    ImGui::Text("Take Screenshot");

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                    ImGui::TextWrapped("Hotkeys work globally - you can use them even when this window is minimized or in the background.");
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Hotkey status
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("STATUS");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text("Hotkeys Active");
                    ImGui::PopStyleColor();

                    ImGui::EndTabItem();
                }

                
                // --- TAB: FREEWARE ---
                if (ImGui::BeginTabItem("  Freeware  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("FREEWARE AS IS");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    
                    //ImGui::TextWrapped("This software is provided as freeware. If you find it useful, consider buying me a coffee!");
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("PRIVACY & MICROSOFT STORE COMPLIANCE");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    ImGui::TextWrapped(
                        "* All screen recordings, audio captures, and screenshots are processed and stored strictly locally on your device in your selected Videos/Pictures folder.\n"
                        "* No personal data, screen content, audio, or telemetry is ever uploaded or transmitted to external servers.\n"
                        "* Capture only runs when explicitly started by the user (Start Recording / F9 or Take Screenshot / F10, or user-activated schedule) and displays a live [REC] status indicator."
                    );
                    ImGui::Spacing();
                    /*
                    if (ImGui::Button("Buy Me A Coffee", ImVec2(200, 40))) {
                        ShellExecuteA(nullptr, "open", "https://buymeacoffee.com/www.nutz.club", nullptr, nullptr, SW_SHOWNORMAL);
                    }
                    */
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.2f, 0.2f, 1.0f));
                        ImGui::Text("  o o    o o   ");
                        ImGui::Text("o      o     o  ");
                        ImGui::Text("o            o ");
                        ImGui::Text(" o          o ");
                        ImGui::Text("   o       o   ");
                        ImGui::Text("    o     o    "); 
                        ImGui::Text("       o       ");
                        ImGui::PopStyleColor();
                        ImGui::Spacing();
                        ImGui::TextDisabled("    freeware   ");
                        ImGui::EndTooltip();
                    }
                    
                    ImGui::EndTabItem();
                }

ImGui::EndTabBar();
            }
            ImGui::End();
        }

        // Start/stop/refresh USB3 live preview stream based on active tab, selection, and recording state
        UpdateUSBPreviewLifecycle();

        ImGui::Render();
        const float clear_color[4] = { 0.04f, 0.04f, 0.04f, 1.0f };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0);
    }

    void SetStatus(const std::string& msg) {
        std::lock_guard<std::mutex> lock(g_statusMutex);
        g_statusMessage = msg;
    }

    void TakeScreenshot() {
        std::shared_ptr<IRecordingEngine> engine;
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            engine = g_engine;
        }
        if (!engine) return;

        // Sync current UI selections to settings for single-frame capture
        g_settings.gpuIndex = m_selectedGPU;
        g_settings.displayIndex = m_selectedDisplay;
        g_settings.usbDeviceIndex = m_selectedUSBDevice;
        g_settings.usbModeIndex = m_selectedUSBMode;
        g_settings.captureBackend = static_cast<CaptureBackend>(g_captureBackendSelection);
        g_settings.showMouseCursor = g_showMouseCursor;
        g_settings.highlightCursor = g_highlightCursor;
        g_settings.cursorHighlightRadius = g_cursorHighlightRadius;
        engine->UpdateSettings(g_settings);

        // Release standalone USB preview handle while taking a non-recording USB screenshot
        if (!g_recording && m_selectedUSBDevice >= 0) {
            m_usbScreenshotBusy.store(true);
            StopUSBPreview();
        }

        // Automatically use the Pictures folder for screenshots
        std::filesystem::path folderPath(GetDefaultPicturesFolderPath());

        // Ensure folder exists
        if (!std::filesystem::exists(folderPath)) {
            try {
                std::filesystem::create_directories(folderPath);
            }
            catch (...) {
                SetStatus("Error: Could not create directory");
                return;
            }
        }

        // FIX: Find unique filename checking both PNG and BMP extensions
        std::string uniquePath;
        int counter = 1;
        do {
            if (counter == 1) {
                uniquePath = (folderPath / "screenshot.png").string();
            }
            else {
                char numStr[32];
                snprintf(numStr, sizeof(numStr), "screenshot_%03d.png", counter);
                uniquePath = (folderPath / numStr).string();
            }

            // Check both PNG and BMP versions
            std::string bmpPath = uniquePath;
            bmpPath.replace(bmpPath.size() - 3, 3, "bmp");

            if (!std::filesystem::exists(uniquePath) && !std::filesystem::exists(bmpPath)) {
                break;  // Found unique name
            }
            counter++;
        } while (counter < 9999);

        SetStatus("Capturing screenshot...");

        // Run in a separate thread to prevent UI hang
        std::thread([this, engine, uniquePath]() {
            bool success = engine->CaptureScreenshot(uniquePath);
            m_usbScreenshotBusy.store(false);

            if (success) {
                std::string filename = std::filesystem::path(uniquePath).filename().string();
                // Check if it might have fallen back to BMP
                if (!std::filesystem::exists(uniquePath)) {
                    std::string bmpPath = uniquePath;
                    if (bmpPath.size() > 4) bmpPath.replace(bmpPath.size() - 3, 3, "bmp");
                    if (std::filesystem::exists(bmpPath)) {
                        filename = std::filesystem::path(bmpPath).filename().string();
                    }
                }

                // Use the global mutex-protected status update
                std::lock_guard<std::mutex> lock(g_statusMutex);
                g_statusMessage = "Screenshot saved: " + filename;
            }
            else {
                std::lock_guard<std::mutex> lock(g_statusMutex);
                g_statusMessage = "Failed to take screenshot";
            }
            }).detach();
    }

    void StartRecording() {
        std::shared_ptr<IRecordingEngine> engine;
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            engine = g_engine;
        }
        if (!engine) return;

        // Auto-correct the file extension based on the selected codec
        std::string currentPath = g_outputPath;
        size_t dotPos = currentPath.find_last_of('.');
        std::string basePath = (dotPos != std::string::npos) ? currentPath.substr(0, dotPos) : currentPath;

        // Set codec and container extension
        if (m_currentCodec == 0) {
            g_settings.codec = Codec::H264;
        }
        else if (m_currentCodec == 1) {
            g_settings.codec = Codec::H265;
        }
        else {
            g_settings.codec = Codec::AV1;
        }

        if (g_containerSelection == 2) {
            g_settings.container = ContainerFormat::MP4;
        } else if (g_containerSelection == 1) {
            g_settings.container = ContainerFormat::MKV;
        } else {
            g_settings.container = ContainerFormat::MKV_AutoRemuxMP4;
        }
        g_settings.keepOriginalMkvAfterRemux = g_keepOriginalMkv;
        std::string ext = (g_settings.container == ContainerFormat::MP4) ? ".mp4" : ".mkv";

        currentPath = basePath + ext;

        // AUTO-INCREMENT: Get unique filename if file already exists
        currentPath = GetUniqueFilename(currentPath);

        // Create output directory if it doesn't exist
        std::filesystem::path outputDir = std::filesystem::path(currentPath).parent_path();
        if (!outputDir.empty() && !std::filesystem::exists(outputDir)) {
            std::filesystem::create_directories(outputDir);
        }

        strcpy_s(g_outputPath, sizeof(g_outputPath), currentPath.c_str());
        g_settings.outputPath = g_outputPath;

        g_settings.gpuIndex = m_selectedGPU;
        g_settings.displayIndex = m_selectedDisplay;
        g_settings.usbDeviceIndex = m_selectedUSBDevice;
        g_settings.usbModeIndex = m_selectedUSBMode;
        g_settings.captureBackend = static_cast<CaptureBackend>(g_captureBackendSelection);

        // Release standalone USB3 preview BEFORE starting recording so RecordingPipeline gets exclusive UVC access!
        StopUSBPreview();
        m_lastRecPreviewSeq = 0;

        // Calculate duration based on mode
        if (g_recordingMode == 0) {
            // Duration mode
            g_settings.recordDurationSeconds = (g_durationHours * 3600) + (g_durationMinutes * 60) + g_durationSeconds;
        }
        else {
            // Schedule mode - calculate duration from current time to stop time
            auto now = std::chrono::system_clock::now();
            auto now_time_t = std::chrono::system_clock::to_time_t(now);
            struct tm local_now;
            localtime_s(&local_now, &now_time_t);

            int currentMinutesSinceMidnight = local_now.tm_hour * 60 + local_now.tm_min;
            int stopMinutesSinceMidnight = g_stopHour * 60 + g_stopMinute;
            int startMinutesSinceMidnight = g_startHour * 60 + g_startMinute;

            // If current time is within schedule window
            if (currentMinutesSinceMidnight >= startMinutesSinceMidnight &&
                currentMinutesSinceMidnight < stopMinutesSinceMidnight) {
                int remainingMinutes = stopMinutesSinceMidnight - currentMinutesSinceMidnight;
                g_settings.recordDurationSeconds = remainingMinutes * 60;
            }
            else {
                // Not in schedule window, don't start
                g_statusMessage = "Cannot start: Current time is outside schedule window";
                return;
            }
        }

        g_settings.ramBufferSize = static_cast<uint64_t>(g_ramBufferSizeGB * 1024.0f * 1024.0f * 1024.0f);
        g_settings.bitrate = static_cast<uint32_t>(g_bitrateMbps * 1000000.0f);

        // === Pass FPS & CFR settings ===
        g_settings.matchDisplayRefreshRate = (m_currentFps == 0);
        g_settings.fps = GetEffectiveSelectedFps();
        g_settings.constantFrameRate = g_constantFrameRate;

        // === Pass WYSIWYG Color, Chroma & Quality settings ===
        g_settings.qualityPreset = g_qualityPreset;
        g_settings.colorRange = (g_colorRangeSelection == 0) ? ColorRangeMode::Full_0_255 : ColorRangeMode::Limited_16_235;
        g_settings.chromaFormat = (g_chromaSelection == 0) ? ChromaFormat::YUV444 : ChromaFormat::YUV420;

        // === Pass 48 kHz Multi-Track Audio settings ===
        g_settings.audioSampleRate = 48000;
        g_settings.captureAudio = g_captureSystemAudio;
        g_settings.captureMicrophone = g_captureMicrophone;
        g_settings.micDeviceIndex = (g_selectedMicIndex <= 0) ? -1 : (g_selectedMicIndex - 1);
        g_settings.separateAudioTracks = g_separateAudioTracks;
        g_settings.excludeRecorderFromCapture = g_excludeRecorderWindow;
        ApplyWindowCaptureAffinity(m_hWnd, g_excludeRecorderWindow);

        // === NEW: Pass cursor options ===
        g_settings.showMouseCursor = g_showMouseCursor;
        g_settings.highlightCursor = g_highlightCursor;
        g_settings.showClickAnimation = g_showClickAnimation;
        g_settings.cursorHighlightRadius = g_cursorHighlightRadius;

        // === Pass cursor colors (ImVec4 is 0-1 float, convert to 0-255) ===
        g_settings.highlightColorR = static_cast<uint8_t>(g_cursorHighlightColor.x * 255.0f);
        g_settings.highlightColorG = static_cast<uint8_t>(g_cursorHighlightColor.y * 255.0f);
        g_settings.highlightColorB = static_cast<uint8_t>(g_cursorHighlightColor.z * 255.0f);
        g_settings.highlightColorA = static_cast<uint8_t>(g_cursorHighlightColor.w * 255.0f);

        g_settings.clickColorR = static_cast<uint8_t>(g_clickAnimationColor.x * 255.0f);
        g_settings.clickColorG = static_cast<uint8_t>(g_clickAnimationColor.y * 255.0f);
        g_settings.clickColorB = static_cast<uint8_t>(g_clickAnimationColor.z * 255.0f);

        if (engine->StartRecording(g_settings)) {
            g_recording = true;
            g_recordingStartTime = std::chrono::system_clock::now();
            UpdateRecordingIndicatorState(g_mainHwnd, true);
        }
    }

    void StopRecording() {
        std::shared_ptr<IRecordingEngine> engine;
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            engine = g_engine;
        }
        if (engine) {
            engine->StopRecording();
            g_recording = false;
            UpdateRecordingIndicatorState(g_mainHwnd, false);
        }
    }

    void Cleanup() {
        StopUSBPreview();
        m_previewDisplaySRV.Reset();
        m_previewDisplayTex.Reset();
        RemoveTrayIcon();
        {
            std::lock_guard<std::mutex> lock(g_engineMutex);
            if (g_engine) {
                g_engine->StopRecording();
                g_engine->Shutdown();
                g_engine.reset();
            }
        }
        ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
        CleanupDeviceD3D(); ::DestroyWindow(m_hWnd);
    }
};

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    UINT createDeviceFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[4] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 4, D3D11_SDK_VERSION, &sd,
        &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (FAILED(hr)) {
        // Fallback to WARP software rasterizer on PCs/VMs without a hardware D3D11 GPU driver
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags,
            featureLevelArray, 4, D3D11_SDK_VERSION, &sd,
            &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (FAILED(hr)) return false;
    {
        ComPtr<ID3D10Multithread> mt;
        if (g_pd3dDevice && SUCCEEDED(g_pd3dDevice->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }
    }
    CreateRenderTarget();
    return true;
}
void CleanupDeviceD3D() { CleanupRenderTarget(); if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; } if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; } if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; } }
void CreateRenderTarget() { ID3D11Texture2D* pBackBuffer = nullptr; if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) { g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView); pBackBuffer->Release(); } }
void CleanupRenderTarget() { if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; } }
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        g_displayConfigChanged = true;
        return 0;
    case WM_DESTROY:
        // Unregister hotkeys on exit
        UnregisterHotKey(hWnd, HOTKEY_START_STOP);
        UnregisterHotKey(hWnd, HOTKEY_SCREENSHOT);
        ::PostQuitMessage(0);
        return 0;
    case WM_HOTKEY:
        // Handle global hotkeys via flags (processed in RenderFrame)
        if (wParam == HOTKEY_START_STOP) {
            g_hotkeyStartStop = true;
        }
        else if (wParam == HOTKEY_SCREENSHOT) {
            g_hotkeyScreenshot = true;
        }
        return 0;
    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(hWnd, SW_RESTORE);
            SetForegroundWindow(hWnd);
        }
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    // Enforce Single Instance: if already running, restore and focus existing window
    HANDLE hSingleInstanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\GPUOpenSourceCapture_SingleInstance_Mutex");
    if (!hSingleInstanceMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existingHwnd = FindWindowW(L"RecordingEngine", nullptr);
        if (existingHwnd) {
            if (IsIconic(existingHwnd)) {
                ShowWindow(existingHwnd, SW_RESTORE);
            } else {
                ShowWindow(existingHwnd, SW_SHOW);
            }
            SetForegroundWindow(existingHwnd);
        }
        if (hSingleInstanceMutex) {
            CloseHandle(hSingleInstanceMutex);
        }
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_MULTITHREADED); SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Initialize default output path to Windows Videos folder (Must be after CoInitialize)
    std::string videoPath = GetDefaultVideoFolderPath() + "\\capture.mp4";
    strcpy_s(g_outputPath, sizeof(g_outputPath), videoPath.c_str());
    RecordingApp app; int res = app.Run(hInstance, nCmdShow); CoUninitialize();
    CloseHandle(hSingleInstanceMutex);
    return res;
}