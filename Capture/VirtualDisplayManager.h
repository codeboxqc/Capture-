#pragma once
#include "RecordingEngine.h"
#include <functional>
#include <array>

// Display information structure
struct DisplayInfo {
    std::wstring displayName;
    std::string deviceName;  // For logging/reference
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t refreshRate = 60;
    int32_t positionX = 0;
    int32_t positionY = 0;
    bool isPrimary = false;
    bool isAttachedToDesktop = true;
    HMONITOR hMonitor = nullptr;
    LUID adapterLuid = { 0, 0 };
    uint32_t dpiX = 96;
    uint32_t dpiY = 96;
    float dpiScale = 1.0f;
    bool isIntegerDpiScale = true;
    bool isHdrActive = false;
    float sdrWhiteNits = 80.0f;
    float sdrWhiteScale = 1.0f; // scRGB linear multiplier for SDR reference white (1.0 = 80 nits)
};

class VirtualDisplayManager {
public:
    VirtualDisplayManager() : m_currentDisplay(0) {}

    bool Initialize() {
        spdlog::info("Initializing Virtual Display Manager");
        DetectAllDisplays();

        if (m_availableDisplays.empty()) {
            spdlog::warn("No displays detected");
            return false;
        }

        spdlog::info("Found {} display(s)", m_availableDisplays.size());
        for (size_t i = 0; i < m_availableDisplays.size(); i++) {
            spdlog::info("  Display {}: {} ({}x{}@{}Hz, Pos: {},{}, DPI: {}% [{}x{}], HDR: {}, SDRWhite: {:.0f} nits)",
                i,
                m_availableDisplays[i].deviceName,
                m_availableDisplays[i].width,
                m_availableDisplays[i].height,
                m_availableDisplays[i].refreshRate,
                m_availableDisplays[i].positionX,
                m_availableDisplays[i].positionY,
                static_cast<int>(m_availableDisplays[i].dpiScale * 100.0f + 0.5f),
                m_availableDisplays[i].dpiX,
                m_availableDisplays[i].dpiY,
                m_availableDisplays[i].isHdrActive ? "ON" : "OFF",
                m_availableDisplays[i].sdrWhiteNits);
        }

        return true;
    }

    bool RefreshDisplays() {
        std::wstring previousDisplayName;
        if (m_currentDisplay < m_availableDisplays.size()) {
            previousDisplayName = m_availableDisplays[m_currentDisplay].displayName;
        }

        DetectAllDisplays();
        if (m_availableDisplays.empty()) return false;

        if (!previousDisplayName.empty()) {
            for (size_t i = 0; i < m_availableDisplays.size(); ++i) {
                if (m_availableDisplays[i].displayName == previousDisplayName) {
                    m_currentDisplay = i;
                    return true;
                }
            }
        }
        m_currentDisplay = GetPrimaryDisplayIndex();
        return true;
    }

    bool ConfigureDisplay(uint32_t width, uint32_t height, uint32_t fps) {
        if (m_availableDisplays.empty()) return false;
        if (m_currentDisplay >= m_availableDisplays.size()) {
            m_currentDisplay = GetPrimaryDisplayIndex();
        }

        spdlog::info("Configured for capture: {}x{}@{}Hz (Display: {})",
            width, height, fps,
            m_availableDisplays[m_currentDisplay].deviceName);
        return true;
    }

    // ========== Display Selection Methods ==========

    size_t GetDisplayCount() const {
        return m_availableDisplays.size();
    }

    const DisplayInfo& GetDisplayInfo(size_t index) const {
        static DisplayInfo s_fallback = CreateFallbackDisplayInfo();
        if (m_availableDisplays.empty()) {
            return s_fallback;
        }
        if (index >= m_availableDisplays.size()) {
            spdlog::warn("Display index {} out of range (count: {}), using primary display",
                index, m_availableDisplays.size());
            return m_availableDisplays[GetPrimaryDisplayIndex()];
        }
        return m_availableDisplays[index];
    }

    std::vector<std::string> GetDisplayNames() const {
        std::vector<std::string> names;
        for (const auto& display : m_availableDisplays) {
            names.push_back(display.deviceName);
        }
        return names;
    }

    bool SetActiveDisplay(size_t index) {
        if (m_availableDisplays.empty()) {
            DetectAllDisplays();
        }
        if (m_availableDisplays.empty()) {
            return false;
        }
        if (index >= m_availableDisplays.size()) {
            spdlog::warn("Display index {} unavailable, falling back to primary display", index);
            m_currentDisplay = GetPrimaryDisplayIndex();
            return true;
        }
        m_currentDisplay = index;
        spdlog::info("Active display set to: {}", m_availableDisplays[m_currentDisplay].deviceName);
        return true;
    }

    size_t GetActiveDisplay() const {
        return m_currentDisplay;
    }

    const DisplayInfo& GetActiveDisplayInfo() const {
        return GetDisplayInfo(m_currentDisplay);
    }

    size_t GetPrimaryDisplayIndex() const {
        for (size_t i = 0; i < m_availableDisplays.size(); i++) {
            if (m_availableDisplays[i].isPrimary) {
                return i;
            }
        }
        return 0;
    }

    // Get DXGI output for active display (returns nullptr if display is on a GDI-only / Basic Render Driver adapter)
    ComPtr<IDXGIOutput> GetActiveDisplayOutput() {
        if (m_availableDisplays.empty()) {
            return nullptr;
        }
        size_t targetIdx = (m_currentDisplay < m_availableDisplays.size()) ? m_currentDisplay : GetPrimaryDisplayIndex();
        const auto& targetInfo = m_availableDisplays[targetIdx];

        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            spdlog::error("Failed to create DXGI factory");
            return nullptr;
        }

        // First pass: exact match by device name or HMONITOR
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; j++) {
                DXGI_OUTPUT_DESC desc = {};
                if (SUCCEEDED(output->GetDesc(&desc))) {
                    if ((!targetInfo.displayName.empty() && wcscmp(desc.DeviceName, targetInfo.displayName.c_str()) == 0) ||
                        (targetInfo.hMonitor != nullptr && desc.Monitor == targetInfo.hMonitor)) {
                        return output;
                    }
                }
                output.Reset();
            }
            adapter.Reset();
        }

        // Second pass: match by desktop coordinates
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; j++) {
                DXGI_OUTPUT_DESC desc = {};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    if (desc.DesktopCoordinates.left == targetInfo.positionX &&
                        desc.DesktopCoordinates.top == targetInfo.positionY) {
                        return output;
                    }
                }
                output.Reset();
            }
            adapter.Reset();
        }

        // Fallback: return first available attached DXGI output
        spdlog::warn("Could not match display '{}' by handle/coordinates, trying first available DXGI output", targetInfo.deviceName);
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            ComPtr<IDXGIOutput> fallbackOutput;
            if (SUCCEEDED(adapter->EnumOutputs(0, &fallbackOutput))) {
                return fallbackOutput;
            }
            adapter.Reset();
        }

        return nullptr;
    }

    ComPtr<IDXGIOutput> GetPrimaryDisplayOutput() {
        SetActiveDisplay(GetPrimaryDisplayIndex());
        return GetActiveDisplayOutput();
    }

    std::vector<DXGI_MODE_DESC> GetDisplayModes() const {
        std::vector<DXGI_MODE_DESC> modes;

        ComPtr<IDXGIOutput> output = const_cast<VirtualDisplayManager*>(this)->GetActiveDisplayOutput();
        if (!output) return modes;

        DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
        UINT numModes = 0;

        HRESULT hr = output->GetDisplayModeList(format, 0, &numModes, nullptr);
        if (SUCCEEDED(hr) && numModes > 0) {
            std::vector<DXGI_MODE_DESC> tempModes(numModes);
            hr = output->GetDisplayModeList(format, 0, &numModes, tempModes.data());
            if (SUCCEEDED(hr)) {
                modes = tempModes;
            }
        }

        return modes;
    }

private:
    std::vector<DisplayInfo> m_availableDisplays;
    size_t m_currentDisplay;

    static DisplayInfo CreateFallbackDisplayInfo() {
        DisplayInfo info;
        info.displayName = L"\\\\.\\DISPLAY1";
        info.deviceName = "\\\\.\\DISPLAY1";
        int cx = GetSystemMetrics(SM_CXSCREEN);
        int cy = GetSystemMetrics(SM_CYSCREEN);
        info.width = (cx > 0) ? static_cast<uint32_t>(cx) : 1920;
        info.height = (cy > 0) ? static_cast<uint32_t>(cy) : 1080;
        info.refreshRate = 60;
        info.positionX = 0;
        info.positionY = 0;
        info.isPrimary = true;
        info.isAttachedToDesktop = true;
        POINT pt = { 0, 0 };
        info.hMonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        QueryMonitorDPI(info.hMonitor, info.dpiX, info.dpiY, info.dpiScale, info.isIntegerDpiScale);
        QueryMonitorColorCalibration(info);
        return info;
    }

    static void QueryMonitorDPI(HMONITOR hMon, uint32_t& outDpiX, uint32_t& outDpiY, float& outScale, bool& outIsInteger) {
        outDpiX = 96;
        outDpiY = 96;
        outScale = 1.0f;
        outIsInteger = true;
        if (!hMon) return;

        // Dynamically resolve GetDpiForMonitor from Shcore.dll for maximum Windows version compatibility
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static HMODULE hShcore = LoadLibraryW(L"Shcore.dll");
        static GetDpiForMonitorFn pfnGetDpiForMonitor = hShcore
            ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hShcore, "GetDpiForMonitor"))
            : nullptr;

        if (pfnGetDpiForMonitor) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(pfnGetDpiForMonitor(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
                outDpiX = dx;
                outDpiY = dy;
                outScale = static_cast<float>(dx) / 96.0f;
                outIsInteger = (dx % 96 == 0);
                return;
            }
        }

        HDC hdc = GetDC(nullptr);
        if (hdc) {
            int logX = GetDeviceCaps(hdc, LOGPIXELSX);
            int logY = GetDeviceCaps(hdc, LOGPIXELSY);
            ReleaseDC(nullptr, hdc);
            if (logX > 0) {
                outDpiX = static_cast<uint32_t>(logX);
                outDpiY = static_cast<uint32_t>(logY > 0 ? logY : logX);
                outScale = static_cast<float>(outDpiX) / 96.0f;
                outIsInteger = (outDpiX % 96 == 0);
            }
        }
    }

    static void QueryMonitorColorCalibration(DisplayInfo& info) {
        info.sdrWhiteNits = 80.0f;
        info.sdrWhiteScale = 1.0f;
        if (info.displayName.empty()) return;

        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
            return;
        }

        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) {
            return;
        }

        for (UINT32 i = 0; i < pathCount; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName = {};
            srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            srcName.header.size = sizeof(srcName);
            srcName.header.adapterId = paths[i].sourceInfo.adapterId;
            srcName.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) {
                continue;
            }
            if (wcscmp(srcName.viewGdiDeviceName, info.displayName.c_str()) != 0) {
                continue;
            }

            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO advColor = {};
            advColor.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            advColor.header.size = sizeof(advColor);
            advColor.header.adapterId = paths[i].targetInfo.adapterId;
            advColor.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&advColor.header) == ERROR_SUCCESS) {
                if (advColor.advancedColorEnabled) {
                    info.isHdrActive = true;
                }
            }

            DISPLAYCONFIG_SDR_WHITE_LEVEL sdrWhite = {};
            sdrWhite.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            sdrWhite.header.size = sizeof(sdrWhite);
            sdrWhite.header.adapterId = paths[i].targetInfo.adapterId;
            sdrWhite.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&sdrWhite.header) == ERROR_SUCCESS && sdrWhite.SDRWhiteLevel > 0) {
                // SDRWhiteLevel is in units where 1000 == 80 nits (1.0x scRGB reference white)
                info.sdrWhiteScale = std::clamp(static_cast<float>(sdrWhite.SDRWhiteLevel) / 1000.0f, 0.5f, 6.0f);
                info.sdrWhiteNits = info.sdrWhiteScale * 80.0f;
            }
            break;
        }
    }

    void PopulateDXGIInfo(DisplayInfo& info) {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 adapterDesc = {};
            adapter->GetDesc1(&adapterDesc);

            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; j++) {
                DXGI_OUTPUT_DESC outDesc = {};
                if (SUCCEEDED(output->GetDesc(&outDesc))) {
                    if (wcscmp(outDesc.DeviceName, info.displayName.c_str()) == 0 ||
                        (info.hMonitor != nullptr && outDesc.Monitor == info.hMonitor)) {
                        info.adapterLuid = adapterDesc.AdapterLuid;
                        if (outDesc.Monitor) {
                            info.hMonitor = outDesc.Monitor;
                        }
                        if (info.width == 0 || info.height == 0) {
                            RECT bounds = outDesc.DesktopCoordinates;
                            info.width = static_cast<uint32_t>(std::max(0L, bounds.right - bounds.left));
                            info.height = static_cast<uint32_t>(std::max(0L, bounds.bottom - bounds.top));
                            info.positionX = bounds.left;
                            info.positionY = bounds.top;
                        }
                        ComPtr<IDXGIOutput6> output6;
                        if (SUCCEEDED(output.As(&output6)) && output6) {
                            DXGI_OUTPUT_DESC1 desc1 = {};
                            if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                                if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                    desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                                    info.isHdrActive = true;
                                }
                            }
                        }
                        return;
                    }
                }
                output.Reset();
            }
            adapter.Reset();
        }
    }

    // ========== Display Detection ==========
    void DetectAllDisplays() {
        m_availableDisplays.clear();

        DISPLAY_DEVICEW displayDevice = {};
        displayDevice.cb = sizeof(DISPLAY_DEVICEW);

        for (UINT i = 0; EnumDisplayDevicesW(nullptr, i, &displayDevice, 0); i++) {
            if (displayDevice.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) {
                continue;
            }
            if (!(displayDevice.StateFlags & DISPLAY_DEVICE_ACTIVE)) {
                continue;
            }

            DisplayInfo info;
            info.displayName = displayDevice.DeviceName;

            int size_needed = WideCharToMultiByte(CP_UTF8, 0, &displayDevice.DeviceName[0],
                (int)wcslen(displayDevice.DeviceName), nullptr, 0, nullptr, nullptr);
            info.deviceName.resize(size_needed, 0);
            WideCharToMultiByte(CP_UTF8, 0, &displayDevice.DeviceName[0],
                (int)wcslen(displayDevice.DeviceName), &info.deviceName[0], size_needed, nullptr, nullptr);

            info.isPrimary = (displayDevice.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;

            DEVMODEW devMode = {};
            devMode.dmSize = sizeof(devMode);

            if (EnumDisplaySettingsW(displayDevice.DeviceName, ENUM_CURRENT_SETTINGS, &devMode)) {
                info.width = devMode.dmPelsWidth;
                info.height = devMode.dmPelsHeight;
                info.refreshRate = (devMode.dmDisplayFrequency > 1) ? devMode.dmDisplayFrequency : 60;
                info.positionX = devMode.dmPosition.x;
                info.positionY = devMode.dmPosition.y;
            }

            // Use center of display rect to resolve HMONITOR reliably across multi-monitor layouts
            POINT ptCenter = {
                info.positionX + static_cast<LONG>(info.width / 2),
                info.positionY + static_cast<LONG>(info.height / 2)
            };
            info.hMonitor = MonitorFromPoint(ptCenter, MONITOR_DEFAULTTONULL);
            if (!info.hMonitor) {
                POINT ptCorner = { info.positionX, info.positionY };
                info.hMonitor = MonitorFromPoint(ptCorner, MONITOR_DEFAULTTOPRIMARY);
            }

            PopulateDXGIInfo(info);
            QueryMonitorDPI(info.hMonitor, info.dpiX, info.dpiY, info.dpiScale, info.isIntegerDpiScale);
            QueryMonitorColorCalibration(info);

            if (info.width > 0 && info.height > 0) {
                m_availableDisplays.push_back(info);
            }
        }

        if (m_availableDisplays.empty()) {
            DetectDisplaysViaDXGI();
        }

        // Ultimate fallback for headless / VM / Basic Render Driver / RDP sessions
        if (m_availableDisplays.empty()) {
            spdlog::warn("No displays reported by EnumDisplayDevices/DXGI; using system primary virtual screen fallback");
            m_availableDisplays.push_back(CreateFallbackDisplayInfo());
        }

        if (!m_availableDisplays.empty()) {
            bool primaryFound = false;
            for (size_t i = 0; i < m_availableDisplays.size(); i++) {
                if (m_availableDisplays[i].isPrimary) {
                    m_currentDisplay = i;
                    primaryFound = true;
                    break;
                }
            }
            if (!primaryFound) {
                m_currentDisplay = 0;
            }
        }
    }

    void DetectDisplaysViaDXGI() {
        spdlog::info("Detecting displays via DXGI (fallback)");

        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) return;

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 adapterDesc = {};
            adapter->GetDesc1(&adapterDesc);

            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; j++) {
                DXGI_OUTPUT_DESC desc = {};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    DisplayInfo info;
                    info.displayName = desc.DeviceName;

                    int size_needed = WideCharToMultiByte(CP_UTF8, 0, &desc.DeviceName[0],
                        (int)wcslen(desc.DeviceName), nullptr, 0, nullptr, nullptr);
                    info.deviceName.resize(size_needed, 0);
                    WideCharToMultiByte(CP_UTF8, 0, &desc.DeviceName[0],
                        (int)wcslen(desc.DeviceName), &info.deviceName[0], size_needed, nullptr, nullptr);

                    RECT bounds = desc.DesktopCoordinates;
                    info.width = static_cast<uint32_t>(std::max(0L, bounds.right - bounds.left));
                    info.height = static_cast<uint32_t>(std::max(0L, bounds.bottom - bounds.top));
                    info.positionX = bounds.left;
                    info.positionY = bounds.top;
                    info.hMonitor = desc.Monitor;
                    info.adapterLuid = adapterDesc.AdapterLuid;
                    info.isPrimary = (bounds.left == 0 && bounds.top == 0);
                    info.refreshRate = 60;
                    QueryMonitorDPI(info.hMonitor, info.dpiX, info.dpiY, info.dpiScale, info.isIntegerDpiScale);
                    QueryMonitorColorCalibration(info);

                    if (info.width > 0 && info.height > 0) {
                        m_availableDisplays.push_back(info);
                    }
                }
                output.Reset();
            }
            adapter.Reset();
        }
    }
};