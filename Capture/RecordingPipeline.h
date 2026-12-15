#pragma once
#include "RecordingEngine.h"
#include "GPUDetector.h"
#include "VirtualDisplayManager.h"
#include "FrameCapture.h"
#include "usbcapture.h"
#include "camera.h"
#include "USBAudioCapture.h"
#include "AudioCapture.h"
#include "HardwareEncoder.h"
#include "DiskWriter.h"
#include "Mouse.h"
#include <d3d11_4.h>
#include <d3d10.h> 
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#include <fstream>
#include <filesystem>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <vector>
#include <memory>

extern std::string GetUserDataFolderPath();

class RecordingPipeline : public IRecordingEngine {
public:
    RecordingPipeline() : m_recording(false), m_droppedFrames(0), m_systemMemory(0),
        m_isSameAdapter(true), m_isUSBCapture(false), m_recordingStartTime(0), m_firstVideoTimestamp(0) {
    }

    ~RecordingPipeline() {
        Shutdown();
    }

    bool Initialize() override {
        SetupLogging();
        spdlog::info("Initializing Recording Engine");

        m_gpuDetector = std::make_unique<GPUDetector>();
        m_displayManager = std::make_unique<VirtualDisplayManager>();

        if (!m_displayManager->Initialize()) {
            spdlog::warn("Virtual display driver not installed");
        }

        m_systemMemory = m_gpuDetector->GetSystemMemory();
        return true;
    }

    void Shutdown() override {
        StopRecording();

        m_frameCapture.reset();
        m_usbCapture.reset();
        m_cameraCapture.reset();
        m_usbAudioCapture.reset();
        m_audioCapture.reset();
        m_micCapture.reset();
        m_encoder.reset();
        m_diskWriter.reset();

        m_sharedD3D11Context.Reset();
        m_sharedD3D11Device.Reset();
        m_d3d12Device.Reset();

        m_captureD3D11Device.Reset();
        m_captureD3D11Context.Reset();
        m_crossAdapterEncodeTexture.Reset();
        m_captureStagingTexture.Reset();
    }

    bool StartRecording(const RecordingSettings& settings) override {
        if (m_recording) StopRecording();

        m_settings = settings;
        m_droppedFrames = 0;

        m_isUSBCapture = (settings.usbDeviceIndex >= 0);
        m_isCameraCapture = (!settings.cameraUrl.empty());

        if (m_isCameraCapture) {
            spdlog::info("=== CAMERA CAPTURE MODE SELECTED ===");
            return StartCameraRecording(settings);
        }
        else if (m_isUSBCapture) {
            spdlog::info("=== USB CAPTURE MODE SELECTED ===");
            return StartUSBRecording(settings);
        }
        else {
            spdlog::info("=== DISPLAY CAPTURE MODE SELECTED ===");
            return StartDisplayRecording(settings);
        }
    }

    void StopRecording() override {
        if (!m_recording) return;

        spdlog::info("Stopping recording...");

        // FIX: Set flag first to stop all loops
        m_recording = false;

        // FIX: Stop audio capture IMMEDIATELY to prevent more audio being queued
        // This must happen BEFORE waiting for threads
        spdlog::info("Stopping audio capture immediately...");
        if (m_audioCapture) m_audioCapture->StopCapture();
        if (m_micCapture) m_micCapture->StopCapture();
        if (m_usbAudioCapture) m_usbAudioCapture->Stop();

        // FIX: Wait for threads BEFORE stopping video captures
        spdlog::info("Waiting for processing thread...");
        if (m_processThread.joinable()) m_processThread.join();

        spdlog::info("Waiting for sync thread...");
        if (m_syncThread.joinable()) m_syncThread.join();

        spdlog::info("Waiting for audio thread...");
        if (m_audioThread.joinable()) m_audioThread.join();

        spdlog::info("Waiting for microphone thread...");
        if (m_micThread.joinable()) m_micThread.join();

        spdlog::info("Waiting for USB audio thread...");
        if (m_usbAudioThread.joinable()) m_usbAudioThread.join();

        // Now stop video captures
        spdlog::info("Stopping video captures...");
        if (m_frameCapture) m_frameCapture->StopCapture();
        if (m_usbCapture) m_usbCapture->Stop();
        if (m_cameraCapture) m_cameraCapture->Stop();

        // Flush Encoder to ensure final frames are saved
        spdlog::info("Flushing encoder...");
        if (m_encoder && m_diskWriter) {
            std::vector<EncodedPacket> finalPackets;
            m_encoder->Flush(finalPackets);
            const int64_t stepUs = static_cast<int64_t>(1000000ULL / std::max(1u, m_settings.fps));
            for (auto& packet : finalPackets) {
                WriteTask task;
                task.pkt = std::move(packet.pkt);
                int64_t lastPts = m_lastEncodedVideoPts.load();
                int64_t validPts = packet.pts;
                if (validPts == AV_NOPTS_VALUE || validPts <= 0 ||
                    (lastPts > 0 && std::llabs(validPts - lastPts) > 10000000LL)) {
                    validPts = (lastPts > 0) ? (lastPts + stepUs) : 0;
                }
                m_lastEncodedVideoPts.store(validPts);
                task.timestamp = static_cast<uint64_t>(validPts);
                task.isVideo = true;
                task.pts = validPts;
                task.keyframe = packet.keyframe;
                m_diskWriter->QueueWriteTask(std::move(task));
            }
        }

        spdlog::info("Stopping disk writer...");
        std::string remuxedMp4;
        if (m_diskWriter) {
            m_diskWriter->StopWriter();
            remuxedMp4 = m_diskWriter->GetRemuxedMp4Path();
            if (!remuxedMp4.empty()) {
                m_lastRemuxedMp4Path = remuxedMp4;
            }
        }
        if (m_mouseCapture) {
            m_mouseCapture->Shutdown();
            m_mouseCapture.reset();
        }
        m_crossAdapterEncodeTexture.Reset();
        m_captureStagingTexture.Reset();

        // Reset sync variables for next recording
        m_recordingStartTime = 0;
        m_firstVideoTimestamp = 0;

        spdlog::info("Recording stopped");
        if (m_statusCallback) {
            if (!remuxedMp4.empty()) {
                std::string mp4Name = std::filesystem::path(remuxedMp4).filename().string();
                m_statusCallback("Saved & lossless-remuxed: " + mp4Name);
            } else {
                m_statusCallback("Recording stopped");
            }
        }
    }

    bool IsRecording() const override { return m_recording; }

    PerformanceMetrics GetMetrics() const override {
        PerformanceMetrics metrics = {};
        metrics.droppedFrames = m_droppedFrames.load();
        if (m_frameCapture) {
            metrics.droppedFrames += static_cast<uint32_t>(m_frameCapture->GetDroppedFrames());
            metrics.activeCaptureBackend = m_frameCapture->GetActiveBackendName();
            metrics.usingFallbackCapture = m_frameCapture->IsUsingFallback();
        } else if (m_isUSBCapture) {
            metrics.activeCaptureBackend = m_usbCapture
                ? ("USB3 Media Foundation [" + m_usbCapture->GetFormatName() + "]")
                : "USB3 Media Foundation";
        } else if (m_isCameraCapture) {
            metrics.activeCaptureBackend = "FFmpeg Network/Camera Stream";
        }
        if (m_encoder) {
            metrics.encodedFrames = static_cast<uint32_t>(m_encoder->GetEncodedFrames());
            metrics.activeEncoderName = m_encoder->GetEncoderName();
            metrics.activePixelFormat = m_encoder->GetPixelFormatDescription();
            metrics.activeColorRange = (m_encoder->GetColorRange() == AVCOL_RANGE_JPEG) ? "Full (0-255, Rec.709)" : "Limited (16-235, Rec.709)";
            metrics.usingFallbackEncoder = m_encoder->IsUsingFallback();
        }
        if (m_diskWriter) {
            metrics.totalBytesWritten = m_diskWriter->GetBytesWritten();
            metrics.activeAudioTracks = m_diskWriter->GetAudioTrackCount();
        }
        metrics.lastRemuxedMp4Path = m_lastRemuxedMp4Path;
        uint64_t startUs = m_recordingStartTime.load();
        if (m_recording && startUs > 0) {
            uint64_t nowUs = GetCurrentTimestampUs();
            if (nowUs > startUs) {
                double elapsedSec = static_cast<double>(nowUs - startUs) / 1000000.0;
                if (elapsedSec > 0.1) {
                    if (m_frameCapture) {
                        metrics.captureFPS = static_cast<double>(m_frameCapture->GetFrameCount()) / elapsedSec;
                    } else if (m_usbCapture) {
                        metrics.captureFPS = static_cast<double>(m_usbCapture->GetFrameCount()) / elapsedSec;
                    }
                    metrics.encodeFPS = static_cast<double>(metrics.encodedFrames) / elapsedSec;
                    metrics.writeSpeedMBs = (static_cast<double>(metrics.totalBytesWritten) / (1024.0 * 1024.0)) / elapsedSec;
                }
            }
        }
        return metrics;
    }

    void UpdateSettings(const RecordingSettings& settings) override {
        m_settings = settings;
    }

    std::vector<ExtendedGPUInfo> GetAvailableGPUs() const override {
        if (!m_gpuDetector) return {};
        return m_gpuDetector->DetectGPUs();
    }

    void SetStatusCallback(std::function<void(const std::string&)> callback) override { m_statusCallback = callback; }
    void SetErrorCallback(std::function<void(const std::string&)> callback) override { m_errorCallback = callback; }

    void SetPreviewEnabled(bool enabled) override {
        m_previewEnabled.store(enabled);
        if (m_usbCapture) {
            m_usbCapture->SetPreviewCaptureEnabled(enabled);
        }
    }

    bool GetLatestPreviewFrame(std::vector<uint8_t>& outBgra, uint32_t& outWidth, uint32_t& outHeight, uint64_t& outSequence) override {
        if (m_recording && m_isUSBCapture && m_usbCapture) {
            return m_usbCapture->GetLatestPreviewBGRA(outBgra, outWidth, outHeight, outSequence);
        }
        return false;
    }

    bool CaptureScreenshot(const std::string& outputPath) override {
        spdlog::info("Capturing screenshot to: {}", outputPath);

        if (m_recording) {
            std::unique_lock<std::mutex> lock(m_screenshotMutex);
            m_screenshotRequested = true;
            m_screenshotPath = outputPath;

            // Wait for screenshot to be taken (timeout after 1s) using a condition variable
            bool success = m_screenshotCv.wait_for(lock, std::chrono::seconds(1), [this] {
                return !m_screenshotRequested;
                });

            if (!success) {
                spdlog::error("Screenshot timeout");
                m_screenshotRequested = false;
                return false;
            }
            return true;
        }
        else {
            // Not recording, need to temporarily start capture
            return CaptureSingleFrame(outputPath);
        }
    }

private:
    bool m_screenshotRequested = false;
    std::mutex m_screenshotMutex;
    std::condition_variable m_screenshotCv;
    std::string m_screenshotPath;

    static bool CreateCompatibleD3D11Device(IDXGIAdapter* preferredAdapter,
        ComPtr<ID3D11Device>& outDevice, ComPtr<ID3D11DeviceContext>& outContext) {
        outDevice.Reset();
        outContext.Reset();

        const D3D_FEATURE_LEVEL featureLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };

        auto enableMultithread = [](ComPtr<ID3D11Device>& dev) {
            ComPtr<ID3D10Multithread> mt;
            if (dev && SUCCEEDED(dev.As(&mt))) {
                mt->SetMultithreadProtected(TRUE);
            }
        };

        HRESULT hr = E_FAIL;

        if (preferredAdapter) {
            // Try with VIDEO_SUPPORT first
            hr = D3D11CreateDevice(
                preferredAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                featureLevels, _countof(featureLevels), D3D11_SDK_VERSION,
                &outDevice, nullptr, &outContext);
            if (SUCCEEDED(hr) && outDevice) {
                enableMultithread(outDevice);
                return true;
            }

            // Retry without VIDEO_SUPPORT (required for older drivers & Basic Render Driver)
            hr = D3D11CreateDevice(
                preferredAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                featureLevels, _countof(featureLevels), D3D11_SDK_VERSION,
                &outDevice, nullptr, &outContext);
            if (SUCCEEDED(hr) && outDevice) {
                spdlog::info("Created D3D11 device on selected adapter without VIDEO_SUPPORT flag");
                enableMultithread(outDevice);
                return true;
            }
        }

        // Fallback 1: Default Hardware Adapter
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            featureLevels, _countof(featureLevels), D3D11_SDK_VERSION,
            &outDevice, nullptr, &outContext);
        if (SUCCEEDED(hr) && outDevice) {
            spdlog::warn("Created D3D11 device using default D3D_DRIVER_TYPE_HARDWARE fallback");
            enableMultithread(outDevice);
            return true;
        }

        // Fallback 2: Windows Advanced Rasterization Platform (WARP) for headless / VM / Basic Render Driver systems
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            featureLevels, _countof(featureLevels), D3D11_SDK_VERSION,
            &outDevice, nullptr, &outContext);
        if (SUCCEEDED(hr) && outDevice) {
            spdlog::warn("Created D3D11 device using D3D_DRIVER_TYPE_WARP software fallback");
            enableMultithread(outDevice);
            return true;
        }

        spdlog::error("Failed to create any D3D11 device: 0x{:08X}", static_cast<uint32_t>(hr));
        return false;
    }

    static ComPtr<IDXGIAdapter1> FindAdapterByLuid(LUID targetLuid) {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return nullptr;

        ComPtr<IDXGIAdapter1> adapter;
        if (targetLuid.LowPart != 0 || targetLuid.HighPart != 0) {
            for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
                DXGI_ADAPTER_DESC1 desc = {};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    if (desc.AdapterLuid.LowPart == targetLuid.LowPart &&
                        desc.AdapterLuid.HighPart == targetLuid.HighPart) {
                        return adapter;
                    }
                }
                adapter.Reset();
            }
        }

        // Fallback to first available DXGI adapter
        if (SUCCEEDED(factory->EnumAdapters1(0, &adapter))) {
            return adapter;
        }
        return nullptr;
    }

    bool CaptureSingleFrame(const std::string& outputPath) {
        spdlog::info("Performing single-frame capture (not recording)");

        if (!m_gpuDetector) {
            m_gpuDetector = std::make_unique<GPUDetector>();
        }
        if (!m_displayManager) {
            m_displayManager = std::make_unique<VirtualDisplayManager>();
            m_displayManager->Initialize();
        } else if (m_displayManager->GetDisplayCount() == 0) {
            m_displayManager->Initialize();
        }

        if (!m_gpuDetector->TryGetGPUByIndex(m_settings.gpuIndex, m_gpuInfo)) {
            m_gpuDetector->TryGetOptimalGPU(m_gpuInfo);
        }

        m_displayManager->SetActiveDisplay(m_settings.displayIndex);
        ComPtr<IDXGIOutput> output = m_displayManager->GetActiveDisplayOutput();

        bool cropEnabled = false;
        int cropX = 0, cropY = 0, cropWidth = 0, cropHeight = 0;

        size_t displayIdx = (m_settings.displayIndex < m_displayManager->GetDisplayCount()) ? m_settings.displayIndex : 0;
        const auto& displayInfo = m_displayManager->GetDisplayInfo(displayIdx);

        if (m_settings.captureRegion && m_settings.regionWidth > 0 && m_settings.regionHeight > 0) {
            int localX = m_settings.regionX - displayInfo.positionX;
            int localY = m_settings.regionY - displayInfo.positionY;

            localX = std::max(0, localX);
            localY = std::max(0, localY);

            int tempCropWidth = std::min((int)displayInfo.width - localX, m_settings.regionWidth);
            int tempCropHeight = std::min((int)displayInfo.height - localY, m_settings.regionHeight);

            if (tempCropWidth > 0 && tempCropHeight > 0) {
                cropX = localX;
                cropY = localY;
                cropWidth = std::max(2, tempCropWidth & ~1);
                cropHeight = std::max(2, tempCropHeight & ~1);
                cropEnabled = true;
            }
        }

        ComPtr<IDXGIAdapter> displayAdapter;
        if (output) {
            output->GetParent(IID_PPV_ARGS(&displayAdapter));
        }

        ComPtr<IDXGIAdapter1> encodeAdapter = FindAdapterByLuid(m_gpuInfo.adapterLuid);

        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        if (!CreateCompatibleD3D11Device(encodeAdapter.Get(), device, context)) {
            if (m_errorCallback) m_errorCallback("Screenshot failed: Unable to initialize D3D11 graphics device");
            return false;
        }

        bool success = false;
        if (m_settings.usbDeviceIndex >= 0) {
            auto usb = std::make_unique<SimpleUSBCapture>();
            if (usb->Initialize(m_settings.usbDeviceIndex, device, m_settings.usbModeIndex)) {
                if (usb->Start(20)) {
                    USBFrame frame;
                    USBFrame lastValidFrame = {};
                    bool gotAnyFrame = false;

                    for (int i = 0; i < 45; ++i) {
                        if (usb->GetFrame(frame, 200)) {
                            if (gotAnyFrame && lastValidFrame.texture) {
                                usb->ReturnTexture(lastValidFrame.texture);
                            }
                            lastValidFrame = frame;
                            gotAnyFrame = true;
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                        if (!usb->IsRunning()) break;
                    }

                    if (gotAnyFrame && lastValidFrame.texture) {
                        SaveTextureAsPngManual(device, context, lastValidFrame.texture, outputPath, cropEnabled, cropX, cropY, cropWidth, cropHeight);
                        usb->ReturnTexture(lastValidFrame.texture);
                        success = true;
                    }
                    usb->Stop();
                }
            }
        }
        else {
            ComPtr<ID3D11Device> captureDevice = device;
            ComPtr<ID3D11DeviceContext> captureContext = context;

            if (displayAdapter && encodeAdapter) {
                DXGI_ADAPTER_DESC displayDesc = {};
                displayAdapter->GetDesc(&displayDesc);
                DXGI_ADAPTER_DESC1 encodeDesc = {};
                encodeAdapter->GetDesc1(&encodeDesc);

                bool isSameAdapter = (displayDesc.AdapterLuid.LowPart == encodeDesc.AdapterLuid.LowPart &&
                    displayDesc.AdapterLuid.HighPart == encodeDesc.AdapterLuid.HighPart);

                if (!isSameAdapter) {
                    spdlog::info("Screenshot: Cross-adapter capture device initialization");
                    if (!CreateCompatibleD3D11Device(displayAdapter.Get(), captureDevice, captureContext)) {
                        captureDevice = device;
                        captureContext = context;
                    }
                }
            }

            auto cap = std::make_unique<FrameCapture>();
            if (cap->Initialize(false, nullptr, m_gpuInfo, captureDevice, captureContext, output, &displayInfo, m_settings.captureBackend)) {
                if (cap->StartCapture(8, 60)) {
                    CapturedFrame frame;
                    CapturedFrame lastValidFrame = {};
                    bool gotAnyFrame = false;

                    for (int i = 0; i < 6; ++i) {
                        if (cap->GetNextFrame(frame, 300)) {
                            if (gotAnyFrame && lastValidFrame.texture) {
                                cap->ReturnTexture(lastValidFrame.texture);
                            }
                            lastValidFrame = frame;
                            gotAnyFrame = true;
                            if (i >= 1) break;
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                        }
                    }

                    if (gotAnyFrame && lastValidFrame.texture) {
                        if (m_settings.showMouseCursor) {
                            MouseCapture mouseCap;
                            if (mouseCap.Initialize(captureDevice, captureContext)) {
                                if (m_settings.highlightCursor) {
                                    mouseCap.DrawCursorHighlight(
                                        lastValidFrame.texture.Get(), 0, 0, displayInfo.positionX, displayInfo.positionY,
                                        m_settings.cursorHighlightRadius,
                                        m_settings.highlightColorR, m_settings.highlightColorG,
                                        m_settings.highlightColorB, m_settings.highlightColorA);
                                }
                                mouseCap.DrawCursorOnTexture(lastValidFrame.texture.Get(), 0, 0, displayInfo.positionX, displayInfo.positionY);
                                mouseCap.Shutdown();
                            }
                        }
                        SaveTextureAsPngManual(captureDevice, captureContext, lastValidFrame.texture, outputPath, cropEnabled, cropX, cropY, cropWidth, cropHeight);
                        cap->ReturnTexture(lastValidFrame.texture);
                        success = true;
                    }
                    cap->StopCapture();
                }
            }
        }

        return success;
    }

    // Helper for CaptureSingleFrame to avoid dependency on pipeline state
    void SaveTextureAsPngManual(ComPtr<ID3D11Device> device, ComPtr<ID3D11DeviceContext> context,
        ComPtr<ID3D11Texture2D> texture, const std::string& path,
        bool cropEnabled = false, int cropX = 0, int cropY = 0, int cropWidth = 0, int cropHeight = 0) {
        if (!texture) return;
        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);

        if (!cropEnabled && desc.Usage == D3D11_USAGE_STAGING && (desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ)) {
            // Already a staging texture, map directly (only if not cropping)
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(context->Map(texture.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                SaveRawRgbaToPng(reinterpret_cast<uint8_t*>(mapped.pData), desc.Width, desc.Height, mapped.RowPitch, path);
                context->Unmap(texture.Get(), 0);
            }
            return;
        }

        ComPtr<ID3D11Texture2D> staging;
        D3D11_TEXTURE2D_DESC sDesc = desc;
        sDesc.Usage = D3D11_USAGE_STAGING;
        sDesc.BindFlags = 0;
        sDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sDesc.MipLevels = 1;
        sDesc.ArraySize = 1;

        if (cropEnabled && cropWidth > 0 && cropHeight > 0) {
            sDesc.Width = cropWidth;
            sDesc.Height = cropHeight;
        }

        if (SUCCEEDED(device->CreateTexture2D(&sDesc, nullptr, &staging))) {
            if (cropEnabled && cropWidth > 0 && cropHeight > 0) {
                D3D11_BOX box;
                box.left = cropX;
                box.right = cropX + cropWidth;
                box.top = cropY;
                box.bottom = cropY + cropHeight;
                box.front = 0;
                box.back = 1;
                context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture.Get(), 0, &box);
            }
            else {
                context->CopyResource(staging.Get(), texture.Get());
            }

            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                SaveRawRgbaToPng(reinterpret_cast<uint8_t*>(mapped.pData), sDesc.Width, sDesc.Height, mapped.RowPitch, path);
                context->Unmap(staging.Get(), 0);
            }
        }
    }

    void SaveTextureAsPngAsync(ComPtr<ID3D11Device> device, ComPtr<ID3D11DeviceContext> context, ComPtr<ID3D11Texture2D> texture, const std::string& path) {
        if (!texture || !device || !context) return;

        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);

        // Calculate region coordinates local to this display
        bool cropEnabled = false;
        int cropX = 0, cropY = 0, cropWidth = 0, cropHeight = 0;

        size_t displayIdx = (m_settings.displayIndex < m_displayManager->GetDisplayCount()) ? m_settings.displayIndex : 0;
        const auto& displayInfo = m_displayManager->GetDisplayInfo(displayIdx);

        if (m_settings.captureRegion && m_settings.regionWidth > 0 && m_settings.regionHeight > 0) {
            int localX = m_settings.regionX - displayInfo.positionX;
            int localY = m_settings.regionY - displayInfo.positionY;

            localX = std::max(0, localX);
            localY = std::max(0, localY);

            int tempCropWidth = std::min((int)displayInfo.width - localX, m_settings.regionWidth);
            int tempCropHeight = std::min((int)displayInfo.height - localY, m_settings.regionHeight);

            if (tempCropWidth > 0 && tempCropHeight > 0) {
                cropX = localX;
                cropY = localY;
                cropWidth = tempCropWidth & ~1;
                cropHeight = tempCropHeight & ~1;
                cropEnabled = true;
            }
        }

        if (!cropEnabled && desc.Usage == D3D11_USAGE_STAGING && (desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ)) {
            // Already a staging texture, map directly (only if not cropping)
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(context->Map(texture.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                size_t dataSize = mapped.RowPitch * desc.Height;
                auto buffer = std::make_shared<std::vector<uint8_t>>(dataSize);
                memcpy(buffer->data(), mapped.pData, dataSize);
                context->Unmap(texture.Get(), 0);

                std::thread([buffer, width = desc.Width, height = desc.Height, stride = mapped.RowPitch, path]() {
                    RecordingPipeline::SaveRawRgbaToPngStatic(buffer->data(), width, height, stride, path);
                    }).detach();
            }
            return;
        }

        // Create staging texture to read back to CPU
        ComPtr<ID3D11Texture2D> stagingTexture;
        D3D11_TEXTURE2D_DESC stagingDesc = desc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;

        if (cropEnabled) {
            stagingDesc.Width = cropWidth;
            stagingDesc.Height = cropHeight;
        }

        HRESULT hr = device->CreateTexture2D(&stagingDesc, nullptr, &stagingTexture);
        if (FAILED(hr)) {
            spdlog::error("Failed to create staging texture for screenshot: 0x{:08X}", static_cast<uint32_t>(hr));
            return;
        }

        if (cropEnabled) {
            D3D11_BOX box;
            box.left = cropX;
            box.right = cropX + cropWidth;
            box.top = cropY;
            box.bottom = cropY + cropHeight;
            box.front = 0;
            box.back = 1;

            context->CopySubresourceRegion(stagingTexture.Get(), 0, 0, 0, 0, texture.Get(), 0, &box);
        }
        else {
            context->CopyResource(stagingTexture.Get(), texture.Get());
        }

        D3D11_MAPPED_SUBRESOURCE mapped;
        hr = context->Map(stagingTexture.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            spdlog::error("Failed to map staging texture for screenshot: 0x{:08X}", static_cast<uint32_t>(hr));
            return;
        }

        // Copy raw data for async processing
        size_t dataSize = mapped.RowPitch * stagingDesc.Height;
        auto buffer = std::make_shared<std::vector<uint8_t>>(dataSize);
        memcpy(buffer->data(), mapped.pData, dataSize);

        context->Unmap(stagingTexture.Get(), 0);

        // Run PNG encoding in a separate thread
        std::thread([buffer, width = stagingDesc.Width, height = stagingDesc.Height, stride = mapped.RowPitch, path]() {
            RecordingPipeline::SaveRawRgbaToPngStatic(buffer->data(), width, height, stride, path);
            }).detach();
    }

    void SaveRawRgbaToPng(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t stride, const std::string& path) {
        SaveRawRgbaToPngStatic(bgraData, width, height, stride, path);
    }

    static void SaveRawBgraToBmp(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t stride, const std::string& path) {
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs) return;

#pragma pack(push, 1)

        struct {
            uint16_t type{ 0x4D42 };
            uint32_t size{ 0 };           
            uint16_t res1{ 0 }, res2{ 0 };
            uint32_t offBits{ 54 };
            uint32_t biSize{ 40 };
            int32_t width{ 0 };          
            int32_t height{ 0 };         
            uint16_t planes{ 1 };
            uint16_t bitCount{ 24 };
            uint32_t compression{ 0 };
            uint32_t sizeImage{ 0 };
            int32_t xPels{ 0 }, yPels{ 0 };
            uint32_t clrUsed{ 0 }, clrImp{ 0 };
        } bmp;

#pragma pack(pop)

        uint32_t rowSize = (width * 3 + 3) & ~3;
        bmp.width = width;
        bmp.height = -static_cast<int32_t>(height);
        bmp.size = 54 + rowSize * height;

        ofs.write(reinterpret_cast<const char*>(&bmp), 54);
        std::vector<uint8_t> row(rowSize, 0);
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t* src = bgraData + y * stride;
            for (uint32_t x = 0; x < width; x++) {
                row[x * 3 + 0] = src[x * 4 + 0]; // B
                row[x * 3 + 1] = src[x * 4 + 1]; // G
                row[x * 3 + 2] = src[x * 4 + 2]; // R
            }
            ofs.write(reinterpret_cast<const char*>(row.data()), rowSize);
        }
        spdlog::info("Screenshot saved as BMP (Perfect Quality): {}", path);
    }

    static bool SaveRawBgraToPngWIC(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t stride, const std::string& path) {
        if (!bgraData || width == 0 || height == 0) return false;

        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool comInit = SUCCEEDED(hrCom);

        bool result = false;
        {
            ComPtr<IWICImagingFactory> factory;
            HRESULT hr = CoCreateInstance(
                CLSID_WICImagingFactory,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&factory));

            if (SUCCEEDED(hr) && factory) {
                std::wstring wpath = std::filesystem::path(path).wstring();
                ComPtr<IWICStream> stream;
                if (SUCCEEDED(factory->CreateStream(&stream)) &&
                    SUCCEEDED(stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE))) {

                    ComPtr<IWICBitmapEncoder> encoder;
                    if (SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
                        SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {

                        ComPtr<IWICBitmapFrameEncode> frameEncode;
                        ComPtr<IPropertyBag2> props;
                        if (SUCCEEDED(encoder->CreateNewFrame(&frameEncode, &props)) &&
                            SUCCEEDED(frameEncode->Initialize(props.Get())) &&
                            SUCCEEDED(frameEncode->SetSize(width, height))) {

                            WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
                            if (SUCCEEDED(frameEncode->SetPixelFormat(&pixelFormat))) {
                                UINT totalBytes = stride * height;
                                if (SUCCEEDED(frameEncode->WritePixels(height, stride, totalBytes, const_cast<BYTE*>(bgraData))) &&
                                    SUCCEEDED(frameEncode->Commit()) &&
                                    SUCCEEDED(encoder->Commit())) {
                                    result = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        if (comInit) CoUninitialize();
        return result;
    }

    static void SaveRawRgbaToPngStatic(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t stride, std::string path) {
        // Primary: Native Windows Imaging Component (WIC) PNG encoder (always available on Windows 10/11)
        if (SaveRawBgraToPngWIC(bgraData, width, height, stride, path)) {
            spdlog::info("Screenshot saved as PNG (WIC): {}", path);
            return;
        }

        // Secondary fallback: FFmpeg PNG encoder if present
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
        if (!codec) {
            spdlog::warn("WIC and FFmpeg PNG encoders unavailable, falling back to BMP for perfect quality");
            if (path.size() > 4) path.replace(path.size() - 3, 3, "bmp");
            SaveRawBgraToBmp(bgraData, width, height, stride, path);
            return;
        }

        AVCodecContext* c = avcodec_alloc_context3(codec);
        if (!c) return;

        c->width = width;
        c->height = height;
        c->pix_fmt = AV_PIX_FMT_RGB24;
        c->time_base = { 1, 1 };

        if (avcodec_open2(c, codec, nullptr) < 0) {
            avcodec_free_context(&c);
            spdlog::warn("Failed to open PNG encoder, falling back to BMP");
            if (path.size() > 4) path.replace(path.size() - 3, 3, "bmp");
            SaveRawBgraToBmp(bgraData, width, height, stride, path);
            return;
        }

        AVFrame* frame = av_frame_alloc();
        frame->format = c->pix_fmt;
        frame->width = c->width;
        frame->height = c->height;

        if (av_image_alloc(frame->data, frame->linesize, width, height, c->pix_fmt, 32) < 0) {
            av_frame_free(&frame);
            avcodec_free_context(&c);
            return;
        }

        SwsContext* sws = sws_getContext(width, height, AV_PIX_FMT_BGRA,
            width, height, AV_PIX_FMT_RGB24,
            SWS_LANCZOS, nullptr, nullptr, nullptr);

        if (sws) {
            const uint8_t* srcData[1] = { bgraData };
            int srcLinesize[1] = { (int)stride };
            sws_scale(sws, srcData, srcLinesize, 0, height, frame->data, frame->linesize);
            sws_freeContext(sws);
        }

        AVPacket* pkt = av_packet_alloc();
        if (avcodec_send_frame(c, frame) >= 0) {
            std::ofstream ofs(path, std::ios::binary);
            if (ofs) {
                while (avcodec_receive_packet(c, pkt) >= 0) {
                    ofs.write(reinterpret_cast<char*>(pkt->data), pkt->size);
                    av_packet_unref(pkt);
                }
                ofs.close();
                spdlog::info("Screenshot saved as PNG: {}", path);
            }
        }

        av_packet_free(&pkt);
        av_freep(&frame->data[0]);
        av_frame_free(&frame);
        avcodec_free_context(&c);
    }
    bool StartCameraRecording(const RecordingSettings& settings) {
        if (!m_gpuDetector) m_gpuDetector = std::make_unique<GPUDetector>();
        if (!m_gpuDetector->TryGetGPUByIndex(settings.gpuIndex, m_gpuInfo)) {
            m_gpuDetector->TryGetOptimalGPU(m_gpuInfo);
        }

        ComPtr<IDXGIAdapter1> encodeAdapter = FindAdapterByLuid(m_gpuInfo.adapterLuid);
        if (!CreateCompatibleD3D11Device(encodeAdapter.Get(), m_sharedD3D11Device, m_sharedD3D11Context)) {
            if (m_errorCallback) m_errorCallback("Camera Recording failed: Unable to initialize D3D11 device");
            return false;
        }

        m_cameraCapture = std::make_unique<CameraCapture>();
        std::string url = settings.cameraUrl;
        if (!m_cameraCapture->Initialize(url, m_sharedD3D11Device)) {
            CleanupOnFailure(); return false;
        }

        m_captureD3D11Device = m_sharedD3D11Device;
        m_captureD3D11Context = m_sharedD3D11Context;

        m_settings.width = m_cameraCapture->GetWidth();
        m_settings.height = m_cameraCapture->GetHeight();
        m_settings.captureRegion = false;

        m_encoder = std::make_unique<HardwareEncoder>();
        if (!m_encoder->Initialize(m_gpuInfo, m_settings, m_sharedD3D11Device, m_sharedD3D11Context)) {
            CleanupOnFailure(); return false;
        }

        if (settings.captureAudio) {
            m_audioCapture = std::make_unique<AudioCapture>();
            if (!m_audioCapture->Initialize(settings.audioSampleRate, settings.audioBitDepth, AudioSourceType::SystemLoopback, -1)) {
                m_audioCapture.reset();
            }
        }
        if (settings.captureMicrophone) {
            m_micCapture = std::make_unique<AudioCapture>();
            if (!m_micCapture->Initialize(settings.audioSampleRate, settings.audioBitDepth, AudioSourceType::Microphone, settings.micDeviceIndex)) {
                m_micCapture.reset();
            }
        }

        m_diskWriter = std::make_unique<DiskWriter>();
        if (!m_diskWriter->Initialize(
                m_settings, m_encoder->GetExtradata(), m_encoder->GetSoftwarePixelFormat(),
                m_encoder->GetCodecId(), m_encoder->GetColorRange(),
                m_audioCapture != nullptr, m_micCapture != nullptr)) {
            CleanupOnFailure(); return false;
        }

        if (m_audioCapture) {
            m_diskWriter->SetAudioFormat(
                m_audioCapture->GetSampleRate(),
                m_audioCapture->GetChannels(),
                m_audioCapture->GetBitDepth(),
                m_audioCapture->IsFloat(),
                0
            );
            if (!m_audioCapture->StartCapture()) {
                m_audioCapture.reset();
            }
        }
        if (m_micCapture) {
            m_diskWriter->SetAudioFormat(
                m_micCapture->GetSampleRate(),
                m_micCapture->GetChannels(),
                m_micCapture->GetBitDepth(),
                m_micCapture->IsFloat(),
                1
            );
            if (!m_micCapture->StartCapture()) {
                m_micCapture.reset();
            }
        }

        if (!m_diskWriter->StartWriter()) { CleanupOnFailure(); return false; }

        m_recordingStartTime.store(GetCurrentTimestampUs());
        m_recording = true;
        m_processThread = std::thread(&RecordingPipeline::ProcessLoop, this);
        m_syncThread = std::thread(&RecordingPipeline::SyncLoop, this);
        if (m_audioCapture) {
            m_audioThread = std::thread(&RecordingPipeline::AudioLoop, this);
        }
        if (m_micCapture) {
            m_micThread = std::thread(&RecordingPipeline::MicAudioLoop, this);
        }

        if (!m_cameraCapture->Start()) { CleanupOnFailure(); return false; }

        spdlog::info("Camera Recording started successfully");
        if (m_statusCallback) m_statusCallback("Camera Recording started");
        return true;
    }

    bool StartUSBRecording(const RecordingSettings& settings) {
        if (!m_gpuDetector) m_gpuDetector = std::make_unique<GPUDetector>();
        if (!m_gpuDetector->TryGetGPUByIndex(settings.gpuIndex, m_gpuInfo)) {
            m_gpuDetector->TryGetOptimalGPU(m_gpuInfo);
        }

        int gpuNameLen = WideCharToMultiByte(CP_UTF8, 0, m_gpuInfo.name.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string gpuNameUtf8(gpuNameLen > 1 ? gpuNameLen - 1 : 0, '\0');
        if (gpuNameLen > 1) {
            WideCharToMultiByte(CP_UTF8, 0, m_gpuInfo.name.c_str(), -1, &gpuNameUtf8[0], gpuNameLen, nullptr, nullptr);
        }
        spdlog::info("Using GPU for USB capture: {}", gpuNameUtf8);

        ComPtr<IDXGIAdapter1> encodeAdapter = FindAdapterByLuid(m_gpuInfo.adapterLuid);
        if (!CreateCompatibleD3D11Device(encodeAdapter.Get(), m_sharedD3D11Device, m_sharedD3D11Context)) {
            if (m_errorCallback) m_errorCallback("USB Recording failed: Unable to initialize D3D11 device");
            return false;
        }

        m_usbCapture = std::make_unique<SimpleUSBCapture>();
        if (!m_usbCapture->Initialize(settings.usbDeviceIndex, m_sharedD3D11Device, settings.usbModeIndex)) {
            spdlog::error("Failed to initialize USB3 capture");
            if (m_errorCallback) m_errorCallback("USB3 capture failed to open (check if another app is using the device)");
            CleanupOnFailure();
            return false;
        }
        m_usbCapture->SetPreviewCaptureEnabled(m_previewEnabled.load());

        m_settings.width = m_usbCapture->GetWidth();
        m_settings.height = m_usbCapture->GetHeight();
        m_settings.fps = (m_usbCapture->GetFPS() > 0) ? m_usbCapture->GetFPS() : 60;
        // Region coordinates are desktop-space; they must never crop a USB capture frame
        m_settings.captureRegion = false;
        spdlog::info("USB3 Capture Configured: {}x{} @ {} FPS [{}]",
            m_settings.width, m_settings.height, m_settings.fps, m_usbCapture->GetFormatName());

        m_captureD3D11Device = m_sharedD3D11Device;
        m_captureD3D11Context = m_sharedD3D11Context;

        // Initialize USB Audio (WASAPI) — respects explicit Hardware tab selection or auto-matches by ContainerId/VID/PID/Name
        if (settings.captureAudio && settings.usbAudioDeviceIndex != -2) {
            int audioDeviceIndex = settings.usbAudioDeviceIndex;
            std::wstring audioEndpointId = settings.usbAudioDeviceId;

            if (audioDeviceIndex < 0 && audioEndpointId.empty()) {
                audioDeviceIndex = USBAudioCapture::FindMatchingAudioDevice(
                    m_usbCapture->GetDeviceName(),
                    m_usbCapture->GetVendorId(),
                    m_usbCapture->GetProductId(),
                    m_usbCapture->GetSymbolicLink()
                );
            }

            if (audioDeviceIndex >= 0 || !audioEndpointId.empty()) {
                m_usbAudioCapture = std::make_unique<USBAudioCapture>();
                if (!m_usbAudioCapture->Initialize(audioDeviceIndex, audioEndpointId)) {
                    spdlog::warn("Failed to initialize USB audio capture (idx={})", audioDeviceIndex);
                    m_usbAudioCapture.reset();
                }
            } else {
                spdlog::warn("No USB audio capture device matched video '{}' (VID:{:04X} PID:{:04X}); select it manually in Hardware tab",
                    m_usbCapture->GetDeviceName(), m_usbCapture->GetVendorId(), m_usbCapture->GetProductId());
            }
        }

        if (settings.captureMicrophone) {
            m_micCapture = std::make_unique<AudioCapture>();
            if (!m_micCapture->Initialize(settings.audioSampleRate, settings.audioBitDepth, AudioSourceType::Microphone, settings.micDeviceIndex)) {
                m_micCapture.reset();
            }
        }

        m_encoder = std::make_unique<HardwareEncoder>();
        if (!m_encoder->Initialize(m_gpuInfo, m_settings, m_sharedD3D11Device, m_sharedD3D11Context)) {
            spdlog::error("Failed to initialize hardware encoder");
            CleanupOnFailure();
            return false;
        }

        m_diskWriter = std::make_unique<DiskWriter>();
        if (!m_diskWriter->Initialize(
                m_settings, m_encoder->GetExtradata(), m_encoder->GetSoftwarePixelFormat(),
                m_encoder->GetCodecId(), m_encoder->GetColorRange(),
                m_usbAudioCapture != nullptr, m_micCapture != nullptr)) {
            spdlog::error("Failed to initialize disk writer");
            CleanupOnFailure();
            return false;
        }

        if (m_usbAudioCapture) {
            m_diskWriter->SetAudioFormat(
                m_usbAudioCapture->GetSampleRate(),
                m_usbAudioCapture->GetChannels(),
                m_usbAudioCapture->GetBitDepth(),
                m_usbAudioCapture->IsFloat(),
                0
            );
        }
        if (m_micCapture) {
            m_diskWriter->SetAudioFormat(
                m_micCapture->GetSampleRate(),
                m_micCapture->GetChannels(),
                m_micCapture->GetBitDepth(),
                m_micCapture->IsFloat(),
                1
            );
            if (!m_micCapture->StartCapture()) {
                m_micCapture.reset();
            }
        }

        if (!m_diskWriter->StartWriter()) {
            spdlog::error("Failed to start disk writer");
            CleanupOnFailure();
            return false;
        }

        // === CALCULATE SAFE VRAM-AWARE GPU RING BUFFER SIZE ===
        uint32_t maxSafeUsbFrames = (m_gpuInfo.dedicatedVideoMemory >= 2ULL * 1024 * 1024 * 1024) ? 48u : 20u;
        uint32_t ringBufferSize = std::clamp(settings.ringBufferSize, 16u, maxSafeUsbFrames);

        // Start USB audio stream BEFORE video frames arrive so audio is flowing from frame 0
        if (m_usbAudioCapture) {
            if (!m_usbAudioCapture->Start(128)) {
                spdlog::warn("Failed to start USB audio capture");
                m_usbAudioCapture.reset();
            }
        }

        // Start USB capture BEFORE launching consumer threads so frames arrive immediately
        if (!m_usbCapture->Start(ringBufferSize)) {
            spdlog::error("Failed to start USB3 capture");
            if (m_errorCallback) m_errorCallback("Failed to start USB3 video stream");
            CleanupOnFailure();
            return false;
        }

        m_lastEncodedVideoPts.store(0);
        m_recordingStartTime.store(GetCurrentTimestampUs());
        m_recording = true;

        m_processThread = std::thread(&RecordingPipeline::ProcessLoop, this);
        SetThreadPriority(m_processThread.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);

        m_syncThread = std::thread(&RecordingPipeline::SyncLoop, this);

        if (m_usbAudioCapture) {
            m_usbAudioThread = std::thread(&RecordingPipeline::USBAudioLoop, this);
        }
        if (m_micCapture) {
            m_micThread = std::thread(&RecordingPipeline::MicAudioLoop, this);
        }

        std::string audioTag = m_usbAudioCapture ? (" + Audio: " + m_usbAudioCapture->GetDeviceName()) : " + No USB Audio";
        std::string usbStartMsg = "USB3 Recording (" + std::to_string(m_settings.width) + "x" +
            std::to_string(m_settings.height) + "@" + std::to_string(m_settings.fps) + " " +
            m_usbCapture->GetFormatName() + " + " + m_encoder->GetEncoderName() + audioTag + ")";
        spdlog::info("{}", usbStartMsg);
        if (m_statusCallback) m_statusCallback(usbStartMsg);
        return true;
    }

    bool StartDisplayRecording(const RecordingSettings& settings) {
        if (!m_gpuDetector) {
            m_gpuDetector = std::make_unique<GPUDetector>();
        }
        if (!m_displayManager) {
            m_displayManager = std::make_unique<VirtualDisplayManager>();
            m_displayManager->Initialize();
        } else if (m_displayManager->GetDisplayCount() == 0) {
            m_displayManager->Initialize();
        }

        if (!m_gpuDetector->TryGetGPUByIndex(settings.gpuIndex, m_gpuInfo)) {
            m_gpuDetector->TryGetOptimalGPU(m_gpuInfo);
        }

        int gpuNameLen = WideCharToMultiByte(CP_UTF8, 0, m_gpuInfo.name.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string gpuNameUtf8(gpuNameLen > 1 ? gpuNameLen - 1 : 0, '\0');
        if (gpuNameLen > 1) {
            WideCharToMultiByte(CP_UTF8, 0, m_gpuInfo.name.c_str(), -1, &gpuNameUtf8[0], gpuNameLen, nullptr, nullptr);
        }
        spdlog::info("Using Selected GPU: {} (Driver: {})", gpuNameUtf8, m_gpuInfo.driverVersion.empty() ? "N/A" : m_gpuInfo.driverVersion);

        m_displayManager->SetActiveDisplay(settings.displayIndex);
        ComPtr<IDXGIOutput> targetDisplayOutput = m_displayManager->GetActiveDisplayOutput();

        // Calculate Region Cropping & ensure even dimensions for hardware/YUV420 encoders
        RecordingSettings activeSettings = settings;
        const auto& displayInfo = m_displayManager->GetActiveDisplayInfo();
        activeSettings.width = std::max(2u, displayInfo.width & ~1u);
        activeSettings.height = std::max(2u, displayInfo.height & ~1u);

        if (activeSettings.captureRegion && activeSettings.regionWidth > 0 && activeSettings.regionHeight > 0) {
            int localX = activeSettings.regionX - displayInfo.positionX;
            int localY = activeSettings.regionY - displayInfo.positionY;

            localX = std::max(0, localX);
            localY = std::max(0, localY);

            int cropWidth = std::min((int)displayInfo.width - localX, activeSettings.regionWidth);
            int cropHeight = std::min((int)displayInfo.height - localY, activeSettings.regionHeight);

            if (cropWidth >= 2 && cropHeight >= 2) {
                activeSettings.width = static_cast<uint32_t>(cropWidth & ~1);
                activeSettings.height = static_cast<uint32_t>(cropHeight & ~1);
                activeSettings.regionX = localX;
                activeSettings.regionY = localY;
                activeSettings.regionWidth = static_cast<int>(activeSettings.width);
                activeSettings.regionHeight = static_cast<int>(activeSettings.height);
                spdlog::info("Region capture enabled: {}x{} at {},{}", activeSettings.width, activeSettings.height, localX, localY);
            }
            else {
                spdlog::warn("Region outside selected display, falling back to full screen.");
                activeSettings.captureRegion = false;
            }
        }

        if (activeSettings.width > 0 && activeSettings.height > 0) {
            m_settings.width = activeSettings.width;
            m_settings.height = activeSettings.height;
            m_settings.captureRegion = activeSettings.captureRegion;
            m_settings.regionX = activeSettings.regionX;
            m_settings.regionY = activeSettings.regionY;
            m_settings.regionWidth = activeSettings.regionWidth;
            m_settings.regionHeight = activeSettings.regionHeight;

            if (displayInfo.refreshRate > 0) {
                if (m_settings.matchDisplayRefreshRate) {
                    m_settings.fps = displayInfo.refreshRate;
                }
                spdlog::info("Display refresh rate: {}Hz, Recording at: {} FPS (CFR: {})",
                    displayInfo.refreshRate, m_settings.fps, m_settings.constantFrameRate ? "ON" : "OFF");

                if (m_settings.fps > displayInfo.refreshRate && displayInfo.refreshRate > 0) {
                    spdlog::warn("Limiting FPS from {} to {} (display refresh rate)",
                        m_settings.fps, displayInfo.refreshRate);
                    m_settings.fps = displayInfo.refreshRate;
                }
            }
        }

        if (!CreateD3D12Device(m_d3d12Device)) {
            spdlog::warn("Failed to create D3D12 device, continuing with D3D11");
        }

        ComPtr<IDXGIAdapter> displayAdapter;
        if (targetDisplayOutput) {
            targetDisplayOutput->GetParent(IID_PPV_ARGS(&displayAdapter));
        }

        ComPtr<IDXGIAdapter1> encodeAdapter = FindAdapterByLuid(m_gpuInfo.adapterLuid);

        if (!CreateCompatibleD3D11Device(encodeAdapter.Get(), m_sharedD3D11Device, m_sharedD3D11Context)) {
            spdlog::error("Failed to create D3D11 encoding device");
            if (m_errorCallback) m_errorCallback("Failed to initialize Direct3D 11 device on this system");
            return false;
        }

        m_isSameAdapter = true;
        if (displayAdapter && encodeAdapter) {
            DXGI_ADAPTER_DESC displayDesc = {};
            displayAdapter->GetDesc(&displayDesc);
            DXGI_ADAPTER_DESC1 encodeDesc = {};
            encodeAdapter->GetDesc1(&encodeDesc);
            m_isSameAdapter = (displayDesc.AdapterLuid.LowPart == encodeDesc.AdapterLuid.LowPart &&
                               displayDesc.AdapterLuid.HighPart == encodeDesc.AdapterLuid.HighPart);
        }

        if (m_isSameAdapter) {
            m_captureD3D11Device = m_sharedD3D11Device;
            m_captureD3D11Context = m_sharedD3D11Context;
        }
        else {
            spdlog::info("Hybrid / Cross-Adapter Capture Detected: Capturing on display GPU and encoding on selected GPU.");
            if (!CreateCompatibleD3D11Device(displayAdapter.Get(), m_captureD3D11Device, m_captureD3D11Context)) {
                spdlog::warn("Cross-adapter capture device creation failed; sharing primary D3D11 device");
                m_captureD3D11Device = m_sharedD3D11Device;
                m_captureD3D11Context = m_sharedD3D11Context;
                m_isSameAdapter = true;
            }
        }

        m_frameCapture = std::make_unique<FrameCapture>();
        if (!m_frameCapture->Initialize(false, m_d3d12Device, m_gpuInfo, m_captureD3D11Device, m_captureD3D11Context,
                                        targetDisplayOutput, &displayInfo, m_settings.captureBackend)) {
            spdlog::error("Failed to initialize frame capture");
            if (m_errorCallback) m_errorCallback("Failed to initialize screen capture");
            CleanupOnFailure();
            return false;
        }

        m_encoder = std::make_unique<HardwareEncoder>();
        if (!m_encoder->Initialize(m_gpuInfo, m_settings, m_sharedD3D11Device, m_sharedD3D11Context)) {
            spdlog::error("Failed to initialize video encoder");
            if (m_errorCallback) m_errorCallback("Failed to initialize video encoder (no compatible hardware/software codec)");
            CleanupOnFailure();
            return false;
        }

        // Initialize 48 kHz locked System Loopback & Microphone BEFORE DiskWriter so track count matches active devices
        if (settings.captureAudio) {
            m_audioCapture = std::make_unique<AudioCapture>();
            if (!m_audioCapture->Initialize(settings.audioSampleRate, settings.audioBitDepth, AudioSourceType::SystemLoopback, -1)) {
                spdlog::warn("System loopback audio init failed (continuing without system audio)");
                m_audioCapture.reset();
            }
        }
        if (settings.captureMicrophone) {
            m_micCapture = std::make_unique<AudioCapture>();
            if (!m_micCapture->Initialize(settings.audioSampleRate, settings.audioBitDepth, AudioSourceType::Microphone, settings.micDeviceIndex)) {
                spdlog::warn("Microphone audio init failed (continuing without microphone)");
                m_micCapture.reset();
            }
        }

        m_diskWriter = std::make_unique<DiskWriter>();
        if (!m_diskWriter->Initialize(
                m_settings, m_encoder->GetExtradata(), m_encoder->GetSoftwarePixelFormat(),
                m_encoder->GetCodecId(), m_encoder->GetColorRange(),
                m_audioCapture != nullptr, m_micCapture != nullptr)) {
            spdlog::error("Failed to initialize disk writer");
            if (m_errorCallback) m_errorCallback("Failed to open output file for writing (check folder permissions)");
            CleanupOnFailure();
            return false;
        }

        // === MOUSE CAPTURE INITIALIZATION ===
        if (settings.showMouseCursor) {
            m_mouseCapture = std::make_unique<MouseCapture>();
            if (!m_mouseCapture->Initialize(m_captureD3D11Device, m_captureD3D11Context)) {
                spdlog::warn("MouseCapture init failed, cursor will not be recorded");
                m_mouseCapture.reset();
            }
            else {
                spdlog::info("MouseCapture initialized - cursor will be recorded");
            }
        }

        if (m_audioCapture) {
            m_diskWriter->SetAudioFormat(
                m_audioCapture->GetSampleRate(),
                m_audioCapture->GetChannels(),
                m_audioCapture->GetBitDepth(),
                m_audioCapture->IsFloat(),
                0
            );
            if (!m_audioCapture->StartCapture()) {
                spdlog::warn("System audio capture start failed");
                m_audioCapture.reset();
            }
        }
        if (m_micCapture) {
            m_diskWriter->SetAudioFormat(
                m_micCapture->GetSampleRate(),
                m_micCapture->GetChannels(),
                m_micCapture->GetBitDepth(),
                m_micCapture->IsFloat(),
                1
            );
            if (!m_micCapture->StartCapture()) {
                spdlog::warn("Microphone capture start failed");
                m_micCapture.reset();
            }
        }

        // === CALCULATE SAFE VRAM-AWARE RING BUFFER SIZE ===
        uint64_t frameSize = static_cast<uint64_t>(m_settings.width) * m_settings.height * 4;
        uint32_t maxSafeFrames = (m_gpuInfo.dedicatedVideoMemory >= 2ULL * 1024 * 1024 * 1024) ? 48u : 20u;
        uint32_t ringBufferSize = std::min(32u, maxSafeFrames);

        if (settings.ramBufferSize > 0 && frameSize > 0) {
            uint64_t framesFromRam = settings.ramBufferSize / frameSize;
            ringBufferSize = static_cast<uint32_t>(std::clamp<uint64_t>(framesFromRam, 12ULL, maxSafeFrames));
            spdlog::info("GPU Ring Buffer: {} frames ({} x {} @ 4 bytes/pixel, capped for VRAM safety)",
                ringBufferSize, m_settings.width, m_settings.height);
        }

        m_frameCapture->SetShowCursor(settings.showMouseCursor);
        m_frameCapture->SetConstantFrameRate(m_settings.constantFrameRate);

        // Start and verify screen capture backend BEFORE launching processing/writer threads
        if (!m_frameCapture->StartCapture(ringBufferSize, m_settings.fps)) {
            spdlog::error("Failed to start frame capture across all backends");
            if (m_errorCallback) m_errorCallback("Screen capture failed to start (access denied or unsupported display)");
            CleanupOnFailure();
            return false;
        }

        if (!m_diskWriter->StartWriter()) {
            spdlog::error("Failed to start disk writer");
            if (m_errorCallback) m_errorCallback("Failed to start disk writer thread");
            CleanupOnFailure();
            return false;
        }

        m_recordingStartTime.store(GetCurrentTimestampUs());
        m_recording = true;

        m_processThread = std::thread(&RecordingPipeline::ProcessLoop, this);
        SetThreadPriority(m_processThread.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);

        m_syncThread = std::thread(&RecordingPipeline::SyncLoop, this);

        if (m_audioCapture) {
            m_audioThread = std::thread(&RecordingPipeline::AudioLoop, this);
        }
        if (m_micCapture) {
            m_micThread = std::thread(&RecordingPipeline::MicAudioLoop, this);
        }

        std::string startMsg = "Recording (" + m_frameCapture->GetActiveBackendName() + " + " + m_encoder->GetEncoderName() + ")";
        spdlog::info("Display Recording started successfully: {}", startMsg);
        if (m_statusCallback) m_statusCallback(startMsg);
        return true;
    }

    void CleanupOnFailure() {
        m_recording = false;
        if (m_audioCapture) m_audioCapture->StopCapture();
        if (m_micCapture) m_micCapture->StopCapture();
        if (m_usbAudioCapture) m_usbAudioCapture->Stop();
        if (m_processThread.joinable()) m_processThread.join();
        if (m_syncThread.joinable()) m_syncThread.join();
        if (m_audioThread.joinable()) m_audioThread.join();
        if (m_micThread.joinable()) m_micThread.join();
        if (m_usbAudioThread.joinable()) m_usbAudioThread.join();
        if (m_frameCapture) m_frameCapture->StopCapture();
        if (m_usbCapture) m_usbCapture->Stop();
        if (m_cameraCapture) m_cameraCapture->Stop();
        if (m_diskWriter) m_diskWriter->StopWriter();
        if (m_mouseCapture) m_mouseCapture->Shutdown();
    }

    bool CreateD3D12Device(ComPtr<ID3D12Device>& device) {
        HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        return SUCCEEDED(hr);
    }

    void SetupLogging() {
        try {
            std::string logFilePath = GetUserDataFolderPath() + "\\recording.log";
            auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
            auto rotating_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(logFilePath, 1024 * 1024 * 10, 3);
            std::vector<spdlog::sink_ptr> sinks{ console_sink, rotating_sink };
            auto logger = std::make_shared<spdlog::logger>("multi_sink", sinks.begin(), sinks.end());
            spdlog::set_default_logger(logger);
            spdlog::set_level(spdlog::level::info);
        }
        catch (...) {}
    }

    void ProcessLoop() {
        spdlog::info("Processing thread started");
        CapturedFrame frame;
        USBFrame usbFrame;
        std::vector<EncodedPacket> encodedPackets;

        // FIX: Track if we've sent the first frame - it MUST be a keyframe
        bool firstFrameSent = false;

        // FIX: For Desktop capture, clear stale frames and wait for fresh ones
        // This fixes the 2-3 second scramble at the start
        if (!m_isUSBCapture && m_frameCapture) {
            spdlog::info("Desktop capture: clearing stale frames from buffer...");
            m_frameCapture->ClearBuffer();

            // Wait a moment for fresh frames to arrive
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            // Discard any frames that arrived during the wait (they may have stale timestamps)
            CapturedFrame discardFrame;
            int discardedCount = 0;
            while (m_frameCapture->GetNextFrame(discardFrame, 10)) {
                if (discardFrame.texture) {
                    m_frameCapture->ReturnTexture(discardFrame.texture);
                }
                discardedCount++;
                if (discardedCount >= 10) break;  // Don't discard too many
            }
            spdlog::info("Desktop capture: discarded {} stale frames, ready for fresh capture", discardedCount);
        }

        while (m_recording) {
            bool gotFrame = false;
            CameraFrame camFrame;

            if (m_isCameraCapture) {
                if (!m_cameraCapture) break;
                gotFrame = m_cameraCapture->GetNextFrame(camFrame, 50);
                if (gotFrame && camFrame.texture) {
                    frame.texture = camFrame.texture;
                    frame.timestamp = camFrame.timestamp;
                    frame.frameIndex = static_cast<uint32_t>(m_cameraFrameCount.fetch_add(1));
                    frame.isKeyframe = (frame.frameIndex % (m_settings.fps > 0 ? m_settings.fps : 60) == 0);
                }
            }
            else if (m_isUSBCapture) {
                if (!m_usbCapture) break;

                gotFrame = m_usbCapture->GetFrame(usbFrame, 50);
                if (gotFrame && usbFrame.texture) {
                    frame.texture = usbFrame.texture;
                    frame.timestamp = usbFrame.timestamp;
                    frame.frameIndex = usbFrame.frameIndex;
                    frame.isKeyframe = usbFrame.isKeyframe;
                }
            }
            else {
                if (!m_frameCapture) break;

                gotFrame = m_frameCapture->GetNextFrame(frame, 50);
                if (gotFrame) {
                    frame.isKeyframe = (frame.frameIndex % (m_settings.fps > 0 ? m_settings.fps : 60) == 0);
                }
            }

            // FIX: Force first frame to be a keyframe to avoid scrambled start
            if (gotFrame && !firstFrameSent) {
                frame.isKeyframe = true;
                spdlog::info("Forcing first frame as keyframe (frameIndex: {}, timestamp: {})",
                    frame.frameIndex, frame.timestamp);
            }

            // Handle screenshot request - MUST be after getting a frame to have texture available
            // but BEFORE potential 'continue' or errors to ensure responsiveness.
            if (gotFrame && frame.texture) {
                bool shouldCaptureScreenshot = false;
                {
                    std::lock_guard<std::mutex> lock(m_screenshotMutex);
                    if (m_screenshotRequested) {
                        shouldCaptureScreenshot = true;
                        m_screenshotRequested = false;
                    }
                }

                if (shouldCaptureScreenshot) {
                    // FIX: Use capture device/context for screenshot since frame texture is on that adapter
                    SaveTextureAsPngAsync(m_captureD3D11Device, m_captureD3D11Context, frame.texture, m_screenshotPath);
                    m_screenshotCv.notify_all();
                }
            }

            if (!gotFrame || !frame.texture) continue;

            // === DRAW MOUSE CURSOR ON FRAME ===
            if (m_settings.showMouseCursor && m_mouseCapture) {
                // Get display offset for multi-monitor
                int offsetX = 0, offsetY = 0;
                if (m_displayManager) {
                    const auto& display = m_displayManager->GetActiveDisplayInfo();
                    offsetX = display.positionX;
                    offsetY = display.positionY;
                }

                MouseState state = m_mouseCapture->GetMouseState();
                auto now = std::chrono::steady_clock::now();

                // Track click for 3-second glow color change
                if (state.leftButton && !m_lastLeftButtonState) {
                    m_clickAnimationStart = now;
                    m_clickX = state.x;
                    m_clickY = state.y;
                    m_clickAnimationActive = true;
                    m_lastClickTime = now; // For 3-second glow
                }
                m_lastLeftButtonState = state.leftButton;

                // Draw cursor highlight if enabled
                if (m_settings.highlightCursor) {
                    // Check if within 3 seconds of last click
                    float secondsSinceClick = std::chrono::duration<float>(now - m_lastClickTime).count();
                    bool useClickGlowColor = (secondsSinceClick <= 3.0f);

                    uint8_t glowR = useClickGlowColor ? m_settings.clickColorR : m_settings.highlightColorR;
                    uint8_t glowG = useClickGlowColor ? m_settings.clickColorG : m_settings.highlightColorG;
                    uint8_t glowB = useClickGlowColor ? m_settings.clickColorB : m_settings.highlightColorB;

                    m_mouseCapture->DrawCursorHighlight(
                        frame.texture.Get(), 0, 0, offsetX, offsetY,
                        m_settings.cursorHighlightRadius,
                        glowR, glowG, glowB, m_settings.highlightColorA
                    );
                }

                // Draw cursor
                m_mouseCapture->DrawCursorOnTexture(frame.texture.Get(), 0, 0, offsetX, offsetY);

                // Draw click animation if enabled
                if (m_settings.showClickAnimation) {
                    if (m_clickAnimationActive) {
                        float elapsed = std::chrono::duration<float>(now - m_clickAnimationStart).count();
                        float progress = elapsed / 0.3f;  // 300ms animation

                        if (progress < 1.0f) {
                            m_mouseCapture->DrawClickAnimation(
                                frame.texture.Get(), m_clickX, m_clickY, offsetX, offsetY,
                                progress,
                                m_settings.clickColorR,
                                m_settings.clickColorG,
                                m_settings.clickColorB
                            );
                        }
                        else {
                            m_clickAnimationActive = false;
                        }
                    }
                }
            }

            // Cross-adapter texture copy if needed
            ComPtr<ID3D11Texture2D> originalTexture = frame.texture;
            if (!m_isSameAdapter && !m_isUSBCapture) {
                // Allow all frames to be processed to maximize video quality

                D3D11_TEXTURE2D_DESC srcTexDesc;
                frame.texture->GetDesc(&srcTexDesc);

                // Ensure we have a matching staging texture on the capture device
                if (m_captureStagingTexture) {
                    D3D11_TEXTURE2D_DESC stgDesc;
                    m_captureStagingTexture->GetDesc(&stgDesc);
                    if (stgDesc.Width != srcTexDesc.Width || stgDesc.Height != srcTexDesc.Height || stgDesc.Format != srcTexDesc.Format) {
                        m_captureStagingTexture.Reset();
                    }
                }
                if (!m_captureStagingTexture) {
                    D3D11_TEXTURE2D_DESC desc = srcTexDesc;
                    desc.Usage = D3D11_USAGE_STAGING;
                    desc.BindFlags = 0;
                    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    desc.MiscFlags = 0;
                    m_captureD3D11Device->CreateTexture2D(&desc, nullptr, &m_captureStagingTexture);
                }

                if (m_captureStagingTexture) {
                    // Copy GPU texture to staging (on capture device)
                    m_captureD3D11Context->CopyResource(m_captureStagingTexture.Get(), frame.texture.Get());
                    m_captureD3D11Context->Flush();

                    D3D11_MAPPED_SUBRESOURCE mapped;
                    HRESULT hr = m_captureD3D11Context->Map(m_captureStagingTexture.Get(), 0, D3D11_MAP_READ, 0, &mapped);
                    if (SUCCEEDED(hr)) {
                        if (m_crossAdapterEncodeTexture) {
                            D3D11_TEXTURE2D_DESC encDesc;
                            m_crossAdapterEncodeTexture->GetDesc(&encDesc);
                            if (encDesc.Width != srcTexDesc.Width || encDesc.Height != srcTexDesc.Height || encDesc.Format != srcTexDesc.Format) {
                                m_crossAdapterEncodeTexture.Reset();
                            }
                        }
                        if (!m_crossAdapterEncodeTexture) {
                            D3D11_TEXTURE2D_DESC desc = srcTexDesc;
                            desc.Usage = D3D11_USAGE_DEFAULT;
                            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                            desc.CPUAccessFlags = 0;
                            desc.MiscFlags = 0;
                            m_sharedD3D11Device->CreateTexture2D(&desc, nullptr, &m_crossAdapterEncodeTexture);
                        }

                        if (m_crossAdapterEncodeTexture) {
                            m_sharedD3D11Context->UpdateSubresource(m_crossAdapterEncodeTexture.Get(), 0, nullptr, mapped.pData, mapped.RowPitch, 0);
                            frame.texture = m_crossAdapterEncodeTexture;
                        }
                        m_captureD3D11Context->Unmap(m_captureStagingTexture.Get(), 0);
                    }
                    else {
                        // Failed to map - skip this frame but return texture
                        if (m_frameCapture) m_frameCapture->ReturnTexture(originalTexture);
                        continue;
                    }
                }
            }

            if (!m_encoder || !m_diskWriter) break;

            encodedPackets.clear();
            if (m_encoder->EncodeFrame(frame, encodedPackets)) {
                firstFrameSent = true;

                // Ensure DiskWriter stream codec ID, color range, and extradata match the active encoder before header is written
                if (!encodedPackets.empty() && m_diskWriter && !m_diskWriter->IsHeaderWritten()) {
                    m_diskWriter->UpdateVideoCodecId(m_encoder->GetCodecId());
                    m_diskWriter->UpdateVideoColorRange(m_encoder->GetColorRange());
                    auto extradata = m_encoder->GetExtradata();
                    if (!extradata.empty()) {
                        m_diskWriter->UpdateVideoExtradata(extradata);
                    }
                }

                for (auto& packet : encodedPackets) {
                    WriteTask task;
                    task.pkt = std::move(packet.pkt);
                    // Guard against encoders (e.g. MFT/QSV) that drop or rewrite PTS out of QPC domain
                    int64_t validPts = packet.pts;
                    if (validPts == AV_NOPTS_VALUE || validPts <= 0 ||
                        std::llabs(validPts - static_cast<int64_t>(frame.timestamp)) > 10000000LL) {
                        validPts = static_cast<int64_t>(frame.timestamp);
                    }
                    m_lastEncodedVideoPts.store(validPts);
                    task.timestamp = static_cast<uint64_t>(validPts);
                    task.isVideo = true;
                    task.pts = validPts;
                    task.keyframe = packet.keyframe;
                    m_diskWriter->QueueWriteTask(std::move(task));
                }
            }

            // Return texture to pool
            if (m_isUSBCapture && m_usbCapture) {
                m_usbCapture->ReturnTexture(usbFrame.texture);
            }
            else if (m_isCameraCapture && m_cameraCapture) {
                m_cameraCapture->ReturnTexture(frame.texture);
            }
            else if (m_frameCapture) {
                m_frameCapture->ReturnTexture(originalTexture);
            }
        }
        spdlog::info("Processing thread exiting");
    }

    void AudioLoop() {
        spdlog::info("System audio loop started");
        AudioPacket packet;

        while (m_recording) {
            if (m_audioCapture && m_diskWriter && m_audioCapture->GetNextPacket(packet, 50)) {
                m_diskWriter->QueueAudioData(packet.data.data(), packet.data.size(), packet.timestamp, 0);
            }
        }
        spdlog::info("System audio loop exiting");
    }

    void MicAudioLoop() {
        spdlog::info("Microphone audio loop started");
        AudioPacket packet;

        while (m_recording) {
            if (m_micCapture && m_diskWriter && m_micCapture->GetNextPacket(packet, 50)) {
                m_diskWriter->QueueAudioData(packet.data.data(), packet.data.size(), packet.timestamp, 1);
            }
        }
        spdlog::info("Microphone audio loop exiting");
    }

    void USBAudioLoop() {
        spdlog::info("USB audio loop started");
        USBAudioPacket packet;

        while (m_recording) {
            if (m_usbAudioCapture && m_diskWriter && m_usbAudioCapture->GetNextPacket(packet, 50)) {
                m_diskWriter->QueueAudioData(packet.data.data(), packet.data.size(), packet.timestamp, 0);
            }
        }
        spdlog::info("USB audio loop exiting");
    }

    void SyncLoop() {
        spdlog::info("AV sync thread started");
        while (m_recording) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        spdlog::info("AV sync thread stopped");
    }

    // FIX: Helper function for consistent timestamp generation
    static uint64_t GetCurrentTimestampUs() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::high_resolution_clock::now().time_since_epoch()
        ).count();
    }

    std::unique_ptr<GPUDetector> m_gpuDetector;
    std::unique_ptr<VirtualDisplayManager> m_displayManager;
    std::unique_ptr<FrameCapture> m_frameCapture;
    std::unique_ptr<SimpleUSBCapture> m_usbCapture;
    std::unique_ptr<CameraCapture> m_cameraCapture;
    std::unique_ptr<USBAudioCapture> m_usbAudioCapture;
    std::unique_ptr<AudioCapture> m_audioCapture;
    std::unique_ptr<AudioCapture> m_micCapture;
    std::unique_ptr<HardwareEncoder> m_encoder;
    std::unique_ptr<DiskWriter> m_diskWriter;
    std::unique_ptr<MouseCapture> m_mouseCapture;  // Mouse cursor capture

    ComPtr<ID3D12Device> m_d3d12Device;
    ComPtr<ID3D11Device> m_sharedD3D11Device;
    ComPtr<ID3D11DeviceContext> m_sharedD3D11Context;
    ComPtr<ID3D11Device> m_captureD3D11Device;
    ComPtr<ID3D11DeviceContext> m_captureD3D11Context;
    ComPtr<ID3D11Texture2D> m_crossAdapterEncodeTexture;
    ComPtr<ID3D11Texture2D> m_captureStagingTexture;

    RecordingSettings m_settings;
    ExtendedGPUInfo m_gpuInfo;
    uint64_t m_systemMemory;

    std::atomic<bool> m_recording;
    std::atomic<bool> m_previewEnabled{ false };
    std::atomic<uint32_t> m_droppedFrames;
    std::atomic<uint64_t> m_cameraFrameCount{ 0 };
    bool m_isSameAdapter;
    bool m_isUSBCapture;
    bool m_isCameraCapture = false;

    // FIX: A/V sync - shared recording clock
    std::atomic<uint64_t> m_recordingStartTime;   // When recording started (common reference)
    std::atomic<uint64_t> m_firstVideoTimestamp;  // First video frame's device timestamp
    std::atomic<int64_t> m_lastEncodedVideoPts{ 0 };

    // Mouse click animation state
    bool m_lastLeftButtonState = false;
    bool m_clickAnimationActive = false;
    std::chrono::steady_clock::time_point m_clickAnimationStart;
    std::chrono::steady_clock::time_point m_lastClickTime;
    int m_clickX = 0;
    int m_clickY = 0;

    std::thread m_processThread;
    std::thread m_syncThread;
    std::thread m_audioThread;
    std::thread m_micThread;
    std::thread m_usbAudioThread;  // FIX: Separate thread for USB audio
    std::string m_lastRemuxedMp4Path;

    std::function<void(const std::string&)> m_statusCallback;
    std::function<void(const std::string&)> m_errorCallback;
};

inline std::unique_ptr<IRecordingEngine> CreateRecordingEngine() {
    return std::make_unique<RecordingPipeline>();
}