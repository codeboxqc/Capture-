#pragma once
#include "RecordingEngine.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <cmath>
#include <algorithm>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

enum class AudioSourceType {
    SystemLoopback = 0,
    Microphone = 1
};

struct MicrophoneDeviceInfo {
    std::wstring id;
    std::string name;
    bool isDefault = false;
};

struct AudioPacket {
    std::vector<BYTE> data;
    uint64_t timestamp = 0;
    uint32_t sampleCount = 0;
    uint32_t bytesPerSample = 0;
};

class AudioCapture {
public:
    AudioCapture()
        : m_running(false)
        , m_sourceType(AudioSourceType::SystemLoopback)
        , m_sampleRate(48000)
        , m_bitDepth(32)
        , m_bytesPerSample(4)
        , m_channels(2)
        , m_nativeChannels(2)
        , m_isFloat(true)
    {
    }

    ~AudioCapture() {
        StopCapture();
    }

    static std::vector<MicrophoneDeviceInfo> EnumerateMicrophones() {
        std::vector<MicrophoneDeviceInfo> devices;
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool comInit = SUCCEEDED(hrCom);

        {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) && enumerator) {
                std::wstring defaultId;
                ComPtr<IMMDevice> defaultDev;
                if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &defaultDev)) ||
                    SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &defaultDev))) {
                    LPWSTR pwszDefId = nullptr;
                    if (defaultDev && SUCCEEDED(defaultDev->GetId(&pwszDefId)) && pwszDefId) {
                        defaultId = pwszDefId;
                        CoTaskMemFree(pwszDefId);
                    }
                }

                ComPtr<IMMDeviceCollection> collection;
                if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection)) && collection) {
                    UINT count = 0;
                    collection->GetCount(&count);
                    for (UINT i = 0; i < count; ++i) {
                        ComPtr<IMMDevice> ep;
                        if (FAILED(collection->Item(i, &ep)) || !ep) continue;

                        MicrophoneDeviceInfo info;
                        LPWSTR pwszId = nullptr;
                        if (SUCCEEDED(ep->GetId(&pwszId)) && pwszId) {
                            info.id = pwszId;
                            CoTaskMemFree(pwszId);
                        }
                        info.isDefault = (!defaultId.empty() && info.id == defaultId);

                        ComPtr<IPropertyStore> props;
                        if (SUCCEEDED(ep->OpenPropertyStore(STGM_READ, &props)) && props) {
                            PROPVARIANT varName;
                            PropVariantInit(&varName);
                            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) && varName.vt == VT_LPWSTR && varName.pwszVal) {
                                int needed = WideCharToMultiByte(CP_UTF8, 0, varName.pwszVal, -1, nullptr, 0, nullptr, nullptr);
                                if (needed > 1) {
                                    info.name.resize(needed - 1);
                                    WideCharToMultiByte(CP_UTF8, 0, varName.pwszVal, -1, &info.name[0], needed, nullptr, nullptr);
                                }
                            }
                            PropVariantClear(&varName);
                        }
                        if (info.name.empty()) {
                            info.name = "Microphone " + std::to_string(i + 1);
                        }
                        devices.push_back(std::move(info));
                    }
                }
            }
        }

        if (comInit) CoUninitialize();
        return devices;
    }

    bool Initialize(uint32_t requestedSampleRate, uint16_t requestedBitDepth,
                    AudioSourceType sourceType = AudioSourceType::SystemLoopback,
                    int32_t deviceIndex = -1) {
        (void)requestedBitDepth;
        m_sourceType = sourceType;
        const uint32_t targetRate = (requestedSampleRate >= 8000) ? requestedSampleRate : 48000;

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr) && hr != S_FALSE && hr != RPC_E_CHANGED_MODE) {
            spdlog::error("COM initialization failed: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&m_deviceEnumerator));
        if (FAILED(hr)) {
            spdlog::error("Failed to create device enumerator: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        m_device.Reset();
        if (sourceType == AudioSourceType::SystemLoopback) {
            hr = m_deviceEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &m_device);
            if (FAILED(hr)) {
                hr = m_deviceEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &m_device);
            }
        } else {
            if (deviceIndex >= 0) {
                ComPtr<IMMDeviceCollection> collection;
                if (SUCCEEDED(m_deviceEnumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection)) && collection) {
                    UINT count = 0;
                    collection->GetCount(&count);
                    if (static_cast<UINT>(deviceIndex) < count) {
                        collection->Item(static_cast<UINT>(deviceIndex), &m_device);
                    }
                }
            }
            if (!m_device) {
                hr = m_deviceEnumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &m_device);
                if (FAILED(hr)) {
                    hr = m_deviceEnumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &m_device);
                }
            }
        }

        if (!m_device) {
            spdlog::warn("Audio endpoint unavailable for {} (0x{:08X})",
                sourceType == AudioSourceType::Microphone ? "Microphone" : "System Loopback",
                static_cast<uint32_t>(hr));
            return false;
        }

        hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&m_audioClient);
        if (FAILED(hr) || !m_audioClient) {
            spdlog::error("Failed to activate audio client: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        const DWORD baseStreamFlags = (sourceType == AudioSourceType::SystemLoopback) ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        const REFERENCE_TIME bufferDuration = 20 * 10000; // 20ms buffer

        // 1. Primary WYSIWYG Path: Lock WASAPI directly to target sample rate (48,000 Hz) Stereo 32-bit IEEE Float
        // using Windows Audio Engine's high-quality SRC so System & Microphone clocks/rates match 1:1 with zero drift!
        WAVEFORMATEX lockedFormat = {};
        lockedFormat.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        lockedFormat.nChannels = 2;
        lockedFormat.nSamplesPerSec = targetRate;
        lockedFormat.wBitsPerSample = 32;
        lockedFormat.nBlockAlign = 8;
        lockedFormat.nAvgBytesPerSec = targetRate * 8;
        lockedFormat.cbSize = 0;

        hr = m_audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            baseStreamFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            bufferDuration,
            0,
            &lockedFormat,
            nullptr
        );

        if (SUCCEEDED(hr)) {
            m_nativeChannels = 2;
            m_channels = 2;
            m_sampleRate = targetRate;
            m_bitDepth = 32;
            m_bytesPerSample = 4;
            m_isFloat = true;
        } else {
            // 2. Fallback: Re-activate client and use device's native mix format (resampling later in DiskWriter if needed)
            m_audioClient.Reset();
            if (FAILED(m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&m_audioClient)) || !m_audioClient) {
                return false;
            }

            WAVEFORMATEX* mixFormat = nullptr;
            hr = m_audioClient->GetMixFormat(&mixFormat);
            if (FAILED(hr) || !mixFormat) {
                spdlog::error("Failed to get audio mix format");
                return false;
            }

            m_nativeChannels = mixFormat->nChannels;
            m_sampleRate = mixFormat->nSamplesPerSec;
            m_bitDepth = mixFormat->wBitsPerSample;
            m_bytesPerSample = m_bitDepth / 8;

            m_isFloat = false;
            if (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                m_isFloat = true;
            } else if (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                WAVEFORMATEXTENSIBLE* wfex = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mixFormat);
                if (IsEqualGUID(wfex->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                    m_isFloat = true;
                }
            }

            m_channels = 2;
            hr = m_audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                baseStreamFlags,
                bufferDuration,
                0,
                mixFormat,
                nullptr
            );

            if (FAILED(hr)) {
                m_audioClient.Reset();
                if (SUCCEEDED(m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&m_audioClient))) {
                    hr = m_audioClient->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        baseStreamFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                        bufferDuration,
                        0,
                        mixFormat,
                        nullptr
                    );
                }
            }

            CoTaskMemFree(mixFormat);
            if (FAILED(hr)) {
                spdlog::error("Failed to initialize audio client: 0x{:08X}", static_cast<uint32_t>(hr));
                return false;
            }
        }

        hr = m_audioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&m_captureClient);
        if (FAILED(hr) || !m_captureClient) {
            spdlog::error("Failed to get capture client: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        spdlog::info("AudioCapture ({}) initialized: {}Hz / {}-bit / {}ch (Native {}ch, {})",
            sourceType == AudioSourceType::Microphone ? "Microphone" : "System Loopback",
            m_sampleRate, m_bitDepth, m_channels, m_nativeChannels, m_isFloat ? "Float" : "Int PCM");
        return true;
    }

    uint32_t GetSampleRate() const { return m_sampleRate; }
    uint16_t GetBitDepth() const { return m_bitDepth; }
    uint16_t GetChannels() const { return m_channels; }
    bool IsFloat() const { return m_isFloat; }
    AudioSourceType GetSourceType() const { return m_sourceType; }

    bool StartCapture() {
        if (!m_audioClient) return false;
        HRESULT hr = m_audioClient->Start();
        if (FAILED(hr)) {
            spdlog::error("Failed to start audio client: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        m_running = true;
        m_captureThread = std::thread(&AudioCapture::CaptureLoop, this);
        return true;
    }

    void StopCapture() {
        m_running = false;
        m_packetAvailable.notify_all();
        if (m_captureThread.joinable()) m_captureThread.join();
        if (m_audioClient) m_audioClient->Stop();

        std::lock_guard<std::mutex> lock(m_packetMutex);
        std::queue<AudioPacket> empty;
        std::swap(m_packetQueue, empty);
    }

    bool GetNextPacket(AudioPacket& packet, uint32_t timeoutMs = 100) {
        std::unique_lock<std::mutex> lock(m_packetMutex);

        if (m_packetQueue.empty()) {
            if (!m_packetAvailable.wait_for(lock,
                std::chrono::milliseconds(timeoutMs),
                [this] { return !m_packetQueue.empty() || !m_running; })) {
                return false;
            }
        }

        if (m_packetQueue.empty()) return false;
        packet = std::move(m_packetQueue.front());
        m_packetQueue.pop();
        return true;
    }

private:
    void DownmixToStereo(const BYTE* src, BYTE* dst, UINT32 numFrames) {
        if (m_isFloat && m_bytesPerSample == 4) {
            const float* in = reinterpret_cast<const float*>(src);
            float* out = reinterpret_cast<float*>(dst);

            if (m_nativeChannels == 2) {
                memcpy(dst, src, numFrames * 2 * sizeof(float));
            }
            else if (m_nativeChannels == 1) { // Mono microphone -> centered Stereo
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float s = in[i];
                    out[i * 2 + 0] = s;
                    out[i * 2 + 1] = s;
                }
            }
            else if (m_nativeChannels == 6) { // 5.1 Surround
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float fl = in[i * 6 + 0];
                    float fr = in[i * 6 + 1];
                    float fc = in[i * 6 + 2];
                    float lfe = in[i * 6 + 3];
                    float bl = in[i * 6 + 4];
                    float br = in[i * 6 + 5];

                    out[i * 2 + 0] = std::clamp(fl + 0.707f * fc + 0.707f * bl + 0.5f * lfe, -1.0f, 1.0f);
                    out[i * 2 + 1] = std::clamp(fr + 0.707f * fc + 0.707f * br + 0.5f * lfe, -1.0f, 1.0f);
                }
            }
            else if (m_nativeChannels == 8) { // 7.1 Surround
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float fl = in[i * 8 + 0];
                    float fr = in[i * 8 + 1];
                    float fc = in[i * 8 + 2];
                    float lfe = in[i * 8 + 3];
                    float bl = in[i * 8 + 4];
                    float br = in[i * 8 + 5];
                    float sl = in[i * 8 + 6];
                    float sr = in[i * 8 + 7];

                    out[i * 2 + 0] = std::clamp(fl + 0.707f * fc + 0.5f * (bl + sl) + 0.5f * lfe, -1.0f, 1.0f);
                    out[i * 2 + 1] = std::clamp(fr + 0.707f * fc + 0.5f * (br + sr) + 0.5f * lfe, -1.0f, 1.0f);
                }
            }
            else {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    out[i * 2 + 0] = in[i * m_nativeChannels + 0];
                    out[i * 2 + 1] = in[i * m_nativeChannels + (m_nativeChannels > 1 ? 1 : 0)];
                }
            }
        }
        else if (m_bytesPerSample == 2) { // 16-bit Integer PCM
            const int16_t* in = reinterpret_cast<const int16_t*>(src);
            int16_t* out = reinterpret_cast<int16_t*>(dst);

            for (UINT32 i = 0; i < numFrames; ++i) {
                out[i * 2 + 0] = in[i * m_nativeChannels + 0];
                out[i * 2 + 1] = in[i * m_nativeChannels + (m_nativeChannels > 1 ? 1 : 0)];
            }
        }
        else {
            for (UINT32 i = 0; i < numFrames; ++i) {
                if (m_nativeChannels == 1) {
                    memcpy(dst + (i * 2 + 0) * m_bytesPerSample, src + i * m_bytesPerSample, m_bytesPerSample);
                    memcpy(dst + (i * 2 + 1) * m_bytesPerSample, src + i * m_bytesPerSample, m_bytesPerSample);
                } else {
                    memcpy(dst + i * 2 * m_bytesPerSample, src + i * m_nativeChannels * m_bytesPerSample, 2 * m_bytesPerSample);
                }
            }
        }
    }

    void CaptureLoop() {
        DWORD mmcssTaskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTaskIdx);

        spdlog::info("Audio capture thread ({}) started ({}Hz / {}-bit)",
            m_sourceType == AudioSourceType::Microphone ? "Mic" : "System",
            m_sampleRate, m_bitDepth);

        const uint32_t targetFrameSize = m_channels * m_bytesPerSample;
        LARGE_INTEGER qpcFreq;
        QueryPerformanceFrequency(&qpcFreq);
        uint64_t lastPacketEndUs = 0;

        while (m_running) {
            UINT32 nextPacketSize = 0;
            HRESULT hr = m_captureClient->GetNextPacketSize(&nextPacketSize);
            if (FAILED(hr)) break;

            if (nextPacketSize == 0) {
                // Windows 11 idle state: sleep briefly and emit continuous silent frames if endpoint is idle >= 20ms
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                LARGE_INTEGER qpcNow;
                QueryPerformanceCounter(&qpcNow);
                const uint64_t qpcRaw = static_cast<uint64_t>(qpcNow.QuadPart);
                const uint64_t qpcDen = static_cast<uint64_t>(qpcFreq.QuadPart);
                uint64_t nowUs = (qpcDen > 0) ? ((qpcRaw / qpcDen) * 1000000ULL + ((qpcRaw % qpcDen) * 1000000ULL) / qpcDen) : 0ULL;
                if (lastPacketEndUs == 0) {
                    lastPacketEndUs = nowUs;
                } else if (nowUs >= lastPacketEndUs + 20000ULL) {
                    UINT32 silentFrames = m_sampleRate / 50; // 20ms of silence
                    AudioPacket silentPacket;
                    silentPacket.timestamp = lastPacketEndUs;
                    silentPacket.sampleCount = silentFrames;
                    silentPacket.bytesPerSample = m_bytesPerSample;
                    silentPacket.data.assign(static_cast<size_t>(silentFrames) * targetFrameSize, 0);
                    lastPacketEndUs += (static_cast<uint64_t>(silentFrames) * 1000000ULL) / m_sampleRate;
                    {
                        std::lock_guard<std::mutex> lock(m_packetMutex);
                        if (m_packetQueue.size() > 300) m_packetQueue.pop();
                        m_packetQueue.push(std::move(silentPacket));
                    }
                    m_packetAvailable.notify_one();
                }
                continue;
            }

            while (nextPacketSize > 0 && m_running) {
                BYTE* data = nullptr;
                UINT32 numFramesAvailable = 0;
                DWORD flags = 0;
                UINT64 devPos = 0, qpcPos = 0;

                hr = m_captureClient->GetBuffer(&data, &numFramesAvailable, &flags, &devPos, &qpcPos);

                if (SUCCEEDED(hr)) {
                    AudioPacket packet;

                    LARGE_INTEGER qpcNow;
                    QueryPerformanceCounter(&qpcNow);
                    const uint64_t qpcRaw = static_cast<uint64_t>(qpcNow.QuadPart);
                    const uint64_t qpcDen = static_cast<uint64_t>(qpcFreq.QuadPart);
                    uint64_t nowUs = (qpcDen > 0) ? ((qpcRaw / qpcDen) * 1000000ULL + ((qpcRaw % qpcDen) * 1000000ULL) / qpcDen) : 0ULL;
                    uint64_t durationUs = (static_cast<uint64_t>(numFramesAvailable) * 1000000ULL) / m_sampleRate;
                    if (lastPacketEndUs > 0 && nowUs < lastPacketEndUs + durationUs && lastPacketEndUs <= nowUs + 50000ULL) {
                        packet.timestamp = lastPacketEndUs;
                    } else {
                        packet.timestamp = (nowUs > durationUs) ? (nowUs - durationUs) : nowUs;
                    }
                    lastPacketEndUs = packet.timestamp + durationUs;

                    packet.sampleCount = numFramesAvailable;
                    packet.bytesPerSample = m_bytesPerSample;

                    size_t outputDataSize = static_cast<size_t>(numFramesAvailable) * targetFrameSize;
                    packet.data.resize(outputDataSize);

                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        memset(packet.data.data(), 0, outputDataSize);
                    }
                    else if (data) {
                        DownmixToStereo(data, packet.data.data(), numFramesAvailable);
                    }

                    {
                        std::lock_guard<std::mutex> lock(m_packetMutex);
                        if (m_packetQueue.size() > 300) m_packetQueue.pop();
                        m_packetQueue.push(std::move(packet));
                    }

                    m_packetAvailable.notify_one();
                    m_captureClient->ReleaseBuffer(numFramesAvailable);
                }

                if (FAILED(hr)) break;
                hr = m_captureClient->GetNextPacketSize(&nextPacketSize);
                if (FAILED(hr)) break;
            }
        }

        if (hMmcss) {
            AvRevertMmThreadCharacteristics(hMmcss);
        }
        spdlog::info("Audio capture thread ({}) stopped",
            m_sourceType == AudioSourceType::Microphone ? "Mic" : "System");
    }

    ComPtr<IMMDeviceEnumerator> m_deviceEnumerator;
    ComPtr<IMMDevice> m_device;
    ComPtr<IAudioClient> m_audioClient;
    ComPtr<IAudioCaptureClient> m_captureClient;

    std::atomic<bool> m_running;
    AudioSourceType m_sourceType;
    std::thread m_captureThread;

    uint32_t m_sampleRate;
    uint16_t m_bitDepth;
    uint16_t m_bytesPerSample;
    uint16_t m_channels;
    uint16_t m_nativeChannels;
    bool m_isFloat;

    std::queue<AudioPacket> m_packetQueue;
    std::mutex m_packetMutex;
    std::condition_variable m_packetAvailable;
};
