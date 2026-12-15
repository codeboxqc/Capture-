#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <memory>
#include <vector>
#include <queue>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <string>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <cstdint>
#include <exception>

#include <Audioclient.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <avrt.h>

#pragma warning(push)
#pragma warning(disable: 4996)  // fmt::v12::fstring deprecated
#pragma warning(disable: 6294)  // fmt ill-defined for-loop
#pragma warning(disable: 26495) // fmt uninitialized variable
#pragma warning(disable: 26498) // fmt constexpr
#pragma warning(disable: 26819) // nlohmann fallthrough
#pragma warning(disable: 26800) // spdlog moved from object
#include <spdlog/spdlog.h>
#include <spdlog/async.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <nlohmann/json.hpp>
#pragma warning(pop)

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>               
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/pixdesc.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}

using namespace Microsoft::WRL;

// ========== Types ==========
enum class EncoderType { NVIDIA_NVENC, AMD_AMF, INTEL_QSV, SOFTWARE };
enum class Codec { H264, H265, AV1 };
enum class RecordingMode { Lossless, NearLossless, CustomBitrate };
enum class ContainerFormat { MKV, MP4, MKV_AutoRemuxMP4, RAW };
enum class ColorRangeMode { Full_0_255, Limited_16_235 };
enum class ChromaFormat { YUV420, YUV444 };
enum class CaptureBackend {
    Auto = 0,
    DXGI_DesktopDuplication = 1,
    WindowsGraphicsCapture = 2,
    GDI_BitBlt = 3
};

inline const char* GetCaptureBackendName(CaptureBackend backend) {
    switch (backend) {
    case CaptureBackend::DXGI_DesktopDuplication: return "DXGI Desktop Duplication";
    case CaptureBackend::WindowsGraphicsCapture: return "Windows.Graphics.Capture (WGC)";
    case CaptureBackend::GDI_BitBlt: return "Win32 GDI BitBlt (Compatibility Fallback)";
    case CaptureBackend::Auto:
    default: return "Auto (DXGI -> WGC -> GDI)";
    }
}

// ========== Base GPU Info ==========
struct GPUInfo {
    std::wstring name;
    std::wstring vendorId;
    uint64_t dedicatedVideoMemory = 0;                     
    uint64_t sharedSystemMemory = 0;                       
    EncoderType encoderType = EncoderType::SOFTWARE;      
    bool supportsAV1 = false;                              
    bool supportsHDR = false;                              
    LUID adapterLuid = { 0, 0 };                          
    bool isSoftwareAdapter = false;
    bool hasConnectedDisplays = false;
    uint32_t connectedOutputs = 0;
};

// ========== GPU Capabilities ==========
struct GPUCapabilities {
    bool supportsH264Encode = false;
    bool supportsH265Encode = false;
    bool supportsAV1Encode = false;
    bool supportsH264Decode = false;
    bool supportsH265Decode = false;
    bool supportsAV1Decode = false;
    bool supportsHDR = false;
    bool supportsHardwareAcceleration = false;
    bool supportsLowLatency = false;
    uint32_t maxEncodedResolution = 0;
    uint32_t maxFramerate = 0;
    uint32_t computeUnits = 0;
};

// ========== Extended GPU Info ==========
struct ExtendedGPUInfo : public GPUInfo {
    GPUCapabilities capabilities;
    std::string driverVersion;
    double performanceScore = 0.0;
};

// ========== Recording Settings ==========
struct RecordingSettings {

    // --- NEW: Region Capture ---
    bool captureRegion = false;
    int regionX = 0;
    int regionY = 0;
    int regionWidth = 0;
    int regionHeight = 0;

    uint32_t width = 3840;
    uint32_t height = 2160;
    uint32_t fps = 120;
    uint32_t bitrate = 50000000;
    RecordingMode mode = RecordingMode::CustomBitrate;
    Codec codec = Codec::H265;
    ContainerFormat container = ContainerFormat::MKV_AutoRemuxMP4;
    CaptureBackend captureBackend = CaptureBackend::Auto;
    bool captureAudio = true;
    bool captureMicrophone = false;
    int32_t micDeviceIndex = -1;       // -1 = Default communications/console microphone
    bool separateAudioTracks = true;   // Track 1: Master Mix, Track 2: System, Track 3: Microphone
    bool captureHDR = false;
    uint32_t audioSampleRate = 48000;
    uint16_t audioBitDepth = 24;
    std::filesystem::path outputPath = L"capture.mkv";

    // --- WYSIWYG Perfect-Quality Options ---
    ColorRangeMode colorRange = ColorRangeMode::Full_0_255;
    ChromaFormat chromaFormat = ChromaFormat::YUV420; // Default 4:2:0 for universal Windows Media Player/editor compatibility (4:4:4 optional)
    bool constantFrameRate = true;     // Strict CFR grid for tear-free motion & editor A/V sync
    bool matchDisplayRefreshRate = false;
    bool keepOriginalMkvAfterRemux = false;
    bool excludeRecorderFromCapture = true; // Hide recorder window from screen capture (WDA_EXCLUDEFROMCAPTURE)

    uint64_t maxFileSize = 0;
    uint32_t ringBufferSize = 32;  // Increased from 8 to 32
    uint64_t ramBufferSize = 4ULL * 1024 * 1024 * 1024;
    bool enableBurstBuffering = true;
    bool enableTimestampMetadata = true;

    // --- NEW FEATURE: TIME LIMIT ---
    uint32_t recordDurationSeconds = 0; // 0 = infinite, >0 = auto stop limit

    // --- SELECTION VARIABLES ---
    uint32_t gpuIndex = 0;
    uint32_t displayIndex = 0;
    int32_t usbDeviceIndex = -1;
    int32_t usbAudioDeviceIndex = -1;  // -1 = Auto-Match USB audio, -2 = Disabled/Mute, >=0 = explicit audio capture device
    std::wstring usbAudioDeviceId;     // Stable WASAPI endpoint ID when explicitly selected
    int32_t usbModeIndex = -1; // -1 = Smart Auto (prefers 16:9 60fps uncompressed YUY2/NV12)

    // --- CAMERA OPTIONS ---
    std::string cameraUrl = "";
    int cameraPort = 0;
    std::string cameraUsername = "";
    std::string cameraPassword = "";

    // --- NEW: Quality Preset ---
    // 0 = True Lossless (QP 0), 1 = Visually Lossless (CQP/CRF 15), 2 = Near-Lossless (CQP/CRF 19), 3 = Balanced (CQP/CRF 23)
    uint32_t qualityPreset = 1;

    // --- NEW: Cursor Options ---
    bool showMouseCursor = true;
    bool highlightCursor = true;
    bool showClickAnimation = true;
    float cursorHighlightRadius = 30.0f;

    // Cursor highlight color (RGBA, 0-255)
    uint8_t highlightColorR = 255;
    uint8_t highlightColorG = 255;
    uint8_t highlightColorB = 0;
    uint8_t highlightColorA = 77;   // ~30% alpha

    // Click animation color (RGB, 0-255)
    uint8_t clickColorR = 255;
    uint8_t clickColorG = 80;
    uint8_t clickColorB = 80;
};

// ========== Performance Metrics ==========
struct PerformanceMetrics {
    double captureFPS = 0.0;
    double encodeFPS = 0.0;
    double writeSpeedMBs = 0.0;
    uint32_t droppedFrames = 0;
    uint32_t encodedFrames = 0;
    uint64_t totalBytesWritten = 0;
    double cpuUsage = 0.0;
    double gpuUsage = 0.0;
    double encoderLatency = 0.0;
    std::string activeCaptureBackend = "Idle";
    std::string activeEncoderName = "Idle";
    std::string activePixelFormat = "Idle";
    std::string activeColorRange = "Full (0-255)";
    uint32_t activeAudioTracks = 0;
    bool usingFallbackCapture = false;
    bool usingFallbackEncoder = false;
    std::string lastRemuxedMp4Path;
};

// ========== Interface ==========
class IRecordingEngine {
public:
    virtual ~IRecordingEngine() = default;
    virtual bool Initialize() = 0;
    virtual void Shutdown() = 0;
    virtual bool StartRecording(const RecordingSettings& settings) = 0;
    virtual void StopRecording() = 0;
    virtual bool IsRecording() const = 0;
    virtual PerformanceMetrics GetMetrics() const = 0;
    virtual std::vector<ExtendedGPUInfo> GetAvailableGPUs() const = 0;
    virtual void SetStatusCallback(std::function<void(const std::string&)> callback) = 0;
    virtual void SetErrorCallback(std::function<void(const std::string&)> callback) = 0;
    virtual void UpdateSettings(const RecordingSettings& settings) = 0;

    // --- NEW FEATURE: SCREENSHOT CAPTURE ---
    virtual bool CaptureScreenshot(const std::string& outputPath) = 0;

    // --- LIVE PREVIEW SUPPORT DURING RECORDING ---
    virtual void SetPreviewEnabled(bool enabled) = 0;
    virtual bool GetLatestPreviewFrame(std::vector<uint8_t>& outBgra, uint32_t& outWidth, uint32_t& outHeight, uint64_t& outSequence) = 0;
};

std::unique_ptr<IRecordingEngine> CreateRecordingEngine();