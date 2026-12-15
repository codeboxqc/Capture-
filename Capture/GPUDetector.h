#pragma once
#include "RecordingEngine.h"

class GPUDetector {
public:
    GPUDetector() = default;
    ~GPUDetector() = default;

    std::vector<ExtendedGPUInfo> DetectGPUs() {
        std::vector<ExtendedGPUInfo> gpus;
        std::vector<ExtendedGPUInfo> softwareGpus;

        // Try DXGI 1.6 first, fall back to 1.1 for older systems
        ComPtr<IDXGIFactory6> factory6;
        ComPtr<IDXGIFactory1> factory1;
        
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory6));
        if (FAILED(hr)) {
            hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory1));
            if (FAILED(hr)) {
                spdlog::error("Failed to create DXGI factory: 0x{:08X}", static_cast<uint32_t>(hr));
                gpus.push_back(CreateSoftwareFallbackAdapter());
                return gpus;
            }
        }

        UINT adapterIndex = 0;
        
        while (true) {
            ComPtr<IDXGIAdapter1> adapter1;
            ComPtr<IDXGIAdapter4> adapter4;
            
            if (factory6) {
                hr = factory6->EnumAdapterByGpuPreference(
                    adapterIndex, 
                    DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                    IID_PPV_ARGS(&adapter4));
            } else {
                hr = factory1->EnumAdapters1(adapterIndex, &adapter1);
            }
            
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            
            if (FAILED(hr)) {
                adapterIndex++;
                continue;
            }
            
            ExtendedGPUInfo info = {};
            info.encoderType = EncoderType::SOFTWARE;
            info.supportsAV1 = false;
            info.supportsHDR = false;
            info.dedicatedVideoMemory = 0;
            info.sharedSystemMemory = 0;
            info.performanceScore = 0.0;
            info.isSoftwareAdapter = false;
            info.hasConnectedDisplays = false;
            info.connectedOutputs = 0;
            info.capabilities = {};
            
            bool gotDesc = false;
            DXGI_ADAPTER_DESC1 desc1 = {};
            
            if (adapter4) {
                DXGI_ADAPTER_DESC3 desc3 = {};
                if (SUCCEEDED(adapter4->GetDesc3(&desc3))) {
                    info.name = desc3.Description;
                    info.vendorId = std::to_wstring(desc3.VendorId);
                    info.dedicatedVideoMemory = desc3.DedicatedVideoMemory;
                    info.sharedSystemMemory = desc3.SharedSystemMemory;
                    info.adapterLuid = desc3.AdapterLuid;
                    desc1.VendorId = desc3.VendorId;
                    desc1.DeviceId = desc3.DeviceId;
                    desc1.Flags = desc3.Flags;
                    gotDesc = true;
                }
            } else if (adapter1) {
                if (SUCCEEDED(adapter1->GetDesc1(&desc1))) {
                    info.name = desc1.Description;
                    info.vendorId = std::to_wstring(desc1.VendorId);
                    info.dedicatedVideoMemory = desc1.DedicatedVideoMemory;
                    info.sharedSystemMemory = desc1.SharedSystemMemory;
                    info.adapterLuid = desc1.AdapterLuid;
                    gotDesc = true;
                }
            }
            
            if (!gotDesc) {
                adapterIndex++;
                continue;
            }

            // Deduplicate adapters by LUID
            bool alreadySeen = false;
            for (const auto& existing : gpus) {
                if (existing.adapterLuid.LowPart == info.adapterLuid.LowPart &&
                    existing.adapterLuid.HighPart == info.adapterLuid.HighPart &&
                    (info.adapterLuid.LowPart != 0 || info.adapterLuid.HighPart != 0)) {
                    alreadySeen = true;
                    break;
                }
            }
            for (const auto& existing : softwareGpus) {
                if (existing.adapterLuid.LowPart == info.adapterLuid.LowPart &&
                    existing.adapterLuid.HighPart == info.adapterLuid.HighPart &&
                    (info.adapterLuid.LowPart != 0 || info.adapterLuid.HighPart != 0)) {
                    alreadySeen = true;
                    break;
                }
            }
            if (alreadySeen) {
                adapterIndex++;
                continue;
            }

            IDXGIAdapter* baseAdapter = adapter4 ? static_cast<IDXGIAdapter*>(adapter4.Get()) 
                                                  : static_cast<IDXGIAdapter*>(adapter1.Get());

            // Query UMD driver version
            if (baseAdapter) {
                LARGE_INTEGER umdVersion = {};
                if (SUCCEEDED(baseAdapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVersion))) {
                    uint16_t p1 = static_cast<uint16_t>((umdVersion.QuadPart >> 48) & 0xFFFF);
                    uint16_t p2 = static_cast<uint16_t>((umdVersion.QuadPart >> 32) & 0xFFFF);
                    uint16_t p3 = static_cast<uint16_t>((umdVersion.QuadPart >> 16) & 0xFFFF);
                    uint16_t p4 = static_cast<uint16_t>(umdVersion.QuadPart & 0xFFFF);
                    char verBuf[64];
                    snprintf(verBuf, sizeof(verBuf), "%u.%u.%u.%u", p1, p2, p3, p4);
                    info.driverVersion = verBuf;
                }

                // Count connected display outputs on this adapter
                ComPtr<IDXGIOutput> output;
                for (UINT outIdx = 0; SUCCEEDED(baseAdapter->EnumOutputs(outIdx, &output)); ++outIdx) {
                    DXGI_OUTPUT_DESC outDesc = {};
                    if (SUCCEEDED(output->GetDesc(&outDesc)) && outDesc.AttachedToDesktop) {
                        info.connectedOutputs++;
                    }
                    output.Reset();
                }
                info.hasConnectedDisplays = (info.connectedOutputs > 0);
            }
            
            // Handle software adapters (Microsoft Basic Render Driver / WARP) as fallback
            if ((desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (desc1.VendorId == 0x1414 && desc1.DeviceId == 0x008C)) {
                info.isSoftwareAdapter = true;
                info.encoderType = EncoderType::SOFTWARE;
                info.capabilities.supportsH264Encode = true;
                info.capabilities.supportsH264Decode = true;
                info.capabilities.supportsH265Decode = true;
                info.capabilities.supportsHardwareAcceleration = false;
                info.capabilities.maxFramerate = 60;
                info.capabilities.maxEncodedResolution = 3840;
                info.performanceScore = 10.0;
                softwareGpus.push_back(info);
                adapterIndex++;
                continue;
            }
            
            // Detect vendor and capabilities
            if (desc1.VendorId == 0x10DE) {
                info.encoderType = EncoderType::NVIDIA_NVENC;
                DetectNVIDIACapabilities(desc1.DeviceId, info);
            }
            else if (desc1.VendorId == 0x1002 || desc1.VendorId == 0x1022) {
                info.encoderType = EncoderType::AMD_AMF;
                DetectAMDCapabilities(desc1.DeviceId, info);
            }
            else if (desc1.VendorId == 0x8086) {
                info.encoderType = EncoderType::INTEL_QSV;
                DetectIntelCapabilities(desc1.DeviceId, info);
            }
            else {
                // Qualcomm / ARM / unknown vendor - supports Media Foundation H.264/HEVC
                info.encoderType = EncoderType::SOFTWARE;
                info.capabilities.supportsH264Encode = true;
                info.capabilities.supportsH265Encode = true;
                info.capabilities.supportsH264Decode = true;
                info.capabilities.supportsH265Decode = true;
                info.capabilities.supportsHardwareAcceleration = false;
                info.capabilities.maxFramerate = 60;
                info.capabilities.maxEncodedResolution = 3840;
            }

            // Check HDR support across all outputs on this adapter
            info.capabilities.supportsHDR = CheckHDRSupport(baseAdapter);
            info.supportsHDR = info.capabilities.supportsHDR;
            
            // Calculate performance score
            info.performanceScore = CalculatePerformanceScore(info);

            spdlog::info("Detected GPU: {} (Vendor: 0x{:04X}, Driver: {}, Outputs: {}, Score: {:.1f})",
                WStringToString(info.name), desc1.VendorId,
                info.driverVersion.empty() ? "N/A" : info.driverVersion,
                info.connectedOutputs, info.performanceScore);
            gpus.push_back(info);
            
            adapterIndex++;
        }

        // Sort hardware GPUs by performance score (highest first)
        std::sort(gpus.begin(), gpus.end(), [](const ExtendedGPUInfo& a, const ExtendedGPUInfo& b) { 
            return a.performanceScore > b.performanceScore; 
        });

        // If no hardware GPUs were detected (e.g., VM, Basic Render Driver, headless PC),
        // include software adapters so capture & encoding always have a valid adapter entry.
        if (gpus.empty()) {
            if (!softwareGpus.empty()) {
                spdlog::warn("No hardware GPU detected; using software adapter: {}",
                    WStringToString(softwareGpus[0].name));
                gpus = std::move(softwareGpus);
            } else {
                spdlog::warn("No DXGI adapters found; synthesizing CPU/WARP fallback adapter");
                gpus.push_back(CreateSoftwareFallbackAdapter());
            }
        }
        
        spdlog::info("Total usable GPUs detected: {}", gpus.size());
        return gpus;
    }

    ExtendedGPUInfo GetOptimalGPU() {
        auto gpus = DetectGPUs();
        if (gpus.empty()) {
            return CreateSoftwareFallbackAdapter();
        }
        return gpus[0];
    }
    
    bool TryGetOptimalGPU(ExtendedGPUInfo& outGPU) {
        auto gpus = DetectGPUs();
        if (gpus.empty()) {
            outGPU = CreateSoftwareFallbackAdapter();
            return true;
        }
        outGPU = gpus[0];
        return true;
    }

    uint64_t GetSystemMemory() {
        MEMORYSTATUSEX status = {};
        status.dwLength = sizeof(status);
        if (!GlobalMemoryStatusEx(&status)) {
            spdlog::warn("Failed to get system memory info");
            return 0;
        }
        return status.ullTotalPhys;
    }

    ExtendedGPUInfo GetGPUByIndex(size_t index) {
        auto gpus = DetectGPUs();
        if (gpus.empty()) {
            return CreateSoftwareFallbackAdapter();
        }
        if (index >= gpus.size()) {
            spdlog::warn("GPU index {} out of range (available: {}), falling back to GPU 0", index, gpus.size());
            return gpus[0];
        }
        return gpus[index];
    }
    
    bool TryGetGPUByIndex(size_t index, ExtendedGPUInfo& outGPU) {
        auto gpus = DetectGPUs();
        if (gpus.empty()) {
            outGPU = CreateSoftwareFallbackAdapter();
            return true;
        }
        if (index >= gpus.size()) {
            outGPU = gpus[0];
            return true;
        }
        outGPU = gpus[index];
        return true;
    }

private:
    static ExtendedGPUInfo CreateSoftwareFallbackAdapter() {
        ExtendedGPUInfo info = {};
        info.name = L"Microsoft Basic Render Driver (CPU/WARP Fallback)";
        info.vendorId = L"5140";
        info.encoderType = EncoderType::SOFTWARE;
        info.isSoftwareAdapter = true;
        info.supportsAV1 = false;
        info.supportsHDR = false;
        info.capabilities.supportsH264Encode = true;
        info.capabilities.supportsH264Decode = true;
        info.capabilities.supportsH265Decode = true;
        info.capabilities.supportsHardwareAcceleration = false;
        info.capabilities.maxFramerate = 60;
        info.capabilities.maxEncodedResolution = 3840;
        info.driverVersion = "WARP";
        info.performanceScore = 10.0;
        return info;
    }

    // Helper to convert wstring to string for logging
    static std::string WStringToString(const std::wstring& wstr) {
        if (wstr.empty()) return std::string();
        int size = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
        std::string str(size, 0);
        WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), &str[0], size, nullptr, nullptr);
        return str;
    }

    void DetectNVIDIACapabilities(UINT deviceId, ExtendedGPUInfo& info) {
        // NVIDIA Device ID ranges:
        // RTX 50 series (Blackwell): 0x2900 - 0x2FFF (AV1 encode support)
        // RTX 40 series (Ada): 0x2600 - 0x28FF (AV1 encode support)
        // RTX 30 series (Ampere): 0x2200 - 0x25FF (AV1 decode)
        // RTX 20 / GTX 16 series (Turing): 0x1E00 - 0x21FF
        // GTX 10 series (Pascal): 0x1B00 - 0x1DFF
        
        info.supportsAV1 = (deviceId >= 0x2600 && deviceId <= 0x2FFF);
        
        info.capabilities.supportsH264Encode = true;
        info.capabilities.supportsH265Encode = (deviceId >= 0x1300); // Maxwell GM206+ and newer
        info.capabilities.supportsH264Decode = true;
        info.capabilities.supportsH265Decode = true;
        info.capabilities.supportsAV1Encode = info.supportsAV1;
        info.capabilities.supportsAV1Decode = (deviceId >= 0x2200);  // RTX 30 series and newer
        info.capabilities.supportsHardwareAcceleration = true;
        info.capabilities.maxFramerate = 240;
        info.capabilities.maxEncodedResolution = (deviceId >= 0x1B00) ? 8192 : 4096;
        info.capabilities.supportsLowLatency = (deviceId >= 0x1E00);
    }

    void DetectAMDCapabilities(UINT deviceId, ExtendedGPUInfo& info) {
        // AMD Device ID ranges:
        // RX 7000/8000/9000 series & RDNA3/4 APUs: 0x7400 - 0x76FF, 0x15BF, 0x15C8, 0x1900 (AV1 encode support)
        // RX 6000 series (RDNA2): 0x73A0 - 0x73FF (AV1 decode only)
        // RX 5000 series (RDNA1): 0x7310 - 0x739F
        
        info.supportsAV1 = (deviceId >= 0x7400 && deviceId <= 0x76FF) ||
                           (deviceId == 0x15BF || deviceId == 0x15C8);
        
        info.capabilities.supportsH264Encode = true;
        info.capabilities.supportsH265Encode = true;
        info.capabilities.supportsH264Decode = true;
        info.capabilities.supportsH265Decode = true;
        info.capabilities.supportsAV1Encode = info.supportsAV1;
        info.capabilities.supportsAV1Decode = (deviceId >= 0x73A0) || info.supportsAV1;
        info.capabilities.supportsHardwareAcceleration = true;
        info.capabilities.maxFramerate = 120;
        info.capabilities.maxEncodedResolution = 4096;
        info.capabilities.supportsLowLatency = (deviceId >= 0x7310) || info.supportsAV1;
    }

    void DetectIntelCapabilities(UINT deviceId, ExtendedGPUInfo& info) {
        // Intel Device ID ranges:
        // Arc Alchemist / Battlemage & Meteor/Lunar/Arrow Lake: 0x5690-0x56FF, 0x6400-0x64FF, 0x7D00-0x7DFF, 0xE200-0xE2FF
        // Iris Xe / UHD Gen12+: 0x4600-0x46FF, 0x9A00-0x9AFF, 0xA700-0xA7FF
        
        info.supportsAV1 = (deviceId >= 0x5690 && deviceId <= 0x56FF) ||
                           (deviceId >= 0x6400 && deviceId <= 0x64FF) ||
                           (deviceId >= 0x7D00 && deviceId <= 0x7DFF) ||
                           (deviceId >= 0xE200 && deviceId <= 0xE2FF);
        
        info.capabilities.supportsH264Encode = true;
        info.capabilities.supportsH265Encode = true;
        info.capabilities.supportsH264Decode = true;
        info.capabilities.supportsH265Decode = true;
        info.capabilities.supportsAV1Encode = info.supportsAV1;
        info.capabilities.supportsAV1Decode = info.supportsAV1 ||
                                              (deviceId >= 0x4600 && deviceId <= 0x46FF) ||
                                              (deviceId >= 0x9A00 && deviceId <= 0x9AFF) ||
                                              (deviceId >= 0xA700 && deviceId <= 0xA7FF);
        info.capabilities.supportsHardwareAcceleration = true;
        info.capabilities.maxFramerate = 120;
        info.capabilities.maxEncodedResolution = 4096;
        info.capabilities.supportsLowLatency = info.supportsAV1;
    }

    bool CheckHDRSupport(IDXGIAdapter* adapter) {
        if (!adapter) return false;
        
        ComPtr<IDXGIOutput> output;
        for (UINT outIdx = 0; SUCCEEDED(adapter->EnumOutputs(outIdx, &output)); ++outIdx) {
            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6))) {
                DXGI_OUTPUT_DESC1 desc1 = {};
                if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                    bool supportsHDR = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                                        desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ||
                                        desc1.BitsPerColor >= 10);
                    if (supportsHDR) return true;
                }
            }
            output.Reset();
        }
        
        return false;
    }

    double CalculatePerformanceScore(const ExtendedGPUInfo& gpu) {
        if (gpu.isSoftwareAdapter) return 10.0;

        double score = 0.0;
        
        // VRAM score (capped at 16GB)
        double dedicatedVRAM_GB = gpu.dedicatedVideoMemory / (1024.0 * 1024.0 * 1024.0);
        score += std::min(dedicatedVRAM_GB, 16.0) * 8.0;  // Max 128 points
        
        // Encoder support
        score += gpu.capabilities.supportsH264Encode ? 5.0 : 0.0;
        score += gpu.capabilities.supportsH265Encode ? 15.0 : 0.0;
        score += gpu.capabilities.supportsAV1Encode ? 25.0 : 0.0;
        
        // Hardware acceleration bonus
        score += gpu.capabilities.supportsHardwareAcceleration ? 30.0 : 0.0;
        
        // Low latency bonus
        score += gpu.capabilities.supportsLowLatency ? 10.0 : 0.0;
        
        // HDR bonus
        score += gpu.capabilities.supportsHDR ? 5.0 : 0.0;
        
        // High framerate bonus
        if (gpu.capabilities.maxFramerate >= 240) score += 10.0;
        else if (gpu.capabilities.maxFramerate >= 120) score += 5.0;
        
        return score;
    }
};
