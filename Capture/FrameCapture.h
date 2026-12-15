#pragma once
#include "RecordingEngine.h"
#include "VirtualDisplayManager.h"
#include <queue>
#include <d3d10.h>
#include <d3dcompiler.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <mmsystem.h>

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "winmm.lib")

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// Windows 11 IGraphicsCaptureSession3 ABI for borderless capture (put_IsBorderRequired)
MIDL_INTERFACE("F2CDD966-22AE-5EA1-9596-3A289344C3BE")
IGraphicsCaptureSession3Win11 : public IInspectable {
public:
    virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(boolean* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(boolean value) = 0;
};

struct CapturedFrame {
    ComPtr<ID3D11Texture2D> texture;
    uint64_t timestamp = 0;       
    uint32_t frameIndex = 0;       
    bool isKeyframe = false;       
    bool hdrMetadata = false;      
};

class FrameCapture {
public:
    FrameCapture()
        : m_running(false)
        , m_frameCount(0)           
        , m_needsStaging(false)
        , m_targetFPS(60)
        , m_ringBufferSize(16)
        , m_droppedFrames(0)
        , m_requestedBackend(CaptureBackend::Auto)
        , m_activeBackend(CaptureBackend::DXGI_DesktopDuplication)
        , m_usingFallback(false)
        , m_initCompleted(false)
        , m_initSucceeded(false)
        , m_targetWidth(1920)
        , m_targetHeight(1080)
        , m_monitorX(0)
        , m_monitorY(0)
        , m_hMonitor(nullptr)
        , m_gdiDcScreen(nullptr)
        , m_gdiDcMem(nullptr)
        , m_gdiBitmap(nullptr)
        , m_gdiOldObj(nullptr)
        , m_gdiBits(nullptr)
        , m_gdiWidth(0)
        , m_gdiHeight(0)
    {
    }

    ~FrameCapture() { StopCapture(); }

    bool Initialize(bool needsStaging, ComPtr<ID3D12Device> d3d12Device, const ExtendedGPUInfo& gpuInfo,
        ComPtr<ID3D11Device> sharedD3D11Device, ComPtr<ID3D11DeviceContext> sharedD3D11Context,
        ComPtr<IDXGIOutput> targetOutput,
        const DisplayInfo* displayInfo = nullptr,
        CaptureBackend requestedBackend = CaptureBackend::Auto) {

        // Always keep ring buffer textures as D3D11_USAGE_DEFAULT with RENDER_TARGET | SHADER_RESOURCE
        // so GPU overlays (MouseCapture) and format conversion shaders always work even on cross-adapter laptops.
        m_needsStaging = false;
        (void)needsStaging;
        (void)d3d12Device;

        m_gpuInfo = gpuInfo;
        m_sharedD3D11Device = sharedD3D11Device;
        m_sharedD3D11Context = sharedD3D11Context;
        m_targetOutput = targetOutput;
        m_requestedBackend = requestedBackend;
        m_usingFallback = false;

        if (!m_sharedD3D11Device || !m_sharedD3D11Context) {
            spdlog::error("FrameCapture missing D3D11 device or context");
            return false;
        }

        m_sharedD3D11Device.As(&m_multithread);

        // Extract monitor geometry from DisplayInfo or IDXGIOutput or system metrics
        m_sdrWhiteScale = 1.0f;
        if (displayInfo && displayInfo->width > 0 && displayInfo->height > 0) {
            m_targetWidth = std::max(2u, displayInfo->width & ~1u);
            m_targetHeight = std::max(2u, displayInfo->height & ~1u);
            m_monitorX = displayInfo->positionX;
            m_monitorY = displayInfo->positionY;
            m_hMonitor = displayInfo->hMonitor;
            m_displayDeviceName = displayInfo->displayName;
            m_sdrWhiteScale = (displayInfo->sdrWhiteScale > 0.1f) ? displayInfo->sdrWhiteScale : 1.0f;
        } else if (m_targetOutput) {
            DXGI_OUTPUT_DESC outDesc = {};
            if (SUCCEEDED(m_targetOutput->GetDesc(&outDesc))) {
                int w = outDesc.DesktopCoordinates.right - outDesc.DesktopCoordinates.left;
                int h = outDesc.DesktopCoordinates.bottom - outDesc.DesktopCoordinates.top;
                m_targetWidth = std::max(2u, static_cast<uint32_t>(w > 0 ? w : 1920) & ~1u);
                m_targetHeight = std::max(2u, static_cast<uint32_t>(h > 0 ? h : 1080) & ~1u);
                m_monitorX = outDesc.DesktopCoordinates.left;
                m_monitorY = outDesc.DesktopCoordinates.top;
                m_hMonitor = outDesc.Monitor;
                m_displayDeviceName = outDesc.DeviceName;
            }
        } else {
            int cx = GetSystemMetrics(SM_CXSCREEN);
            int cy = GetSystemMetrics(SM_CYSCREEN);
            m_targetWidth = std::max(2u, static_cast<uint32_t>(cx > 0 ? cx : 1920) & ~1u);
            m_targetHeight = std::max(2u, static_cast<uint32_t>(cy > 0 ? cy : 1080) & ~1u);
            m_monitorX = 0;
            m_monitorY = 0;
            POINT pt = { 0, 0 };
            m_hMonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        }

        if (!m_hMonitor) {
            POINT pt = { m_monitorX + static_cast<LONG>(m_targetWidth / 2), m_monitorY + static_cast<LONG>(m_targetHeight / 2) };
            m_hMonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        }

        return true;
    }

    bool StartCapture(uint32_t ringBufferSize, uint32_t targetFPS) {
        StopCapture();

        // Cap ringBufferSize to avoid exhausting GPU VRAM
        m_ringBufferSize = std::clamp(ringBufferSize, 4u, 64u);
        m_targetFPS = (targetFPS > 0) ? targetFPS : 60;
        m_running = true;
        m_droppedFrames = 0;
        m_frameCount = 0;
        m_initCompleted = false;
        m_initSucceeded = false;

        m_captureThread = std::thread(&FrameCapture::CaptureLoop, this);

        // Wait synchronously for capture backend initialization (up to 5 seconds)
        std::unique_lock<std::mutex> lock(m_initMutex);
        m_initCv.wait_for(lock, std::chrono::seconds(5), [this] { return m_initCompleted; });

        if (!m_initSucceeded) {
            spdlog::error("FrameCapture failed to initialize any capture backend");
            lock.unlock();
            StopCapture();
            return false;
        }

        spdlog::info("FrameCapture started using backend: {} ({}x{} @ {} FPS)",
            GetCaptureBackendName(m_activeBackend), m_targetWidth, m_targetHeight, m_targetFPS);
        return true;
    }

    void ClearBuffer() {
        std::lock_guard<std::mutex> lock(m_bufferMutex);
        while (!m_ringBuffer.empty()) {
            auto& frame = m_ringBuffer.front();
            if (frame.texture) {
                std::lock_guard<std::mutex> poolLock(m_texturePoolMutex);
                if (m_texturePool.size() < m_ringBufferSize + 4) {
                    m_texturePool.push(frame.texture);
                }
            }
            m_ringBuffer.pop();
        }
        spdlog::info("FrameCapture buffer cleared");
    }

    void StopCapture() {
        m_running = false;
        m_frameAvailable.notify_all();
        m_initCv.notify_all();

        if (m_captureThread.joinable()) {
            m_captureThread.join();
        }

        ShutdownWGC();
        ShutdownGDI();
        ShutdownBlitResources();

        {
            std::lock_guard<std::mutex> lock(m_bufferMutex);
            while (!m_ringBuffer.empty()) m_ringBuffer.pop();
        }
        {
            std::lock_guard<std::mutex> lock(m_texturePoolMutex);
            while (!m_texturePool.empty()) m_texturePool.pop();
        }

        if (m_droppedFrames > 0) {
            spdlog::warn("Total frames dropped during capture: {}", m_droppedFrames.load());
        }
    }

    bool GetNextFrame(CapturedFrame& frame, uint32_t timeoutMs = 100) {
        std::unique_lock<std::mutex> lock(m_bufferMutex);
        if (m_ringBuffer.empty()) {
            if (!m_frameAvailable.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                [this] { return !m_ringBuffer.empty() || !m_running; })) {
                return false;
            }
        }
        if (m_ringBuffer.empty()) return false;
        frame = m_ringBuffer.front();
        m_ringBuffer.pop();
        return true;
    }

    void ReturnTexture(ComPtr<ID3D11Texture2D> texture) {
        if (!texture) return;
        std::lock_guard<std::mutex> lock(m_texturePoolMutex);
        // Bound pool size to prevent VRAM accumulation
        if (m_texturePool.size() < m_ringBufferSize + 4) {
            m_texturePool.push(texture);
        }
    }

    void SetShowCursor(bool show) { m_showCursor = show; }
    bool GetShowCursor() const { return m_showCursor; }
    void SetConstantFrameRate(bool cfr) { m_constantFrameRate = cfr; }
    bool GetConstantFrameRate() const { return m_constantFrameRate; }

    uint64_t GetTimestamp() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::high_resolution_clock::now().time_since_epoch()).count();
    }

    uint64_t GetFrameCount() const { return m_frameCount.load(); }
    uint64_t GetDroppedFrames() const { return m_droppedFrames.load(); }
    CaptureBackend GetActiveBackend() const { return m_activeBackend; }
    std::string GetActiveBackendName() const { return GetCaptureBackendName(m_activeBackend); }
    bool IsUsingFallback() const { return m_usingFallback; }
    uint32_t GetTargetWidth() const { return m_targetWidth; }
    uint32_t GetTargetHeight() const { return m_targetHeight; }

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

    void SignalInitResult(bool succeeded) {
        {
            std::lock_guard<std::mutex> lock(m_initMutex);
            if (m_initCompleted) return;
            m_initCompleted = true;
            m_initSucceeded = succeeded;
        }
        m_initCv.notify_all();
    }

    // Select and initialize capture backend with automatic fallback chain:
    // Auto / DXGI -> Windows.Graphics.Capture (WGC) -> Win32 GDI BitBlt
    bool SelectAndInitializeBackend(ComPtr<IDXGIOutputDuplication>& outDuplication) {
        std::vector<CaptureBackend> order;
        if (m_requestedBackend == CaptureBackend::Auto ||
            m_requestedBackend == CaptureBackend::DXGI_DesktopDuplication) {
            order = {
                CaptureBackend::DXGI_DesktopDuplication,
                CaptureBackend::WindowsGraphicsCapture,
                CaptureBackend::GDI_BitBlt
            };
        } else if (m_requestedBackend == CaptureBackend::WindowsGraphicsCapture) {
            order = {
                CaptureBackend::WindowsGraphicsCapture,
                CaptureBackend::DXGI_DesktopDuplication,
                CaptureBackend::GDI_BitBlt
            };
        } else {
            order = {
                CaptureBackend::GDI_BitBlt,
                CaptureBackend::WindowsGraphicsCapture,
                CaptureBackend::DXGI_DesktopDuplication
            };
        }

        for (size_t i = 0; i < order.size(); ++i) {
            CaptureBackend candidate = order[i];
            if (candidate == CaptureBackend::DXGI_DesktopDuplication) {
                HRESULT hr = InitializeDesktopDuplication(&outDuplication);
                if (SUCCEEDED(hr) && outDuplication) {
                    m_activeBackend = CaptureBackend::DXGI_DesktopDuplication;
                    m_usingFallback = (i > 0);
                    spdlog::info("Initialized DXGI Desktop Duplication backend{}",
                        m_usingFallback ? " (fallback)" : "");
                    return true;
                }
                spdlog::warn("DXGI Desktop Duplication unavailable (0x{:08X}), trying next capture backend...",
                    static_cast<uint32_t>(hr));
            }
            else if (candidate == CaptureBackend::WindowsGraphicsCapture) {
                if (InitializeWGC()) {
                    m_activeBackend = CaptureBackend::WindowsGraphicsCapture;
                    m_usingFallback = (m_requestedBackend != CaptureBackend::WindowsGraphicsCapture && i > 0);
                    spdlog::info("Initialized Windows.Graphics.Capture (WGC) backend{}",
                        m_usingFallback ? " (automatic fallback)" : "");
                    return true;
                }
                spdlog::warn("Windows.Graphics.Capture unavailable, trying next capture backend...");
            }
            else if (candidate == CaptureBackend::GDI_BitBlt) {
                if (InitializeGDI()) {
                    m_activeBackend = CaptureBackend::GDI_BitBlt;
                    m_usingFallback = (m_requestedBackend != CaptureBackend::GDI_BitBlt);
                    spdlog::info("Initialized Win32 GDI BitBlt capture backend{}",
                        m_usingFallback ? " (automatic compatibility fallback)" : "");
                    return true;
                }
                spdlog::error("Win32 GDI BitBlt capture initialization failed");
            }
        }
        return false;
    }

    void PushFrameToRingBuffer(ComPtr<ID3D11Texture2D> destTexture, uint32_t keyframeInterval,
                               bool hdrMetadata = false, uint64_t overrideTimestampUs = 0) {
        if (!destTexture) return;

        uint64_t currentFrameIndex = m_frameCount.fetch_add(1);
        CapturedFrame frame;
        frame.texture = destTexture;

        if (overrideTimestampUs > 0) {
            frame.timestamp = overrideTimestampUs;
        } else {
            LARGE_INTEGER qpcFreq, qpcNow;
            QueryPerformanceFrequency(&qpcFreq);
            QueryPerformanceCounter(&qpcNow);
            const uint64_t qRaw = static_cast<uint64_t>(qpcNow.QuadPart);
            const uint64_t qDen = static_cast<uint64_t>(qpcFreq.QuadPart);
            frame.timestamp = (qDen > 0) ? ((qRaw / qDen) * 1000000ULL + ((qRaw % qDen) * 1000000ULL) / qDen) : 0ULL;
        }
        frame.frameIndex = static_cast<uint32_t>(currentFrameIndex);
        frame.isKeyframe = (currentFrameIndex == 0) || (currentFrameIndex % keyframeInterval == 0);
        frame.hdrMetadata = hdrMetadata;

        ComPtr<ID3D11Texture2D> textureToReturn = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_bufferMutex);
            if (m_ringBuffer.size() >= m_ringBufferSize) {
                textureToReturn = m_ringBuffer.front().texture;
                m_ringBuffer.pop();
                m_droppedFrames++;
            }
            m_ringBuffer.push(frame);
        }

        if (textureToReturn) {
            ReturnTexture(textureToReturn);
        }

        m_frameAvailable.notify_one();
    }

    // Copy or GPU-convert/scale arbitrary source texture into a normalized B8G8R8A8_UNORM ring buffer texture
    bool CopyOrNormalizeTexture(ID3D11Texture2D* sourceTexture, ID3D11Texture2D* destTexture) {
        if (!sourceTexture || !destTexture) return false;

        D3D11_TEXTURE2D_DESC srcDesc = {};
        sourceTexture->GetDesc(&srcDesc);

        D3D11_TEXTURE2D_DESC dstDesc = {};
        destTexture->GetDesc(&dstDesc);

        ContextLockGuard ctxGuard(m_multithread);

        // Fast zero-shader path when dimensions and format match
        if (srcDesc.Width == dstDesc.Width &&
            srcDesc.Height == dstDesc.Height &&
            (srcDesc.Format == dstDesc.Format ||
             (srcDesc.Format == DXGI_FORMAT_B8G8R8X8_UNORM && dstDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM))) {
            m_sharedD3D11Context->CopyResource(destTexture, sourceTexture);
            return true;
        }

        // Different format (e.g., HDR R16G16B16A16_FLOAT, 10-bit R10G10B10A2_UNORM, R8G8B8A8_UNORM)
        // or dynamic resolution change mid-recording: use GPU pixel shader blit
        if (BlitTextureOnGPU(sourceTexture, srcDesc, destTexture, dstDesc)) {
            return true;
        }

        // Safe subresource box copy fallback if shader blit is unavailable and formats are compatible
        if (srcDesc.Format == dstDesc.Format) {
            D3D11_BOX box = {};
            box.left = 0;
            box.top = 0;
            box.front = 0;
            box.right = std::min(srcDesc.Width, dstDesc.Width);
            box.bottom = std::min(srcDesc.Height, dstDesc.Height);
            box.back = 1;
            m_sharedD3D11Context->CopySubresourceRegion(destTexture, 0, 0, 0, 0, sourceTexture, 0, &box);
            return true;
        }

        return false;
    }

    void CaptureLoop() {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool comInitialized = SUCCEEDED(hrCom);

        spdlog::info("Frame capture thread starting for monitor ({}x{} at {},{})",
            m_targetWidth, m_targetHeight, m_monitorX, m_monitorY);

        ComPtr<IDXGIOutputDuplication> duplication;
        if (!SelectAndInitializeBackend(duplication)) {
            SignalInitResult(false);
            if (comInitialized) CoUninitialize();
            return;
        }

        // Allocate persistent cache texture for static-screen CFR frame duplication
        ComPtr<ID3D11Texture2D> lastDesktopTexture = CreateRingBufferTexture(
            m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);

        // Seed lastDesktopTexture via GDI snapshot so static screens and immediate screenshots
        // never wait on DXGI_ERROR_WAIT_TIMEOUT or emit black frames before DWM presents a change.
        if (lastDesktopTexture) {
            if (InitializeGDI()) {
                CaptureGDIFrameIntoTexture(lastDesktopTexture.Get());
            }
        }

        SignalInitResult(true);

        const uint32_t targetFPS = (m_targetFPS > 0) ? m_targetFPS : 60;
        const uint32_t keyframeInterval = targetFPS;

        // High-resolution sub-millisecond frame pacer for tear-free Constant Frame Rate (CFR)
        HANDLE hWaitTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!hWaitTimer) {
            hWaitTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
        timeBeginPeriod(1);

        LARGE_INTEGER qpcFreq;
        QueryPerformanceFrequency(&qpcFreq);
        LARGE_INTEGER qpcOrigin;
        QueryPerformanceCounter(&qpcOrigin);
        auto qpcToUs = [&](LONGLONG raw) -> uint64_t {
            const uint64_t q = static_cast<uint64_t>(raw);
            const uint64_t f = static_cast<uint64_t>(qpcFreq.QuadPart);
            return (f > 0) ? ((q / f) * 1000000ULL + ((q % f) * 1000000ULL) / f) : 0ULL;
        };
        const uint64_t originUs = qpcToUs(qpcOrigin.QuadPart);
        uint64_t tickIndex = 0;
        bool hasCapturedLiveDxgiFrame = false;

        int consecutiveDxgiRecoveries = 0;

        while (m_running) {
            // Compute exact rational target timestamp in microseconds without cumulative floating/integer drift
            uint64_t targetElapsedUs = (tickIndex * 1000000ULL) / targetFPS;
            uint64_t targetTimestampUs = originUs + targetElapsedUs;

            LARGE_INTEGER qpcNow;
            QueryPerformanceCounter(&qpcNow);
            uint64_t nowUs = qpcToUs(qpcNow.QuadPart);

            if (nowUs < targetTimestampUs) {
                uint64_t remainingUs = targetTimestampUs - nowUs;
                // Sleep via high-resolution waitable timer leaving a 350us spin margin for <0.1ms jitter
                if (remainingUs > 450 && hWaitTimer) {
                    LARGE_INTEGER dueTime;
                    dueTime.QuadPart = -static_cast<LONGLONG>((remainingUs - 350) * 10ULL); // 100ns units, relative
                    if (SetWaitableTimer(hWaitTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                        WaitForSingleObject(hWaitTimer, 50);
                    }
                }
                // Precision spin-yield for the final sub-millisecond window
                while (m_running) {
                    QueryPerformanceCounter(&qpcNow);
                    nowUs = qpcToUs(qpcNow.QuadPart);
                    if (nowUs >= targetTimestampUs) break;
                    YieldProcessor();
                }
            } else if (nowUs > targetTimestampUs + (2000000ULL / targetFPS)) {
                // If system stalled by >2 frames (e.g., UAC desktop switch), advance grid smoothly to current QPC
                uint64_t elapsedSinceOrigin = (nowUs > originUs) ? (nowUs - originUs) : 0;
                tickIndex = (elapsedSinceOrigin * targetFPS) / 1000000ULL;
                targetTimestampUs = originUs + (tickIndex * 1000000ULL) / targetFPS;
            }

            const uint64_t frameOutTimestamp = m_constantFrameRate ? targetTimestampUs : 0;
            tickIndex++;

            // =================================================================
            // BACKEND 1: DXGI Desktop Duplication
            // =================================================================
            if (m_activeBackend == CaptureBackend::DXGI_DesktopDuplication) {
                ComPtr<IDXGIResource> desktopResource;
                DXGI_OUTDUPL_FRAME_INFO frameInfo = {};

                // Non-blocking (0ms) poll after our precision frame pacer prevents 16ms+16.6ms = 30fps VFR drop on static screens!
                UINT acquireTimeoutMs = hasCapturedLiveDxgiFrame ? 0u : 8u;
                HRESULT hr = duplication ? duplication->AcquireNextFrame(acquireTimeoutMs, &frameInfo, &desktopResource) : DXGI_ERROR_ACCESS_LOST;

                if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                    if (lastDesktopTexture) {
                        ComPtr<ID3D11Texture2D> destTexture = GetRingBufferTexture(
                            m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                        if (destTexture) {
                            {
                                ContextLockGuard ctxGuard(m_multithread);
                                m_sharedD3D11Context->CopyResource(destTexture.Get(), lastDesktopTexture.Get());
                            }
                            PushFrameToRingBuffer(destTexture, keyframeInterval, m_lastFrameWasHdr, frameOutTimestamp);
                        }
                    }
                    continue;
                }

                if (FAILED(hr)) {
                    // Handle transient desktop loss (UAC prompt, fullscreen switch, resolution change, lock screen, driver reset)
                    spdlog::warn("DXGI Desktop Duplication interrupted (0x{:08X}), attempting recovery (attempt {})...",
                        static_cast<uint32_t>(hr), consecutiveDxgiRecoveries + 1);

                    duplication.Reset();
                    hasCapturedLiveDxgiFrame = false;
                    RefreshTargetMonitorGeometry();

                    // Emit a live GDI frame or cached frame during recovery so the recording never freezes!
                    ComPtr<ID3D11Texture2D> fallbackTex = GetRingBufferTexture(
                        m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                    if (fallbackTex) {
                        if (InitializeGDI() && CaptureGDIFrameIntoTexture(fallbackTex.Get())) {
                            if (lastDesktopTexture) {
                                ContextLockGuard ctxGuard(m_multithread);
                                m_sharedD3D11Context->CopyResource(lastDesktopTexture.Get(), fallbackTex.Get());
                            }
                            PushFrameToRingBuffer(fallbackTex, keyframeInterval, false, frameOutTimestamp);
                        } else if (lastDesktopTexture) {
                            {
                                ContextLockGuard ctxGuard(m_multithread);
                                m_sharedD3D11Context->CopyResource(fallbackTex.Get(), lastDesktopTexture.Get());
                            }
                            PushFrameToRingBuffer(fallbackTex, keyframeInterval, m_lastFrameWasHdr, frameOutTimestamp);
                        } else {
                            ReturnTexture(fallbackTex);
                        }
                    }

                    // Re-acquire IDXGIOutput in case a resolution or display mode change invalidated m_targetOutput
                    ReacquireTargetOutput();
                    HRESULT recoverHr = InitializeDesktopDuplication(&duplication);
                    if (SUCCEEDED(recoverHr) && duplication) {
                        spdlog::info("DXGI Desktop Duplication recovered successfully");
                        consecutiveDxgiRecoveries = 0;
                        continue;
                    }

                    consecutiveDxgiRecoveries++;
                    if (consecutiveDxgiRecoveries >= 8) {
                        spdlog::warn("DXGI Desktop Duplication failed to recover after {} attempts (last hr=0x{:08X}); switching to fallback backend",
                            consecutiveDxgiRecoveries, static_cast<uint32_t>(recoverHr));
                        if (InitializeWGC()) {
                            m_activeBackend = CaptureBackend::WindowsGraphicsCapture;
                            m_usingFallback = true;
                            spdlog::info("Switched active capture backend to Windows.Graphics.Capture (WGC)");
                            continue;
                        }
                        if (InitializeGDI()) {
                            m_activeBackend = CaptureBackend::GDI_BitBlt;
                            m_usingFallback = true;
                            spdlog::info("Switched active capture backend to Win32 GDI BitBlt");
                            continue;
                        }
                    }

                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    continue;
                }

                consecutiveDxgiRecoveries = 0;
                hasCapturedLiveDxgiFrame = true;

                ComPtr<ID3D11Texture2D> sourceTexture;
                hr = desktopResource.As(&sourceTexture);

                if (SUCCEEDED(hr) && sourceTexture) {
                    D3D11_TEXTURE2D_DESC srcDesc = {};
                    sourceTexture->GetDesc(&srcDesc);

                    ComPtr<ID3D11Texture2D> destTexture = GetRingBufferTexture(
                        m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                    if (destTexture) {
                        bool isHdrSource = (srcDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                                            srcDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
                        m_lastFrameWasHdr = isHdrSource;
                        if (CopyOrNormalizeTexture(sourceTexture.Get(), destTexture.Get())) {
                            if (lastDesktopTexture) {
                                ContextLockGuard ctxGuard(m_multithread);
                                m_sharedD3D11Context->CopyResource(lastDesktopTexture.Get(), destTexture.Get());
                            }
                            PushFrameToRingBuffer(destTexture, keyframeInterval, isHdrSource, frameOutTimestamp);
                        } else {
                            ReturnTexture(destTexture);
                        }
                    }
                }

                duplication->ReleaseFrame();
                continue;
            }

            // =================================================================
            // BACKEND 2: Windows.Graphics.Capture (WGC)
            // =================================================================
            if (m_activeBackend == CaptureBackend::WindowsGraphicsCapture) {
                if (!m_wgcFramePool || !m_wgcSession) {
                    if (!InitializeWGC()) {
                        spdlog::warn("WGC session lost; falling back to Win32 GDI BitBlt");
                        if (InitializeGDI()) {
                            m_activeBackend = CaptureBackend::GDI_BitBlt;
                            m_usingFallback = true;
                            continue;
                        }
                        break;
                    }
                }

                // Drain WGC pool to the latest presented frame so fast motion has zero 1-frame lag
                ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> wgcFrame;
                ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> newerFrame;
                HRESULT hr = m_wgcFramePool->TryGetNextFrame(&wgcFrame);
                if (SUCCEEDED(hr) && wgcFrame) {
                    while (SUCCEEDED(m_wgcFramePool->TryGetNextFrame(&newerFrame)) && newerFrame) {
                        ComPtr<ABI::Windows::Foundation::IClosable> oldClosable;
                        if (SUCCEEDED(wgcFrame.As(&oldClosable)) && oldClosable) oldClosable->Close();
                        wgcFrame = newerFrame;
                        newerFrame.Reset();
                    }
                }

                if (SUCCEEDED(hr) && wgcFrame) {
                    ABI::Windows::Graphics::SizeInt32 contentSize = {};
                    if (SUCCEEDED(wgcFrame->get_ContentSize(&contentSize)) &&
                        contentSize.Width > 0 && contentSize.Height > 0) {
                        if (contentSize.Width != m_wgcPoolSize.Width || contentSize.Height != m_wgcPoolSize.Height) {
                            m_wgcPoolSize = contentSize;
                            m_wgcFramePool->Recreate(
                                m_wgcDirect3DDevice.Get(),
                                ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                                2,
                                m_wgcPoolSize);
                        }
                    }

                    ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surface;
                    if (SUCCEEDED(wgcFrame->get_Surface(&surface)) && surface) {
                        ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> dxgiAccess;
                        if (SUCCEEDED(surface.As(&dxgiAccess)) && dxgiAccess) {
                            ComPtr<ID3D11Texture2D> sourceTexture;
                            if (SUCCEEDED(dxgiAccess->GetInterface(IID_PPV_ARGS(&sourceTexture))) && sourceTexture) {
                                ComPtr<ID3D11Texture2D> destTexture = GetRingBufferTexture(
                                    m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                                if (destTexture) {
                                    if (CopyOrNormalizeTexture(sourceTexture.Get(), destTexture.Get())) {
                                        if (lastDesktopTexture) {
                                            ContextLockGuard ctxGuard(m_multithread);
                                            m_sharedD3D11Context->CopyResource(lastDesktopTexture.Get(), destTexture.Get());
                                        }
                                        PushFrameToRingBuffer(destTexture, keyframeInterval, false, frameOutTimestamp);
                                    } else {
                                        ReturnTexture(destTexture);
                                    }
                                }
                            }
                        }
                    }

                    // Close the WGC frame immediately so the 2-buffer pool never stalls
                    ComPtr<ABI::Windows::Foundation::IClosable> closableFrame;
                    if (SUCCEEDED(wgcFrame.As(&closableFrame)) && closableFrame) {
                        closableFrame->Close();
                    }
                    continue;
                }

                // Static screen (no new DWM frame since last TryGetNextFrame): emit cached desktop texture
                if (lastDesktopTexture) {
                    ComPtr<ID3D11Texture2D> destTexture = GetRingBufferTexture(
                        m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                    if (destTexture) {
                        {
                            ContextLockGuard ctxGuard(m_multithread);
                            m_sharedD3D11Context->CopyResource(destTexture.Get(), lastDesktopTexture.Get());
                        }
                        PushFrameToRingBuffer(destTexture, keyframeInterval, false, frameOutTimestamp);
                    }
                }
                continue;
            }

            // =================================================================
            // BACKEND 3: Win32 GDI BitBlt (Universal Compatibility Fallback)
            // =================================================================
            if (m_activeBackend == CaptureBackend::GDI_BitBlt) {
                RefreshTargetMonitorGeometry();
                ComPtr<ID3D11Texture2D> destTexture = GetRingBufferTexture(
                    m_targetWidth, m_targetHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
                if (destTexture) {
                    if (CaptureGDIFrameIntoTexture(destTexture.Get())) {
                        if (lastDesktopTexture) {
                            ContextLockGuard ctxGuard(m_multithread);
                            m_sharedD3D11Context->CopyResource(lastDesktopTexture.Get(), destTexture.Get());
                        }
                        PushFrameToRingBuffer(destTexture, keyframeInterval, false, frameOutTimestamp);
                    } else if (lastDesktopTexture) {
                        {
                            ContextLockGuard ctxGuard(m_multithread);
                            m_sharedD3D11Context->CopyResource(destTexture.Get(), lastDesktopTexture.Get());
                        }
                        PushFrameToRingBuffer(destTexture, keyframeInterval, false, frameOutTimestamp);
                    } else {
                        ReturnTexture(destTexture);
                    }
                }
                continue;
            }
        }

        timeEndPeriod(1);
        if (hWaitTimer) {
            CloseHandle(hWaitTimer);
        }

        ShutdownWGC();
        ShutdownGDI();

        spdlog::info("Frame capture thread stopped. Backend: {}, Captured: {}, Dropped: {}",
            GetCaptureBackendName(m_activeBackend), m_frameCount.load(), m_droppedFrames.load());

        if (comInitialized) CoUninitialize();
    }

    // =========================================================================
    // DXGI Desktop Duplication Helpers
    // =========================================================================
    void ReacquireTargetOutput() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; ++j) {
                DXGI_OUTPUT_DESC desc = {};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    if ((!m_displayDeviceName.empty() && wcscmp(desc.DeviceName, m_displayDeviceName.c_str()) == 0) ||
                        (m_hMonitor && desc.Monitor == m_hMonitor)) {
                        m_targetOutput = output;
                        return;
                    }
                }
                output.Reset();
            }
            adapter.Reset();
        }

        // If the original display was disconnected, fall back to the first attached DXGI output
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            ComPtr<IDXGIOutput> output;
            if (SUCCEEDED(adapter->EnumOutputs(0, &output))) {
                DXGI_OUTPUT_DESC desc = {};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    spdlog::warn("Original display disconnected; falling back to primary DXGI output");
                    m_targetOutput = output;
                    m_hMonitor = desc.Monitor;
                    m_monitorX = desc.DesktopCoordinates.left;
                    m_monitorY = desc.DesktopCoordinates.top;
                    return;
                }
            }
            adapter.Reset();
        }
    }

    HRESULT InitializeDesktopDuplication(IDXGIOutputDuplication** duplication) {
        if (!duplication) return E_POINTER;
        *duplication = nullptr;

        if (!m_targetOutput) {
            ReacquireTargetOutput();
        }
        if (!m_targetOutput) return DXGI_ERROR_NOT_FOUND;

        ComPtr<IDXGIOutput1> output1;
        HRESULT hr = m_targetOutput.As(&output1);
        if (FAILED(hr)) return hr;

        return output1->DuplicateOutput(m_sharedD3D11Device.Get(), duplication);
    }

    // =========================================================================
    // Windows.Graphics.Capture (WGC) Helpers (Pure COM/WinRT ABI)
    // =========================================================================
    bool InitializeWGC() {
        ShutdownWGC();

        if (!m_sharedD3D11Device || !m_hMonitor) {
            return false;
        }

        // Ensure WinRT is initialized on this thread
        HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
        (void)hrRo; // S_OK, S_FALSE, or RPC_E_CHANGED_MODE are all acceptable

        // 1. Check GraphicsCaptureSession::IsSupported()
        HSTRING hstrSessionClass = nullptr;
        HSTRING_HEADER sessionHeader = {};
        const wchar_t* kSessionClass = L"Windows.Graphics.Capture.GraphicsCaptureSession";
        HRESULT hr = WindowsCreateStringReference(
            kSessionClass,
            static_cast<UINT32>(wcslen(kSessionClass)),
            &sessionHeader,
            &hstrSessionClass);
        if (FAILED(hr)) return false;

        ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics> sessionStatics;
        hr = RoGetActivationFactory(hstrSessionClass, IID_PPV_ARGS(&sessionStatics));
        if (FAILED(hr) || !sessionStatics) {
            return false;
        }

        boolean isSupported = false;
        if (FAILED(sessionStatics->IsSupported(&isSupported)) || !isSupported) {
            spdlog::warn("WGC GraphicsCaptureSession::IsSupported() returned false");
            return false;
        }

        // 2. Create IGraphicsCaptureItem for HMONITOR via IGraphicsCaptureItemInterop
        HSTRING hstrItemClass = nullptr;
        HSTRING_HEADER itemHeader = {};
        const wchar_t* kItemClass = L"Windows.Graphics.Capture.GraphicsCaptureItem";
        hr = WindowsCreateStringReference(
            kItemClass,
            static_cast<UINT32>(wcslen(kItemClass)),
            &itemHeader,
            &hstrItemClass);
        if (FAILED(hr)) return false;

        ComPtr<IGraphicsCaptureItemInterop> itemInterop;
        hr = RoGetActivationFactory(hstrItemClass, IID_PPV_ARGS(&itemInterop));
        if (FAILED(hr) || !itemInterop) {
            return false;
        }

        hr = itemInterop->CreateForMonitor(
            m_hMonitor,
            __uuidof(ABI::Windows::Graphics::Capture::IGraphicsCaptureItem),
            reinterpret_cast<void**>(m_wgcItem.GetAddressOf()));
        if (FAILED(hr) || !m_wgcItem) {
            spdlog::warn("WGC CreateForMonitor failed: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        hr = m_wgcItem->get_Size(&m_wgcPoolSize);
        if (FAILED(hr) || m_wgcPoolSize.Width <= 0 || m_wgcPoolSize.Height <= 0) {
            m_wgcPoolSize.Width = static_cast<INT32>(m_targetWidth);
            m_wgcPoolSize.Height = static_cast<INT32>(m_targetHeight);
        }

        // 3. Wrap ID3D11Device into WinRT IDirect3DDevice
        ComPtr<IDXGIDevice> dxgiDevice;
        hr = m_sharedD3D11Device.As(&dxgiDevice);
        if (FAILED(hr) || !dxgiDevice) {
            ShutdownWGC();
            return false;
        }

        ComPtr<IInspectable> inspectableDevice;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), &inspectableDevice);
        if (FAILED(hr) || !inspectableDevice) {
            ShutdownWGC();
            return false;
        }

        hr = inspectableDevice.As(&m_wgcDirect3DDevice);
        if (FAILED(hr) || !m_wgcDirect3DDevice) {
            ShutdownWGC();
            return false;
        }

        // 4. Create FreeThreaded Direct3D11CaptureFramePool
        HSTRING hstrPoolClass = nullptr;
        HSTRING_HEADER poolHeader = {};
        const wchar_t* kPoolClass = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
        hr = WindowsCreateStringReference(
            kPoolClass,
            static_cast<UINT32>(wcslen(kPoolClass)),
            &poolHeader,
            &hstrPoolClass);
        if (FAILED(hr)) {
            ShutdownWGC();
            return false;
        }

        ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics2;
        hr = RoGetActivationFactory(hstrPoolClass, IID_PPV_ARGS(&poolStatics2));
        if (FAILED(hr) || !poolStatics2) {
            ShutdownWGC();
            return false;
        }

        hr = poolStatics2->CreateFreeThreaded(
            m_wgcDirect3DDevice.Get(),
            ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
            2,
            m_wgcPoolSize,
            &m_wgcFramePool);
        if (FAILED(hr) || !m_wgcFramePool) {
            spdlog::warn("WGC CreateFreeThreaded failed: 0x{:08X}", static_cast<uint32_t>(hr));
            ShutdownWGC();
            return false;
        }

        // 5. Create and start GraphicsCaptureSession
        hr = m_wgcFramePool->CreateCaptureSession(m_wgcItem.Get(), &m_wgcSession);
        if (FAILED(hr) || !m_wgcSession) {
            spdlog::warn("WGC CreateCaptureSession failed: 0x{:08X}", static_cast<uint32_t>(hr));
            ShutdownWGC();
            return false;
        }

        // Disable OS cursor in WGC frame because MouseCapture draws cursor + highlight + click effects
        ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2> session2;
        if (SUCCEEDED(m_wgcSession.As(&session2)) && session2) {
            session2->put_IsCursorCaptureEnabled(false);
        }

        // Disable yellow WGC capture border on Windows 11 21H2+ for true edge-to-edge WYSIWYG capture
        ComPtr<IGraphicsCaptureSession3Win11> session3;
        if (SUCCEEDED(m_wgcSession.As(&session3)) && session3) {
            session3->put_IsBorderRequired(false);
        }

        hr = m_wgcSession->StartCapture();
        if (FAILED(hr)) {
            spdlog::warn("WGC StartCapture failed: 0x{:08X}", static_cast<uint32_t>(hr));
            ShutdownWGC();
            return false;
        }

        return true;
    }

    void ShutdownWGC() {
        if (m_wgcSession) {
            ComPtr<ABI::Windows::Foundation::IClosable> closable;
            if (SUCCEEDED(m_wgcSession.As(&closable)) && closable) {
                closable->Close();
            }
            m_wgcSession.Reset();
        }
        if (m_wgcFramePool) {
            ComPtr<ABI::Windows::Foundation::IClosable> closable;
            if (SUCCEEDED(m_wgcFramePool.As(&closable)) && closable) {
                closable->Close();
            }
            m_wgcFramePool.Reset();
        }
        m_wgcItem.Reset();
        m_wgcDirect3DDevice.Reset();
    }

    // =========================================================================
    // Win32 GDI BitBlt Capture Fallback Helpers
    // =========================================================================
    void RefreshTargetMonitorGeometry() {
        if (!m_displayDeviceName.empty()) {
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(m_displayDeviceName.c_str(), ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
                m_monitorX = dm.dmPosition.x;
                m_monitorY = dm.dmPosition.y;
                m_liveMonitorWidth = dm.dmPelsWidth;
                m_liveMonitorHeight = dm.dmPelsHeight;
                return;
            }
        }
        if (m_hMonitor) {
            MONITORINFO mi = {};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(m_hMonitor, &mi)) {
                m_monitorX = mi.rcMonitor.left;
                m_monitorY = mi.rcMonitor.top;
                m_liveMonitorWidth = static_cast<uint32_t>( std::max(1L, mi.rcMonitor.right - mi.rcMonitor.left));
                m_liveMonitorHeight = static_cast<uint32_t>(std::max(1L, mi.rcMonitor.bottom - mi.rcMonitor.top));
                return;
            }
        }
        // Fallback to primary screen if monitor was disconnected
        int cx = GetSystemMetrics(SM_CXSCREEN);
        int cy = GetSystemMetrics(SM_CYSCREEN);
        m_monitorX = 0;
        m_monitorY = 0;
        m_liveMonitorWidth = (cx > 0) ? static_cast<uint32_t>(cx) : m_targetWidth;
        m_liveMonitorHeight = (cy > 0) ? static_cast<uint32_t>(cy) : m_targetHeight;
    }

    bool InitializeGDI() {
        if (m_gdiDcScreen && m_gdiDcMem && m_gdiBitmap && m_gdiBits &&
            m_gdiWidth == m_targetWidth && m_gdiHeight == m_targetHeight) {
            return true;
        }

        ShutdownGDI();
        RefreshTargetMonitorGeometry();

        m_gdiDcScreen = GetDC(nullptr);
        if (!m_gdiDcScreen) return false;

        m_gdiDcMem = CreateCompatibleDC(m_gdiDcScreen);
        if (!m_gdiDcMem) {
            ShutdownGDI();
            return false;
        }

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(m_targetWidth);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(m_targetHeight); // Top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        m_gdiBitmap = CreateDIBSection(m_gdiDcMem, &bmi, DIB_RGB_COLORS, &m_gdiBits, nullptr, 0);
        if (!m_gdiBitmap || !m_gdiBits) {
            ShutdownGDI();
            return false;
        }

        m_gdiOldObj = SelectObject(m_gdiDcMem, m_gdiBitmap);
        SetStretchBltMode(m_gdiDcMem, HALFTONE);
        m_gdiWidth = m_targetWidth;
        m_gdiHeight = m_targetHeight;
        return true;
    }

    bool CaptureGDIFrameIntoTexture(ID3D11Texture2D* destTexture) {
        if (!destTexture) return false;
        if (!InitializeGDI()) return false;

        BOOL ok = FALSE;
        uint32_t srcW = (m_liveMonitorWidth > 0) ? m_liveMonitorWidth : m_targetWidth;
        uint32_t srcH = (m_liveMonitorHeight > 0) ? m_liveMonitorHeight : m_targetHeight;

        if (srcW == m_targetWidth && srcH == m_targetHeight) {
            ok = BitBlt(
                m_gdiDcMem, 0, 0,
                static_cast<int>(m_targetWidth), static_cast<int>(m_targetHeight),
                m_gdiDcScreen, m_monitorX, m_monitorY,
                SRCCOPY | CAPTUREBLT);
        } else {
            ok = StretchBlt(
                m_gdiDcMem, 0, 0,
                static_cast<int>(m_targetWidth), static_cast<int>(m_targetHeight),
                m_gdiDcScreen, m_monitorX, m_monitorY,
                static_cast<int>(srcW), static_cast<int>(srcH),
                SRCCOPY | CAPTUREBLT);
        }

        if (!ok) {
            // Re-acquire screen DC in case desktop changed
            ShutdownGDI();
            if (!InitializeGDI()) return false;
            ok = BitBlt(
                m_gdiDcMem, 0, 0,
                static_cast<int>(m_targetWidth), static_cast<int>(m_targetHeight),
                m_gdiDcScreen, m_monitorX, m_monitorY,
                SRCCOPY);
            if (!ok) return false;
        }

        GdiFlush();

        // Ensure opaque alpha channel (0xFF000000) across 64-bit pairs of BGRA pixels
        uint64_t* pixelPairs = static_cast<uint64_t*>(m_gdiBits);
        const size_t pairCount = (static_cast<size_t>(m_targetWidth) * m_targetHeight) / 2;
        for (size_t i = 0; i < pairCount; ++i) {
            pixelPairs[i] |= 0xFF000000FF000000ULL;
        }

        ContextLockGuard ctxGuard(m_multithread);
        m_sharedD3D11Context->UpdateSubresource(
            destTexture, 0, nullptr, m_gdiBits, m_targetWidth * 4, 0);
        return true;
    }

    void ShutdownGDI() {
        if (m_gdiDcMem) {
            if (m_gdiOldObj) {
                SelectObject(m_gdiDcMem, m_gdiOldObj);
                m_gdiOldObj = nullptr;
            }
            DeleteDC(m_gdiDcMem);
            m_gdiDcMem = nullptr;
        }
        if (m_gdiBitmap) {
            DeleteObject(m_gdiBitmap);
            m_gdiBitmap = nullptr;
        }
        if (m_gdiDcScreen) {
            ReleaseDC(nullptr, m_gdiDcScreen);
            m_gdiDcScreen = nullptr;
        }
        m_gdiBits = nullptr;
        m_gdiWidth = 0;
        m_gdiHeight = 0;
    }

    // =========================================================================
    // GPU Format Normalizer & Resolution Scaler (HDR / 10-bit / Dynamic Resize)
    // =========================================================================
    __declspec(align(16))
    struct BlitParamsCB {
        uint32_t isLinearScRGB;
        uint32_t isExact1to1;
        float invSdrWhiteScale;
        float padding;
    };

    bool EnsureBlitPipeline() {
        if (m_blitVS && m_blitPS && m_blitSampler && m_blitParamsCB) return true;

        static const char* kBlitHLSL = R"(
Texture2D srcTex : register(t0);
SamplerState samLinear : register(s0);

cbuffer BlitParams : register(b0) {
    uint isLinearScRGB;
    uint isExact1to1;
    float invSdrWhiteScale;
    float padding;
};

struct VS_OUT {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VS_OUT VSMain(uint id : SV_VertexID) {
    VS_OUT o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

float3 LinearToSRGB(float3 lin) {
    lin = max(lin, 0.0f);
    float3 lo = lin * 12.92f;
    float3 hi = 1.055f * pow(lin, 1.0f / 2.4f) - 0.055f;
    return float3(
        (lin.r <= 0.0031308f) ? lo.r : hi.r,
        (lin.g <= 0.0031308f) ? lo.g : hi.g,
        (lin.b <= 0.0031308f) ? lo.b : hi.b
    );
}

float4 PSMain(VS_OUT i) : SV_TARGET {
    // Use exact 1:1 integer texel fetch when dimensions match so text/UI never gets bilinear blur
    float4 c = (isExact1to1 != 0)
        ? srcTex.Load(int3(int2(i.pos.xy), 0))
        : srcTex.Sample(samLinear, i.uv);

    if (isLinearScRGB != 0) {
        // Normalize Windows scRGB linear light by the monitor's calibrated SDR white level
        float3 lin = max(c.rgb * invSdrWhiteScale, 0.0f);
        // Preserve 1:1 SDR colors below knee (0.85), smoothly roll off HDR highlights (>0.85) into [0.85, 1.0]
        const float knee = 0.85f;
        float peak = max(lin.r, max(lin.g, lin.b));
        if (peak > knee) {
            float excess = peak - knee;
            float compressedPeak = knee + (1.0f - knee) * (excess / (excess + (1.0f - knee)));
            lin *= (compressedPeak / peak);
        }
        c.rgb = LinearToSRGB(saturate(lin));
    }
    return float4(saturate(c.rgb), 1.0f);
}
)";

        ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        if (FAILED(D3DCompile(kBlitHLSL, strlen(kBlitHLSL), "BlitVS", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, &errBlob))) {
            return false;
        }
        if (FAILED(D3DCompile(kBlitHLSL, strlen(kBlitHLSL), "BlitPS", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, &errBlob))) {
            return false;
        }

        if (FAILED(m_sharedD3D11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_blitVS))) {
            return false;
        }
        if (FAILED(m_sharedD3D11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_blitPS))) {
            return false;
        }

        D3D11_SAMPLER_DESC sampDesc = {};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        if (FAILED(m_sharedD3D11Device->CreateSamplerState(&sampDesc, &m_blitSampler))) {
            return false;
        }

        D3D11_BUFFER_DESC cbDesc = {};
        cbDesc.ByteWidth = sizeof(BlitParamsCB);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_sharedD3D11Device->CreateBuffer(&cbDesc, nullptr, &m_blitParamsCB))) {
            return false;
        }

        return true;
    }

    bool BlitTextureOnGPU(ID3D11Texture2D* sourceTexture, const D3D11_TEXTURE2D_DESC& srcDesc,
                          ID3D11Texture2D* destTexture, const D3D11_TEXTURE2D_DESC& dstDesc) {
        if (!EnsureBlitPipeline()) return false;

        ComPtr<ID3D11Texture2D> srvSource = sourceTexture;
        if (!(srcDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            if (!m_blitInputCopy || m_blitInputWidth != srcDesc.Width ||
                m_blitInputHeight != srcDesc.Height || m_blitInputFormat != srcDesc.Format) {
                m_blitInputCopy.Reset();
                D3D11_TEXTURE2D_DESC copyDesc = srcDesc;
                copyDesc.Usage = D3D11_USAGE_DEFAULT;
                copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                copyDesc.CPUAccessFlags = 0;
                copyDesc.MiscFlags = 0;
                if (FAILED(m_sharedD3D11Device->CreateTexture2D(&copyDesc, nullptr, &m_blitInputCopy))) {
                    return false;
                }
                m_blitInputWidth = srcDesc.Width;
                m_blitInputHeight = srcDesc.Height;
                m_blitInputFormat = srcDesc.Format;
            }
            m_sharedD3D11Context->CopyResource(m_blitInputCopy.Get(), sourceTexture);
            srvSource = m_blitInputCopy;
        }

        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(m_sharedD3D11Device->CreateShaderResourceView(srvSource.Get(), nullptr, &srv))) {
            return false;
        }

        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(m_sharedD3D11Device->CreateRenderTargetView(destTexture, nullptr, &rtv))) {
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mappedCB = {};
        if (SUCCEEDED(m_sharedD3D11Context->Map(m_blitParamsCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCB))) {
            BlitParamsCB* cb = static_cast<BlitParamsCB*>(mappedCB.pData);
            cb->isLinearScRGB = (srcDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 1u : 0u;
            cb->isExact1to1 = (srcDesc.Width == dstDesc.Width && srcDesc.Height == dstDesc.Height) ? 1u : 0u;
            cb->invSdrWhiteScale = (m_sdrWhiteScale > 0.1f) ? (1.0f / m_sdrWhiteScale) : 1.0f;
            cb->padding = 0.0f;
            m_sharedD3D11Context->Unmap(m_blitParamsCB.Get(), 0);
        }

        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(dstDesc.Width);
        vp.Height = static_cast<float>(dstDesc.Height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;

        m_sharedD3D11Context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        m_sharedD3D11Context->RSSetViewports(1, &vp);
        m_sharedD3D11Context->VSSetShader(m_blitVS.Get(), nullptr, 0);
        m_sharedD3D11Context->PSSetShader(m_blitPS.Get(), nullptr, 0);
        m_sharedD3D11Context->PSSetConstantBuffers(0, 1, m_blitParamsCB.GetAddressOf());
        m_sharedD3D11Context->PSSetShaderResources(0, 1, srv.GetAddressOf());
        m_sharedD3D11Context->PSSetSamplers(0, 1, m_blitSampler.GetAddressOf());
        m_sharedD3D11Context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        m_sharedD3D11Context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        m_sharedD3D11Context->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrv[1] = { nullptr };
        ID3D11RenderTargetView* nullRtv[1] = { nullptr };
        m_sharedD3D11Context->PSSetShaderResources(0, 1, nullSrv);
        m_sharedD3D11Context->OMSetRenderTargets(1, nullRtv, nullptr);
        return true;
    }

    void ShutdownBlitResources() {
        m_blitInputCopy.Reset();
        m_blitParamsCB.Reset();
        m_blitVS.Reset();
        m_blitPS.Reset();
        m_blitSampler.Reset();
    }

    ComPtr<ID3D11Texture2D> CreateRingBufferTexture(uint32_t width, uint32_t height, DXGI_FORMAT format) {
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;

        HRESULT hr = m_sharedD3D11Device->CreateTexture2D(&desc, nullptr, &texture);
        if (FAILED(hr)) {
            spdlog::error("Failed to create ring buffer texture ({}x{}): 0x{:08X}",
                width, height, static_cast<uint32_t>(hr));
            return nullptr;
        }
        return texture;
    }

    ComPtr<ID3D11Texture2D> GetRingBufferTexture(uint32_t width, uint32_t height, DXGI_FORMAT format) {
        std::lock_guard<std::mutex> lock(m_texturePoolMutex);
        while (!m_texturePool.empty()) {
            auto texture = m_texturePool.front();
            m_texturePool.pop();

            if (texture) {
                D3D11_TEXTURE2D_DESC desc = {};
                texture->GetDesc(&desc);
                if (desc.Width == width && desc.Height == height && desc.Format == format) {
                    return texture;
                }
            }
        }
        return CreateRingBufferTexture(width, height, format);
    }

    ExtendedGPUInfo m_gpuInfo;
    ComPtr<ID3D11Device> m_sharedD3D11Device;
    ComPtr<ID3D11DeviceContext> m_sharedD3D11Context;
    ComPtr<ID3D10Multithread> m_multithread;
    ComPtr<IDXGIOutput> m_targetOutput;

    bool m_needsStaging;
    std::atomic<bool> m_running;
    std::thread m_captureThread;

    uint32_t m_targetFPS;
    uint32_t m_ringBufferSize;
    std::queue<CapturedFrame> m_ringBuffer;
    std::mutex m_bufferMutex;
    std::condition_variable m_frameAvailable;

    std::queue<ComPtr<ID3D11Texture2D>> m_texturePool;
    std::mutex m_texturePoolMutex;

    std::atomic<uint64_t> m_frameCount;
    std::atomic<uint64_t> m_droppedFrames;

    bool m_showCursor = true;
    bool m_constantFrameRate = true;
    bool m_lastFrameWasHdr = false;
    float m_sdrWhiteScale = 1.0f;

    // Multi-backend selection and synchronous startup state
    CaptureBackend m_requestedBackend;
    CaptureBackend m_activeBackend;
    bool m_usingFallback;
    std::mutex m_initMutex;
    std::condition_variable m_initCv;
    bool m_initCompleted;
    bool m_initSucceeded;

    // Target monitor geometry
    uint32_t m_targetWidth;
    uint32_t m_targetHeight;
    uint32_t m_liveMonitorWidth = 0;
    uint32_t m_liveMonitorHeight = 0;
    int32_t m_monitorX;
    int32_t m_monitorY;
    HMONITOR m_hMonitor;
    std::wstring m_displayDeviceName;

    // Windows.Graphics.Capture (WGC) state
    ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> m_wgcDirect3DDevice;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> m_wgcItem;
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool> m_wgcFramePool;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession> m_wgcSession;
    ABI::Windows::Graphics::SizeInt32 m_wgcPoolSize = { 0, 0 };

    // Win32 GDI BitBlt fallback state
    HDC m_gdiDcScreen;
    HDC m_gdiDcMem;
    HBITMAP m_gdiBitmap;
    HGDIOBJ m_gdiOldObj;
    void* m_gdiBits;
    uint32_t m_gdiWidth;
    uint32_t m_gdiHeight;

    // GPU format normalization & scaling shader state
    ComPtr<ID3D11VertexShader> m_blitVS;
    ComPtr<ID3D11PixelShader> m_blitPS;
    ComPtr<ID3D11SamplerState> m_blitSampler;
    ComPtr<ID3D11Buffer> m_blitParamsCB;
    ComPtr<ID3D11Texture2D> m_blitInputCopy;
    uint32_t m_blitInputWidth = 0;
    uint32_t m_blitInputHeight = 0;
    DXGI_FORMAT m_blitInputFormat = DXGI_FORMAT_UNKNOWN;
};