#pragma once
#include "RecordingEngine.h"
#include <devicetopology.h>
#include <ksmedia.h>
#include <functiondiscoverykeys_devpkey.h>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <cmath>
#include <cctype>
#include <cwctype>
#include <sstream>

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

// USB Audio device info (enumerated via Windows Core Audio WASAPI)
struct USBAudioDeviceInfo {
    std::string name;               // Full friendly name, e.g. "HDMI (USB Capture HDMI)"
    std::string interfaceName;      // Adapter/device name, e.g. "USB Capture HDMI"
    std::string symbolicLink;       // Underlying KS/PnP device path (contains VID_xxxx&PID_xxxx)
    std::wstring endpointId;        // Stable WASAPI endpoint ID
    GUID containerId = GUID_NULL;   // Physical USB device container GUID (shared by video + audio)
    uint16_t vendorId = 0;
    uint16_t productId = 0;
    int index = 0;
    bool isCapture = true;
    bool isCaptureCardAudio = false;
};

// Audio packet from USB capture
struct USBAudioPacket {
    std::vector<uint8_t> data;
    uint64_t timestamp = 0;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
};

class USBAudioCapture {
public:
    USBAudioCapture()
        : m_running(false)
        , m_sampleRate(48000)
        , m_channels(2)
        , m_nativeChannels(2)
        , m_bitsPerSample(32)
        , m_bytesPerSample(4)
        , m_isFloat(true)
        , m_comInitialized(false)
        , m_bufferSize(64)
        , m_packetsProcessed(0)
    {
    }

    ~USBAudioCapture() {
        Stop();
        Shutdown();
    }

    // Overflow-safe QPC timestamp in microseconds (immune to 21-day uptime uint64 overflow)
    static inline uint64_t QueryQpcUs() {
        LARGE_INTEGER freq = {}, now = {};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        if (freq.QuadPart <= 0) return 0;
        const uint64_t q = static_cast<uint64_t>(now.QuadPart);
        const uint64_t f = static_cast<uint64_t>(freq.QuadPart);
        return (q / f) * 1000000ULL + ((q % f) * 1000000ULL) / f;
    }

    // Enumerate all active audio capture devices via WASAPI, sorting USB capture card audio first
    static std::vector<USBAudioDeviceInfo> EnumerateAudioDevices() {
        std::vector<USBAudioDeviceInfo> devices;

        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool shouldUninit = SUCCEEDED(hrCom);

        {
            ComPtr<IMMDeviceEnumerator> enumerator;
            HRESULT hr = CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

            if (SUCCEEDED(hr) && enumerator) {
                ComPtr<IMMDeviceCollection> collection;
                hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
                if (SUCCEEDED(hr) && collection) {
                    UINT count = 0;
                    collection->GetCount(&count);

                    for (UINT i = 0; i < count; ++i) {
                        ComPtr<IMMDevice> ep;
                        if (FAILED(collection->Item(i, &ep)) || !ep) continue;

                        USBAudioDeviceInfo info;
                        info.isCapture = true;

                        LPWSTR pwszId = nullptr;
                        if (SUCCEEDED(ep->GetId(&pwszId)) && pwszId) {
                            info.endpointId = pwszId;
                            CoTaskMemFree(pwszId);
                        }

                        // Query FriendlyName, InterfaceFriendlyName (adapter name), and ContainerId
                        ComPtr<IPropertyStore> props;
                        if (SUCCEEDED(ep->OpenPropertyStore(STGM_READ, &props)) && props) {
                            info.name = ReadStringProp(props.Get(), kPkeyDeviceFriendlyName);
                            info.interfaceName = ReadStringProp(props.Get(), kPkeyDeviceInterfaceFriendlyName);
                            info.containerId = ReadGuidProp(props.Get(), kPkeyDeviceContainerId);
                        }

                        if (info.name.empty()) {
                            info.name = "Audio Capture Device " + std::to_string(i + 1);
                        }

                        // Traverse IDeviceTopology -> parent hardware filter to extract USB VID/PID
                        ComPtr<IDeviceTopology> endpointTopo;
                        if (SUCCEEDED(ep->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(endpointTopo.GetAddressOf()))) && endpointTopo) {
                            ComPtr<IConnector> connFrom;
                            if (SUCCEEDED(endpointTopo->GetConnector(0, &connFrom)) && connFrom) {
                                ComPtr<IConnector> connTo;
                                if (SUCCEEDED(connFrom->GetConnectedTo(&connTo)) && connTo) {
                                    ComPtr<IPart> part;
                                    if (SUCCEEDED(connTo.As(&part)) && part) {
                                        ComPtr<IDeviceTopology> parentTopo;
                                        if (SUCCEEDED(part->GetTopologyObject(&parentTopo)) && parentTopo) {
                                            LPWSTR pwszParentId = nullptr;
                                            if (SUCCEEDED(parentTopo->GetDeviceId(&pwszParentId)) && pwszParentId) {
                                                info.symbolicLink = WideToUtf8(pwszParentId);
                                                ExtractVidPid(pwszParentId, info.vendorId, info.productId);
                                                CoTaskMemFree(pwszParentId);
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        info.isCaptureCardAudio = DetectCaptureCardAudio(info);
                        devices.push_back(std::move(info));
                    }
                }
            }
        }

        if (shouldUninit) {
            CoUninitialize();
        }

        // Put USB Capture Card audio endpoints (Magewell, Elgato, AVerMedia, HDMI, etc.) at the top
        std::stable_sort(devices.begin(), devices.end(), [](const USBAudioDeviceInfo& a, const USBAudioDeviceInfo& b) {
            if (a.isCaptureCardAudio != b.isCaptureCardAudio) {
                return a.isCaptureCardAudio > b.isCaptureCardAudio;
            }
            return a.name < b.name;
        });

        for (size_t i = 0; i < devices.size(); ++i) {
            devices[i].index = static_cast<int>(i);
            spdlog::info("Audio capture device [{}]: '{}' (Interface: '{}', VID:{:04X} PID:{:04X}, CaptureCard: {})",
                devices[i].index, devices[i].name, devices[i].interfaceName,
                devices[i].vendorId, devices[i].productId,
                devices[i].isCaptureCardAudio ? "YES" : "NO");
        }

        return devices;
    }

    // Multi-tier matcher pairing a USB video capture device with its corresponding USB audio endpoint
    // Matches by: 1) Physical USB ContainerId GUID, 2) Exact VID+PID, 3) Capture-card VID,
    //             4) Normalized FriendlyName / InterfaceFriendlyName / parentheses, 5) Token overlap
    static int FindMatchingAudioDevice(const std::string& videoDeviceName,
                                       uint16_t videoVendorId = 0,
                                       uint16_t videoProductId = 0,
                                       const std::string& videoSymbolicLink = "") {
        auto audioDevices = EnumerateAudioDevices();
        if (audioDevices.empty()) {
            spdlog::warn("No active WASAPI audio capture devices found");
            return -1;
        }

        if ((videoVendorId == 0 || videoProductId == 0) && !videoSymbolicLink.empty()) {
            std::wstring wLink = Utf8ToWide(videoSymbolicLink);
            ExtractVidPid(wLink.c_str(), videoVendorId, videoProductId);
        }

        GUID videoContainerId = GUID_NULL;
        if (!videoSymbolicLink.empty()) {
            QueryVideoInterfaceContainerId(videoSymbolicLink, videoContainerId);
        }

        const std::string normVideo = NormalizeName(videoDeviceName);
        const std::vector<std::string> videoTokens = TokenizeModelName(normVideo);

        spdlog::info("Matching USB audio for video '{}' (Norm: '{}', VID:{:04X} PID:{:04X})",
            videoDeviceName, normVideo, videoVendorId, videoProductId);

        int bestIdx = -1;
        int bestScore = 0;

        for (const auto& audio : audioDevices) {
            int score = 0;
            const std::string normAudio = NormalizeName(audio.name);
            const std::string normIface = NormalizeName(audio.interfaceName);

            // Tier 1: Exact physical USB device ContainerId GUID (distinguishes identical multi-card rigs!)
            if (!IsEqualGUID(videoContainerId, GUID_NULL) &&
                !IsEqualGUID(audio.containerId, GUID_NULL) &&
                IsEqualGUID(videoContainerId, audio.containerId)) {
                score += 10000;
            }

            // Tier 2: Exact USB VID + PID hardware match (e.g. Magewell VID 0x2935 + exact model PID)
            if (videoVendorId != 0 && videoProductId != 0 &&
                audio.vendorId == videoVendorId && audio.productId == videoProductId) {
                score += 5000;
            }
            // Tier 3: Same known capture card vendor ID (e.g. Magewell 0x2935)
            else if (videoVendorId != 0 && audio.vendorId == videoVendorId &&
                     IsKnownCaptureCardVendorId(videoVendorId)) {
                score += 2500;
            }

            // Tier 4: Interface name / Friendly name / Parentheses match
            if (!normVideo.empty()) {
                if (!normIface.empty() && (normIface == normVideo ||
                    normIface.find(normVideo) != std::string::npos ||
                    normVideo.find(normIface) != std::string::npos)) {
                    score += 1500;
                }
                if (!normAudio.empty() && (normAudio.find(normVideo) != std::string::npos ||
                    normVideo.find(normAudio) != std::string::npos)) {
                    score += 1200;
                }

                // Check inside parentheses of audio friendly name: e.g. "HDMI (USB Capture HDMI)"
                size_t pOpen = audio.name.find('(');
                size_t pClose = audio.name.rfind(')');
                if (pOpen != std::string::npos && pClose != std::string::npos && pClose > pOpen + 1) {
                    std::string normParens = NormalizeName(audio.name.substr(pOpen + 1, pClose - pOpen - 1));
                    if (!normParens.empty() && (normParens == normVideo ||
                        normParens.find(normVideo) != std::string::npos ||
                        normVideo.find(normParens) != std::string::npos)) {
                        score += 1400;
                    }
                }
            }

            // Tier 5: Distinctive model token overlap
            if (!videoTokens.empty()) {
                std::string combinedAudio = normAudio + " " + normIface;
                int matchedTokens = 0;
                for (const auto& tok : videoTokens) {
                    if (tok.size() >= 3 && combinedAudio.find(tok) != std::string::npos) {
                        matchedTokens++;
                    }
                }
                score += matchedTokens * 250;
            }

            // Prefer HDMI / Digital Audio Interface endpoints slightly when multiple sub-pins exist on the same card
            std::string lowerName = ToLowerAscii(audio.name);
            if (score > 0 && (lowerName.find("hdmi") != std::string::npos ||
                              lowerName.find("digital audio") != std::string::npos ||
                              lowerName.find("sdi") != std::string::npos)) {
                score += 100;
            }

            if (score > bestScore) {
                bestScore = score;
                bestIdx = audio.index;
            }
        }

        // Tier 6: If the video card is a known capture card and no direct match scored,
        // pick the only capture-card audio endpoint if exactly one exists.
        if (bestIdx < 0) {
            int singleCaptureIdx = -1;
            int captureCount = 0;
            for (const auto& audio : audioDevices) {
                if (audio.isCaptureCardAudio) {
                    singleCaptureIdx = audio.index;
                    captureCount++;
                }
            }
            if (captureCount == 1) {
                bestIdx = singleCaptureIdx;
                bestScore = 150;
            }
        }

        if (bestIdx >= 0 && bestIdx < static_cast<int>(audioDevices.size())) {
            spdlog::info("Matched USB audio device [{}] '{}' (score={}) for video '{}'",
                bestIdx, audioDevices[bestIdx].name, bestScore, videoDeviceName);
            return bestIdx;
        }

        spdlog::warn("No matching USB audio device found for: '{}'", videoDeviceName);
        return -1;
    }

    // Initialize WASAPI audio capture by explicit endpointId (preferred) or sorted EnumerateAudioDevices index
    bool Initialize(int deviceIndex, const std::wstring& preferredEndpointId = L"") {
        Stop();
        Shutdown();

        std::wstring targetEndpointId = preferredEndpointId;
        std::string resolvedName;

        if (targetEndpointId.empty()) {
            auto devices = EnumerateAudioDevices();
            if (deviceIndex < 0 || deviceIndex >= static_cast<int>(devices.size())) {
                spdlog::error("Invalid USB audio device index: {} (available: {})", deviceIndex, devices.size());
                return false;
            }
            targetEndpointId = devices[deviceIndex].endpointId;
            resolvedName = devices[deviceIndex].name;
        }

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            m_comInitialized = true;
        } else if (hr != RPC_E_CHANGED_MODE) {
            spdlog::error("USB audio COM initialization failed: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&m_deviceEnumerator));
        if (FAILED(hr) || !m_deviceEnumerator) {
            spdlog::error("USB audio failed to create IMMDeviceEnumerator: 0x{:08X}", static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        hr = m_deviceEnumerator->GetDevice(targetEndpointId.c_str(), &m_device);
        if (FAILED(hr) || !m_device) {
            spdlog::error("USB audio failed to open WASAPI endpoint (hr=0x{:08X})", static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        m_endpointId = targetEndpointId;

        if (resolvedName.empty()) {
            ComPtr<IPropertyStore> props;
            if (SUCCEEDED(m_device->OpenPropertyStore(STGM_READ, &props)) && props) {
                resolvedName = ReadStringProp(props.Get(), kPkeyDeviceFriendlyName);
            }
        }
        m_deviceName = resolvedName.empty() ? "USB Audio Capture" : resolvedName;

        hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(m_audioClient.GetAddressOf()));
        if (FAILED(hr) || !m_audioClient) {
            spdlog::error("USB audio failed to activate IAudioClient for '{}': 0x{:08X}",
                m_deviceName, static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        const REFERENCE_TIME bufferDuration = 20 * 10000; // 20 ms low-latency buffer

        // Primary path: Lock WASAPI directly to 48,000 Hz Stereo 32-bit IEEE Float via Windows Audio Engine SRC.
        // Works seamlessly with Magewell/Elgato/AVerMedia 16-bit/24-bit PCM and multi-channel HDMI endpoints!
        WAVEFORMATEX lockedFormat = {};
        lockedFormat.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        lockedFormat.nChannels = 2;
        lockedFormat.nSamplesPerSec = 48000;
        lockedFormat.wBitsPerSample = 32;
        lockedFormat.nBlockAlign = 8;
        lockedFormat.nAvgBytesPerSec = 48000 * 8;
        lockedFormat.cbSize = 0;

        hr = m_audioClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            bufferDuration,
            0,
            &lockedFormat,
            nullptr
        );

        if (SUCCEEDED(hr)) {
            m_sampleRate = 48000;
            m_nativeChannels = 2;
            m_channels = 2;
            m_bitsPerSample = 32;
            m_bytesPerSample = 4;
            m_isFloat = true;
        } else {
            spdlog::warn("USB audio '{}' auto-convert 48kHz float failed (0x{:08X}), falling back to native mix format",
                m_deviceName, static_cast<uint32_t>(hr));

            m_audioClient.Reset();
            hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(m_audioClient.GetAddressOf()));
            if (FAILED(hr) || !m_audioClient) {
                Shutdown();
                return false;
            }

            WAVEFORMATEX* mixFormat = nullptr;
            hr = m_audioClient->GetMixFormat(&mixFormat);
            if (FAILED(hr) || !mixFormat) {
                spdlog::error("USB audio '{}' GetMixFormat failed: 0x{:08X}", m_deviceName, static_cast<uint32_t>(hr));
                Shutdown();
                return false;
            }

            m_nativeChannels = (mixFormat->nChannels > 0) ? mixFormat->nChannels : 2;
            m_channels = 2;
            m_sampleRate = (mixFormat->nSamplesPerSec > 0) ? mixFormat->nSamplesPerSec : 48000;
            m_bitsPerSample = (mixFormat->wBitsPerSample > 0) ? mixFormat->wBitsPerSample : 16;
            m_bytesPerSample = std::max<uint16_t>(1, m_bitsPerSample / 8);

            m_isFloat = false;
            if (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                m_isFloat = true;
            } else if (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat);
                if (IsEqualGUID(wfex->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                    m_isFloat = true;
                }
            }

            hr = m_audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                0,
                bufferDuration,
                0,
                mixFormat,
                nullptr
            );

            if (FAILED(hr)) {
                m_audioClient.Reset();
                if (SUCCEEDED(m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                        reinterpret_cast<void**>(m_audioClient.GetAddressOf()))) && m_audioClient) {
                    hr = m_audioClient->Initialize(
                        AUDCLNT_SHAREMODE_SHARED,
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                        bufferDuration,
                        0,
                        mixFormat,
                        nullptr
                    );
                }
            }

            CoTaskMemFree(mixFormat);

            if (FAILED(hr)) {
                spdlog::error("USB audio '{}' IAudioClient::Initialize failed: 0x{:08X}",
                    m_deviceName, static_cast<uint32_t>(hr));
                Shutdown();
                return false;
            }
        }

        hr = m_audioClient->GetService(__uuidof(IAudioCaptureClient),
            reinterpret_cast<void**>(m_captureClient.GetAddressOf()));
        if (FAILED(hr) || !m_captureClient) {
            spdlog::error("USB audio '{}' failed to get IAudioCaptureClient: 0x{:08X}",
                m_deviceName, static_cast<uint32_t>(hr));
            Shutdown();
            return false;
        }

        spdlog::info("USB audio (WASAPI) initialized: '{}' -> {}Hz / {}-bit ({}) / {}ch (native {}ch)",
            m_deviceName, m_sampleRate, m_bitsPerSample,
            m_isFloat ? "Float" : "Int PCM", m_channels, m_nativeChannels);
        return true;
    }

    bool Start(uint32_t bufferSize = 128) {
        if (!m_audioClient || !m_captureClient) {
            spdlog::error("USB audio Start() called before Initialize()");
            return false;
        }

        HRESULT hr = m_audioClient->Start();
        if (FAILED(hr)) {
            spdlog::error("USB audio '{}' IAudioClient::Start failed: 0x{:08X}",
                m_deviceName, static_cast<uint32_t>(hr));
            return false;
        }

        m_bufferSize = std::clamp(bufferSize, 32u, 512u);
        m_packetsProcessed = 0;
        m_running = true;

        m_captureThread = std::thread(&USBAudioCapture::CaptureThreadFunc, this);
        SetThreadPriority(m_captureThread.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);
        return true;
    }

    void Stop() {
        if (!m_running && !m_captureThread.joinable()) return;

        m_running = false;
        m_packetAvailable.notify_all();

        if (m_captureThread.joinable()) {
            m_captureThread.join();
        }

        if (m_audioClient) {
            m_audioClient->Stop();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (!m_packetQueue.empty()) m_packetQueue.pop();
        }

        spdlog::info("USB audio '{}' stopped. Packets captured: {}", m_deviceName, m_packetsProcessed.load());
    }

    bool GetNextPacket(USBAudioPacket& packet, uint32_t timeoutMs = 100) {
        std::unique_lock<std::mutex> lock(m_mutex);

        if (m_packetQueue.empty()) {
            if (!m_packetAvailable.wait_for(
                lock,
                std::chrono::milliseconds(timeoutMs),
                [this] { return !m_packetQueue.empty() || !m_running; }
            )) {
                return false;
            }
        }

        if (m_packetQueue.empty()) return false;

        packet = std::move(m_packetQueue.front());
        m_packetQueue.pop();
        return true;
    }

    uint32_t GetSampleRate() const { return m_sampleRate; }
    uint16_t GetChannels() const { return m_channels; }
    uint16_t GetBitDepth() const { return m_bitsPerSample; }
    bool IsFloat() const { return m_isFloat; }
    const std::string& GetDeviceName() const { return m_deviceName; }
    const std::wstring& GetEndpointId() const { return m_endpointId; }
    bool IsRunning() const { return m_running; }
    uint64_t GetPacketsProcessed() const { return m_packetsProcessed.load(); }

private:
    // Official Windows Core Audio PROPERTYKEY constants defined inline to avoid INITGUID linker conflicts
    static constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
        { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
    };
    static constexpr PROPERTYKEY kPkeyDeviceInterfaceFriendlyName = {
        { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2
    };
    static constexpr PROPERTYKEY kPkeyDeviceContainerId = {
        { 0x8c7ed206, 0x3f8a, 0x4827, { 0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c } }, 2
    };

    struct LocalDevPropKey {
        GUID fmtid;
        ULONG pid;
    };

    static std::string WideToUtf8(const WCHAR* wstr) {
        if (!wstr || !*wstr) return {};
        int size = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string out(static_cast<size_t>(size - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wstr, -1, &out[0], size, nullptr, nullptr);
        return out;
    }

    static std::wstring Utf8ToWide(const std::string& str) {
        if (str.empty()) return {};
        int size = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
        if (size <= 1) return {};
        std::wstring out(static_cast<size_t>(size - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, &out[0], size);
        return out;
    }

    static std::string ToLowerAscii(const std::string& s) {
        std::string out = s;
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return out;
    }

    static std::string ReadStringProp(IPropertyStore* props, const PROPERTYKEY& key) {
        if (!props) return {};
        PROPVARIANT var;
        PropVariantInit(&var);
        std::string result;
        if (SUCCEEDED(props->GetValue(key, &var)) && var.vt == VT_LPWSTR && var.pwszVal) {
            result = WideToUtf8(var.pwszVal);
        }
        PropVariantClear(&var);
        return result;
    }

    static GUID ReadGuidProp(IPropertyStore* props, const PROPERTYKEY& key) {
        GUID result = GUID_NULL;
        if (!props) return result;
        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(props->GetValue(key, &var)) && var.vt == VT_CLSID && var.puuid) {
            result = *var.puuid;
        }
        PropVariantClear(&var);
        return result;
    }

    static void ExtractVidPid(const WCHAR* path, uint16_t& outVid, uint16_t& outPid) {
        if (!path || !*path) return;
        std::wstring s(path);
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
            return static_cast<wchar_t>(std::towupper(c));
        });
        size_t vp = s.find(L"VID_");
        if (vp != std::wstring::npos && vp + 8 <= s.size()) {
            outVid = static_cast<uint16_t>(std::wcstol(s.substr(vp + 4, 4).c_str(), nullptr, 16));
        }
        size_t pp = s.find(L"PID_");
        if (pp != std::wstring::npos && pp + 8 <= s.size()) {
            outPid = static_cast<uint16_t>(std::wcstol(s.substr(pp + 4, 4).c_str(), nullptr, 16));
        }
    }

    // Dynamically query DEVPKEY_Device_ContainerId on a UVC video symbolic link via cfgmgr32.dll
    static bool QueryVideoInterfaceContainerId(const std::string& symbolicLink, GUID& outGuid) {
        outGuid = GUID_NULL;
        if (symbolicLink.empty()) return false;

        using CmGetDevIfPropWFn = ULONG(WINAPI*)(LPCWSTR, const LocalDevPropKey*, ULONG*, PBYTE, PULONG, ULONG);
        static HMODULE hCfgMgr = LoadLibraryW(L"cfgmgr32.dll");
        static CmGetDevIfPropWFn pfnGetProp = hCfgMgr
            ? reinterpret_cast<CmGetDevIfPropWFn>(GetProcAddress(hCfgMgr, "CM_Get_Device_Interface_PropertyW"))
            : nullptr;
        if (!pfnGetProp) return false;

        static const LocalDevPropKey kContainerProp = {
            { 0x8c7ed206, 0x3f8a, 0x4827, { 0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c } }, 2
        };

        std::wstring wLink = Utf8ToWide(symbolicLink);
        ULONG propType = 0;
        GUID guid = GUID_NULL;
        ULONG bufSize = sizeof(guid);
        constexpr ULONG kDevPropTypeGuid = 0x0000000D;

        if (pfnGetProp(wLink.c_str(), &kContainerProp, &propType,
                       reinterpret_cast<PBYTE>(&guid), &bufSize, 0) == 0 &&
            propType == kDevPropTypeGuid && bufSize == sizeof(GUID)) {
            outGuid = guid;
            return true;
        }
        return false;
    }

    static bool IsKnownCaptureCardVendorId(uint16_t vid) {
        switch (vid) {
            case 0x2935: // Magewell USB Capture
            case 0x1CD7: // Magewell Pro Capture
            case 0x0FD9: // Elgato
            case 0x07CA: // AVerMedia
            case 0x1EDB: // Blackmagic
            case 0x1BCF: // StarTech
            case 0x1532: // Razer
            case 0x2040: // Hauppauge
            case 0x1164: // Yuan
            case 0x1D6B: // Epiphan
            case 0x0955: // Datapath
            case 0x25A4: // Inogeni
            case 0x534D: // Pengo / MacroSilicon HDMI Capture
            case 0x1B80: // EzCap
            case 0x28DE: // Genki
            case 0x2109: // j5create
            case 0x0547: // Atomos
            case 0x1D6C: // Osprey
            case 0x345F: // Mokose / MS2130 HDMI Capture
            case 0x1F4D: // DigitNow
            case 0x1908: // LinkStable
                return true;
            default:
                return false;
        }
    }

    static bool DetectCaptureCardAudio(const USBAudioDeviceInfo& info) {
        if (IsKnownCaptureCardVendorId(info.vendorId)) return true;

        const std::string combined = ToLowerAscii(info.name + " " + info.interfaceName);
        static const char* kKeywords[] = {
            "magewell", "usb capture", "usb3.0 capture", "pro capture", "xi100dusb",
            "elgato", "game capture", "hd60", "4k60", "cam link",
            "avermedia", "live gamer", "blackmagic", "decklink",
            "digital audio interface", "hdmi", "sdi", "capture audio",
            "video capture", "pengo", "ezcap", "inogeni", "epiphan", "ripsaw", "j5create"
        };
        for (const char* kw : kKeywords) {
            if (combined.find(kw) != std::string::npos) return true;
        }
        return false;
    }

    static std::string NormalizeName(const std::string& raw) {
        std::string s = ToLowerAscii(raw);

        // Strip trailing bracket tags like "[capture card]"
        size_t br = s.find('[');
        if (br != std::string::npos) {
            s = s.substr(0, br);
        }

        // Strip Windows duplicate-instance prefix like "2- " or "3- "
        if (s.size() >= 3 && std::isdigit(static_cast<unsigned char>(s[0])) && s[1] == '-' && s[2] == ' ') {
            s = s.substr(3);
        }

        static const char* kNoise[] = {
            "digital audio interface", "video capture", "audio capture",
            " video", " audio"
        };
        for (const char* n : kNoise) {
            size_t pos = s.find(n);
            while (pos != std::string::npos) {
                s.erase(pos, strlen(n));
                pos = s.find(n);
            }
        }

        // Collapse whitespace and trim
        std::string clean;
        bool prevSpace = true;
        for (unsigned char c : s) {
            if (std::isalnum(c) || c == '+' || c == '.') {
                clean.push_back(static_cast<char>(c));
                prevSpace = false;
            } else if (!prevSpace) {
                clean.push_back(' ');
                prevSpace = true;
            }
        }
        while (!clean.empty() && clean.back() == ' ') clean.pop_back();
        return clean;
    }

    static std::vector<std::string> TokenizeModelName(const std::string& norm) {
        static const char* kStopWords[] = {
            "usb", "device", "audio", "video", "line", "mic", "microphone",
            "digital", "interface", "input", "output", "in", "out"
        };
        std::vector<std::string> tokens;
        std::istringstream iss(norm);
        std::string word;
        while (iss >> word) {
            bool stop = false;
            for (const char* sw : kStopWords) {
                if (word == sw) { stop = true; break; }
            }
            if (!stop && word.size() >= 2) {
                tokens.push_back(word);
            }
        }
        return tokens;
    }

    void DownmixToStereo(const BYTE* src, BYTE* dst, UINT32 numFrames) {
        if (m_isFloat && m_bytesPerSample == 4) {
            const float* in = reinterpret_cast<const float*>(src);
            float* out = reinterpret_cast<float*>(dst);

            if (m_nativeChannels == 2) {
                memcpy(dst, src, static_cast<size_t>(numFrames) * 2 * sizeof(float));
            } else if (m_nativeChannels == 1) {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float s = in[i];
                    out[i * 2 + 0] = s;
                    out[i * 2 + 1] = s;
                }
            } else if (m_nativeChannels == 6) {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float fl = in[i * 6 + 0], fr = in[i * 6 + 1], fc = in[i * 6 + 2];
                    float lfe = in[i * 6 + 3], bl = in[i * 6 + 4], br = in[i * 6 + 5];
                    out[i * 2 + 0] = std::clamp(fl + 0.707f * fc + 0.707f * bl + 0.5f * lfe, -1.0f, 1.0f);
                    out[i * 2 + 1] = std::clamp(fr + 0.707f * fc + 0.707f * br + 0.5f * lfe, -1.0f, 1.0f);
                }
            } else if (m_nativeChannels == 8) {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    float fl = in[i * 8 + 0], fr = in[i * 8 + 1], fc = in[i * 8 + 2], lfe = in[i * 8 + 3];
                    float bl = in[i * 8 + 4], br = in[i * 8 + 5], sl = in[i * 8 + 6], sr = in[i * 8 + 7];
                    out[i * 2 + 0] = std::clamp(fl + 0.707f * fc + 0.5f * (bl + sl) + 0.5f * lfe, -1.0f, 1.0f);
                    out[i * 2 + 1] = std::clamp(fr + 0.707f * fc + 0.5f * (br + sr) + 0.5f * lfe, -1.0f, 1.0f);
                }
            } else {
                for (UINT32 i = 0; i < numFrames; ++i) {
                    out[i * 2 + 0] = in[i * m_nativeChannels + 0];
                    out[i * 2 + 1] = in[i * m_nativeChannels + (m_nativeChannels > 1 ? 1 : 0)];
                }
            }
        } else if (m_bytesPerSample == 2) {
            const int16_t* in = reinterpret_cast<const int16_t*>(src);
            int16_t* out = reinterpret_cast<int16_t*>(dst);
            for (UINT32 i = 0; i < numFrames; ++i) {
                out[i * 2 + 0] = in[i * m_nativeChannels + 0];
                out[i * 2 + 1] = in[i * m_nativeChannels + (m_nativeChannels > 1 ? 1 : 0)];
            }
        } else {
            for (UINT32 i = 0; i < numFrames; ++i) {
                if (m_nativeChannels == 1) {
                    memcpy(dst + (i * 2 + 0) * m_bytesPerSample, src + i * m_bytesPerSample, m_bytesPerSample);
                    memcpy(dst + (i * 2 + 1) * m_bytesPerSample, src + i * m_bytesPerSample, m_bytesPerSample);
                } else {
                    memcpy(dst + i * 2 * m_bytesPerSample,
                           src + i * m_nativeChannels * m_bytesPerSample,
                           2 * m_bytesPerSample);
                }
            }
        }
    }

    void Shutdown() {
        m_captureClient.Reset();
        m_audioClient.Reset();
        m_device.Reset();
        m_deviceEnumerator.Reset();

        if (m_comInitialized) {
            CoUninitialize();
            m_comInitialized = false;
        }
    }

    void CaptureThreadFunc() {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool threadComInit = SUCCEEDED(hrCom);

        DWORD mmcssTaskIdx = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTaskIdx);

        spdlog::info("USB audio WASAPI thread started for '{}' ({}Hz / {}-bit / {} / {}ch)",
            m_deviceName, m_sampleRate, m_bitsPerSample,
            m_isFloat ? "Float" : "PCM", m_channels);

        const uint32_t targetFrameSize = static_cast<uint32_t>(m_channels) * m_bytesPerSample;
        uint64_t lastPacketEndUs = 0;

        while (m_running) {
            UINT32 nextPacketSize = 0;
            HRESULT hr = m_captureClient->GetNextPacketSize(&nextPacketSize);
            if (FAILED(hr)) {
                spdlog::warn("USB audio '{}' GetNextPacketSize failed: 0x{:08X}",
                    m_deviceName, static_cast<uint32_t>(hr));
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            if (nextPacketSize == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                const uint64_t nowUs = QueryQpcUs();
                if (lastPacketEndUs == 0) {
                    lastPacketEndUs = nowUs;
                } else if (nowUs >= lastPacketEndUs + 20000ULL) {
                    // Emit continuous silence when HDMI audio pauses so A/V sync never drifts
                    const UINT32 silentFrames = std::max<UINT32>(1, m_sampleRate / 50);
                    USBAudioPacket silentPacket;
                    silentPacket.timestamp = lastPacketEndUs;
                    silentPacket.sampleRate = m_sampleRate;
                    silentPacket.channels = m_channels;
                    silentPacket.bitsPerSample = m_bitsPerSample;
                    silentPacket.data.assign(static_cast<size_t>(silentFrames) * targetFrameSize, 0);
                    lastPacketEndUs += (static_cast<uint64_t>(silentFrames) * 1000000ULL) / m_sampleRate;

                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_packetQueue.size() >= m_bufferSize) m_packetQueue.pop();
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
                if (FAILED(hr)) {
                    break;
                }

                if (numFramesAvailable > 0) {
                    const uint64_t nowUs = QueryQpcUs();
                    const uint64_t durationUs = (static_cast<uint64_t>(numFramesAvailable) * 1000000ULL) / m_sampleRate;

                    USBAudioPacket packet;
                    if (lastPacketEndUs > 0 &&
                        nowUs < lastPacketEndUs + durationUs &&
                        lastPacketEndUs <= nowUs + 50000ULL) {
                        packet.timestamp = lastPacketEndUs;
                    } else {
                        packet.timestamp = (nowUs > durationUs) ? (nowUs - durationUs) : nowUs;
                    }
                    lastPacketEndUs = packet.timestamp + durationUs;

                    packet.sampleRate = m_sampleRate;
                    packet.channels = m_channels;
                    packet.bitsPerSample = m_bitsPerSample;

                    const size_t outputBytes = static_cast<size_t>(numFramesAvailable) * targetFrameSize;
                    packet.data.resize(outputBytes);

                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                        memset(packet.data.data(), 0, outputBytes);
                    } else {
                        DownmixToStereo(data, packet.data.data(), numFramesAvailable);
                    }

                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        if (m_packetQueue.size() >= m_bufferSize) {
                            m_packetQueue.pop();
                        }
                        m_packetQueue.push(std::move(packet));
                    }

                    m_packetAvailable.notify_one();
                    const uint64_t count = m_packetsProcessed.fetch_add(1) + 1;
                    if (count == 1) {
                        spdlog::info("USB audio '{}' first live audio packet captured ({} frames, ts={})",
                            m_deviceName, numFramesAvailable, lastPacketEndUs);
                    }
                }

                m_captureClient->ReleaseBuffer(numFramesAvailable);

                hr = m_captureClient->GetNextPacketSize(&nextPacketSize);
                if (FAILED(hr)) break;
            }
        }

        if (hMmcss) {
            AvRevertMmThreadCharacteristics(hMmcss);
        }
        if (threadComInit) {
            CoUninitialize();
        }
        spdlog::info("USB audio WASAPI thread stopped for '{}'", m_deviceName);
    }

    ComPtr<IMMDeviceEnumerator> m_deviceEnumerator;
    ComPtr<IMMDevice>           m_device;
    ComPtr<IAudioClient>        m_audioClient;
    ComPtr<IAudioCaptureClient> m_captureClient;

    std::string               m_deviceName;
    std::wstring              m_endpointId;

    std::atomic<bool>         m_running;
    std::thread               m_captureThread;

    uint32_t  m_sampleRate;
    uint16_t  m_channels;
    uint16_t  m_nativeChannels;
    uint16_t  m_bitsPerSample;
    uint16_t  m_bytesPerSample;
    bool      m_isFloat;
    uint32_t  m_bufferSize;
    bool      m_comInitialized;

    std::atomic<uint64_t>      m_packetsProcessed;
    std::queue<USBAudioPacket> m_packetQueue;
    std::mutex                 m_mutex;
    std::condition_variable    m_packetAvailable;
};
