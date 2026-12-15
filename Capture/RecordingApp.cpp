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
int g_qualityPreset = 0;  // 0=Lossless, 1=High, 2=Medium, 3=Low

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

// Generate unique filename with auto-increment if file exists
std::string GetUniqueFilename(const std::string& basePath) {
    std::filesystem::path path(basePath);

    if (!std::filesystem::exists(path)) {
        return basePath;  // File doesn't exist, use as-is
    }

    // File exists, need to increment
    std::filesystem::path parent = path.parent_path();
    std::string stem = path.stem().string();
    std::string ext = path.extension().string();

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

    // Find next available number
    int counter = 1;
    std::filesystem::path newPath;
    do {
        char numStr[16];
        snprintf(numStr, sizeof(numStr), "_%03d", counter);
        newPath = parent / (baseStem + numStr + ext);
        counter++;
    } while (std::filesystem::exists(newPath) && counter < 9999);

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
    colors[ImGuiCol_TabActive] = redPrimary;
    colors[ImGuiCol_TabUnfocused] = ImVec4(0.12f, 0.04f, 0.04f, 1.00f);
    colors[ImGuiCol_TabUnfocusedActive] = redDark;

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

        // === NEW: Register Global Hotkeys ===
        g_mainHwnd = m_hWnd;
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
    int m_currentFps = 1;        // Default 60/120
    int m_currentCodec = 1;      // Default HEVC

    int m_selectedGPU = 0;
    int m_selectedDisplay = 0;
    int m_selectedUSBDevice = -1;
    int m_selectedUSBAudioDevice = -1; // -1 = Auto-Match, -2 = Disabled, >=0 = explicit audio capture device
    int m_durationMinutes = 0;   // Auto-stop limit (kept for backward compatibility)

    std::vector<DisplayInfo> m_displayList;
    std::vector<USBDeviceInfo> m_usbDeviceList;
    std::vector<USBAudioDeviceInfo> m_usbAudioDeviceList;
    std::vector<std::string> m_displayNames;
    std::vector<std::string> m_usbDeviceNames;
    std::vector<std::string> m_usbAudioDeviceNames;

    VirtualDisplayManager m_displayManager; 
    HWND m_hWnd = nullptr;

    bool CreateMainWindow(HINSTANCE hInstance, int nCmdShow) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"RecordingEngine", nullptr };
        ::RegisterClassExW(&wc);
        m_hWnd = ::CreateWindowW(wc.lpszClassName, L"GPU Open Source Capture", WS_OVERLAPPEDWINDOW, 100, 100, 820, 666, nullptr, nullptr, wc.hInstance, nullptr);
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
            if (displayInfo.isPrimary) displayName += " [Primary]";
            m_displayNames.push_back(displayName);
        }
        if (!m_displayList.empty() && (m_selectedDisplay < 0 || m_selectedDisplay >= static_cast<int>(m_displayList.size()))) {
            m_selectedDisplay = static_cast<int>(m_displayManager.GetPrimaryDisplayIndex());
        }
    }

    void DetectUSBDevices() {
        // The list index MUST equal the Media Foundation enumeration index used by
        // SimpleUSBCapture::Initialize(). USBDeviceDetector merges MF + SetupAPI results and
        // re-sorts them, so its indices do not match (caused "Invalid device index").
        m_usbDeviceList.clear();
        m_usbDeviceNames.clear();

        std::vector<USBDeviceInfo> detected = USBDeviceDetector::DetectUSBDevices();
        std::vector<USBCaptureDevice> mfDevices = SimpleUSBCapture::EnumerateDevices();

        for (const auto& mf : mfDevices) {
            USBDeviceInfo info;
            info.deviceName = mf.name;
            info.devicePath = mf.symbolicLink;
            info.vendorId = mf.vendorId;
            info.productId = mf.productId;
            info.isVideoCapture = true;
            info.deviceType = "Video Capture";
            info.maxWidth = mf.width;
            info.maxHeight = mf.height;
            info.maxFps = mf.fps;
            for (const auto& d : detected) {
                if (d.deviceName == mf.name) {
                    info.deviceType = d.deviceType;
                    if (info.vendorId == 0) info.vendorId = d.vendorId;
                    if (info.productId == 0) info.productId = d.productId;
                    break;
                }
            }
            m_usbDeviceList.push_back(info);

            char labelBuf[256];
            if (info.vendorId != 0) {
                snprintf(labelBuf, sizeof(labelBuf), "%s [%s | %ux%u@%u | VID:%04X]",
                    info.deviceName.c_str(), info.deviceType.c_str(),
                    info.maxWidth, info.maxHeight, info.maxFps, info.vendorId);
            } else {
                snprintf(labelBuf, sizeof(labelBuf), "%s [%s | %ux%u@%u]",
                    info.deviceName.c_str(), info.deviceType.c_str(),
                    info.maxWidth, info.maxHeight, info.maxFps);
            }
            m_usbDeviceNames.push_back(labelBuf);
        }

        if (m_selectedUSBDevice >= static_cast<int>(m_usbDeviceNames.size())) {
            m_selectedUSBDevice = -1;
        }

        DetectUSBAudioDevices();
    }

    void DetectUSBAudioDevices() {
        std::wstring prevEndpointId;
        if (m_selectedUSBAudioDevice >= 0 &&
            m_selectedUSBAudioDevice < static_cast<int>(m_usbAudioDeviceList.size())) {
            prevEndpointId = m_usbAudioDeviceList[m_selectedUSBAudioDevice].endpointId;
        }

        m_usbAudioDeviceList = USBAudioCapture::EnumerateAudioDevices();
        m_usbAudioDeviceNames.clear();

        for (const auto& dev : m_usbAudioDeviceList) {
            char labelBuf[320];
            const char* tag = dev.isCaptureCardAudio ? "USB Capture Audio" : "Audio Capture";
            if (dev.vendorId != 0) {
                snprintf(labelBuf, sizeof(labelBuf), "%s [%s | VID:%04X]",
                    dev.name.c_str(), tag, dev.vendorId);
            } else {
                snprintf(labelBuf, sizeof(labelBuf), "%s [%s]",
                    dev.name.c_str(), tag);
            }
            m_usbAudioDeviceNames.push_back(labelBuf);
        }

        // Preserve previously selected endpoint across refreshes
        if (!prevEndpointId.empty()) {
            m_selectedUSBAudioDevice = -1;
            for (size_t i = 0; i < m_usbAudioDeviceList.size(); ++i) {
                if (m_usbAudioDeviceList[i].endpointId == prevEndpointId) {
                    m_selectedUSBAudioDevice = static_cast<int>(i);
                    break;
                }
            }
        } else if (m_selectedUSBAudioDevice >= static_cast<int>(m_usbAudioDeviceList.size())) {
            m_selectedUSBAudioDevice = -1;
        }

        AutoPairSelectedUSBAudio(false);
    }

    void AutoPairSelectedUSBAudio(bool forceAutoSelect) {
        if (m_selectedUSBDevice < 0 || m_selectedUSBDevice >= static_cast<int>(m_usbDeviceList.size())) {
            return;
        }
        if (!forceAutoSelect && m_selectedUSBAudioDevice != -1) {
            return;
        }
        const auto& vidDev = m_usbDeviceList[m_selectedUSBDevice];
        int matched = USBAudioCapture::FindMatchingAudioDevice(
            vidDev.deviceName, vidDev.vendorId, vidDev.productId, vidDev.devicePath);
        if (matched >= 0 && matched < static_cast<int>(m_usbAudioDeviceList.size())) {
            m_selectedUSBAudioDevice = matched;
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

            ImGui::SameLine(ImGui::GetWindowWidth() - 150);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.6f, 1.0f, 1.0f));
            if (ImGui::Button("Open source github")) {
                ShellExecuteA(nullptr, "open", "https://github.com/codeboxqc/Capture-", nullptr, nullptr, SW_SHOWNORMAL);
            }
            ImGui::PopStyleColor();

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
                            ImGui::SetTooltip("* Start capturing the screen immediately.\n* Automatically minimizes the interface.\n* Shortcut: F9");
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
                    ImGui::Spacing();

                    // === Mouse Cursor Options (Moved here per user request) ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("CURSOR OPTIONS");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    ImGui::Checkbox("Show Mouse Cursor", &g_showMouseCursor);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Capture the system mouse cursor in the recording.");
                    ImGui::Checkbox("Highlight Cursor (Yellow Circle)", &g_highlightCursor);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Draw a prominent circle around the cursor for presentations.");
                    ImGui::Checkbox("Show Click Animation", &g_showClickAnimation);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Animate cursor clicks to visually indicate mouse inputs.");

                    ImGui::EndTabItem();
                }

                // --- TAB 2: ENCODING SETTINGS ---
                if (ImGui::BeginTabItem("  Encoding  ")) {
                    ImGui::Spacing();
                    ImGui::Spacing();

                    // === NEW: Quality Preset ===
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("QUALITY PRESET");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    const char* qualityPresets[] = { "Lossless (Perfect)", "High (QP 5)", "Medium (QP 15)", "Low (QP 25)" };
                    ImGui::SetNextItemWidth(250);
                    if (ImGui::Combo("##Quality", &g_qualityPreset, qualityPresets, IM_ARRAYSIZE(qualityPresets))) {
                        // Quality preset descriptions
                        switch (g_qualityPreset) {
                        case 0: g_statusMessage = "Lossless: Perfect quality, large files"; break;
                        case 1: g_statusMessage = "High: Excellent quality, smaller files"; break;
                        case 2: g_statusMessage = "Medium: Good quality, balanced size"; break;
                        case 3: g_statusMessage = "Low: Smaller files, visible compression"; break;
                        }
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Choose the visual quality of the output video.\n* Higher quality uses more storage space.");
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("Lossless recommended for screen recording");
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Resolution (Auto-detected from source)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("RESOLUTION");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    // Show auto-detected resolution based on selected source
                    std::string resolutionText = "Auto-detect from source";
                    if (m_selectedUSBDevice >= 0 && m_selectedUSBDevice < (int)m_usbDeviceList.size()) {
                        // USB device selected - show its native resolution
                        const auto& usb = m_usbDeviceList[m_selectedUSBDevice];
                        char buf[64];
                        snprintf(buf, sizeof(buf), "USB: %ux%u @ %uHz (Auto)", usb.maxWidth, usb.maxHeight, usb.maxFps);
                        resolutionText = buf;
                    }
                    else if (m_selectedDisplay >= 0 && m_selectedDisplay < (int)m_displayList.size()) {
                        // Display selected - show its resolution
                        const auto& display = m_displayList[m_selectedDisplay];
                        char buf[64];
                        snprintf(buf, sizeof(buf), "%dx%d @ %dHz (Auto)",
                            display.width, display.height, display.refreshRate);
                        resolutionText = buf;
                    }

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
                    ImGui::Text("%s", resolutionText.c_str());
                    ImGui::PopStyleColor();

                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("(Always matches source device)");
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Frame Rate
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("FRAME RATE");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    const char* frameRates[] = { "60 FPS", "120 FPS", "144 FPS", "240 FPS" };
                    ImGui::SetNextItemWidth(250);
                    ImGui::Combo("##FPS", &m_currentFps, frameRates, IM_ARRAYSIZE(frameRates));
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Sets the target recording frame rate.\n* Higher FPS creates smoother videos but uses more resources.");

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // Codec
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("CODEC");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    const char* codecs[] = { "H.264 (AVC)", "H.265 (HEVC)", "AV1" };
                    ImGui::SetNextItemWidth(250);
                    ImGui::Combo("##Codec", &m_currentCodec, codecs, IM_ARRAYSIZE(codecs));
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Select the video encoding format.\n* HEVC is recommended for most uses.\n* H.264 offers maximum compatibility.");

                    ImGui::Spacing();
                    ImGui::Spacing();

                    // RAM Buffer
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("RAM BUFFER");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();
                    ImGui::SetNextItemWidth(300);
                    ImGui::SliderFloat("##RAMBuffer", &g_ramBufferSizeGB, 1.0f, 16.0f, "%.1f GB");
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("* Allocate RAM to buffer frames before encoding.\n* Higher values prevent frame drops during spikes.\n* Requires sufficient system RAM.");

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
                if (ImGui::BeginTabItem("  Hardware  ")) {
                    ImGui::Spacing();

                    // GPU Selection
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("GPU SELECTION");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    if (ImGui::BeginListBox("##GPUs", ImVec2(-1, 60))) {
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
                    ImGui::SameLine(ImGui::GetWindowWidth() - 160);
                    if (ImGui::Button("Refresh Hardware", ImVec2(140, 0))) {
                        DetectGPUs();
                        DetectDisplays();
                        m_usbDeviceList.clear();
                        m_usbDeviceNames.clear();
                        DetectUSBDevices();
                    }
                    ImGui::Spacing();

                    if (ImGui::BeginListBox("##Displays", ImVec2(-1, 60))) {
                        for (size_t i = 0; i < m_displayNames.size(); i++) {
                            const bool isSelected = (m_selectedDisplay == (int)i);
                            if (ImGui::Selectable(m_displayNames[i].c_str(), isSelected)) m_selectedDisplay = static_cast<int>(i);
                        }
                        ImGui::EndListBox();
                    }

                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("SCREEN CAPTURE API (COMPATIBILITY)");
                    ImGui::PopStyleColor();
                    const char* captureApis[] = {
                        "Auto (Recommended: DXGI -> WGC -> GDI Fallback)",
                        "DXGI Desktop Duplication (Hardware Zero-Copy)",
                        "Windows.Graphics.Capture (Store & Hybrid GPU Compatible)",
                        "Win32 GDI BitBlt (Universal Software Fallback)"
                    };
                    ImGui::SetNextItemWidth(380);
                    ImGui::Combo("##CaptureAPI", &g_captureBackendSelection, captureApis, IM_ARRAYSIZE(captureApis));
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("* Auto automatically selects the fastest compatible capture method\n  and falls back seamlessly on hybrid laptops, VMs, or restricted desktops.");
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // Camera Options
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("CAMERA STREAM (IP / URL)");
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    static char cameraUrl[256] = "";
                    static bool initCameraUrl = true;
                    if (initCameraUrl) {
                        strncpy_s(cameraUrl, g_settings.cameraUrl.c_str(), sizeof(cameraUrl) - 1);
                        initCameraUrl = false;
                    }

                    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                    if (ImGui::InputTextWithHint("##CameraUrl", "rtsp://admin:12345@192.168.1.100:554/stream", cameraUrl, IM_ARRAYSIZE(cameraUrl))) {
                        g_settings.cameraUrl = cameraUrl;
                    }
                    
                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                    ImGui::TextWrapped("If URL is provided, it overrides USB/Display capture modes.");
                    ImGui::PopStyleColor();

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // USB Video Capture Device Selection (Device 1: Video)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("USB VIDEO CAPTURE DEVICES (%zu)", m_usbDeviceNames.size());
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    if (!m_usbDeviceNames.empty()) {
                        if (ImGui::BeginListBox("##USBDevices", ImVec2(-1, 60))) {
                            for (size_t i = 0; i < m_usbDeviceNames.size(); i++) {
                                const bool isSelected = (m_selectedUSBDevice == (int)i);
                                if (ImGui::Selectable(m_usbDeviceNames[i].c_str(), isSelected)) {
                                    m_selectedUSBDevice = static_cast<int>(i);
                                    AutoPairSelectedUSBAudio(true);
                                }
                            }
                            ImGui::EndListBox();
                        }
                        if (ImGui::Button("Clear Video Selection", ImVec2(160, 0))) {
                            m_selectedUSBDevice = -1;
                        }
                    }
                    else {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("No USB video capture devices detected");
                        ImGui::PopStyleColor();
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();

                    // USB / Capture Card Audio Device Selection (Device 2: Audio)
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.5f, 1.0f));
                    ImGui::Text("USB AUDIO CAPTURE DEVICES (%zu)", m_usbAudioDeviceNames.size());
                    ImGui::PopStyleColor();
                    ImGui::Spacing();

                    if (!m_usbAudioDeviceNames.empty()) {
                        if (ImGui::BeginListBox("##USBAudioDevices", ImVec2(-1, 75))) {
                            for (size_t i = 0; i < m_usbAudioDeviceNames.size(); i++) {
                                const bool isSelected = (m_selectedUSBAudioDevice == (int)i);
                                if (ImGui::Selectable(m_usbAudioDeviceNames[i].c_str(), isSelected)) {
                                    m_selectedUSBAudioDevice = static_cast<int>(i);
                                }
                            }
                            ImGui::EndListBox();
                        }

                        if (ImGui::Button("Auto-Match Audio", ImVec2(140, 0))) {
                            m_selectedUSBAudioDevice = -1;
                            AutoPairSelectedUSBAudio(true);
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Mute USB Audio", ImVec2(130, 0))) {
                            m_selectedUSBAudioDevice = -2;
                        }
                        ImGui::SameLine();
                        if (m_selectedUSBAudioDevice == -2) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.4f, 0.4f, 1.0f));
                            ImGui::Text("Audio: Muted");
                            ImGui::PopStyleColor();
                        } else if (m_selectedUSBAudioDevice >= 0 &&
                                   m_selectedUSBAudioDevice < static_cast<int>(m_usbAudioDeviceList.size())) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 0.9f, 0.3f, 1.0f));
                            ImGui::Text("Active: %s", m_usbAudioDeviceList[m_selectedUSBAudioDevice].name.c_str());
                            ImGui::PopStyleColor();
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.8f, 0.3f, 1.0f));
                            ImGui::Text("Audio: Auto-Match on Start");
                            ImGui::PopStyleColor();
                        }
                    }
                    else {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
                        ImGui::Text("No audio capture devices detected (check Windows Sound -> Recording)");
                        ImGui::PopStyleColor();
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
                        ImGui::Text("ACTIVE CAPTURE & ENCODER PIPELINE");
                        ImGui::PopStyleColor();
                        ImGui::Text("Capture Backend: %s", g_metrics.activeCaptureBackend.c_str());
                        ImGui::Text("Video Encoder: %s  |  Audio Tracks: %u", g_metrics.activeEncoderName.c_str(), g_metrics.activeAudioTracks);
                        ImGui::Text("Encoded Frames: %u  |  Dropped: %u  |  Written: %.2f MB",
                            g_metrics.encodedFrames, g_metrics.droppedFrames,
                            static_cast<double>(g_metrics.totalBytesWritten) / (1024.0 * 1024.0));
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
                    
                    ImGui::TextWrapped("This software is provided as freeware. If you find it useful, consider buying me a coffee!");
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
                    if (ImGui::Button("Buy Me A Coffee", ImVec2(200, 40))) {
                        ShellExecuteA(nullptr, "open", "https://buymeacoffee.com/www.nutz.club", nullptr, nullptr, SW_SHOWNORMAL);
                    }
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
        g_settings.usbAudioDeviceIndex = m_selectedUSBAudioDevice;
        g_settings.usbAudioDeviceId.clear();
        if (m_selectedUSBAudioDevice >= 0 &&
            m_selectedUSBAudioDevice < static_cast<int>(m_usbAudioDeviceList.size())) {
            g_settings.usbAudioDeviceId = m_usbAudioDeviceList[m_selectedUSBAudioDevice].endpointId;
        }
        g_settings.captureBackend = static_cast<CaptureBackend>(g_captureBackendSelection);
        g_settings.showMouseCursor = g_showMouseCursor;
        g_settings.highlightCursor = g_highlightCursor;
        g_settings.cursorHighlightRadius = g_cursorHighlightRadius;
        engine->UpdateSettings(g_settings);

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
        std::thread([engine, uniquePath]() {
            bool success = engine->CaptureScreenshot(uniquePath);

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

        // Set extension based on codec
        std::string ext = ".mkv";  // Default MKV container
        if (m_currentCodec == 0) {
            g_settings.codec = Codec::H264;
            ext = ".mkv";
        }
        else if (m_currentCodec == 1) {
            g_settings.codec = Codec::H265;
            ext = ".mkv";
        }
        else {
            g_settings.codec = Codec::AV1;
            ext = ".mkv";
        }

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
        g_settings.captureBackend = static_cast<CaptureBackend>(g_captureBackendSelection);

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

        // === Pass FPS from dropdown ===
        // frameRates[] = { "60 FPS", "120 FPS", "144 FPS", "240 FPS" }
        switch (m_currentFps) {
        case 0: g_settings.fps = 60; break;
        case 1: g_settings.fps = 120; break;
        case 2: g_settings.fps = 144; break;
        case 3: g_settings.fps = 240; break;
        default: g_settings.fps = 60; break;
        }

        // === NEW: Pass quality preset ===
        g_settings.qualityPreset = g_qualityPreset;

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
            if (g_mainHwnd) {
                ShowWindow(g_mainHwnd, SW_MINIMIZE);
            }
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
    UINT createDeviceFlags = 0;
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
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Initialize default output path to Windows Videos folder (Must be after CoInitialize)
    std::string videoPath = GetDefaultVideoFolderPath() + "\\capture.mkv";
    strcpy_s(g_outputPath, sizeof(g_outputPath), videoPath.c_str());
    RecordingApp app; int res = app.Run(hInstance, nCmdShow); CoUninitialize(); return res;
}