#pragma once
#include "RecordingEngine.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <d3d10.h>
#include <queue>
#include <mutex>
#include <cwctype>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

// Simple USB Frame structure
struct USBFrame {
    ComPtr<ID3D11Texture2D> texture;
    uint64_t timestamp = 0;
    uint32_t frameIndex = 0;
    bool isKeyframe = false;
};

// Distinct UVC / Capture Card Video Mode
struct USBVideoMode {
    DWORD nativeTypeIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 60;
    uint32_t fpsDen = 1;
    uint32_t fps = 60;
    GUID subtype = GUID_NULL;
    std::string formatName;
    std::string description;
    int64_t score = 0;
};

// USB Capture Device Info
struct USBCaptureDevice {
    std::string name;
    std::string symbolicLink;
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    int index = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    std::string activeFormat;
    std::vector<USBVideoMode> modes;
};

class SimpleUSBCapture {
public:
    SimpleUSBCapture()
        : m_running(false)
        , m_width(0)
        , m_height(0)
        , m_fps(60)
        , m_fpsNum(60)
        , m_fpsDen(1)
        , m_bufferSize(8)
        , m_frameCount(0)
        , m_comInitialized(false)
        , m_mfInitialized(false)
        , m_anchorMfTime(0)
        , m_anchorQpcUs(0)
        , m_clockAnchored(false)
        , m_lastDeviceTimestamp(0)
        , m_lastValidTimestamp(0)
        , m_defaultStride(0)
        , m_subtype(GUID_NULL)
        , m_swsCtx(nullptr)
        , m_swsSrcFmt(AV_PIX_FMT_NONE)
        , m_swsWidth(0)
        , m_swsHeight(0)
        , m_noSignalCount(0)
        , m_hasSignal(false)
        , m_previewEnabled(false)
        , m_previewWidth(0)
        , m_previewHeight(0)
        , m_previewSeq(0)
        , m_vendorId(0)
        , m_productId(0)
    {
    }

    ~SimpleUSBCapture() {
        Stop();
        Shutdown();
    }

    static std::string SubtypeToFormatName(const GUID& subtype) {
        if (subtype == MFVideoFormat_YUY2) return "YUY2";
        if (subtype == MFVideoFormat_NV12) return "NV12";
        if (subtype == MFVideoFormat_UYVY) return "UYVY";
        if (subtype == MFVideoFormat_RGB32) return "RGB32";
        if (subtype == MFVideoFormat_ARGB32) return "ARGB32";
        if (subtype == MFVideoFormat_RGB24) return "RGB24";
        if (subtype == MFVideoFormat_I420 || subtype == MFVideoFormat_IYUV) return "I420";
        if (subtype == MFVideoFormat_YV12) return "YV12";
        if (subtype == MFVideoFormat_MJPG) return "MJPG";
        if (subtype == MFVideoFormat_H264) return "H264";
        if (subtype == MFVideoFormat_HEVC) return "HEVC";
        if (subtype == MFVideoFormat_P010) return "P010";
        return "RAW";
    }

    static bool IsDirectUncompressedSubtype(const GUID& subtype) {
        return (subtype == MFVideoFormat_YUY2 ||
                subtype == MFVideoFormat_NV12 ||
                subtype == MFVideoFormat_UYVY ||
                subtype == MFVideoFormat_RGB32 ||
                subtype == MFVideoFormat_ARGB32 ||
                subtype == MFVideoFormat_RGB24 ||
                subtype == MFVideoFormat_I420 ||
                subtype == MFVideoFormat_IYUV ||
                subtype == MFVideoFormat_YV12);
    }

    static int64_t ScoreVideoMode(uint32_t width, uint32_t height, uint32_t fps, const GUID& subtype, bool isDriverDefault) {
        if (width < 160 || height < 120 || (width & 1u) || (height & 1u)) return -1;

        // Format fidelity bonus: prefer uncompressed USB 3.0 SuperSpeed formats over lossy MJPEG
        int64_t formatRank = 10;
        if (subtype == MFVideoFormat_YUY2 || subtype == MFVideoFormat_UYVY) formatRank = 100; // 4:2:2 uncompressed HDMI
        else if (subtype == MFVideoFormat_RGB32 || subtype == MFVideoFormat_ARGB32) formatRank = 98;
        else if (subtype == MFVideoFormat_NV12 || subtype == MFVideoFormat_I420 || subtype == MFVideoFormat_IYUV || subtype == MFVideoFormat_YV12) formatRank = 92;
        else if (subtype == MFVideoFormat_RGB24) formatRank = 85;
        else if (subtype == MFVideoFormat_MJPG) formatRank = 40; // Lossy compressed USB 2.0 fallback
        else if (subtype == MFVideoFormat_H264 || subtype == MFVideoFormat_HEVC) formatRank = 30;

        // Standard 16:9 HDMI broadcast/console/PC resolutions get strong priority over 16:10 VESA modes (like 1920x1200 on FX3 cards)
        const bool is16by9 = (static_cast<uint64_t>(width) * 9ULL == static_cast<uint64_t>(height) * 16ULL);
        const bool isStandardHdmi =
            (width == 1920 && height == 1080) ||
            (width == 3840 && height == 2160) ||
            (width == 2560 && height == 1440) ||
            (width == 1280 && height == 720);

        int64_t aspectBonus = 0;
        if (isStandardHdmi) aspectBonus = 500000000LL;
        else if (is16by9)   aspectBonus = 300000000LL;

        // Smooth 50/60+ FPS priority for live HDMI capture
        uint32_t effectiveFps = (fps > 0) ? std::min(fps, 240u) : 30u;
        int64_t fpsBonus = (effectiveFps >= 50) ? 400000000LL : (static_cast<int64_t>(effectiveFps) * 4000000LL);
        int64_t uncompressed60Bonus = (effectiveFps >= 50 && formatRank >= 85) ? 600000000LL : 0;

        int64_t pixels = static_cast<int64_t>(width) * static_cast<int64_t>(height);
        int64_t defaultBonus = (isDriverDefault && is16by9) ? 50000000LL : 0;

        return uncompressed60Bonus + aspectBonus + fpsBonus + defaultBonus + (pixels * 40LL) + (formatRank * 100000LL) + effectiveFps;
    }

    static std::vector<USBVideoMode> QueryReaderModes(IMFSourceReader* reader) {
        std::vector<USBVideoMode> modes;
        if (!reader) return modes;

        UINT32 defW = 0, defH = 0, defFpsNum = 0, defFpsDen = 1;
        GUID defSub = GUID_NULL;
        ComPtr<IMFMediaType> curType;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) && curType) {
            MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &defW, &defH);
            MFGetAttributeRatio(curType.Get(), MF_MT_FRAME_RATE, &defFpsNum, &defFpsDen);
            curType->GetGUID(MF_MT_SUBTYPE, &defSub);
        }

        DWORD typeIdx = 0;
        ComPtr<IMFMediaType> mt;
        while (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, typeIdx, &mt)) && mt) {
            GUID major = GUID_NULL, sub = GUID_NULL;
            mt->GetGUID(MF_MT_MAJOR_TYPE, &major);
            mt->GetGUID(MF_MT_SUBTYPE, &sub);
            if (major == MFMediaType_Video) {
                UINT32 w = 0, h = 0, fpsNum = 0, fpsDen = 1;
                MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
                MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
                uint32_t fps = (fpsDen > 0 && fpsNum > 0) ? ((fpsNum + fpsDen / 2) / fpsDen) : 30;

                bool isDef = (w == defW && h == defH && sub == defSub &&
                              ((defFpsDen > 0 ? defFpsNum / defFpsDen : 0) == fps));
                int64_t score = ScoreVideoMode(w, h, fps, sub, isDef);
                if (score > 0) {
                    USBVideoMode mode;
                    mode.nativeTypeIndex = typeIdx;
                    mode.width = w;
                    mode.height = h;
                    mode.fpsNum = (fpsNum > 0) ? fpsNum : 30;
                    mode.fpsDen = (fpsDen > 0) ? fpsDen : 1;
                    mode.fps = fps;
                    mode.subtype = sub;
                    mode.formatName = SubtypeToFormatName(sub);
                    mode.score = score;

                    char descBuf[96];
                    snprintf(descBuf, sizeof(descBuf), "%ux%u @ %u FPS [%s]",
                        mode.width, mode.height, mode.fps, mode.formatName.c_str());
                    mode.description = descBuf;

                    // Deduplicate identical (width, height, fps, formatName) entries
                    bool duplicate = false;
                    for (auto& existing : modes) {
                        if (existing.width == mode.width &&
                            existing.height == mode.height &&
                            existing.fps == mode.fps &&
                            existing.formatName == mode.formatName) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (!duplicate) {
                        modes.push_back(std::move(mode));
                    }
                }
            }
            mt.Reset();
            typeIdx++;
        }

        std::sort(modes.begin(), modes.end(), [](const USBVideoMode& a, const USBVideoMode& b) {
            return a.score > b.score;
        });

        return modes;
    }

    // List all available USB capture devices and their supported modes in a single clean MF pass
    static std::vector<USBCaptureDevice> EnumerateDevices() {
        std::vector<USBCaptureDevice> devices;

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool needsUninit = SUCCEEDED(hr);

        hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            if (needsUninit) CoUninitialize();
            return devices;
        }

        ComPtr<IMFAttributes> attributes;
        if (SUCCEEDED(MFCreateAttributes(&attributes, 1))) {
            attributes->SetGUID(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID
            );

            IMFActivate** activateArray = nullptr;
            UINT32 count = 0;
            if (SUCCEEDED(MFEnumDeviceSources(attributes.Get(), &activateArray, &count))) {
                for (UINT32 i = 0; i < count; i++) {
                    USBCaptureDevice device;
                    device.index = static_cast<int>(i);

                    WCHAR* name = nullptr;
                    UINT32 nameLen = 0;
                    if (SUCCEEDED(activateArray[i]->GetAllocatedString(
                        MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &nameLen)) && name) {
                        int size = WideCharToMultiByte(CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr);
                        if (size > 1) {
                            device.name.resize(size - 1);
                            WideCharToMultiByte(CP_UTF8, 0, name, -1, &device.name[0], size, nullptr, nullptr);
                        }
                        CoTaskMemFree(name);
                    }

                    WCHAR* symLink = nullptr;
                    UINT32 symLen = 0;
                    if (SUCCEEDED(activateArray[i]->GetAllocatedString(
                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &symLink, &symLen)) && symLink) {
                        int size = WideCharToMultiByte(CP_UTF8, 0, symLink, -1, nullptr, 0, nullptr, nullptr);
                        if (size > 1) {
                            device.symbolicLink.resize(size - 1);
                            WideCharToMultiByte(CP_UTF8, 0, symLink, -1, &device.symbolicLink[0], size, nullptr, nullptr);
                        }
                        ExtractVidPid(symLink, device.vendorId, device.productId);
                        CoTaskMemFree(symLink);
                    }

                    ComPtr<IMFMediaSource> source;
                    if (SUCCEEDED(activateArray[i]->ActivateObject(IID_PPV_ARGS(&source))) && source) {
                        ComPtr<IMFSourceReader> reader;
                        if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, &reader)) && reader) {
                            device.modes = QueryReaderModes(reader.Get());
                            if (!device.modes.empty()) {
                                device.width = device.modes[0].width;
                                device.height = device.modes[0].height;
                                device.fps = device.modes[0].fps;
                                device.activeFormat = device.modes[0].formatName;
                            }
                        }
                        source->Shutdown();
                    }

                    if (device.width == 0 || device.height == 0) {
                        device.width = 1920;
                        device.height = 1080;
                        device.fps = 60;
                        device.activeFormat = "AUTO";
                    }

                    devices.push_back(std::move(device));
                    activateArray[i]->Release();
                }
                CoTaskMemFree(activateArray);
            }
        }

        MFShutdown();
        if (needsUninit) CoUninitialize();

        return devices;
    }

    // Initialize with device index, D3D11 device, and optional mode index (-1 = smart best 16:9 60fps mode)
    bool Initialize(int deviceIndex, ComPtr<ID3D11Device> d3d11Device, int requestedModeIndex = -1) {
        Stop();
        Shutdown();

        if (!d3d11Device) {
            spdlog::error("USB Capture: D3D11 device is null");
            return false;
        }

        m_d3d11Device = d3d11Device;
        m_d3d11Device->GetImmediateContext(&m_d3d11Context);
        m_d3d11Device.As(&m_multithread);

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            m_comInitialized = true;
        } else if (hr != RPC_E_CHANGED_MODE && hr != S_FALSE) {
            spdlog::error("USB Capture COM init failed: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            spdlog::error("USB Capture MFStartup failed: 0x{:08X}", static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }
        m_mfInitialized = true;

        ComPtr<IMFAttributes> attributes;
        if (FAILED(MFCreateAttributes(&attributes, 1))) {
            Shutdown();
            return false;
        }

        attributes->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID
        );

        IMFActivate** activateArray = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attributes.Get(), &activateArray, &count);
        if (FAILED(hr) || count == 0) {
            spdlog::error("No USB capture devices found");
            Shutdown();
            return false;
        }

        if ((deviceIndex < 0 || deviceIndex >= static_cast<int>(count)) && count == 1) {
            spdlog::warn("USB device index {} out of range; using the only available device (0)", deviceIndex);
            deviceIndex = 0;
        }

        if (deviceIndex < 0 || deviceIndex >= static_cast<int>(count)) {
            spdlog::error("Invalid USB device index: {} (count={})", deviceIndex, count);
            for (UINT32 i = 0; i < count; i++) activateArray[i]->Release();
            CoTaskMemFree(activateArray);
            Shutdown();
            return false;
        }

        WCHAR* deviceName = nullptr;
        UINT32 nameLen = 0;
        if (SUCCEEDED(activateArray[deviceIndex]->GetAllocatedString(
            MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &deviceName, &nameLen)) && deviceName) {
            int size = WideCharToMultiByte(CP_UTF8, 0, deviceName, -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                m_deviceName.resize(size - 1);
                WideCharToMultiByte(CP_UTF8, 0, deviceName, -1, &m_deviceName[0], size, nullptr, nullptr);
            }
            CoTaskMemFree(deviceName);
        }
        m_symbolicLink.clear();
        m_vendorId = 0;
        m_productId = 0;
        WCHAR* symLink = nullptr;
        UINT32 symLen = 0;
        if (SUCCEEDED(activateArray[deviceIndex]->GetAllocatedString(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &symLink, &symLen)) && symLink) {
            int size = WideCharToMultiByte(CP_UTF8, 0, symLink, -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                m_symbolicLink.resize(size - 1);
                WideCharToMultiByte(CP_UTF8, 0, symLink, -1, &m_symbolicLink[0], size, nullptr, nullptr);
            }
            ExtractVidPid(symLink, m_vendorId, m_productId);
            CoTaskMemFree(symLink);
        }
        spdlog::info("Opening USB3 capture device [{}]: {} (VID:{:04X} PID:{:04X})",
            deviceIndex, m_deviceName, m_vendorId, m_productId);

        // Retry ActivateObject briefly in case a preview handle was closed milliseconds earlier
        for (int attempt = 0; attempt < 4; ++attempt) {
            hr = activateArray[deviceIndex]->ActivateObject(IID_PPV_ARGS(&m_mediaSource));
            if (SUCCEEDED(hr) && m_mediaSource) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }

        for (UINT32 i = 0; i < count; i++) activateArray[i]->Release();
        CoTaskMemFree(activateArray);

        if (FAILED(hr) || !m_mediaSource) {
            spdlog::error("Failed to activate USB device '{}': 0x{:08X}", m_deviceName, static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        ComPtr<IMFAttributes> readerAttrs;
        if (SUCCEEDED(MFCreateAttributes(&readerAttrs, 3))) {
            readerAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            readerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        }

        hr = MFCreateSourceReaderFromMediaSource(m_mediaSource.Get(), readerAttrs.Get(), &m_sourceReader);
        if (FAILED(hr) || !m_sourceReader) {
            spdlog::error("Failed to create USB IMFSourceReader: 0x{:08X}", static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        m_availableModes = QueryReaderModes(m_sourceReader.Get());
        if (!m_availableModes.empty()) {
            size_t chosenIdx = 0;
            if (requestedModeIndex >= 0 && requestedModeIndex < static_cast<int>(m_availableModes.size())) {
                chosenIdx = static_cast<size_t>(requestedModeIndex);
            }
            const USBVideoMode& targetMode = m_availableModes[chosenIdx];
            spdlog::info("Selecting USB3 mode [{} / native {}]: {}",
                chosenIdx, targetMode.nativeTypeIndex, targetMode.description);

            ComPtr<IMFMediaType> nativeType;
            if (SUCCEEDED(m_sourceReader->GetNativeMediaType(
                    MF_SOURCE_READER_FIRST_VIDEO_STREAM, targetMode.nativeTypeIndex, &nativeType)) && nativeType) {

                // Set the exact native UVC media type first so hardware locks resolution AND full frame rate (e.g. 60 FPS)
                hr = m_sourceReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nativeType.Get());

                // Only ask MF to decode if the native UVC stream is compressed (MJPG / H264 / HEVC).
                // For uncompressed USB 3.0 streams (YUY2 / NV12 / UYVY / RGB32), reading native samples directly
                // and converting via AVX2 swscale avoids MF's 30fps MFT bottleneck and RGB32 alpha/stride bugs!
                if (!IsDirectUncompressedSubtype(targetMode.subtype)) {
                    const GUID decodeTargets[] = { MFVideoFormat_NV12, MFVideoFormat_YUY2, MFVideoFormat_RGB32 };
                    for (const GUID& outGuid : decodeTargets) {
                        ComPtr<IMFMediaType> decodedType;
                        if (SUCCEEDED(MFCreateMediaType(&decodedType))) {
                            decodedType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                            decodedType->SetGUID(MF_MT_SUBTYPE, outGuid);
                            MFSetAttributeSize(decodedType.Get(), MF_MT_FRAME_SIZE, targetMode.width, targetMode.height);
                            MFSetAttributeRatio(decodedType.Get(), MF_MT_FRAME_RATE, targetMode.fpsNum, targetMode.fpsDen);
                            if (SUCCEEDED(m_sourceReader->SetCurrentMediaType(
                                    MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, decodedType.Get()))) {
                                break;
                            }
                        }
                    }
                }
            }
        }

        if (!RefreshCurrentMediaFormat()) {
            spdlog::error("Failed to configure valid USB media type");
            Shutdown();
            return false;
        }

        spdlog::info("USB3 capture ready: {}x{} @ {}fps [{}]",
            m_width, m_height, m_fps, SubtypeToFormatName(m_subtype));
        return true;
    }

    bool Start(uint32_t bufferSize = 16) {
        if (!m_sourceReader) {
            spdlog::error("USB capture Start() called before Initialize()");
            return false;
        }

        m_sourceReader->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

        m_bufferSize = std::clamp(bufferSize, 4u, 256u);
        m_frameCount = 0;
        m_clockAnchored = false;
        m_anchorMfTime = 0;
        m_anchorQpcUs = 0;
        m_lastDeviceTimestamp = 0;
        m_lastValidTimestamp = 0;
        m_noSignalCount = 0;
        m_hasSignal = false;
        m_running = true;

        m_captureThread = std::thread(&SimpleUSBCapture::CaptureThreadFunc, this);
        SetThreadPriority(m_captureThread.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);
        return true;
    }

    void Stop() {
        if (!m_running) return;

        m_running = false;
        m_frameAvailable.notify_all();

        if (m_sourceReader) {
            m_sourceReader->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
        }

        if (m_captureThread.joinable()) {
            m_captureThread.join();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_frameQueue.empty()) m_frameQueue.pop();
        }
        {
            std::lock_guard<std::mutex> poolLock(m_poolMutex);
            while (!m_texturePool.empty()) m_texturePool.pop();
        }

        spdlog::info("USB capture stopped. Total frames: {}", m_frameCount.load());
    }

    bool GetFrame(USBFrame& frame, uint32_t timeoutMs = 100) {
        std::unique_lock<std::mutex> lock(m_mutex);

        if (m_frameQueue.empty()) {
            if (!m_frameAvailable.wait_for(
                lock,
                std::chrono::milliseconds(timeoutMs),
                [this] { return !m_frameQueue.empty() || !m_running; }
            )) {
                return false;
            }
        }

        if (m_frameQueue.empty()) return false;

        frame = m_frameQueue.front();
        m_frameQueue.pop();
        return true;
    }

    // Non-blocking drain returning the freshest frame for zero-lag ImGui Live Preview
    bool GetLatestFrame(USBFrame& frame) {
        std::vector<ComPtr<ID3D11Texture2D>> staleTextures;
        bool gotAny = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_frameQueue.empty()) {
                if (gotAny && frame.texture) {
                    staleTextures.push_back(frame.texture);
                }
                frame = m_frameQueue.front();
                m_frameQueue.pop();
                gotAny = true;
            }
        }
        for (auto& tex : staleTextures) {
            ReturnTexture(tex);
        }
        return gotAny;
    }

    void SetPreviewCaptureEnabled(bool enabled) {
        m_previewEnabled.store(enabled);
    }

    bool GetLatestPreviewBGRA(std::vector<uint8_t>& outBgra, uint32_t& outWidth, uint32_t& outHeight, uint64_t& outSeq) {
        std::lock_guard<std::mutex> lock(m_previewMutex);
        if (m_latestPreviewBgra.empty() || m_previewWidth == 0 || m_previewHeight == 0) {
            return false;
        }
        if (outSeq == m_previewSeq) {
            return false; // Caller already has the newest preview frame
        }
        outBgra = m_latestPreviewBgra;
        outWidth = m_previewWidth;
        outHeight = m_previewHeight;
        outSeq = m_previewSeq;
        return true;
    }

    void ReturnTexture(ComPtr<ID3D11Texture2D> texture) {
        if (!texture) return;
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_texturePool.size() < m_bufferSize + 8) {
            m_texturePool.push(texture);
        }
    }

    uint32_t GetWidth() const { return m_width; }
    uint32_t GetHeight() const { return m_height; }
    uint32_t GetFPS() const { return m_fps; }
    const std::string& GetDeviceName() const { return m_deviceName; }
    const std::string& GetSymbolicLink() const { return m_symbolicLink; }
    uint16_t GetVendorId() const { return m_vendorId; }
    uint16_t GetProductId() const { return m_productId; }
    std::string GetFormatName() const { return SubtypeToFormatName(m_subtype); }
    const std::vector<USBVideoMode>& GetAvailableModes() const { return m_availableModes; }
    bool IsRunning() const { return m_running; }
    uint64_t GetFrameCount() const { return m_frameCount; }
    bool HasSignal() const { return m_hasSignal; }

private:
    class ContextLockGuard {
    public:
        explicit ContextLockGuard(ComPtr<ID3D10Multithread>& mt) : m_mt(mt) {
            if (m_mt) m_mt->Enter();
        }
        ~ContextLockGuard() {
            if (m_mt) m_mt->Leave();
        }
    private:
        ComPtr<ID3D10Multithread>& m_mt;
    };

    static void ExtractVidPid(const WCHAR* path, uint16_t& outVid, uint16_t& outPid) {
        if (!path) return;
        std::wstring s(path);
        std::transform(s.begin(), s.end(), s.begin(), ::towupper);
        size_t vp = s.find(L"VID_");
        if (vp != std::wstring::npos && vp + 8 <= s.size()) {
            outVid = static_cast<uint16_t>(std::wcstol(s.substr(vp + 4, 4).c_str(), nullptr, 16));
        }
        size_t pp = s.find(L"PID_");
        if (pp != std::wstring::npos && pp + 8 <= s.size()) {
            outPid = static_cast<uint16_t>(std::wcstol(s.substr(pp + 4, 4).c_str(), nullptr, 16));
        }
    }

    bool RefreshCurrentMediaFormat() {
        if (!m_sourceReader) return false;

        ComPtr<IMFMediaType> currentType;
        if (FAILED(m_sourceReader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &currentType)) || !currentType) {
            return false;
        }

        UINT32 width = 0, height = 0;
        if (FAILED(MFGetAttributeSize(currentType.Get(), MF_MT_FRAME_SIZE, &width, &height)) || width == 0 || height == 0) {
            return false;
        }

        m_width = width & ~1u;
        m_height = height & ~1u;
        currentType->GetGUID(MF_MT_SUBTYPE, &m_subtype);

        UINT32 fpsNum = 0, fpsDen = 1;
        MFGetAttributeRatio(currentType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
        m_fpsNum = (fpsNum > 0) ? fpsNum : 60;
        m_fpsDen = (fpsDen > 0) ? fpsDen : 1;
        m_fps = (m_fpsDen > 0) ? ((m_fpsNum + m_fpsDen / 2) / m_fpsDen) : 60;
        if (m_fps == 0) m_fps = 60;

        UINT32 rawStride = 0;
        if (SUCCEEDED(currentType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
            m_defaultStride = static_cast<LONG>(static_cast<INT32>(rawStride));
        } else {
            LONG calcStride = 0;
            if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(m_subtype.Data1, width, &calcStride))) {
                m_defaultStride = calcStride;
            } else {
                m_defaultStride = 0;
            }
        }
        return (m_width >= 2 && m_height >= 2);
    }

    void Shutdown() {
        if (m_swsCtx) {
            sws_freeContext(m_swsCtx);
            m_swsCtx = nullptr;
        }
        m_swsSrcFmt = AV_PIX_FMT_NONE;
        m_swsWidth = 0;
        m_swsHeight = 0;
        m_bgraScratch.clear();

        if (m_sourceReader) {
            m_sourceReader->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
            m_sourceReader.Reset();
        }

        if (m_mediaSource) {
            m_mediaSource->Shutdown();
            m_mediaSource.Reset();
        }

        if (m_mfInitialized) {
            MFShutdown();
            m_mfInitialized = false;
        }

        if (m_comInitialized) {
            CoUninitialize();
            m_comInitialized = false;
        }

        m_multithread.Reset();
        m_d3d11Context.Reset();
        m_d3d11Device.Reset();
    }

    void CaptureThreadFunc() {
        HRESULT hrThreadCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool threadComInit = SUCCEEDED(hrThreadCom);

        spdlog::info("USB3 capture thread started ({}x{} @ {}fps [{}])",
            m_width, m_height, m_fps, SubtypeToFormatName(m_subtype));

        const int NO_SIGNAL_THRESHOLD = 60;
        int consecutiveEmpty = 0;
        bool loggedNoSignal = false;

        while (m_running) {
            IMFSample* sample = nullptr;
            DWORD streamFlags = 0;
            LONGLONG timestamp = 0;

            HRESULT hr = m_sourceReader->ReadSample(
                MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                0,
                nullptr,
                &streamFlags,
                &timestamp,
                &sample
            );

            LARGE_INTEGER qpcFreq, qpcNow;
            QueryPerformanceFrequency(&qpcFreq);
            QueryPerformanceCounter(&qpcNow);
            const uint64_t qpcRaw = static_cast<uint64_t>(qpcNow.QuadPart);
            const uint64_t qpcDen = static_cast<uint64_t>(qpcFreq.QuadPart);
            uint64_t qpcUs = (qpcDen > 0) ? ((qpcRaw / qpcDen) * 1000000ULL + ((qpcRaw % qpcDen) * 1000000ULL) / qpcDen) : 0ULL;

            if (!m_running) {
                if (sample) sample->Release();
                break;
            }

            if (streamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                RefreshCurrentMediaFormat();
                spdlog::info("USB3 active stream format updated dynamically: {}x{} @ {}fps [{}]",
                    m_width, m_height, m_fps, SubtypeToFormatName(m_subtype));
            }

            if (FAILED(hr)) {
                if (sample) sample->Release();
                if (hr == static_cast<HRESULT>(0xC00D4E85) || hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED) {
                    spdlog::error("USB3 capture device busy or invalidated (0x{:08X})", static_cast<uint32_t>(hr));
                    m_hasSignal = false;
                    break;
                }

                consecutiveEmpty++;
                if (consecutiveEmpty >= NO_SIGNAL_THRESHOLD && !loggedNoSignal) {
                    spdlog::warn("No signal detected from USB3 capture device (waiting for HDMI input...)");
                    loggedNoSignal = true;
                    m_hasSignal = false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                continue;
            }

            if (streamFlags & MF_SOURCE_READERF_ERROR) {
                if (sample) sample->Release();
                spdlog::error("USB3 stream error flag detected");
                consecutiveEmpty++;
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
                continue;
            }

            if (streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sample) sample->Release();
                spdlog::info("USB3 end of stream");
                break;
            }

            if ((streamFlags & MF_SOURCE_READERF_STREAMTICK) || !sample) {
                if (sample) sample->Release();
                consecutiveEmpty++;
                if (consecutiveEmpty >= NO_SIGNAL_THRESHOLD && !loggedNoSignal) {
                    spdlog::warn("USB3 capture device waiting for active video signal...");
                    loggedNoSignal = true;
                    m_hasSignal = false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            if (!m_hasSignal || loggedNoSignal) {
                spdlog::info("USB3 HDMI/video signal locked: {}x{} @ {}fps [{}]",
                    m_width, m_height, m_fps, SubtypeToFormatName(m_subtype));
                m_hasSignal = true;
                loggedNoSignal = false;
            }
            consecutiveEmpty = 0;

            ComPtr<ID3D11Texture2D> texture = ConvertToTexture(sample);
            sample->Release();

            if (texture) {
                USBFrame frame;
                frame.texture = texture;

                if (timestamp >= m_lastDeviceTimestamp || m_lastDeviceTimestamp == 0) {
                    m_lastDeviceTimestamp = timestamp;
                    if (!m_clockAnchored && timestamp > 0) {
                        m_anchorMfTime = timestamp;
                        m_anchorQpcUs = qpcUs;
                        m_clockAnchored = true;
                        spdlog::info("USB3 video clock anchor set: MF={} QPC_us={}", timestamp, qpcUs);
                    }
                }

                if (m_clockAnchored && timestamp > 0) {
                    int64_t deltaMfUs = static_cast<int64_t>(timestamp - m_anchorMfTime) / 10;
                    frame.timestamp = static_cast<uint64_t>(static_cast<int64_t>(m_anchorQpcUs) + deltaMfUs);
                } else {
                    frame.timestamp = qpcUs;
                }

                if (m_lastValidTimestamp > 0 && m_fps > 0) {
                    uint64_t expectedInterval = 1000000ULL / m_fps;
                    int64_t diff = static_cast<int64_t>(frame.timestamp) - static_cast<int64_t>(m_lastValidTimestamp);
                    if (std::abs(diff - static_cast<int64_t>(expectedInterval)) < static_cast<int64_t>(expectedInterval / 4)) {
                        frame.timestamp = m_lastValidTimestamp + expectedInterval;
                    } else if (frame.timestamp <= m_lastValidTimestamp) {
                        frame.timestamp = m_lastValidTimestamp + 1000;
                    }
                }
                m_lastValidTimestamp = frame.timestamp;

                uint64_t curIdx = m_frameCount.fetch_add(1);
                frame.frameIndex = static_cast<uint32_t>(curIdx);
                frame.isKeyframe = (curIdx == 0) || (curIdx % (m_fps > 0 ? m_fps : 60) == 0);

                ComPtr<ID3D11Texture2D> textureToReturn = nullptr;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_frameQueue.size() >= m_bufferSize) {
                        textureToReturn = m_frameQueue.front().texture;
                        m_frameQueue.pop();
                    }
                    m_frameQueue.push(frame);
                }

                if (textureToReturn) {
                    ReturnTexture(textureToReturn);
                }

                m_frameAvailable.notify_one();
            }
        }

        spdlog::info("USB3 capture thread stopped. Frames captured: {}", m_frameCount.load());
        if (threadComInit) {
            CoUninitialize();
        }
    }

    bool EnsureSwsConverter(AVPixelFormat srcFmt, uint32_t width, uint32_t height) {
        if (m_swsCtx && m_swsSrcFmt == srcFmt && m_swsWidth == width && m_swsHeight == height) {
            return true;
        }
        if (m_swsCtx) {
            sws_freeContext(m_swsCtx);
            m_swsCtx = nullptr;
        }

        m_swsCtx = sws_getContext(
            static_cast<int>(width), static_cast<int>(height), srcFmt,
            static_cast<int>(width), static_cast<int>(height), AV_PIX_FMT_BGRA,
            SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr, nullptr, nullptr);
        if (!m_swsCtx) return false;

        // Configure HD Rec. 709 color matrix -> Full-Range (0-255) BGRA
        const int* coeffs = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(m_swsCtx, coeffs, 0 /* HDMI YUV studio 16-235 */, coeffs, 1 /* BGRA full 0-255 */, 0, 1 << 16, 1 << 16);

        m_swsSrcFmt = srcFmt;
        m_swsWidth = width;
        m_swsHeight = height;
        return true;
    }

    void UpdatePreviewSnapshotFromBGRA(const uint8_t* bgraSrc, uint32_t srcStride, uint32_t width, uint32_t height) {
        if (!m_previewEnabled.load() || !bgraSrc || width == 0 || height == 0) return;
        // Throttle preview snapshot during recording to ~30 Hz to keep CPU overhead near zero
        if ((m_frameCount.load() & 1ULL) != 0) return;

        // Downscale to compact 480p-class thumbnail (<= 640px wide) for instant UI upload
        uint32_t dstW = std::min<uint32_t>(width, 640u);
        uint32_t dstH = std::max<uint32_t>(2u, (height * dstW) / width);
        dstW &= ~1u;
        dstH &= ~1u;

        std::vector<uint8_t> thumb(static_cast<size_t>(dstW) * dstH * 4);
        for (uint32_t y = 0; y < dstH; ++y) {
            uint32_t srcY = (y * height) / dstH;
            const uint32_t* srcRow = reinterpret_cast<const uint32_t*>(bgraSrc + static_cast<size_t>(srcY) * srcStride);
            uint32_t* dstRow = reinterpret_cast<uint32_t*>(thumb.data() + static_cast<size_t>(y) * dstW * 4);
            for (uint32_t x = 0; x < dstW; ++x) {
                uint32_t srcX = (x * width) / dstW;
                dstRow[x] = srcRow[srcX] | 0xFF000000u;
            }
        }

        std::lock_guard<std::mutex> lock(m_previewMutex);
        m_latestPreviewBgra = std::move(thumb);
        m_previewWidth = dstW;
        m_previewHeight = dstH;
        m_previewSeq++;
    }

    ComPtr<ID3D11Texture2D> AcquirePooledTexture(uint32_t width, uint32_t height) {
        ComPtr<ID3D11Texture2D> texture;
        {
            std::lock_guard<std::mutex> lock(m_poolMutex);
            while (!m_texturePool.empty()) {
                auto candidate = m_texturePool.front();
                m_texturePool.pop();
                if (candidate) {
                    D3D11_TEXTURE2D_DESC desc = {};
                    candidate->GetDesc(&desc);
                    if (desc.Width == width && desc.Height == height) {
                        return candidate;
                    }
                }
            }
        }

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        // Include both SHADER_RESOURCE (for ImGui Live Preview & shaders) and RENDER_TARGET (for D3D11 VideoProcessor)
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

        if (FAILED(m_d3d11Device->CreateTexture2D(&desc, nullptr, &texture))) {
            return nullptr;
        }
        return texture;
    }

    ComPtr<ID3D11Texture2D> ConvertToTexture(IMFSample* sample) {
        if (!sample || !m_d3d11Device || !m_d3d11Context || m_width == 0 || m_height == 0) return nullptr;

        DWORD bufferCount = 0;
        sample->GetBufferCount(&bufferCount);
        if (bufferCount == 0) return nullptr;

        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = (bufferCount == 1)
            ? sample->GetBufferByIndex(0, &buffer)
            : sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr) || !buffer) return nullptr;

        ComPtr<IMF2DBuffer> buffer2D;
        BYTE* scanline0 = nullptr;
        BYTE* rawStart = nullptr;
        LONG pitch = 0;
        DWORD totalLength = 0;

        bool locked2D = false;
        if (SUCCEEDED(buffer.As(&buffer2D)) && buffer2D) {
            if (SUCCEEDED(buffer2D->Lock2D(&scanline0, &pitch)) && scanline0) {
                locked2D = true;
            }
        }

        if (!locked2D) {
            if (FAILED(buffer->Lock(&rawStart, nullptr, &totalLength)) || !rawStart || totalLength == 0) {
                return nullptr;
            }
            if (m_defaultStride != 0) {
                pitch = m_defaultStride;
            } else if (m_subtype == MFVideoFormat_NV12 || m_subtype == MFVideoFormat_I420 ||
                       m_subtype == MFVideoFormat_IYUV || m_subtype == MFVideoFormat_YV12) {
                pitch = static_cast<LONG>(m_width);
            } else if (m_subtype == MFVideoFormat_YUY2 || m_subtype == MFVideoFormat_UYVY) {
                pitch = static_cast<LONG>(m_width * 2);
            } else if (m_subtype == MFVideoFormat_RGB24) {
                pitch = static_cast<LONG>(m_width * 3);
            } else {
                pitch = static_cast<LONG>(m_width * 4);
            }

            if (pitch < 0) {
                // Bottom-up 1D buffer: scanline 0 (top visual row) is the last row in memory
                size_t absStride = static_cast<size_t>(-pitch);
                if (totalLength >= absStride * m_height) {
                    scanline0 = rawStart + absStride * (m_height - 1);
                } else {
                    pitch = static_cast<LONG>(absStride);
                    scanline0 = rawStart;
                }
            } else {
                scanline0 = rawStart;
            }
        }

        auto unlockBuffer = [&]() {
            if (locked2D) buffer2D->Unlock2D();
            else buffer->Unlock();
        };

        const uint32_t dstStride = m_width * 4;
        const size_t dstBytes = static_cast<size_t>(dstStride) * m_height;
        if (m_bgraScratch.size() < dstBytes) {
            m_bgraScratch.resize(dstBytes);
        }

        const uint8_t* uploadPtr = m_bgraScratch.data();
        bool converted = false;

        if (m_subtype == MFVideoFormat_YUY2 || m_subtype == MFVideoFormat_UYVY) {
            AVPixelFormat avFmt = (m_subtype == MFVideoFormat_YUY2) ? AV_PIX_FMT_YUYV422 : AV_PIX_FMT_UYVY422;
            if (EnsureSwsConverter(avFmt, m_width, m_height)) {
                const uint8_t* srcSlice[4] = { scanline0, nullptr, nullptr, nullptr };
                int srcStride[4] = { static_cast<int>(pitch), 0, 0, 0 };
                uint8_t* dstSlice[4] = { m_bgraScratch.data(), nullptr, nullptr, nullptr };
                int outStride[4] = { static_cast<int>(dstStride), 0, 0, 0 };
                sws_scale(m_swsCtx, srcSlice, srcStride, 0, static_cast<int>(m_height), dstSlice, outStride);
                converted = true;
            }
        }
        else if (m_subtype == MFVideoFormat_NV12) {
            int absPitch = std::abs(static_cast<int>(pitch));
            const uint8_t* yPlane = scanline0;
            const uint8_t* uvPlane = yPlane + static_cast<size_t>(absPitch) * m_height;
            if (EnsureSwsConverter(AV_PIX_FMT_NV12, m_width, m_height)) {
                const uint8_t* srcSlice[4] = { yPlane, uvPlane, nullptr, nullptr };
                int srcStride[4] = { absPitch, absPitch, 0, 0 };
                uint8_t* dstSlice[4] = { m_bgraScratch.data(), nullptr, nullptr, nullptr };
                int outStride[4] = { static_cast<int>(dstStride), 0, 0, 0 };
                sws_scale(m_swsCtx, srcSlice, srcStride, 0, static_cast<int>(m_height), dstSlice, outStride);
                converted = true;
            }
        }
        else if (m_subtype == MFVideoFormat_I420 || m_subtype == MFVideoFormat_IYUV || m_subtype == MFVideoFormat_YV12) {
            int yPitch = std::abs(static_cast<int>(pitch));
            int uvPitch = yPitch / 2;
            const uint8_t* yPlane = scanline0;
            const uint8_t* plane1 = yPlane + static_cast<size_t>(yPitch) * m_height;
            const uint8_t* plane2 = plane1 + static_cast<size_t>(uvPitch) * (m_height / 2);
            const uint8_t* uPlane = (m_subtype == MFVideoFormat_YV12) ? plane2 : plane1;
            const uint8_t* vPlane = (m_subtype == MFVideoFormat_YV12) ? plane1 : plane2;
            if (EnsureSwsConverter(AV_PIX_FMT_YUV420P, m_width, m_height)) {
                const uint8_t* srcSlice[4] = { yPlane, uPlane, vPlane, nullptr };
                int srcStride[4] = { yPitch, uvPitch, uvPitch, 0 };
                uint8_t* dstSlice[4] = { m_bgraScratch.data(), nullptr, nullptr, nullptr };
                int outStride[4] = { static_cast<int>(dstStride), 0, 0, 0 };
                sws_scale(m_swsCtx, srcSlice, srcStride, 0, static_cast<int>(m_height), dstSlice, outStride);
                converted = true;
            }
        }
        else if (m_subtype == MFVideoFormat_RGB24) {
            if (EnsureSwsConverter(AV_PIX_FMT_BGR24, m_width, m_height)) {
                const uint8_t* srcSlice[4] = { scanline0, nullptr, nullptr, nullptr };
                int srcStride[4] = { static_cast<int>(pitch), 0, 0, 0 };
                uint8_t* dstSlice[4] = { m_bgraScratch.data(), nullptr, nullptr, nullptr };
                int outStride[4] = { static_cast<int>(dstStride), 0, 0, 0 };
                sws_scale(m_swsCtx, srcSlice, srcStride, 0, static_cast<int>(m_height), dstSlice, outStride);
                converted = true;
            }
        }
        else {
            // RGB32 (X8R8G8B8 where alpha byte is 0x00!) or ARGB32:
            // Copy using signed intptr_t pitch (supports bottom-up negative pitch safely) and force opaque alpha = 0xFF!
            const intptr_t signedPitch = static_cast<intptr_t>(pitch);
            const bool forceOpaqueAlpha = (m_subtype != MFVideoFormat_ARGB32);
            for (uint32_t y = 0; y < m_height; ++y) {
                const uint8_t* srcRow = scanline0 + static_cast<intptr_t>(y) * signedPitch;
                uint8_t* dstRow = m_bgraScratch.data() + static_cast<size_t>(y) * dstStride;
                memcpy(dstRow, srcRow, dstStride);
                if (forceOpaqueAlpha) {
                    uint64_t* pairs = reinterpret_cast<uint64_t*>(dstRow);
                    const size_t pairCount = m_width / 2;
                    for (size_t i = 0; i < pairCount; ++i) {
                        pairs[i] |= 0xFF000000FF000000ULL;
                    }
                }
            }
            converted = true;
        }

        if (!converted) {
            unlockBuffer();
            return nullptr;
        }

        UpdatePreviewSnapshotFromBGRA(uploadPtr, dstStride, m_width, m_height);

        ComPtr<ID3D11Texture2D> texture = AcquirePooledTexture(m_width, m_height);
        if (texture) {
            ContextLockGuard ctxGuard(m_multithread);
            m_d3d11Context->UpdateSubresource(texture.Get(), 0, nullptr, uploadPtr, dstStride, 0);
        }

        unlockBuffer();
        return texture;
    }

    ComPtr<ID3D11Device> m_d3d11Device;
    ComPtr<ID3D11DeviceContext> m_d3d11Context;
    ComPtr<ID3D10Multithread> m_multithread;
    ComPtr<IMFMediaSource> m_mediaSource;
    ComPtr<IMFSourceReader> m_sourceReader;

    std::string m_deviceName;
    std::string m_symbolicLink;
    uint16_t m_vendorId;
    uint16_t m_productId;
    std::vector<USBVideoMode> m_availableModes;

    std::atomic<bool> m_running;
    std::thread m_captureThread;

    uint32_t m_width;
    uint32_t m_height;
    uint32_t m_fps;
    uint32_t m_fpsNum;
    uint32_t m_fpsDen;
    uint32_t m_bufferSize;
    std::atomic<uint64_t> m_frameCount;

    bool m_comInitialized;
    bool m_mfInitialized;

    LONGLONG m_anchorMfTime;
    uint64_t m_anchorQpcUs;
    bool m_clockAnchored;
    LONGLONG m_lastDeviceTimestamp;
    uint64_t m_lastValidTimestamp;

    LONG m_defaultStride;
    GUID m_subtype;

    SwsContext* m_swsCtx;
    AVPixelFormat m_swsSrcFmt;
    uint32_t m_swsWidth;
    uint32_t m_swsHeight;
    std::vector<uint8_t> m_bgraScratch;

    std::atomic<int> m_noSignalCount;
    std::atomic<bool> m_hasSignal;

    std::atomic<bool> m_previewEnabled;
    std::mutex m_previewMutex;
    std::vector<uint8_t> m_latestPreviewBgra;
    uint32_t m_previewWidth;
    uint32_t m_previewHeight;
    uint64_t m_previewSeq;

    std::queue<USBFrame> m_frameQueue;
    std::mutex m_mutex;
    std::condition_variable m_frameAvailable;

    std::queue<ComPtr<ID3D11Texture2D>> m_texturePool;
    std::mutex m_poolMutex;
};
