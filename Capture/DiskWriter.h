#pragma once
#include "RecordingEngine.h"
#include <queue>
#include <mutex>
#include <condition_variable>
#include <filesystem>
#include <atomic>
#include <cmath>
#include <array>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
#ifndef FF_PROFILE_AAC_LOW
#define FF_PROFILE_AAC_LOW 1
#endif
}

struct WriteTask {
    std::vector<uint8_t> data;
    std::shared_ptr<AVPacket> pkt;
    uint64_t timestamp = 0;
    bool isVideo = false;
    int audioSourceId = 0; // 0 = System / USB Audio, 1 = Microphone
    int64_t pts = 0;
    bool keyframe = false;
};

class DiskWriter {
public:
    DiskWriter()
        : m_formatContext(nullptr)
        , m_videoStream(nullptr)
        , m_running(false)
        , m_headerWritten(false)
        , m_startTimestamp(0)
        , m_lastVideoTimestamp(0)
        , m_lastVideoPts(-1)
        , m_fps(60)
        , m_firstVideoReceived(false)
        , m_outputSampleRate(48000)
        , m_hasSystemSource(false)
        , m_hasMicSource(false)
        , m_masterTrackIdx(-1)
        , m_systemTrackIdx(-1)
        , m_micTrackIdx(-1)
        , m_bytesWritten(0)
        , m_framesWritten(0)
        , m_audioPacketsWritten(0)
    {
        for (int s = 0; s < 2; ++s) {
            m_sources[s].sampleRate = 48000;
            m_sources[s].channels = 2;
            m_sources[s].bitsPerSample = 32;
            m_sources[s].isFloat = true;
            m_sources[s].swrCtx = nullptr;
        }
    }

    ~DiskWriter() { StopWriter(); }

    bool Initialize(const RecordingSettings& settings,
                    const std::vector<uint8_t>& extradata = {},
                    AVPixelFormat pixelFormat = AV_PIX_FMT_YUV420P,
                    AVCodecID activeCodecId = AV_CODEC_ID_NONE,
                    AVColorRange colorRange = AVCOL_RANGE_JPEG,
                    bool hasSystemAudio = true,
                    bool hasMicAudio = false) {
        StopWriter();

        m_settings = settings;
        m_fps = std::max(1u, settings.fps);
        m_outputSampleRate = (settings.audioSampleRate >= 8000) ? settings.audioSampleRate : 48000;
        m_remuxedMp4Path.clear();

        m_outputPath = settings.outputPath;
        const bool directMp4 = (settings.container == ContainerFormat::MP4);
        m_outputPath.replace_extension(directMp4 ? ".mp4" : ".mkv");

        if (!m_outputPath.parent_path().empty()) {
            std::error_code ec;
            std::filesystem::create_directories(m_outputPath.parent_path(), ec);
            if (ec) {
                spdlog::error("Failed to create output directory: {}", ec.message());
                return false;
            }
        }

        const char* muxerFormat = directMp4 ? "mp4" : "matroska";
        if (avformat_alloc_output_context2(&m_formatContext, nullptr, muxerFormat, m_outputPath.string().c_str()) < 0 || !m_formatContext) {
            spdlog::error("Failed to allocate {} output context", muxerFormat);
            return false;
        }

        // 1. Video Stream Configuration
        m_videoStream = avformat_new_stream(m_formatContext, nullptr);
        if (!m_videoStream) {
            spdlog::error("Failed to create video stream");
            CleanupContext();
            return false;
        }

        m_videoStream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        if (activeCodecId != AV_CODEC_ID_NONE) {
            m_videoStream->codecpar->codec_id = activeCodecId;
        } else {
            m_videoStream->codecpar->codec_id = (settings.codec == Codec::H264) ? AV_CODEC_ID_H264 :
                (settings.codec == Codec::AV1) ? AV_CODEC_ID_AV1 : AV_CODEC_ID_HEVC;
        }
        m_videoStream->codecpar->width = settings.width;
        m_videoStream->codecpar->height = settings.height;
        m_videoStream->codecpar->format = pixelFormat;
        m_videoStream->codecpar->color_primaries = AVCOL_PRI_BT709;
        m_videoStream->codecpar->color_trc = AVCOL_TRC_BT709;
        m_videoStream->codecpar->color_space = AVCOL_SPC_BT709;
        m_videoStream->codecpar->color_range = colorRange;

        // Request microsecond precision timebase (MP4 preserves high-res timescale; MKV updates time_base in avformat_write_header)
        m_videoStream->time_base = { 1, 1000000 };
        m_videoStream->avg_frame_rate = { static_cast<int>(m_fps), 1 };
        m_videoStream->r_frame_rate = m_videoStream->avg_frame_rate;

        if (!extradata.empty()) {
            m_videoStream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (m_videoStream->codecpar->extradata) {
                memcpy(m_videoStream->codecpar->extradata, extradata.data(), extradata.size());
                m_videoStream->codecpar->extradata_size = static_cast<int>(extradata.size());
            }
        }

        // 2. Multi-Track Audio Configuration (48 kHz Stereo Studio 320 kbps AAC-LC)
        m_hasSystemSource = settings.captureAudio && hasSystemAudio;
        m_hasMicSource = settings.captureMicrophone && hasMicAudio;
        m_masterTrackIdx = -1;
        m_systemTrackIdx = -1;
        m_micTrackIdx = -1;

        if (m_hasSystemSource && m_hasMicSource) {
            if (settings.separateAudioTracks) {
                // Track 1 (Default): Master Mix so every media player plays both System + Mic out of the box
                // Track 2: Isolated System Audio for NLE editing (Resolve / Premiere)
                // Track 3: Isolated Microphone for NLE editing
                m_masterTrackIdx = CreateAudioTrack("Master Mix (System + Mic)", true);
                m_systemTrackIdx = CreateAudioTrack("System Audio", false);
                m_micTrackIdx = CreateAudioTrack("Microphone", false);
            } else {
                m_masterTrackIdx = CreateAudioTrack("Master Mix (System + Mic)", true);
            }
        } else if (m_hasSystemSource) {
            const char* trackTitle = (settings.usbDeviceIndex >= 0) ? "USB Capture Audio" : "System Audio";
            m_systemTrackIdx = CreateAudioTrack(trackTitle, true);
        } else if (m_hasMicSource) {
            m_micTrackIdx = CreateAudioTrack("Microphone", true);
        }

        for (int s = 0; s < 2; ++s) {
            m_sources[s].sampleRate = m_outputSampleRate;
            m_sources[s].channels = 2;
            m_sources[s].bitsPerSample = 32;
            m_sources[s].isFloat = true;
            RebuildResampler(s);
        }

        av_dict_set(&m_formatContext->metadata, "creation_time", "now", 0);

        if (!(m_formatContext->oformat->flags & AVFMT_NOFILE)) {
            int ret = avio_open(&m_formatContext->pb, m_outputPath.string().c_str(), AVIO_FLAG_WRITE);
            if (ret < 0) {
                char errBuf[AV_ERROR_MAX_STRING_SIZE];
                av_strerror(ret, errBuf, sizeof(errBuf));
                spdlog::error("Failed to open output file '{}': {}", m_outputPath.string(), errBuf);
                CleanupContext();
                return false;
            }
        }

        spdlog::info("DiskWriter initialized: {} (Container: {}, Audio tracks: {}, Rate: {}Hz)",
            m_outputPath.string(),
            directMp4 ? "MP4" : (settings.container == ContainerFormat::MKV_AutoRemuxMP4 ? "MKV + Auto-Remux MP4" : "MKV"),
            m_audioTracks.size(),
            m_outputSampleRate);
        return true;
    }

    void SetAudioFormat(uint32_t sampleRate, uint16_t channels, uint16_t bitsPerSample, bool isFloat = true, int sourceId = 0) {
        if (sourceId < 0 || sourceId > 1) return;
        std::lock_guard<std::mutex> hdrLock(m_headerMutex);
        if (m_headerWritten.load()) return;

        auto& src = m_sources[sourceId];
        src.sampleRate = (sampleRate > 0) ? sampleRate : m_outputSampleRate;
        src.channels = (channels > 0) ? channels : 2;
        src.bitsPerSample = (bitsPerSample > 0) ? bitsPerSample : 32;
        src.isFloat = (src.bitsPerSample == 32) ? isFloat : false;
        RebuildResampler(sourceId);

        // If there is only a single raw PCM fallback track, match its rate to the input source
        if (m_audioTracks.size() == 1 && !m_audioTracks[0]->codecCtx && src.sampleRate != m_outputSampleRate) {
            m_outputSampleRate = src.sampleRate;
            ConfigureTrackCodec(*m_audioTracks[0]);
            RebuildResampler(sourceId);
        }

        spdlog::info("Audio source [{}] format set: {}Hz / {}-bit ({}) / {}ch -> Output {}Hz",
            sourceId == 0 ? "System" : "Microphone",
            src.sampleRate, src.bitsPerSample, src.isFloat ? "Float" : "PCM Int", src.channels, m_outputSampleRate);
    }

    bool StartWriter() {
        m_running = true;
        m_lastVideoTimestamp = 0;
        m_writerThread = std::thread([this]() {
            while (true) {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_taskAvailable.wait(lock, [this] { return !m_taskQueue.empty() || !m_running; });

                if (!m_running && m_taskQueue.empty()) {
                    break;
                }
                if (m_taskQueue.empty()) continue;

                WriteTask task = std::move(m_taskQueue.front());
                m_taskQueue.pop();
                lock.unlock();

                if (task.isVideo) {
                    m_lastVideoTimestamp = task.timestamp;
                }

                if (!m_headerWritten.load()) {
                    if (task.isVideo && task.keyframe) {
                        std::lock_guard<std::mutex> hdrLock(m_headerMutex);
                        if (m_startTimestamp == 0 && task.timestamp > 0) {
                            m_startTimestamp = task.timestamp;
                            spdlog::info("Recording start timestamp set from first video keyframe: {}", m_startTimestamp);
                        }

                        AVDictionary* muxOpts = nullptr;
                        if (m_settings.container == ContainerFormat::MP4) {
                            // Use fragmented+faststart or standard faststart-safe MP4 options
                            av_dict_set(&muxOpts, "movflags", "+faststart", 0);
                        } else {
                            // Reserve Cues index space at front of MKV for instant seeking without post-rewrite
                            av_dict_set(&muxOpts, "reserve_index_space", "200k", 0);
                        }

                        int ret = avformat_write_header(m_formatContext, &muxOpts);
                        av_dict_free(&muxOpts);
                        if (ret < 0) {
                            char errBuf[AV_ERROR_MAX_STRING_SIZE];
                            av_strerror(ret, errBuf, sizeof(errBuf));
                            spdlog::error("Failed to write container header: {}", errBuf);
                            continue;
                        }
                        m_headerWritten.store(true);
                        m_firstVideoReceived = true;
                        spdlog::info("Container header written (video time_base={}/{}, start_ts={})",
                            m_videoStream->time_base.num, m_videoStream->time_base.den, m_startTimestamp);
                    }
                    else {
                        if (!task.isVideo) {
                            m_pendingAudio.push(std::move(task));
                            if (m_pendingAudio.size() > 800) {
                                m_pendingAudio.pop();
                            }
                        }
                        continue;
                    }

                    WriteVideo(task);

                    while (!m_pendingAudio.empty()) {
                        WriteTask audioTask = std::move(m_pendingAudio.front());
                        m_pendingAudio.pop();
                        WriteAudio(audioTask);
                    }
                    continue;
                }

                if (task.isVideo) {
                    WriteVideo(task);
                } else {
                    WriteAudio(task);
                }
            }

            spdlog::info("Writer thread stopped. Frames: {}, Audio packets: {}, Bytes: {}",
                m_framesWritten.load(), m_audioPacketsWritten.load(), m_bytesWritten.load());
        });

        SetThreadPriority(m_writerThread.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
        return true;
    }

    void StopWriter() {
        m_running = false;
        m_taskAvailable.notify_all();

        if (m_writerThread.joinable()) {
            m_writerThread.join();
        }

        const bool wasHeaderWritten = m_headerWritten.load();
        const std::filesystem::path finishedMkvPath = m_outputPath;
        const bool shouldAutoRemux = wasHeaderWritten &&
                                     (m_settings.container == ContainerFormat::MKV_AutoRemuxMP4) &&
                                     (m_framesWritten.load() > 0);

        if (m_formatContext) {
            if (wasHeaderWritten) {
                FlushAllAudioTracks();
                av_interleaved_write_frame(m_formatContext, nullptr);

                int ret = av_write_trailer(m_formatContext);
                if (ret < 0) {
                    spdlog::warn("Failed to write container trailer");
                }
            }
            if (m_formatContext->pb) {
                avio_closep(&m_formatContext->pb);
            }
            avformat_free_context(m_formatContext);
            m_formatContext = nullptr;
        }

        CleanupAudioResources();

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            std::queue<WriteTask> empty;
            std::swap(m_taskQueue, empty);
        }

        m_videoStream = nullptr;
        m_headerWritten.store(false);
        m_startTimestamp = 0;
        m_lastVideoPts = -1;
        m_firstVideoReceived = false;

        std::queue<WriteTask> emptyAudio;
        std::swap(m_pendingAudio, emptyAudio);

        // Perform instant zero-loss MKV -> MP4 stream-copy remux when enabled
        if (shouldAutoRemux) {
            std::filesystem::path mp4Path = finishedMkvPath;
            mp4Path.replace_extension(".mp4");
            if (RemuxMkvToMp4(finishedMkvPath, mp4Path)) {
                m_remuxedMp4Path = mp4Path.string();
                if (!m_settings.keepOriginalMkvAfterRemux) {
                    std::error_code ec;
                    std::filesystem::remove(finishedMkvPath, ec);
                    if (!ec) {
                        spdlog::info("Removed temporary crash-safe MKV after verified MP4 remux: {}", finishedMkvPath.string());
                    }
                }
            }
        }
    }

    static bool RemuxMkvToMp4(const std::filesystem::path& mkvPath, const std::filesystem::path& mp4Path) {
        std::error_code ec;
        if (!std::filesystem::exists(mkvPath, ec)) return false;

        AVFormatContext* inCtx = nullptr;
        if (avformat_open_input(&inCtx, mkvPath.string().c_str(), nullptr, nullptr) < 0 || !inCtx) {
            spdlog::error("Auto-remux: Failed to open recorded MKV '{}'", mkvPath.string());
            return false;
        }

        if (avformat_find_stream_info(inCtx, nullptr) < 0) {
            spdlog::error("Auto-remux: Failed to read MKV stream info");
            avformat_close_input(&inCtx);
            return false;
        }

        AVFormatContext* outCtx = nullptr;
        if (avformat_alloc_output_context2(&outCtx, nullptr, "mp4", mp4Path.string().c_str()) < 0 || !outCtx) {
            spdlog::error("Auto-remux: Failed to allocate MP4 context for '{}'", mp4Path.string());
            avformat_close_input(&inCtx);
            return false;
        }

        std::vector<int> streamMapping(inCtx->nb_streams, -1);
        int outStreamIdx = 0;

        for (unsigned int i = 0; i < inCtx->nb_streams; ++i) {
            AVStream* inStream = inCtx->streams[i];
            AVCodecParameters* inCodecPar = inStream->codecpar;

            if (inCodecPar->codec_type != AVMEDIA_TYPE_VIDEO &&
                inCodecPar->codec_type != AVMEDIA_TYPE_AUDIO) {
                continue;
            }

            // Ensure codec is supported in standard MP4 container before remuxing
            if (avformat_query_codec(outCtx->oformat, inCodecPar->codec_id, FF_COMPLIANCE_NORMAL) <= 0) {
                spdlog::warn("Auto-remux: Codec ID {} is not standard in MP4; keeping lossless MKV '{}'",
                    static_cast<int>(inCodecPar->codec_id), mkvPath.string());
                avformat_free_context(outCtx);
                avformat_close_input(&inCtx);
                return false;
            }

            AVStream* outStream = avformat_new_stream(outCtx, nullptr);
            if (!outStream) {
                avformat_free_context(outCtx);
                avformat_close_input(&inCtx);
                return false;
            }

            if (avcodec_parameters_copy(outStream->codecpar, inCodecPar) < 0) {
                avformat_free_context(outCtx);
                avformat_close_input(&inCtx);
                return false;
            }
            outStream->codecpar->codec_tag = 0;
            outStream->time_base = inStream->time_base;
            outStream->avg_frame_rate = inStream->avg_frame_rate;
            outStream->r_frame_rate = inStream->r_frame_rate;
            outStream->disposition = inStream->disposition;
            av_dict_copy(&outStream->metadata, inStream->metadata, 0);

            streamMapping[i] = outStreamIdx++;
        }

        if (outStreamIdx == 0) {
            avformat_free_context(outCtx);
            avformat_close_input(&inCtx);
            return false;
        }

        if (!(outCtx->oformat->flags & AVFMT_NOFILE)) {
            if (avio_open(&outCtx->pb, mp4Path.string().c_str(), AVIO_FLAG_WRITE) < 0) {
                spdlog::error("Auto-remux: Failed to open MP4 file '{}' for writing", mp4Path.string());
                avformat_free_context(outCtx);
                avformat_close_input(&inCtx);
                return false;
            }
        }

        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "movflags", "+faststart", 0);
        int ret = avformat_write_header(outCtx, &opts);
        av_dict_free(&opts);

        if (ret < 0) {
            char errBuf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, errBuf, sizeof(errBuf));
            spdlog::error("Auto-remux: Failed to write MP4 header: {}", errBuf);
            if (outCtx->pb) avio_closep(&outCtx->pb);
            avformat_free_context(outCtx);
            avformat_close_input(&inCtx);
            std::filesystem::remove(mp4Path, ec);
            return false;
        }

        AVPacket* pkt = av_packet_alloc();
        bool writeOk = (pkt != nullptr);
        while (writeOk && av_read_frame(inCtx, pkt) >= 0) {
            if (pkt->stream_index < 0 ||
                pkt->stream_index >= static_cast<int>(streamMapping.size()) ||
                streamMapping[pkt->stream_index] < 0) {
                av_packet_unref(pkt);
                continue;
            }

            AVStream* inStream = inCtx->streams[pkt->stream_index];
            pkt->stream_index = streamMapping[pkt->stream_index];
            AVStream* outStream = outCtx->streams[pkt->stream_index];

            av_packet_rescale_ts(pkt, inStream->time_base, outStream->time_base);
            pkt->pos = -1;

            if (av_interleaved_write_frame(outCtx, pkt) < 0) {
                writeOk = false;
            }
            av_packet_unref(pkt);
        }
        if (pkt) av_packet_free(&pkt);

        if (writeOk) {
            writeOk = (av_write_trailer(outCtx) >= 0);
        }

        if (outCtx->pb) avio_closep(&outCtx->pb);
        avformat_free_context(outCtx);
        avformat_close_input(&inCtx);

        if (!writeOk) {
            spdlog::error("Auto-remux: Packet copy failed; removing incomplete MP4 and preserving MKV");
            std::filesystem::remove(mp4Path, ec);
            return false;
        }

        spdlog::info("Auto-remux complete (instant lossless 1:1 copy): {}", mp4Path.string());
        return true;
    }

    void QueueWriteTask(WriteTask&& task) {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_taskQueue.push(std::move(task));
        m_taskAvailable.notify_one();
    }

    void QueueAudioData(const uint8_t* data, size_t size, uint64_t timestamp, int sourceId = 0) {
        if (m_audioTracks.empty()) return;
        if (!data || size == 0) return;

        WriteTask task;
        task.data.assign(data, data + size);
        task.timestamp = timestamp;
        task.isVideo = false;
        task.audioSourceId = sourceId;
        task.keyframe = true;
        QueueWriteTask(std::move(task));
    }

    uint64_t GetBytesWritten() const { return m_bytesWritten.load(); }
    uint64_t GetFramesWritten() const { return m_framesWritten.load(); }
    uint64_t GetAudioPacketsWritten() const { return m_audioPacketsWritten.load(); }
    uint32_t GetAudioTrackCount() const { return static_cast<uint32_t>(m_audioTracks.size()); }
    std::string GetRemuxedMp4Path() const { return m_remuxedMp4Path; }

    size_t GetQueueSize() const {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        return m_taskQueue.size();
    }

    bool IsHeaderWritten() const { return m_headerWritten.load(); }

    void UpdateVideoCodecId(AVCodecID codecId) {
        std::lock_guard<std::mutex> hdrLock(m_headerMutex);
        if (!m_videoStream || m_headerWritten.load() || codecId == AV_CODEC_ID_NONE) return;
        m_videoStream->codecpar->codec_id = codecId;
    }

    void UpdateVideoColorRange(AVColorRange colorRange) {
        std::lock_guard<std::mutex> hdrLock(m_headerMutex);
        if (!m_videoStream || m_headerWritten.load()) return;
        m_videoStream->codecpar->color_range = colorRange;
    }

    void UpdateVideoExtradata(const std::vector<uint8_t>& extradata) {
        std::lock_guard<std::mutex> hdrLock(m_headerMutex);
        if (!m_videoStream || m_headerWritten.load()) return;

        if (m_videoStream->codecpar->extradata) {
            av_free(m_videoStream->codecpar->extradata);
        }

        m_videoStream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (m_videoStream->codecpar->extradata) {
            memcpy(m_videoStream->codecpar->extradata, extradata.data(), extradata.size());
            m_videoStream->codecpar->extradata_size = static_cast<int>(extradata.size());
            spdlog::info("Video extradata updated ({} bytes)", extradata.size());
        }
    }

private:
    struct AudioTrackState {
        std::string title;
        AVStream* stream = nullptr;
        AVCodecContext* codecCtx = nullptr;
        std::vector<float> fifoL;
        std::vector<float> fifoR;
        int64_t nextSamplePts = -1;
        int64_t lastPacketPts = -1;
        bool isDefault = false;
    };

    struct AudioSourceConfig {
        uint32_t sampleRate = 48000;
        uint16_t channels = 2;
        uint16_t bitsPerSample = 32;
        bool isFloat = true;
        SwrContext* swrCtx = nullptr;
    };

    static inline float SoftLimitSample(float x) {
        // Transparent below 0.92, smooth soft-knee limiting above 0.92 so Master Mix never hard-clips
        const float threshold = 0.92f;
        const float absX = std::fabs(x);
        if (absX <= threshold) return x;
        const float excess = absX - threshold;
        const float compressed = threshold + (1.0f - threshold) * (excess / (excess + (1.0f - threshold)));
        return (x >= 0.0f) ? compressed : -compressed;
    }

    int CreateAudioTrack(const std::string& title, bool isDefault) {
        if (!m_formatContext) return -1;
        AVStream* stream = avformat_new_stream(m_formatContext, nullptr);
        if (!stream) return -1;

        auto track = std::make_unique<AudioTrackState>();
        track->title = title;
        track->stream = stream;
        track->isDefault = isDefault;
        stream->disposition = isDefault ? AV_DISPOSITION_DEFAULT : 0;
        av_dict_set(&stream->metadata, "title", title.c_str(), 0);

        ConfigureTrackCodec(*track);
        int idx = static_cast<int>(m_audioTracks.size());
        m_audioTracks.push_back(std::move(track));
        return idx;
    }

    void ConfigureTrackCodec(AudioTrackState& track) {
        if (!track.stream) return;
        if (track.codecCtx) {
            avcodec_free_context(&track.codecCtx);
            track.codecCtx = nullptr;
        }

        const AVCodec* aacCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (aacCodec) {
            track.codecCtx = avcodec_alloc_context3(aacCodec);
            if (track.codecCtx) {
                track.codecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
                track.codecCtx->sample_rate = static_cast<int>(m_outputSampleRate);
                av_channel_layout_default(&track.codecCtx->ch_layout, 2);
                track.codecCtx->bit_rate = 320000; // Studio 320 kbps AAC-LC
                track.codecCtx->profile = FF_PROFILE_AAC_LOW;
                track.codecCtx->time_base = { 1, static_cast<int>(m_outputSampleRate) };
                track.codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

                if (avcodec_open2(track.codecCtx, aacCodec, nullptr) >= 0) {
                    avcodec_parameters_from_context(track.stream->codecpar, track.codecCtx);
                    track.stream->time_base = { 1, static_cast<int>(m_outputSampleRate) };
                    spdlog::info("Audio track '{}' initialized: AAC-LC 320kbps @ {}Hz stereo",
                        track.title, m_outputSampleRate);
                    return;
                }
                avcodec_free_context(&track.codecCtx);
                track.codecCtx = nullptr;
            }
        }

        // Lossless 32-bit float PCM fallback (supported natively in MKV)
        track.stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        track.stream->codecpar->codec_id = AV_CODEC_ID_PCM_F32LE;
        track.stream->codecpar->format = AV_SAMPLE_FMT_FLT;
        track.stream->codecpar->sample_rate = static_cast<int>(m_outputSampleRate);
        av_channel_layout_default(&track.stream->codecpar->ch_layout, 2);
        track.stream->codecpar->bits_per_coded_sample = 32;
        track.stream->codecpar->block_align = 8;
        track.stream->time_base = { 1, static_cast<int>(m_outputSampleRate) };
    }

    void RebuildResampler(int sourceId) {
        if (sourceId < 0 || sourceId > 1) return;
        auto& src = m_sources[sourceId];
        if (src.swrCtx) {
            swr_free(&src.swrCtx);
            src.swrCtx = nullptr;
        }
        if (src.sampleRate == m_outputSampleRate) {
            return; // 1:1 48kHz locked path requires zero resampling
        }

        AVChannelLayout stereoLayout = {};
        av_channel_layout_default(&stereoLayout, 2);
        SwrContext* swr = nullptr;
        if (swr_alloc_set_opts2(&swr,
                &stereoLayout, AV_SAMPLE_FMT_FLTP, static_cast<int>(m_outputSampleRate),
                &stereoLayout, AV_SAMPLE_FMT_FLTP, static_cast<int>(src.sampleRate),
                0, nullptr) >= 0 && swr) {
            if (swr_init(swr) >= 0) {
                src.swrCtx = swr;
            } else {
                swr_free(&swr);
            }
        }
        av_channel_layout_uninit(&stereoLayout);
    }

    void CleanupAudioResources() {
        for (auto& track : m_audioTracks) {
            if (track && track->codecCtx) {
                avcodec_free_context(&track->codecCtx);
                track->codecCtx = nullptr;
            }
        }
        m_audioTracks.clear();

        for (int s = 0; s < 2; ++s) {
            if (m_sources[s].swrCtx) {
                swr_free(&m_sources[s].swrCtx);
                m_sources[s].swrCtx = nullptr;
            }
        }

        m_mixSysL.clear();
        m_mixSysR.clear();
        m_mixMicL.clear();
        m_mixMicR.clear();
        m_masterTrackIdx = -1;
        m_systemTrackIdx = -1;
        m_micTrackIdx = -1;
    }

    void CleanupContext() {
        CleanupAudioResources();
        if (m_formatContext) {
            if (m_formatContext->pb) {
                avio_closep(&m_formatContext->pb);
            }
            avformat_free_context(m_formatContext);
            m_formatContext = nullptr;
        }
        m_videoStream = nullptr;
    }

    void WriteVideo(WriteTask& task) {
        AVPacket* pkt = task.pkt.get();
        AVPacket* allocatedPkt = nullptr;

        if (!pkt) {
            allocatedPkt = av_packet_alloc();
            if (!allocatedPkt) return;
            if (av_new_packet(allocatedPkt, static_cast<int>(task.data.size())) < 0) {
                av_packet_free(&allocatedPkt);
                return;
            }
            memcpy(allocatedPkt->data, task.data.data(), task.data.size());
            pkt = allocatedPkt;
        }

        pkt->stream_index = m_videoStream->index;

        // Rescale microsecond elapsed time accurately into the muxer's active stream timebase
        int64_t elapsedUs = static_cast<int64_t>(task.timestamp) - static_cast<int64_t>(m_startTimestamp);
        if (elapsedUs < 0) elapsedUs = 0;

        int64_t ptsStream = av_rescale_q_rnd(elapsedUs, AVRational{ 1, 1000000 }, m_videoStream->time_base, AV_ROUND_NEAR_INF);
        if (ptsStream <= m_lastVideoPts) {
            ptsStream = m_lastVideoPts + 1;
        }
        m_lastVideoPts = ptsStream;

        int64_t nextElapsedUs = elapsedUs + static_cast<int64_t>(1000000ULL / m_fps);
        int64_t nextPtsStream = av_rescale_q_rnd(nextElapsedUs, AVRational{ 1, 1000000 }, m_videoStream->time_base, AV_ROUND_NEAR_INF);
        int64_t durationStream = std::max<int64_t>(1, nextPtsStream - ptsStream);

        pkt->pts = ptsStream;
        pkt->dts = ptsStream;
        pkt->duration = durationStream;

        if (task.keyframe) pkt->flags |= AV_PKT_FLAG_KEY;

        const int pktSize = pkt->size;
        int ret = av_interleaved_write_frame(m_formatContext, pkt);
        if (ret >= 0) {
            if (pktSize > 0) m_bytesWritten += static_cast<uint64_t>(pktSize);
            m_framesWritten++;
        }

        if (allocatedPkt) {
            av_packet_free(&allocatedPkt);
        }
    }

    void AppendSamplesToTrack(AudioTrackState& track, const float* samplesL, const float* samplesR, int count, int64_t elapsedUs) {
        if (!track.stream || count <= 0) return;

        if (track.codecCtx) {
            int64_t targetSamplePts = av_rescale_q(elapsedUs, AVRational{ 1, 1000000 }, track.codecCtx->time_base);
            if (track.nextSamplePts < 0) {
                track.nextSamplePts = std::max<int64_t>(0, targetSamplePts);
            } else {
                int64_t buffered = static_cast<int64_t>(track.fifoL.size());
                int64_t expectedPts = track.nextSamplePts + buffered;
                if (std::abs(targetSamplePts - expectedPts) > static_cast<int64_t>(m_outputSampleRate / 10)) {
                    track.nextSamplePts = std::max<int64_t>(track.nextSamplePts, targetSamplePts - buffered);
                }
            }

            track.fifoL.insert(track.fifoL.end(), samplesL, samplesL + count);
            track.fifoR.insert(track.fifoR.end(), samplesR, samplesR + count);

            const int frameSamples = (track.codecCtx->frame_size > 0) ? track.codecCtx->frame_size : 1024;
            while (static_cast<int>(track.fifoL.size()) >= frameSamples) {
                EncodeAndWriteTrackFrame(track, frameSamples);
            }
            return;
        }

        // Interleaved float32 PCM fallback path
        AVPacket* pkt = av_packet_alloc();
        if (!pkt) return;
        const int payloadBytes = count * 2 * static_cast<int>(sizeof(float));
        if (av_new_packet(pkt, payloadBytes) < 0) {
            av_packet_free(&pkt);
            return;
        }

        float* dst = reinterpret_cast<float*>(pkt->data);
        for (int i = 0; i < count; ++i) {
            dst[i * 2 + 0] = samplesL[i];
            dst[i * 2 + 1] = samplesR[i];
        }

        pkt->stream_index = track.stream->index;
        if (track.nextSamplePts < 0) {
            track.nextSamplePts = std::max<int64_t>(0, av_rescale_q(elapsedUs, AVRational{ 1, 1000000 }, AVRational{ 1, static_cast<int>(m_outputSampleRate) }));
        }

        int64_t ptsStream = av_rescale_q(track.nextSamplePts, AVRational{ 1, static_cast<int>(m_outputSampleRate) }, track.stream->time_base);
        track.nextSamplePts += count;
        if (ptsStream <= track.lastPacketPts) {
            ptsStream = track.lastPacketPts + 1;
        }
        track.lastPacketPts = ptsStream;

        pkt->pts = ptsStream;
        pkt->dts = ptsStream;
        pkt->duration = av_rescale_q(count, AVRational{ 1, static_cast<int>(m_outputSampleRate) }, track.stream->time_base);

        const int pktSize = pkt->size;
        if (av_interleaved_write_frame(m_formatContext, pkt) >= 0) {
            if (pktSize > 0) m_bytesWritten += static_cast<uint64_t>(pktSize);
            m_audioPacketsWritten++;
        }
        av_packet_free(&pkt);
    }

    void EncodeAndWriteTrackFrame(AudioTrackState& track, int frameSamples) {
        if (!track.codecCtx || !track.stream) return;

        AVFrame* frame = av_frame_alloc();
        if (!frame) return;

        frame->nb_samples = frameSamples;
        frame->format = track.codecCtx->sample_fmt;
        av_channel_layout_copy(&frame->ch_layout, &track.codecCtx->ch_layout);
        frame->sample_rate = track.codecCtx->sample_rate;

        if (av_frame_get_buffer(frame, 0) < 0) {
            av_frame_free(&frame);
            return;
        }

        memcpy(frame->data[0], track.fifoL.data(), frameSamples * sizeof(float));
        memcpy(frame->data[1], track.fifoR.data(), frameSamples * sizeof(float));

        track.fifoL.erase(track.fifoL.begin(), track.fifoL.begin() + frameSamples);
        track.fifoR.erase(track.fifoR.begin(), track.fifoR.begin() + frameSamples);

        frame->pts = track.nextSamplePts;
        track.nextSamplePts += frameSamples;

        if (avcodec_send_frame(track.codecCtx, frame) >= 0) {
            ReceiveAndWriteTrackPackets(track);
        }
        av_frame_free(&frame);
    }

    void ReceiveAndWriteTrackPackets(AudioTrackState& track) {
        AVPacket* pkt = av_packet_alloc();
        if (!pkt) return;

        while (avcodec_receive_packet(track.codecCtx, pkt) >= 0) {
            pkt->stream_index = track.stream->index;
            av_packet_rescale_ts(pkt, track.codecCtx->time_base, track.stream->time_base);

            if (pkt->pts <= track.lastPacketPts) {
                pkt->pts = track.lastPacketPts + 1;
            }
            pkt->dts = pkt->pts;
            track.lastPacketPts = pkt->pts;

            const int pktSize = pkt->size;
            if (av_interleaved_write_frame(m_formatContext, pkt) >= 0) {
                if (pktSize > 0) m_bytesWritten += static_cast<uint64_t>(pktSize);
                m_audioPacketsWritten++;
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }

    void DrainMasterMixBuffers(int64_t elapsedUs, bool forceFlush) {
        if (m_masterTrackIdx < 0 || m_masterTrackIdx >= static_cast<int>(m_audioTracks.size())) return;
        auto& masterTrack = *m_audioTracks[m_masterTrackIdx];
        const size_t chunk = 1024;
        const size_t maxLagSamples = m_outputSampleRate / 5; // ~200ms max wait if one endpoint stops delivering

        while (true) {
            size_t sysAvail = m_mixSysL.size();
            size_t micAvail = m_mixMicL.size();

            size_t mixCount = 0;
            if (sysAvail >= chunk && micAvail >= chunk) {
                mixCount = chunk;
            } else if (!forceFlush && sysAvail >= maxLagSamples && micAvail < chunk) {
                mixCount = chunk;
            } else if (!forceFlush && micAvail >= maxLagSamples && sysAvail < chunk) {
                mixCount = chunk;
            } else if (forceFlush && (sysAvail > 0 || micAvail > 0)) {
                mixCount = std::max(sysAvail, micAvail);
            } else {
                break;
            }

            std::vector<float> mixedL(mixCount, 0.0f);
            std::vector<float> mixedR(mixCount, 0.0f);

            size_t takeSys = std::min(mixCount, sysAvail);
            size_t takeMic = std::min(mixCount, micAvail);

            for (size_t i = 0; i < mixCount; ++i) {
                float sL = (i < takeSys) ? m_mixSysL[i] : 0.0f;
                float sR = (i < takeSys) ? m_mixSysR[i] : 0.0f;
                float mL = (i < takeMic) ? m_mixMicL[i] : 0.0f;
                float mR = (i < takeMic) ? m_mixMicR[i] : 0.0f;
                mixedL[i] = SoftLimitSample(sL + mL);
                mixedR[i] = SoftLimitSample(sR + mR);
            }

            if (takeSys > 0) {
                m_mixSysL.erase(m_mixSysL.begin(), m_mixSysL.begin() + takeSys);
                m_mixSysR.erase(m_mixSysR.begin(), m_mixSysR.begin() + takeSys);
            }
            if (takeMic > 0) {
                m_mixMicL.erase(m_mixMicL.begin(), m_mixMicL.begin() + takeMic);
                m_mixMicR.erase(m_mixMicR.begin(), m_mixMicR.begin() + takeMic);
            }

            AppendSamplesToTrack(masterTrack, mixedL.data(), mixedR.data(), static_cast<int>(mixCount), elapsedUs);
        }
    }

    void FlushAllAudioTracks() {
        DrainMasterMixBuffers(0, true);

        for (auto& trackPtr : m_audioTracks) {
            if (!trackPtr || !trackPtr->codecCtx || !trackPtr->stream) continue;
            auto& track = *trackPtr;

            if (!track.fifoL.empty()) {
                int remaining = static_cast<int>(track.fifoL.size());
                int frameSize = (track.codecCtx->frame_size > 0) ? track.codecCtx->frame_size : remaining;
                if (remaining < frameSize) {
                    track.fifoL.resize(frameSize, 0.0f);
                    track.fifoR.resize(frameSize, 0.0f);
                }
                if (track.nextSamplePts < 0) track.nextSamplePts = 0;
                EncodeAndWriteTrackFrame(track, frameSize);
            }

            if (avcodec_send_frame(track.codecCtx, nullptr) >= 0) {
                ReceiveAndWriteTrackPackets(track);
            }
        }
    }

    void WriteAudio(WriteTask& task) {
        if (m_audioTracks.empty() || task.data.empty()) return;
        const int sourceId = (task.audioSourceId == 1) ? 1 : 0;
        auto& srcCfg = m_sources[sourceId];

        const int channels = (srcCfg.channels > 0) ? srcCfg.channels : 2;
        const int bytesPerSample = (srcCfg.bitsPerSample > 0) ? (srcCfg.bitsPerSample / 8) : 4;
        const int inputFrameSize = channels * bytesPerSample;
        if (inputFrameSize <= 0) return;

        const int totalSamples = static_cast<int>(task.data.size()) / inputFrameSize;
        if (totalSamples <= 0) return;

        const int64_t packetDurationUs = (static_cast<int64_t>(totalSamples) * 1000000LL) / srcCfg.sampleRate;
        int64_t elapsedUs = static_cast<int64_t>(task.timestamp) - static_cast<int64_t>(m_startTimestamp);

        if (elapsedUs + packetDurationUs <= 0) {
            if (elapsedUs < -10000000LL) {
                spdlog::warn("DiskWriter::WriteAudio dropping pre-start packet (elapsedUs={}, audioTs={}, startTs={})",
                    elapsedUs, task.timestamp, m_startTimestamp);
            }
            return;
        }

        int startSampleOffset = 0;
        if (elapsedUs < 0) {
            startSampleOffset = static_cast<int>(((-elapsedUs) * srcCfg.sampleRate) / 1000000LL);
            if (startSampleOffset >= totalSamples) return;
            elapsedUs = 0;
        }

        const int validSamples = totalSamples - startSampleOffset;
        const uint8_t* rawPtr = task.data.data() + static_cast<size_t>(startSampleOffset) * inputFrameSize;

        // Convert incoming packet into planar float stereo [inL, inR]
        std::vector<float> inL(validSamples);
        std::vector<float> inR(validSamples);

        if (srcCfg.bitsPerSample == 32 && srcCfg.isFloat) {
            const float* src = reinterpret_cast<const float*>(rawPtr);
            for (int i = 0; i < validSamples; ++i) {
                inL[i] = std::clamp(src[i * channels + 0], -1.0f, 1.0f);
                inR[i] = std::clamp(src[i * channels + (channels > 1 ? 1 : 0)], -1.0f, 1.0f);
            }
        } else if (srcCfg.bitsPerSample == 16) {
            const int16_t* src = reinterpret_cast<const int16_t*>(rawPtr);
            for (int i = 0; i < validSamples; ++i) {
                inL[i] = src[i * channels + 0] * (1.0f / 32768.0f);
                inR[i] = src[i * channels + (channels > 1 ? 1 : 0)] * (1.0f / 32768.0f);
            }
        } else if (srcCfg.bitsPerSample == 24) {
            for (int i = 0; i < validSamples; ++i) {
                const uint8_t* pL = rawPtr + (i * channels + 0) * 3;
                int32_t vL = (static_cast<int32_t>(static_cast<int8_t>(pL[2])) << 16) | (static_cast<int32_t>(pL[1]) << 8) | pL[0];
                const uint8_t* pR = rawPtr + (i * channels + (channels > 1 ? 1 : 0)) * 3;
                int32_t vR = (static_cast<int32_t>(static_cast<int8_t>(pR[2])) << 16) | (static_cast<int32_t>(pR[1]) << 8) | pR[0];
                inL[i] = vL * (1.0f / 8388608.0f);
                inR[i] = vR * (1.0f / 8388608.0f);
            }
        } else {
            const int32_t* src = reinterpret_cast<const int32_t*>(rawPtr);
            for (int i = 0; i < validSamples; ++i) {
                inL[i] = static_cast<float>(src[i * channels + 0] * (1.0 / 2147483648.0));
                inR[i] = static_cast<float>(src[i * channels + (channels > 1 ? 1 : 0)] * (1.0 / 2147483648.0));
            }
        }

        // Resample to locked output sample rate (48,000 Hz) if input source rate differs
        const float* outPtrL = inL.data();
        const float* outPtrR = inR.data();
        int outSamples = validSamples;
        std::vector<float> resampledL;
        std::vector<float> resampledR;

        if (srcCfg.swrCtx && srcCfg.sampleRate != m_outputSampleRate) {
            int maxDstSamples = static_cast<int>(av_rescale_rnd(
                swr_get_delay(srcCfg.swrCtx, srcCfg.sampleRate) + validSamples,
                m_outputSampleRate, srcCfg.sampleRate, AV_ROUND_UP)) + 16;
            resampledL.resize(maxDstSamples);
            resampledR.resize(maxDstSamples);
            uint8_t* dstPlanes[2] = {
                reinterpret_cast<uint8_t*>(resampledL.data()),
                reinterpret_cast<uint8_t*>(resampledR.data())
            };
            const uint8_t* srcPlanes[2] = {
                reinterpret_cast<const uint8_t*>(inL.data()),
                reinterpret_cast<const uint8_t*>(inR.data())
            };
            int converted = swr_convert(srcCfg.swrCtx, dstPlanes, maxDstSamples, srcPlanes, validSamples);
            if (converted <= 0) return;
            outSamples = converted;
            outPtrL = resampledL.data();
            outPtrR = resampledR.data();
        }

        // Route to isolated System / Microphone tracks
        if (sourceId == 0 && m_systemTrackIdx >= 0 && m_systemTrackIdx < static_cast<int>(m_audioTracks.size())) {
            AppendSamplesToTrack(*m_audioTracks[m_systemTrackIdx], outPtrL, outPtrR, outSamples, elapsedUs);
        }
        if (sourceId == 1 && m_micTrackIdx >= 0 && m_micTrackIdx < static_cast<int>(m_audioTracks.size())) {
            AppendSamplesToTrack(*m_audioTracks[m_micTrackIdx], outPtrL, outPtrR, outSamples, elapsedUs);
        }

        // Route to sample-aligned Master Mix track when both System + Mic are active
        if (m_masterTrackIdx >= 0 && m_masterTrackIdx < static_cast<int>(m_audioTracks.size())) {
            if (sourceId == 0) {
                m_mixSysL.insert(m_mixSysL.end(), outPtrL, outPtrL + outSamples);
                m_mixSysR.insert(m_mixSysR.end(), outPtrR, outPtrR + outSamples);
            } else {
                m_mixMicL.insert(m_mixMicL.end(), outPtrL, outPtrL + outSamples);
                m_mixMicR.insert(m_mixMicR.end(), outPtrR, outPtrR + outSamples);
            }
            DrainMasterMixBuffers(elapsedUs, false);
        }
    }

    AVFormatContext* m_formatContext;
    AVStream* m_videoStream;
    std::vector<std::unique_ptr<AudioTrackState>> m_audioTracks;
    std::array<AudioSourceConfig, 2> m_sources;

    RecordingSettings m_settings;
    std::filesystem::path m_outputPath;
    std::string m_remuxedMp4Path;
    std::atomic<bool> m_running;
    std::thread m_writerThread;
    std::queue<WriteTask> m_taskQueue;
    mutable std::mutex m_queueMutex;
    mutable std::mutex m_headerMutex;
    std::condition_variable m_taskAvailable;
    std::atomic<bool> m_headerWritten;

    uint64_t m_startTimestamp;
    uint64_t m_lastVideoTimestamp;
    int64_t m_lastVideoPts;
    uint32_t m_fps;
    bool m_firstVideoReceived;
    uint32_t m_outputSampleRate;

    bool m_hasSystemSource;
    bool m_hasMicSource;
    int m_masterTrackIdx;
    int m_systemTrackIdx;
    int m_micTrackIdx;

    std::vector<float> m_mixSysL;
    std::vector<float> m_mixSysR;
    std::vector<float> m_mixMicL;
    std::vector<float> m_mixMicR;
    std::queue<WriteTask> m_pendingAudio;

    std::atomic<uint64_t> m_bytesWritten;
    std::atomic<uint64_t> m_framesWritten;
    std::atomic<uint64_t> m_audioPacketsWritten;
};
