#pragma once
#include "RecordingEngine.h"
#include "FrameCapture.h"
#include <d3d11_1.h>
#include <d3d10.h>

extern "C" {
#include <libavutil/hwcontext_d3d11va.h>
}

struct EncodedPacket {
    std::shared_ptr<AVPacket> pkt;
    int64_t pts = 0;             
    bool keyframe = false;       
};

class HardwareEncoder {
public:
    HardwareEncoder()
        : m_codecContext(nullptr)
        , m_packet(nullptr)
        , m_hwDeviceCtx(nullptr)
        , m_hwFramesCtx(nullptr)
        , m_swsContext(nullptr)
        , m_useSystemMemory(false)
        , m_useD3D12VA(false)
        , m_useGpuNv12Converter(false)
        , m_usingFallback(false)
        , m_activeCodecId(AV_CODEC_ID_HEVC)
        , m_effectiveColorRange(AVCOL_RANGE_JPEG)
        , m_frameCount(0)
        , m_encodedFrames(0)
        , m_keyframeInterval(60)
    {
    }

    ~HardwareEncoder() {
        Cleanup();
    }

    bool Initialize(const GPUInfo& gpuInfo, const RecordingSettings& settings,
        ComPtr<ID3D11Device> d3d11Device, ComPtr<ID3D11DeviceContext> d3d11Context) {

        Cleanup();

        m_d3d11Device = d3d11Device;
        m_d3d11Context = d3d11Context;
        m_gpuInfo = gpuInfo;
        m_settings = settings;
        m_settings.width = std::max(2u, settings.width & ~1u);
        m_settings.height = std::max(2u, settings.height & ~1u);
        m_settings.fps = std::max(1u, settings.fps);

        if (!m_d3d11Device || !m_d3d11Context) {
            spdlog::error("D3D11 device/context is null");
            return false;
        }

        m_d3d11Device.As(&m_multithread);

        av_log_set_level(AV_LOG_INFO);

        // WYSIWYG Quality Presets:
        // 0 = True Lossless (QP 0), 1 = Visually Lossless (CQP/CRF 15), 2 = Near-Lossless (CQP/CRF 19), 3 = Balanced (CQP/CRF 23)
        int targetQuality = 15;
        switch (m_settings.qualityPreset) {
        case 0: targetQuality = 0; break;
        case 1: targetQuality = 15; break;
        case 2: targetQuality = 19; break;
        case 3: targetQuality = 23; break;
        default: targetQuality = 15; break;
        }
        m_targetQuality = targetQuality;
        spdlog::info("Quality preset: {} (Target CQP/CRF: {}, Chroma: {}, ColorRange: {})",
            m_settings.qualityPreset,
            targetQuality,
            (m_settings.chromaFormat == ChromaFormat::YUV444) ? "4:4:4" : "4:2:0",
            (m_settings.colorRange == ColorRangeMode::Full_0_255) ? "Full (0-255)" : "Limited (16-235)");

        // Build ordered candidate encoder list across requested codec + fallback codecs
        std::vector<EncoderCandidate> candidates = BuildCandidateList(gpuInfo, m_settings.codec);

        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& cand = candidates[i];
            const AVCodec* codec = avcodec_find_encoder_by_name(cand.encoderName.c_str());
            if (!codec) {
                continue;
            }

            if (TryInitializeCandidate(codec, cand, targetQuality)) {
                m_activeEncoderName = codec->name;
                m_activeCodecId = codec->id;
                m_usingFallback = (i > 0) || (cand.codec != m_settings.codec) || (cand.mode == BackendMode::MF_SW) || (cand.mode == BackendMode::FFMPEG_SW);
                m_frameCount = 0;
                m_encodedFrames = 0;

                spdlog::info("HardwareEncoder initialized with '{}' (CodecID: {}, Mode: {}, PixFmt: {}, Range: {}, Fallback: {}): {}x{} @ {} fps, GOP: {}",
                    m_activeEncoderName,
                    static_cast<int>(m_activeCodecId),
                    static_cast<int>(cand.mode),
                    GetPixelFormatDescription(),
                    (m_effectiveColorRange == AVCOL_RANGE_JPEG) ? "Full (0-255)" : "Limited (16-235)",
                    m_usingFallback ? "YES" : "NO",
                    m_settings.width, m_settings.height, m_settings.fps, m_codecContext->gop_size);
                return true;
            }
        }

        spdlog::error("Failed to initialize any hardware or software video encoder");
        Cleanup();
        return false;
    }

    bool EncodeFrame(const CapturedFrame& frame, std::vector<EncodedPacket>& outPackets) {
        if (!m_codecContext || !m_packet) {
            spdlog::error("Encoder not initialized");
            return false;
        }

        if (!frame.texture) {
            spdlog::warn("Frame texture is null");
            return false;
        }

        if (!EncodeSingleFrameInternal(frame, outPackets)) {
            // If a hardware/MFT encoder accepted avcodec_open2 but failed on the first live frame
            // (e.g., dual-GPU MFT D3D11 manager mismatch), transparently hot-fallback to software MFT/CPU encoder!
            if (m_frameCount == 0 && !m_useSystemMemory) {
                spdlog::warn("Hardware encoder '{}' failed on first frame submission; switching to system-memory fallback encoder...",
                    m_activeEncoderName);
                if (FallbackToSystemMemoryEncoder()) {
                    return EncodeSingleFrameInternal(frame, outPackets);
                }
            }
            return false;
        }

        return true;
    }

    void Flush(std::vector<EncodedPacket>& outPackets) {
        if (!m_codecContext || !m_packet) return;

        int ret = avcodec_send_frame(m_codecContext, nullptr);

        while (ret >= 0 || ret == AVERROR(EAGAIN)) {
            ret = avcodec_receive_packet(m_codecContext, m_packet);
            if (ret == AVERROR(EAGAIN)) {
                continue;
            }
            if (ret == AVERROR_EOF || ret < 0) {
                break;
            }

            EncodedPacket ep;
            AVPacket* moved_pkt = av_packet_alloc();
            av_packet_move_ref(moved_pkt, m_packet);
            ExtractExtradataFromPacketIfNeeded(moved_pkt);
            ep.pkt = std::shared_ptr<AVPacket>(moved_pkt, [](AVPacket* p) { av_packet_free(&p); });
            ep.pts = moved_pkt->pts;
            ep.keyframe = (moved_pkt->flags & AV_PKT_FLAG_KEY) != 0;

            outPackets.push_back(std::move(ep));
            m_encodedFrames++;
        }

        spdlog::info("Encoder '{}' flushed. Total frames: {}, Encoded packets: {}",
            m_activeEncoderName, m_frameCount, m_encodedFrames.load());
    }

    std::vector<uint8_t> GetExtradata() const {
        if (m_codecContext && m_codecContext->extradata && m_codecContext->extradata_size > 0) {
            return std::vector<uint8_t>(
                m_codecContext->extradata,
                m_codecContext->extradata + m_codecContext->extradata_size
            );
        }
        if (!m_fallbackExtradata.empty()) {
            return m_fallbackExtradata;
        }
        return {};
    }

    uint64_t GetFrameCount() const { return m_frameCount; }
    uint64_t GetEncodedFrames() const { return m_encodedFrames.load(); }
    bool IsInitialized() const { return m_codecContext != nullptr && m_packet != nullptr; }
    bool UsesSystemMemory() const { return m_useSystemMemory; }
    bool IsUsingFallback() const { return m_usingFallback; }
    std::string GetEncoderName() const { return m_activeEncoderName; }
    AVCodecID GetCodecId() const { return m_codecContext ? m_codecContext->codec_id : m_activeCodecId; }
    AVPixelFormat GetPixelFormat() const { return m_codecContext ? m_codecContext->pix_fmt : AV_PIX_FMT_NONE; }
    AVPixelFormat GetSoftwarePixelFormat() const {
        if (!m_codecContext) return AV_PIX_FMT_YUV420P;
        if (m_codecContext->sw_pix_fmt != AV_PIX_FMT_NONE) return m_codecContext->sw_pix_fmt;
        if (m_codecContext->pix_fmt == AV_PIX_FMT_D3D11 || m_codecContext->pix_fmt == AV_PIX_FMT_D3D12) {
            return AV_PIX_FMT_NV12;
        }
        return m_codecContext->pix_fmt;
    }
    AVColorRange GetColorRange() const { return m_effectiveColorRange; }
    std::string GetPixelFormatDescription() const {
        AVPixelFormat swFmt = GetSoftwarePixelFormat();
        const char* swName = av_get_pix_fmt_name(swFmt);
        std::string desc = swName ? swName : "unknown";
        if (swFmt == AV_PIX_FMT_YUV444P || swFmt == AV_PIX_FMT_GBRP) {
            desc += " (4:4:4 Full Chroma)";
        } else {
            desc += " (4:2:0)";
        }
        if (!m_useSystemMemory) {
            desc = "d3d11 -> " + desc;
        }
        return desc;
    }

private:
    enum class BackendMode {
        NVENC_D3D11_NV12,
        NVENC_D3D11,
        NVENC_D3D11_SAFE,
        NVENC_SW_YUV444P,
        NVENC_SW_NV12,
        AMF_D3D11_NV12,
        AMF_D3D11,
        AMF_SW_NV12,
        QSV_SW_NV12,
        D3D12VA_HW,
        MF_HW_NV12,
        MF_SW,
        LIBX_SW_444,
        LIBX_SW,
        FFMPEG_SW_444,
        FFMPEG_SW
    };

    struct EncoderCandidate {
        Codec codec;
        std::string encoderName;
        BackendMode mode;
    };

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

    std::vector<EncoderCandidate> BuildCandidateList(const GPUInfo& gpuInfo, Codec requestedCodec) const {
        // Order codecs starting with user's choice, then compatible fallbacks (H.265 -> H.264)
        std::vector<Codec> codecOrder;
        codecOrder.push_back(requestedCodec);
        if (requestedCodec != Codec::H265) codecOrder.push_back(Codec::H265);
        if (requestedCodec != Codec::H264) codecOrder.push_back(Codec::H264);

        const bool want444 = (m_settings.chromaFormat == ChromaFormat::YUV444);
        const bool wantFullRange = (m_settings.colorRange == ColorRangeMode::Full_0_255);

        std::vector<EncoderCandidate> list;

        for (Codec c : codecOrder) {
            // 1. Vendor-specific hardware encoders first
            if (!gpuInfo.isSoftwareAdapter && gpuInfo.encoderType == EncoderType::NVIDIA_NVENC) {
                std::string nvName = (c == Codec::AV1) ? "av1_nvenc" : (c == Codec::H265 ? "hevc_nvenc" : "h264_nvenc");
                if (c != Codec::AV1 || gpuInfo.supportsAV1) {
                    // NVENC H.264 (high444p) and HEVC (rext) support true 4:4:4 chroma via YUV444P
                    if (want444 && c != Codec::AV1) {
                        list.push_back({ c, nvName, BackendMode::NVENC_SW_YUV444P });
                    }
                    // GPU D3D11 VideoProcessor -> NV12 preserves exact Full (0-255) or Studio (16-235) Rec.709 on GPU
                    if (wantFullRange) {
                        list.push_back({ c, nvName, BackendMode::NVENC_D3D11_NV12 });
                    }
                    list.push_back({ c, nvName, BackendMode::NVENC_D3D11 });
                    list.push_back({ c, nvName, BackendMode::NVENC_D3D11_SAFE });
                    list.push_back({ c, nvName, BackendMode::NVENC_SW_NV12 });
                }
            }
            else if (!gpuInfo.isSoftwareAdapter && gpuInfo.encoderType == EncoderType::AMD_AMF) {
                std::string amfName = (c == Codec::AV1) ? "av1_amf" : (c == Codec::H265 ? "hevc_amf" : "h264_amf");
                std::string d12Name = (c == Codec::AV1) ? "av1_d3d12va" : (c == Codec::H265 ? "hevc_d3d12va" : "h264_d3d12va");
                if (c != Codec::AV1 || gpuInfo.supportsAV1) {
                    // If user requested 4:4:4 and libx264/libx265 is compiled in, try 4:4:4 software before 4:2:0 AMF?
                    // Prefer hardware GPU encoding first for real-time performance, with GPU Full-Range NV12 support:
                    if (wantFullRange) {
                        list.push_back({ c, amfName, BackendMode::AMF_D3D11_NV12 });
                    }
                    list.push_back({ c, amfName, BackendMode::AMF_D3D11 });
                    list.push_back({ c, amfName, BackendMode::AMF_SW_NV12 });
                    list.push_back({ c, d12Name, BackendMode::D3D12VA_HW });
                }
            }
            else if (!gpuInfo.isSoftwareAdapter && gpuInfo.encoderType == EncoderType::INTEL_QSV) {
                std::string qsvName = (c == Codec::AV1) ? "av1_qsv" : (c == Codec::H265 ? "hevc_qsv" : "h264_qsv");
                std::string d12Name = (c == Codec::AV1) ? "av1_d3d12va" : (c == Codec::H265 ? "hevc_d3d12va" : "h264_d3d12va");
                if (c != Codec::AV1 || gpuInfo.supportsAV1) {
                    list.push_back({ c, qsvName, BackendMode::QSV_SW_NV12 });
                    list.push_back({ c, d12Name, BackendMode::D3D12VA_HW });
                }
            }

            // 2. Dedicated software encoders if compiled into FFmpeg (libx264/libx265/libsvtav1/libopenh264)
            if (c == Codec::H264) {
                if (want444) {
                    list.push_back({ c, "libx264", BackendMode::LIBX_SW_444 });
                }
                list.push_back({ c, "libx264", BackendMode::LIBX_SW });
                list.push_back({ c, "libopenh264", BackendMode::LIBX_SW });
            } else if (c == Codec::H265) {
                if (want444) {
                    list.push_back({ c, "libx265", BackendMode::LIBX_SW_444 });
                }
                list.push_back({ c, "libx265", BackendMode::LIBX_SW });
            } else if (c == Codec::AV1) {
                list.push_back({ c, "libsvtav1", BackendMode::LIBX_SW });
                list.push_back({ c, "libaom-av1", BackendMode::LIBX_SW });
            }

            // 3. Windows Media Foundation encoders (present in avcodec-63.dll, universal across Windows 10/11)
            std::string mfName = (c == Codec::AV1) ? "av1_mf" : (c == Codec::H265 ? "hevc_mf" : "h264_mf");
            list.push_back({ c, mfName, BackendMode::MF_SW });
        }

        // 4. Ultimate pure-FFmpeg built-in software fallbacks (zero external codec dependencies)
        if (want444) {
            list.push_back({ Codec::H264, "utvideo", BackendMode::FFMPEG_SW_444 });
        }
        list.push_back({ Codec::H264, "mpeg4", BackendMode::FFMPEG_SW });
        list.push_back({ Codec::H264, "utvideo", BackendMode::FFMPEG_SW });
        list.push_back({ Codec::H264, "ffv1", BackendMode::FFMPEG_SW });

        return list;
    }

    bool TryInitializeCandidate(const AVCodec* codec, const EncoderCandidate& cand, int targetQuality) {
        Cleanup();

        m_codecContext = avcodec_alloc_context3(codec);
        if (!m_codecContext) {
            return false;
        }

        const bool wantFullRange = (m_settings.colorRange == ColorRangeMode::Full_0_255);
        m_effectiveColorRange = wantFullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;

        m_codecContext->width = m_settings.width;
        m_codecContext->height = m_settings.height;
        m_codecContext->time_base = { 1, 1000000 }; // Microsecond timebase
        m_codecContext->framerate = { static_cast<int>(m_settings.fps), 1 };
        m_codecContext->gop_size = static_cast<int>(m_settings.fps * 2); // 2-second GOP for better CQP/CRF compression efficiency
        m_codecContext->max_b_frames = 0;
        m_codecContext->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        m_codecContext->colorspace = AVCOL_SPC_BT709;
        m_codecContext->color_primaries = AVCOL_PRI_BT709;
        m_codecContext->color_trc = AVCOL_TRC_BT709;
        m_codecContext->color_range = m_effectiveColorRange;
        m_keyframeInterval = m_codecContext->gop_size;

        m_useSystemMemory = false;
        m_useD3D12VA = false;
        m_useGpuNv12Converter = false;

        switch (cand.mode) {
        case BackendMode::NVENC_D3D11_NV12:
        case BackendMode::AMF_D3D11_NV12:
            if (!InitializeGpuVideoProcessor(m_settings, wantFullRange) ||
                !InitializeHardwareContext(m_settings, AV_PIX_FMT_NV12)) {
                Cleanup();
                return false;
            }
            m_useGpuNv12Converter = true;
            break;

        case BackendMode::NVENC_D3D11:
        case BackendMode::NVENC_D3D11_SAFE:
        case BackendMode::AMF_D3D11:
            // Direct D3D11 BGRA input uses the GPU's fixed-function BGRA->YUV CSC, which outputs Studio/Limited (16-235).
            // Tag VUI accurately as AVCOL_RANGE_MPEG so players expand 16-235 -> 0-255 properly without milky blacks!
            m_effectiveColorRange = AVCOL_RANGE_MPEG;
            m_codecContext->color_range = AVCOL_RANGE_MPEG;
            if (!InitializeHardwareContext(m_settings, AV_PIX_FMT_BGRA)) {
                Cleanup();
                return false;
            }
            break;

        case BackendMode::NVENC_SW_YUV444P:
            m_useSystemMemory = true;
            m_codecContext->pix_fmt = AV_PIX_FMT_YUV444P;
            m_codecContext->sw_pix_fmt = AV_PIX_FMT_YUV444P;
            if (!InitializeSystemMemoryContext(m_settings, false)) {
                Cleanup();
                return false;
            }
            break;

        case BackendMode::D3D12VA_HW:
            m_useSystemMemory = true;
            m_useD3D12VA = true;
            if (!InitializeD3D12VAContext(m_settings)) {
                Cleanup();
                return false;
            }
            break;

        case BackendMode::NVENC_SW_NV12:
        case BackendMode::AMF_SW_NV12:
        case BackendMode::QSV_SW_NV12:
        case BackendMode::MF_HW_NV12:
        case BackendMode::MF_SW:
            m_useSystemMemory = true;
            if (cand.mode == BackendMode::MF_HW_NV12 || cand.mode == BackendMode::MF_SW) {
                // Windows Media Foundation H.264/HEVC MFTs expect Studio/Limited NV12
                m_effectiveColorRange = AVCOL_RANGE_MPEG;
                m_codecContext->color_range = AVCOL_RANGE_MPEG;
            }
            m_codecContext->pix_fmt = AV_PIX_FMT_NV12;
            m_codecContext->sw_pix_fmt = AV_PIX_FMT_NV12;
            if (!InitializeSystemMemoryContext(m_settings, cand.mode == BackendMode::QSV_SW_NV12)) {
                Cleanup();
                return false;
            }
            break;

        case BackendMode::LIBX_SW_444:
        case BackendMode::FFMPEG_SW_444:
            m_useSystemMemory = true;
            m_codecContext->pix_fmt = AV_PIX_FMT_YUV444P;
            m_codecContext->sw_pix_fmt = AV_PIX_FMT_YUV444P;
            if (!InitializeSystemMemoryContext(m_settings, false)) {
                Cleanup();
                return false;
            }
            break;

        case BackendMode::LIBX_SW:
        case BackendMode::FFMPEG_SW:
            m_useSystemMemory = true;
            m_codecContext->pix_fmt = AV_PIX_FMT_YUV420P;
            m_codecContext->sw_pix_fmt = AV_PIX_FMT_YUV420P;
            if (!InitializeSystemMemoryContext(m_settings, false)) {
                Cleanup();
                return false;
            }
            break;
        }

        ConfigureCandidateOptions(cand, targetQuality);

        int ret = avcodec_open2(m_codecContext, codec, nullptr);
        if (ret < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errBuf, sizeof(errBuf));
            spdlog::warn("Candidate encoder '{}' (mode {}) failed to open: {}",
                cand.encoderName, static_cast<int>(cand.mode), errBuf);
            Cleanup();
            return false;
        }

        m_packet = av_packet_alloc();
        if (!m_packet) {
            Cleanup();
            return false;
        }

        return true;
    }

    bool FallbackToSystemMemoryEncoder() {
        std::vector<EncoderCandidate> fallbackCandidates;
        if (!m_gpuInfo.isSoftwareAdapter && m_useGpuNv12Converter) {
            if (m_gpuInfo.encoderType == EncoderType::NVIDIA_NVENC) {
                std::string nvName = (m_settings.codec == Codec::AV1) ? "av1_nvenc" : (m_settings.codec == Codec::H265 ? "hevc_nvenc" : "h264_nvenc");
                fallbackCandidates.push_back({ m_settings.codec, nvName, BackendMode::NVENC_D3D11 });
                fallbackCandidates.push_back({ m_settings.codec, nvName, BackendMode::NVENC_D3D11_SAFE });
            } else if (m_gpuInfo.encoderType == EncoderType::AMD_AMF) {
                std::string amfName = (m_settings.codec == Codec::AV1) ? "av1_amf" : (m_settings.codec == Codec::H265 ? "hevc_amf" : "h264_amf");
                fallbackCandidates.push_back({ m_settings.codec, amfName, BackendMode::AMF_D3D11 });
            }
        }
        fallbackCandidates.push_back({ m_settings.codec, (m_settings.codec == Codec::H265) ? "hevc_mf" : "h264_mf", BackendMode::MF_SW });
        fallbackCandidates.push_back({ Codec::H264, "h264_mf", BackendMode::MF_SW });
        fallbackCandidates.push_back({ Codec::H264, "mpeg4", BackendMode::FFMPEG_SW });
        fallbackCandidates.push_back({ Codec::H264, "utvideo", BackendMode::FFMPEG_SW });

        for (const auto& cand : fallbackCandidates) {
            const AVCodec* codec = avcodec_find_encoder_by_name(cand.encoderName.c_str());
            if (!codec) continue;
            if (TryInitializeCandidate(codec, cand, m_targetQuality)) {
                m_activeEncoderName = codec->name;
                m_activeCodecId = codec->id;
                m_usingFallback = true;
                spdlog::info("Hot-fallback initialized encoder: '{}' (mode {})", m_activeEncoderName, static_cast<int>(cand.mode));
                return true;
            }
        }
        return false;
    }

    bool EncodeSingleFrameInternal(const CapturedFrame& frame, std::vector<EncodedPacket>& outPackets) {
        AVFrame* avFrame = av_frame_alloc();
        if (!avFrame) {
            spdlog::error("Failed to allocate AVFrame");
            return false;
        }

        bool success = false;
        if (m_useD3D12VA) {
            success = PrepareD3D12VAFrame(frame, avFrame);
        }
        else if (m_useSystemMemory) {
            success = PrepareSystemMemoryFrame(frame, avFrame);
        }
        else {
            success = PrepareHardwareFrame(frame, avFrame);
        }

        if (!success) {
            av_frame_free(&avFrame);
            return false;
        }

        avFrame->pts = frame.timestamp;
        avFrame->colorspace = AVCOL_SPC_BT709;
        avFrame->color_primaries = AVCOL_PRI_BT709;
        avFrame->color_trc = AVCOL_TRC_BT709;
        avFrame->color_range = m_effectiveColorRange;

        if (frame.isKeyframe || (m_frameCount > 0 && m_keyframeInterval > 0 && m_frameCount % m_keyframeInterval == 0)) {
            avFrame->pict_type = AV_PICTURE_TYPE_I;
        }
        else {
            avFrame->pict_type = AV_PICTURE_TYPE_NONE;
        }

        int ret = avcodec_send_frame(m_codecContext, avFrame);
        av_frame_free(&avFrame);

        if (ret < 0) {
            if (ret == AVERROR(EAGAIN)) {
                spdlog::debug("Encoder buffer full, draining...");
            }
            else {
                char errBuf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(ret, errBuf, sizeof(errBuf));
                spdlog::error("Failed to send frame to '{}': {}", m_activeEncoderName, errBuf);
                return false;
            }
        }

        while (true) {
            ret = avcodec_receive_packet(m_codecContext, m_packet);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) {
                char errBuf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(ret, errBuf, sizeof(errBuf));
                spdlog::error("Failed to receive packet from '{}': {}", m_activeEncoderName, errBuf);
                return false;
            }

            EncodedPacket ep;
            AVPacket* moved_pkt = av_packet_alloc();
            av_packet_move_ref(moved_pkt, m_packet);
            ExtractExtradataFromPacketIfNeeded(moved_pkt);
            ep.pkt = std::shared_ptr<AVPacket>(moved_pkt, [](AVPacket* p) { av_packet_free(&p); });
            ep.pts = moved_pkt->pts;
            ep.keyframe = (moved_pkt->flags & AV_PKT_FLAG_KEY) != 0;

            outPackets.push_back(std::move(ep));
            m_encodedFrames++;
        }

        m_frameCount++;
        return true;
    }

    void ExtractExtradataFromPacketIfNeeded(const AVPacket* pkt) {
        if (!pkt || !pkt->data || pkt->size <= 4) return;
        if (m_codecContext && m_codecContext->extradata && m_codecContext->extradata_size > 0) return;
        if (!m_fallbackExtradata.empty()) return;

        // 1. Check if encoder attached AV_PKT_DATA_NEW_EXTRADATA side data
        size_t sideSize = 0;
        const uint8_t* sideData = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &sideSize);
        if (sideData && sideSize > 0) {
            m_fallbackExtradata.assign(sideData, sideData + sideSize);
            return;
        }

        // 2. For Annex-B H.264 / HEVC streams (such as h264_mf / hevc_mf), extract leading SPS/PPS/VPS NAL units
        if (m_activeCodecId != AV_CODEC_ID_H264 && m_activeCodecId != AV_CODEC_ID_HEVC) return;

        const uint8_t* buf = pkt->data;
        const int size = pkt->size;
        int lastParamEnd = 0;
        int i = 0;

        auto findStartCode = [&](int from, int& scLen) -> int {
            for (int p = from; p + 3 < size; ++p) {
                if (buf[p] == 0 && buf[p + 1] == 0) {
                    if (buf[p + 2] == 1) { scLen = 3; return p; }
                    if (p + 4 < size && buf[p + 2] == 0 && buf[p + 3] == 1) { scLen = 4; return p; }
                }
            }
            return -1;
        };

        int scLen = 0;
        int nalStart = findStartCode(0, scLen);
        while (nalStart >= 0 && nalStart + scLen < size) {
            int nextScLen = 0;
            int nextNalStart = findStartCode(nalStart + scLen, nextScLen);
            int nalEnd = (nextNalStart >= 0) ? nextNalStart : size;
            uint8_t nalHeader = buf[nalStart + scLen];

            bool isParamSet = false;
            if (m_activeCodecId == AV_CODEC_ID_H264) {
                int nalType = nalHeader & 0x1F;
                isParamSet = (nalType == 7 || nalType == 8); // SPS or PPS
            } else if (m_activeCodecId == AV_CODEC_ID_HEVC) {
                int nalType = (nalHeader >> 1) & 0x3F;
                isParamSet = (nalType == 32 || nalType == 33 || nalType == 34); // VPS, SPS, PPS
            }

            if (isParamSet) {
                lastParamEnd = nalEnd;
            } else if (lastParamEnd > 0) {
                break;
            }

            if (nextNalStart < 0) break;
            nalStart = nextNalStart;
            scLen = nextScLen;
        }

        if (lastParamEnd > 0 && lastParamEnd <= size) {
            m_fallbackExtradata.assign(buf, buf + lastParamEnd);
            spdlog::info("Extracted {} bytes of codec parameter sets (SPS/PPS) from first keyframe packet",
                m_fallbackExtradata.size());
        }
    }

    void Cleanup() {
        if (m_swsContext) {
            sws_freeContext(m_swsContext);
            m_swsContext = nullptr;
        }

        if (m_packet) {
            av_packet_free(&m_packet);
            m_packet = nullptr;
        }

        if (m_codecContext) {
            avcodec_free_context(&m_codecContext);
            m_codecContext = nullptr;
        }

        if (m_hwFramesCtx) {
            av_buffer_unref(&m_hwFramesCtx);
            m_hwFramesCtx = nullptr;
        }

        if (m_hwDeviceCtx) {
            av_buffer_unref(&m_hwDeviceCtx);
            m_hwDeviceCtx = nullptr;
        }

        m_stagingTexture.Reset();
        m_croppedBgraTexture.Reset();
        m_gpuNv12Texture.Reset();
        m_vpOutputView.Reset();
        m_videoProcessor.Reset();
        m_videoEnumerator.Reset();
        m_videoContext1.Reset();
        m_videoContext.Reset();
        m_videoDevice.Reset();
        m_useGpuNv12Converter = false;
        m_fallbackExtradata.clear();
    }

    bool InitializeGpuVideoProcessor(const RecordingSettings& settings, bool fullColorRange) {
        if (!m_d3d11Device || !m_d3d11Context) return false;

        if (FAILED(m_d3d11Device.As(&m_videoDevice)) || !m_videoDevice) return false;
        if (FAILED(m_d3d11Context.As(&m_videoContext)) || !m_videoContext) return false;
        if (FAILED(m_videoContext.As(&m_videoContext1)) || !m_videoContext1) return false;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputFrameRate = { settings.fps, 1 };
        contentDesc.InputWidth = settings.width;
        contentDesc.InputHeight = settings.height;
        contentDesc.OutputFrameRate = { settings.fps, 1 };
        contentDesc.OutputWidth = settings.width;
        contentDesc.OutputHeight = settings.height;
        contentDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;

        if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_videoEnumerator)) || !m_videoEnumerator) {
            return false;
        }

        UINT formatFlags = 0;
        if (FAILED(m_videoEnumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &formatFlags)) ||
            !(formatFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
            return false;
        }
        formatFlags = 0;
        if (FAILED(m_videoEnumerator->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &formatFlags)) ||
            !(formatFlags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
            return false;
        }

        if (FAILED(m_videoDevice->CreateVideoProcessor(m_videoEnumerator.Get(), 0, &m_videoProcessor)) || !m_videoProcessor) {
            return false;
        }

        D3D11_TEXTURE2D_DESC nv12Desc = {};
        nv12Desc.Width = settings.width;
        nv12Desc.Height = settings.height;
        nv12Desc.MipLevels = 1;
        nv12Desc.ArraySize = 1;
        nv12Desc.Format = DXGI_FORMAT_NV12;
        nv12Desc.SampleDesc.Count = 1;
        nv12Desc.Usage = D3D11_USAGE_DEFAULT;
        nv12Desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(m_d3d11Device->CreateTexture2D(&nv12Desc, nullptr, &m_gpuNv12Texture)) || !m_gpuNv12Texture) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outViewDesc = {};
        outViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outViewDesc.Texture2D.MipSlice = 0;
        if (FAILED(m_videoDevice->CreateVideoProcessorOutputView(
                m_gpuNv12Texture.Get(), m_videoEnumerator.Get(), &outViewDesc, &m_vpOutputView)) || !m_vpOutputView) {
            return false;
        }

        // Pre-allocate exact-sized BGRA intermediate texture when cropping or normalizing input size
        D3D11_TEXTURE2D_DESC cropDesc = {};
        cropDesc.Width = settings.width;
        cropDesc.Height = settings.height;
        cropDesc.MipLevels = 1;
        cropDesc.ArraySize = 1;
        cropDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cropDesc.SampleDesc.Count = 1;
        cropDesc.Usage = D3D11_USAGE_DEFAULT;
        cropDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(m_d3d11Device->CreateTexture2D(&cropDesc, nullptr, &m_croppedBgraTexture))) {
            return false;
        }

        ContextLockGuard ctxGuard(m_multithread);
        m_videoContext->VideoProcessorSetStreamFrameFormat(m_videoProcessor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        m_videoContext1->VideoProcessorSetStreamColorSpace1(
            m_videoProcessor.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        m_videoContext1->VideoProcessorSetOutputColorSpace1(
            m_videoProcessor.Get(),
            fullColorRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);

        return true;
    }

    bool InitializeHardwareContext(const RecordingSettings& settings, AVPixelFormat swFormat) {
        m_hwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!m_hwDeviceCtx) {
            spdlog::error("Failed to allocate D3D11VA hardware device context");
            return false;
        }

        AVHWDeviceContext* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(m_hwDeviceCtx->data);
        AVD3D11VADeviceContext* d3d11hwCtx = reinterpret_cast<AVD3D11VADeviceContext*>(deviceCtx->hwctx);

        d3d11hwCtx->device = m_d3d11Device.Get();
        d3d11hwCtx->device->AddRef();
        d3d11hwCtx->device_context = m_d3d11Context.Get();
        d3d11hwCtx->device_context->AddRef();

        int ret = av_hwdevice_ctx_init(m_hwDeviceCtx);
        if (ret < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errBuf, sizeof(errBuf));
            spdlog::error("Failed to initialize D3D11VA hardware device context: {}", errBuf);
            return false;
        }

        m_hwFramesCtx = av_hwframe_ctx_alloc(m_hwDeviceCtx);
        if (!m_hwFramesCtx) {
            spdlog::error("Failed to allocate D3D11VA hardware frames context");
            return false;
        }

        AVHWFramesContext* framesCtx = reinterpret_cast<AVHWFramesContext*>(m_hwFramesCtx->data);
        framesCtx->format = AV_PIX_FMT_D3D11;
        framesCtx->sw_format = swFormat;
        framesCtx->width = settings.width;
        framesCtx->height = settings.height;
        // Keep initial_pool_size modest (8 instead of 64) to avoid exhausting VRAM on 2GB-4GB GPUs
        framesCtx->initial_pool_size = 8;

        ret = av_hwframe_ctx_init(m_hwFramesCtx);
        if (ret < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errBuf, sizeof(errBuf));
            spdlog::error("Failed to initialize D3D11VA hardware frames context: {}", errBuf);
            return false;
        }

        m_codecContext->hw_frames_ctx = av_buffer_ref(m_hwFramesCtx);
        if (!m_codecContext->hw_frames_ctx) {
            return false;
        }

        m_codecContext->pix_fmt = AV_PIX_FMT_D3D11;
        m_codecContext->sw_pix_fmt = framesCtx->sw_format;
        return true;
    }

    bool InitializeD3D12VAContext(const RecordingSettings& settings) {
        if (!InitializeSystemMemoryContext(settings, false, AV_PIX_FMT_NV12)) {
            return false;
        }

        int ret = av_hwdevice_ctx_create(&m_hwDeviceCtx, AV_HWDEVICE_TYPE_D3D12VA, nullptr, nullptr, 0);
        if (ret < 0 || !m_hwDeviceCtx) {
            return false;
        }

        m_hwFramesCtx = av_hwframe_ctx_alloc(m_hwDeviceCtx);
        if (!m_hwFramesCtx) {
            return false;
        }

        AVHWFramesContext* framesCtx = reinterpret_cast<AVHWFramesContext*>(m_hwFramesCtx->data);
        framesCtx->format = AV_PIX_FMT_D3D12;
        framesCtx->sw_format = AV_PIX_FMT_NV12;
        framesCtx->width = settings.width;
        framesCtx->height = settings.height;
        framesCtx->initial_pool_size = 8;

        if (av_hwframe_ctx_init(m_hwFramesCtx) < 0) {
            return false;
        }

        m_codecContext->hw_frames_ctx = av_buffer_ref(m_hwFramesCtx);
        if (!m_codecContext->hw_frames_ctx) {
            return false;
        }

        m_codecContext->pix_fmt = AV_PIX_FMT_D3D12;
        m_codecContext->sw_pix_fmt = AV_PIX_FMT_NV12;
        return true;
    }

    bool InitializeSystemMemoryContext(const RecordingSettings& settings, bool attachD3D11Device,
                                       AVPixelFormat targetSwFormat = AV_PIX_FMT_NONE) {
        AVPixelFormat dstFormat = (targetSwFormat != AV_PIX_FMT_NONE) ? targetSwFormat : m_codecContext->pix_fmt;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = settings.width;
        desc.Height = settings.height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        HRESULT hr = m_d3d11Device->CreateTexture2D(&desc, nullptr, &m_stagingTexture);
        if (FAILED(hr)) {
            spdlog::error("Failed to create staging texture: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        // High-accuracy chroma conversion (accurate rounding + full horizontal chroma interpolation) prevents UI text blur
        const int swsFlags = SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP;
        m_swsContext = sws_getContext(
            settings.width, settings.height, AV_PIX_FMT_BGRA,
            settings.width, settings.height, dstFormat,
            swsFlags, nullptr, nullptr, nullptr);

        if (!m_swsContext) {
            spdlog::error("Failed to create SWS context");
            return false;
        }

        const int* coeffs = sws_getCoefficients(SWS_CS_ITU709);
        const int dstFullRange = (m_effectiveColorRange == AVCOL_RANGE_JPEG) ? 1 : 0;
        sws_setColorspaceDetails(m_swsContext, coeffs, 1 /* BGRA is full 0-255 */, coeffs, dstFullRange, 0, 1 << 16, 1 << 16);

        if (attachD3D11Device) {
            m_hwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            if (m_hwDeviceCtx) {
                AVHWDeviceContext* deviceCtx = reinterpret_cast<AVHWDeviceContext*>(m_hwDeviceCtx->data);
                AVD3D11VADeviceContext* d3d11hwCtx = reinterpret_cast<AVD3D11VADeviceContext*>(deviceCtx->hwctx);
                d3d11hwCtx->device = m_d3d11Device.Get();
                d3d11hwCtx->device->AddRef();
                d3d11hwCtx->device_context = m_d3d11Context.Get();
                d3d11hwCtx->device_context->AddRef();

                if (av_hwdevice_ctx_init(m_hwDeviceCtx) >= 0) {
                    m_codecContext->hw_device_ctx = av_buffer_ref(m_hwDeviceCtx);
                }
            }
        }

        return true;
    }

    void ConfigureCandidateOptions(const EncoderCandidate& cand, int targetQuality) {
        if (!m_codecContext) return;

        // Calculate target bitrate for bitrate/quality-based encoders
        int64_t defaultBitrate = (m_settings.bitrate > 0) ? m_settings.bitrate : 25000000LL;
        if (targetQuality == 0) defaultBitrate = std::max<int64_t>(defaultBitrate, 50000000LL);
        else if (targetQuality <= 5) defaultBitrate = std::max<int64_t>(defaultBitrate, 30000000LL);
        else if (targetQuality <= 15) defaultBitrate = std::max<int64_t>(defaultBitrate, 15000000LL);
        else defaultBitrate = std::max<int64_t>(defaultBitrate, 8000000LL);

        m_codecContext->bit_rate = defaultBitrate;

        if (!m_codecContext->priv_data) return;

        switch (cand.mode) {
        case BackendMode::NVENC_SW_YUV444P: {
            av_opt_set(m_codecContext->priv_data, "preset", "p6", 0);
            const char* profile444 = (m_codecContext->codec_id == AV_CODEC_ID_HEVC) ? "rext" : "high444p";
            av_opt_set(m_codecContext->priv_data, "profile", profile444, 0);
            if (targetQuality == 0) {
                av_opt_set(m_codecContext->priv_data, "tune", "lossless", 0);
                av_opt_set(m_codecContext->priv_data, "rc", "lossless", 0);
            } else {
                av_opt_set(m_codecContext->priv_data, "tune", "hq", 0);
                av_opt_set(m_codecContext->priv_data, "rc", "constqp", 0);
                av_opt_set_int(m_codecContext->priv_data, "qp", targetQuality, 0);
                av_opt_set(m_codecContext->priv_data, "multipass", "fullres", 0);
                av_opt_set(m_codecContext->priv_data, "spatial-aq", "1", 0);
            }
            av_opt_set(m_codecContext->priv_data, "forced-idr", "1", 0);
            av_opt_set(m_codecContext->priv_data, "repeat-headers", "1", 0);
            break;
        }

        case BackendMode::NVENC_D3D11_NV12:
        case BackendMode::NVENC_D3D11:
            av_opt_set(m_codecContext->priv_data, "preset", "p7", 0);
            if (targetQuality == 0 && m_codecContext->codec_id != AV_CODEC_ID_AV1) {
                av_opt_set(m_codecContext->priv_data, "tune", "lossless", 0);
                av_opt_set(m_codecContext->priv_data, "rc", "lossless", 0);
                if (cand.mode == BackendMode::NVENC_D3D11) {
                    const char* profile = (m_codecContext->codec_id == AV_CODEC_ID_HEVC) ? "rext" : "high444p";
                    av_opt_set(m_codecContext->priv_data, "profile", profile, 0);
                }
            } else {
                int effectiveQp = (targetQuality == 0) ? 1 : targetQuality;
                av_opt_set(m_codecContext->priv_data, "tune", "hq", 0);
                av_opt_set(m_codecContext->priv_data, "rc", "constqp", 0);
                av_opt_set_int(m_codecContext->priv_data, "qp", effectiveQp, 0);
                if (m_codecContext->codec_id != AV_CODEC_ID_AV1) {
                    const char* profile = (m_codecContext->codec_id == AV_CODEC_ID_H264) ? "high" : "main";
                    av_opt_set(m_codecContext->priv_data, "profile", profile, 0);
                }
                av_opt_set(m_codecContext->priv_data, "multipass", "fullres", 0);
                av_opt_set(m_codecContext->priv_data, "spatial-aq", "1", 0);
            }
            av_opt_set(m_codecContext->priv_data, "forced-idr", "1", 0);
            av_opt_set(m_codecContext->priv_data, "repeat-headers", "1", 0);
            break;

        case BackendMode::NVENC_D3D11_SAFE:
        case BackendMode::NVENC_SW_NV12: {
            int effectiveQp = (targetQuality == 0) ? 1 : targetQuality;
            if (m_codecContext->codec_id != AV_CODEC_ID_AV1) {
                const char* safeProfile = (m_codecContext->codec_id == AV_CODEC_ID_H264) ? "high" : "main";
                av_opt_set(m_codecContext->priv_data, "profile", safeProfile, 0);
            }
            av_opt_set(m_codecContext->priv_data, "preset", "p5", 0);
            av_opt_set(m_codecContext->priv_data, "tune", "hq", 0);
            av_opt_set(m_codecContext->priv_data, "rc", "constqp", 0);
            av_opt_set_int(m_codecContext->priv_data, "qp", effectiveQp, 0);
            av_opt_set(m_codecContext->priv_data, "zerolatency", "1", 0);
            av_opt_set(m_codecContext->priv_data, "forced-idr", "1", 0);
            av_opt_set(m_codecContext->priv_data, "repeat-headers", "1", 0);
            break;
        }

        case BackendMode::AMF_D3D11_NV12:
        case BackendMode::AMF_D3D11:
        case BackendMode::AMF_SW_NV12: {
            int amfQuality = (targetQuality == 0) ? 1 : targetQuality;
            av_opt_set(m_codecContext->priv_data, "quality", "quality", 0);
            av_opt_set(m_codecContext->priv_data, "rc", "cqp", 0);
            av_opt_set_int(m_codecContext->priv_data, "qp_i", amfQuality, 0);
            av_opt_set_int(m_codecContext->priv_data, "qp_p", amfQuality, 0);
            break;
        }

        case BackendMode::QSV_SW_NV12: {
            int qsvQuality = (targetQuality == 0) ? 1 : targetQuality;
            m_codecContext->flags |= AV_CODEC_FLAG_QSCALE;
            m_codecContext->global_quality = qsvQuality;
            m_codecContext->max_b_frames = 0;
            av_opt_set(m_codecContext->priv_data, "preset", "medium", 0);
            break;
        }

        case BackendMode::D3D12VA_HW: {
            int d12Qp = (targetQuality == 0) ? 4 : targetQuality;
            av_opt_set(m_codecContext->priv_data, "rc_mode", "CQP", 0);
            av_opt_set_int(m_codecContext->priv_data, "qp", d12Qp, 0);
            break;
        }

        case BackendMode::MF_HW_NV12:
        case BackendMode::MF_SW: {
            // Map QP (0, 15, 19, 23) to Media Foundation quality (1-100, higher is better)
            int mfQuality = 95;
            if (targetQuality == 0) mfQuality = 100;
            else if (targetQuality <= 15) mfQuality = 94;
            else if (targetQuality <= 19) mfQuality = 86;
            else mfQuality = 75;

            av_opt_set_int(m_codecContext->priv_data, "rate_control", 3 /* quality */, 0);
            av_opt_set_int(m_codecContext->priv_data, "quality", mfQuality, 0);
            av_opt_set_int(m_codecContext->priv_data, "scenario", 1 /* display_remoting */, 0);
            av_opt_set_int(m_codecContext->priv_data, "hw_encoding", (cand.mode == BackendMode::MF_HW_NV12) ? 1 : 0, 0);
            break;
        }

        case BackendMode::LIBX_SW_444:
        case BackendMode::LIBX_SW: {
            av_opt_set(m_codecContext->priv_data, "preset", "ultrafast", 0);
            if (cand.mode == BackendMode::LIBX_SW_444 && m_codecContext->codec_id == AV_CODEC_ID_H264) {
                av_opt_set(m_codecContext->priv_data, "profile", "high444", 0);
            }
            int crf = (targetQuality == 0) ? 0 : targetQuality;
            av_opt_set(m_codecContext->priv_data, "crf", std::to_string(crf).c_str(), 0);
            break;
        }

        case BackendMode::FFMPEG_SW_444:
        case BackendMode::FFMPEG_SW: {
            m_codecContext->thread_count = std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 2, 8);
            if (m_codecContext->codec_id == AV_CODEC_ID_MPEG4) {
                m_codecContext->flags |= AV_CODEC_FLAG_QSCALE;
                int qscale = (targetQuality == 0) ? 1 : std::clamp(targetQuality / 6, 2, 8);
                m_codecContext->global_quality = FF_QP2LAMBDA * qscale;
            }
            break;
        }
        }
    }

    void CopyTextureWithSafeCrop(ID3D11Texture2D* dstTex, UINT dstSubresource, ID3D11Texture2D* srcTex) {
        D3D11_TEXTURE2D_DESC srcDesc = {};
        srcTex->GetDesc(&srcDesc);
        D3D11_TEXTURE2D_DESC dstDesc = {};
        dstTex->GetDesc(&dstDesc);

        ContextLockGuard ctxGuard(m_multithread);

        if (m_settings.captureRegion && m_settings.regionWidth > 0 && m_settings.regionHeight > 0) {
            UINT left = std::min<UINT>(static_cast<UINT>(std::max(0, m_settings.regionX)), srcDesc.Width > 0 ? srcDesc.Width - 1 : 0);
            UINT top = std::min<UINT>(static_cast<UINT>(std::max(0, m_settings.regionY)), srcDesc.Height > 0 ? srcDesc.Height - 1 : 0);
            UINT right = std::min<UINT>(left + static_cast<UINT>(m_settings.regionWidth), srcDesc.Width);
            UINT bottom = std::min<UINT>(top + static_cast<UINT>(m_settings.regionHeight), srcDesc.Height);
            right = left + std::min<UINT>(right - left, dstDesc.Width);
            bottom = top + std::min<UINT>(bottom - top, dstDesc.Height);

            if (right > left && bottom > top) {
                D3D11_BOX box = { left, top, 0, right, bottom, 1 };
                m_d3d11Context->CopySubresourceRegion(dstTex, dstSubresource, 0, 0, 0, srcTex, 0, &box);
                return;
            }
        }

        if (srcDesc.Width == dstDesc.Width && srcDesc.Height == dstDesc.Height) {
            m_d3d11Context->CopySubresourceRegion(dstTex, dstSubresource, 0, 0, 0, srcTex, 0, nullptr);
        } else {
            D3D11_BOX box = { 0, 0, 0, std::min(srcDesc.Width, dstDesc.Width), std::min(srcDesc.Height, dstDesc.Height), 1 };
            m_d3d11Context->CopySubresourceRegion(dstTex, dstSubresource, 0, 0, 0, srcTex, 0, &box);
        }
    }

    bool PrepareSystemMemoryFrame(const CapturedFrame& frame, AVFrame* avFrame, AVPixelFormat overrideFmt = AV_PIX_FMT_NONE) {
        avFrame->format = (overrideFmt != AV_PIX_FMT_NONE) ? overrideFmt : m_codecContext->pix_fmt;
        avFrame->width = m_codecContext->width;
        avFrame->height = m_codecContext->height;

        if (av_frame_get_buffer(avFrame, 32) < 0) {
            spdlog::error("Failed to allocate software frame buffer");
            return false;
        }

        CopyTextureWithSafeCrop(m_stagingTexture.Get(), 0, frame.texture.Get());

        ContextLockGuard ctxGuard(m_multithread);
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT hr = m_d3d11Context->Map(m_stagingTexture.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            spdlog::error("Failed to map staging texture: 0x{:08X}", static_cast<uint32_t>(hr));
            return false;
        }

        const uint8_t* inData[1] = { reinterpret_cast<const uint8_t*>(mapped.pData) };
        int inLinesize[1] = { static_cast<int>(mapped.RowPitch) };

        sws_scale(m_swsContext, inData, inLinesize, 0, m_codecContext->height, avFrame->data, avFrame->linesize);

        m_d3d11Context->Unmap(m_stagingTexture.Get(), 0);
        return true;
    }

    bool PrepareD3D12VAFrame(const CapturedFrame& frame, AVFrame* avFrame) {
        if (!m_hwFramesCtx) return false;

        AVFrame* swFrame = av_frame_alloc();
        if (!swFrame) return false;

        if (!PrepareSystemMemoryFrame(frame, swFrame, AV_PIX_FMT_NV12)) {
            av_frame_free(&swFrame);
            return false;
        }

        avFrame->format = AV_PIX_FMT_D3D12;
        avFrame->hw_frames_ctx = av_buffer_ref(m_hwFramesCtx);
        if (!avFrame->hw_frames_ctx || av_hwframe_get_buffer(m_hwFramesCtx, avFrame, 0) < 0) {
            if (avFrame->hw_frames_ctx) av_buffer_unref(&avFrame->hw_frames_ctx);
            av_frame_free(&swFrame);
            return false;
        }

        int ret = av_hwframe_transfer_data(avFrame, swFrame, 0);
        av_frame_free(&swFrame);
        return (ret >= 0);
    }

    bool PrepareHardwareFrame(const CapturedFrame& frame, AVFrame* avFrame) {
        avFrame->format = AV_PIX_FMT_D3D11;

        if (!m_hwFramesCtx) {
            spdlog::error("Hardware frames context is null");
            return false;
        }

        avFrame->hw_frames_ctx = av_buffer_ref(m_hwFramesCtx);
        if (!avFrame->hw_frames_ctx) {
            spdlog::error("Failed to reference hardware frames context");
            return false;
        }

        int ret = av_hwframe_get_buffer(m_hwFramesCtx, avFrame, 0);
        if (ret < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errBuf, sizeof(errBuf));
            spdlog::error("Failed to allocate hardware frame buffer: {}", errBuf);
            av_buffer_unref(&avFrame->hw_frames_ctx);
            return false;
        }

        ID3D11Texture2D* dstTex = reinterpret_cast<ID3D11Texture2D*>(avFrame->data[0]);
        UINT dstSubresource = static_cast<UINT>(reinterpret_cast<intptr_t>(avFrame->data[1]));
        ID3D11Texture2D* srcTex = frame.texture.Get();

        if (!dstTex || !srcTex) {
            spdlog::error("Invalid texture pointers");
            return false;
        }

        if (m_useGpuNv12Converter && m_videoDevice && m_videoContext && m_videoProcessor && m_vpOutputView && m_gpuNv12Texture) {
            D3D11_TEXTURE2D_DESC srcDesc = {};
            srcTex->GetDesc(&srcDesc);

            ID3D11Texture2D* vpInputTex = srcTex;
            if (m_settings.captureRegion || srcDesc.Width != m_settings.width || srcDesc.Height != m_settings.height) {
                if (!m_croppedBgraTexture) return false;
                CopyTextureWithSafeCrop(m_croppedBgraTexture.Get(), 0, srcTex);
                vpInputTex = m_croppedBgraTexture.Get();
            }

            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inViewDesc = {};
            inViewDesc.FourCC = 0;
            inViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            inViewDesc.Texture2D.MipSlice = 0;
            inViewDesc.Texture2D.ArraySlice = 0;

            ComPtr<ID3D11VideoProcessorInputView> inputView;
            if (FAILED(m_videoDevice->CreateVideoProcessorInputView(
                    vpInputTex, m_videoEnumerator.Get(), &inViewDesc, &inputView)) || !inputView) {
                return false;
            }

            D3D11_VIDEO_PROCESSOR_STREAM stream = {};
            stream.Enable = TRUE;
            stream.pInputSurface = inputView.Get();

            {
                ContextLockGuard ctxGuard(m_multithread);
                HRESULT hrBlt = m_videoContext->VideoProcessorBlt(
                    m_videoProcessor.Get(), m_vpOutputView.Get(), 0, 1, &stream);
                if (FAILED(hrBlt)) {
                    spdlog::error("GPU VideoProcessorBlt (BGRA -> Full/Studio NV12) failed: 0x{:08X}", static_cast<uint32_t>(hrBlt));
                    return false;
                }
                m_d3d11Context->CopySubresourceRegion(dstTex, dstSubresource, 0, 0, 0, m_gpuNv12Texture.Get(), 0, nullptr);
                m_d3d11Context->Flush();
            }
            return true;
        }

        CopyTextureWithSafeCrop(dstTex, dstSubresource, srcTex);

        {
            ContextLockGuard ctxGuard(m_multithread);
            m_d3d11Context->Flush();
        }
        return true;
    }

    ComPtr<ID3D11Device> m_d3d11Device;
    ComPtr<ID3D11DeviceContext> m_d3d11Context;
    ComPtr<ID3D10Multithread> m_multithread;
    ComPtr<ID3D11Texture2D> m_stagingTexture;
    ComPtr<ID3D11Texture2D> m_croppedBgraTexture;
    ComPtr<ID3D11Texture2D> m_gpuNv12Texture;
    ComPtr<ID3D11VideoDevice> m_videoDevice;
    ComPtr<ID3D11VideoContext> m_videoContext;
    ComPtr<ID3D11VideoContext1> m_videoContext1;
    ComPtr<ID3D11VideoProcessorEnumerator> m_videoEnumerator;
    ComPtr<ID3D11VideoProcessor> m_videoProcessor;
    ComPtr<ID3D11VideoProcessorOutputView> m_vpOutputView;

    AVCodecContext* m_codecContext;
    AVPacket* m_packet;
    AVBufferRef* m_hwDeviceCtx;
    AVBufferRef* m_hwFramesCtx;
    SwsContext* m_swsContext;

    GPUInfo m_gpuInfo;
    RecordingSettings m_settings;
    int m_targetQuality = 15;
    bool m_useSystemMemory;
    bool m_useD3D12VA;
    bool m_useGpuNv12Converter;
    bool m_usingFallback;
    std::string m_activeEncoderName;
    AVCodecID m_activeCodecId;
    AVColorRange m_effectiveColorRange;
    std::vector<uint8_t> m_fallbackExtradata;
    uint64_t m_frameCount;
    std::atomic<uint64_t> m_encodedFrames;
    int m_keyframeInterval;
};