#include "audio_encoder.h"

// FFMpeg includes
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/error.h>
}

// NOTE: When creating a plugin for release, please generate a new Codec UUID in order to prevent conflicts with other third-party plugins.
const uint8_t AudioEncoder::s_UUID[] = { 0x6a, 0x88, 0xe8, 0x41, 0xd8, 0xe4, 0x41, 0x4b, 0x87, 0x9e, 0xa4, 0x80, 0xfc, 0x90, 0xda, 0xb5 };

class UIAudioSettingsController
{
public:
    UIAudioSettingsController()
    {
        InitDefaults();
    }

    ~UIAudioSettingsController()
    {
    }

    void Load(IPropertyProvider* p_pValues)
    {
        p_pValues->GetINT32("aud_enc_bitrate", m_BitRate);
    }

    StatusCode Render(HostListRef* p_pSettingsList)
    {
        HostUIConfigEntryRef item("aud_enc_bitrate");
        item.MakeSlider("Bit Rate", "kbps", m_BitRate, 128, 512, 128, 128);

        item.SetTriggersUpdate(true);
        if (!item.IsSuccess() || !p_pSettingsList->Append(&item))
        {
            g_Log(logLevelError, "Audio Plugin :: Failed to populate bitrate slider UI entry");
            return errFail;
        }

        return errNone;
    }

    int32_t GetBitRate() const
    {
        return m_BitRate;
    }

private:
    void InitDefaults()
    {
        m_BitRate = 128;
    }

private:
    int32_t m_BitRate;
};

// --- FFMpeg fields for AudioEncoder ---
struct AudioEncoderFFmpegContext {
    AVCodecContext* codecCtx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    int frame_size = 0;
    int64_t pts = 0;
};

StatusCode AudioEncoder::s_RegisterCodecs(HostListRef* p_pList)
{
    // add audio encoder
    HostPropertyCollectionRef codecInfo;
    if (!codecInfo.IsValid())
    {
        return errAlloc;
    }

    codecInfo.SetProperty(pIOPropUUID, propTypeUInt8, AudioEncoder::s_UUID, 16);

    const char* pCodecName = "AAC (FFMpeg Plugin)";
    codecInfo.SetProperty(pIOPropName, propTypeString, pCodecName, strlen(pCodecName));

    uint32_t val = 'aac ';
    codecInfo.SetProperty(pIOPropFourCC, propTypeUInt32, &val, 1);

    val = mediaAudio;
    codecInfo.SetProperty(pIOPropMediaType, propTypeUInt32, &val, 1);

    val = dirEncode;
    codecInfo.SetProperty(pIOPropCodecDirection, propTypeUInt32, &val, 1);

    // if need ieeefloat, set pIOPropIsFloat to 1 with bitdepth 32, supports only single bitdepth option of 32
    std::vector<uint32_t> bitDepths({16, 24});
    codecInfo.SetProperty(pIOPropBitDepth, propTypeUInt32, bitDepths.data(), bitDepths.size());
    codecInfo.SetProperty(pIOPropBitsPerSample, propTypeUInt32, &val, 1);

    // supported sampling rates, or empty
    std::vector<uint32_t> samplingRates({44100, 48000});
    codecInfo.SetProperty(pIOPropSamplingRate, propTypeUInt32, samplingRates.data(), samplingRates.size());

    std::vector<std::string> containerVec;

    containerVec.push_back("mp4");
    containerVec.push_back("mov");
    containerVec.push_back("mkv");
    std::string valStrings;
    for (size_t i = 0; i < containerVec.size(); ++i)
    {
        valStrings.append(containerVec[i]);
        if (i < (containerVec.size() - 1))
        {
            valStrings.append(1, '\0');
        }
    }

    codecInfo.SetProperty(pIOPropContainerList, propTypeString, valStrings.c_str(), valStrings.size());

    if (!p_pList->Append(&codecInfo))
    {
        return errFail;
    }

    return errNone;
}

StatusCode AudioEncoder::s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList)
{
    UIAudioSettingsController settings;
    settings.Load(p_pValues);

    return settings.Render(p_pSettingsList);
}

AudioEncoder::AudioEncoder()
{
    m_ffmpegCtx = nullptr;
}

AudioEncoder::~AudioEncoder()
{
    if (m_ffmpegCtx) {
        if (m_ffmpegCtx->frame) av_frame_free(&m_ffmpegCtx->frame);
        if (m_ffmpegCtx->pkt) av_packet_free(&m_ffmpegCtx->pkt);
        if (m_ffmpegCtx->codecCtx) avcodec_free_context(&m_ffmpegCtx->codecCtx);
        m_ffmpegCtx.reset();
    }
}

StatusCode AudioEncoder::DoInit(HostPropertyCollectionRef* p_pProps)
{
    // NOTE: Resolve calls DoInit() BEFORE DoOpen(). The actual FFmpeg encoder is
    // created lazily in DoOpen() (see InitEncoder), because that is the first
    // point where the user's codec settings (bit rate) are guaranteed available.
    // Here we only cache the media format coming from the host.
    uint32_t outputBitDepth = 0;
    p_pProps->GetUINT32(pIOPropBitDepth, outputBitDepth);
    if (outputBitDepth != 16 && outputBitDepth != 24) {
        g_Log(logLevelError, "AAC Audio Plugin :: Only 16-bit or 24-bit PCM is supported, got %d", outputBitDepth);
        return errFail;
    }
    m_outputBitDepth_ = outputBitDepth;

    uint8_t isFloat = 0;
    p_pProps->GetUINT8(pIOPropIsFloat, isFloat);
    p_pProps->GetUINT32(pIOPropSamplingRate, m_samplingRate);
    p_pProps->GetUINT32(pIOPropNumChannels, m_numChannels);
    uint32_t trackIdx = 0xFFFFFFFF;
    p_pProps->GetUINT32(pIOPropTrackIdx, trackIdx);

    // The encoder settings may already be present in the init property bag; read
    // them here as well so the chosen bit rate is honoured even if DoOpen does
    // not receive them. DoOpen will refresh this from the authoritative buffer.
    UIAudioSettingsController settings;
    settings.Load(p_pProps);
    if (settings.GetBitRate() > 0) {
        m_bitRate = settings.GetBitRate() * 1000;
    }

    g_Log(logLevelWarn, "AAC Audio Plugin :: Init Bit Depth: %d, isFloat: %d, Sampling Rate: %d, Num Channels: %d, Track Index: %d, Bit Rate: %d", m_outputBitDepth_, isFloat, m_samplingRate, m_numChannels, trackIdx, m_bitRate);

    return errNone;
}

StatusCode AudioEncoder::InitEncoder()
{
    if (m_ffmpegCtx && m_ffmpegCtx->codecCtx) {
        return errNone; // already initialised
    }
    if (m_outputBitDepth_ != 16 && m_outputBitDepth_ != 24) {
        g_Log(logLevelError, "AAC Audio Plugin :: Only 16-bit or 24-bit PCM is supported, got %d", m_outputBitDepth_);
        return errFail;
    }
    if (m_samplingRate == 0 || m_numChannels == 0) {
        g_Log(logLevelError, "AAC Audio Plugin :: Invalid format (sampleRate=%u, channels=%u)", m_samplingRate, m_numChannels);
        return errFail;
    }

    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec) {
        g_Log(logLevelError, "AAC encoder not found");
        return errFail;
    }
    m_ffmpegCtx.reset(new AudioEncoderFFmpegContext());
    m_ffmpegCtx->codecCtx = avcodec_alloc_context3(codec);
    if (!m_ffmpegCtx->codecCtx) {
        g_Log(logLevelError, "Could not allocate AVCodecContext");
        return errFail;
    }
    m_ffmpegCtx->codecCtx->bit_rate = m_bitRate;
    m_ffmpegCtx->codecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP; // AAC prefers planar float
    m_ffmpegCtx->codecCtx->sample_rate = m_samplingRate;
    av_channel_layout_default(&m_ffmpegCtx->codecCtx->ch_layout, m_numChannels);
    m_ffmpegCtx->codecCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    // Ask the encoder to emit the AudioSpecificConfig out-of-band (extradata)
    // instead of inline, which is what MP4/MOV need for the esds box.
    m_ffmpegCtx->codecCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(m_ffmpegCtx->codecCtx, codec, nullptr) < 0) {
        g_Log(logLevelError, "Could not open AAC encoder");
        return errFail;
    }

    // Capture the AudioSpecificConfig so DoOpen can publish it as the magic
    // cookie (esds). Without it the MP4 reports profile=-1 / mp4a.40.0 and
    // browsers play it silently.
    if (m_ffmpegCtx->codecCtx->extradata && m_ffmpegCtx->codecCtx->extradata_size > 0) {
        m_magicCookie.assign(m_ffmpegCtx->codecCtx->extradata,
                             m_ffmpegCtx->codecCtx->extradata + m_ffmpegCtx->codecCtx->extradata_size);
    } else {
        g_Log(logLevelError, "AAC Audio Plugin :: Encoder produced no extradata (AudioSpecificConfig)");
    }

    m_ffmpegCtx->pkt = av_packet_alloc();
    if (!m_ffmpegCtx->pkt) {
        g_Log(logLevelError, "AAC Audio Plugin :: av_packet_alloc failed");
        return errFail;
    }
    m_ffmpegCtx->frame_size = m_ffmpegCtx->codecCtx->frame_size;
    m_ffmpegCtx->pts = 0;

    if (m_ffmpegCtx->frame_size <= 0) {
        g_Log(logLevelError, "AAC Audio Plugin :: Encoder reported invalid frame_size %d", m_ffmpegCtx->frame_size);
        return errFail;
    }

    g_Log(logLevelWarn, "AAC Audio Plugin :: Encoder opened. Bit Rate: %d, Sampling Rate: %u, Num Channels: %u, ASC bytes: %zu", m_bitRate, m_samplingRate, m_numChannels, m_magicCookie.size());

    // --- RINGBUFFER INIT ---
    m_channels = m_numChannels;
    m_frameSize = m_ffmpegCtx->frame_size;
    m_pcmRingBuffer.clear();
    m_pcmRingBuffer.resize(m_channels);
    for (size_t ch = 0; ch < m_channels; ++ch) {
        m_pcmRingBuffer[ch].resize(m_frameSize, 0.0f);
    }
    m_ringBufferFill = 0;

    return errNone;
}

void AudioEncoder::DoFlush()
{
    // Flush FFMpeg encoder
    if (m_ffmpegCtx && m_ffmpegCtx->codecCtx) {
        avcodec_flush_buffers(m_ffmpegCtx->codecCtx);
    }
    g_Log(logLevelWarn, "AAC Audio Plugin :: Flush");
}

StatusCode AudioEncoder::DoOpen(HostBufferRef* p_pBuff)
{
    m_pSettings.reset(new UIAudioSettingsController());
    m_pSettings->Load(p_pBuff);

    // The settings buffer is the authoritative source for the user-selected bit
    // rate. Apply it (this is what makes the UI slider actually take effect).
    if (m_pSettings->GetBitRate() > 0)
    {
        m_bitRate = m_pSettings->GetBitRate() * 1000;

        // bitrate info hint for Resolve (pIOPropBitRate is uint64 bits/sec)
        const uint64_t bitRate = static_cast<uint64_t>(m_bitRate);
        StatusCode sts = p_pBuff->SetProperty(pIOPropBitRate, propTypeUInt64, &bitRate, 1);
        if (sts != errNone)
        {
            return sts;
        }
    }

    // Refresh the media format from the buffer, falling back to the values
    // cached in DoInit if the buffer does not carry them.
    uint32_t v = 0;
    if (p_pBuff->GetUINT32(pIOPropBitDepth, v) && (v == 16 || v == 24)) m_outputBitDepth_ = v;
    v = 0;
    if (p_pBuff->GetUINT32(pIOPropSamplingRate, v) && v != 0) m_samplingRate = v;
    v = 0;
    if (p_pBuff->GetUINT32(pIOPropNumChannels, v) && v != 0) m_numChannels = v;

    uint8_t isFloat = 0;
    p_pBuff->GetUINT8(pIOPropIsFloat, isFloat);
    uint32_t trackIdx = 0xFFFFFFFF;
    p_pBuff->GetUINT32(pIOPropTrackIdx, trackIdx);
    g_Log(logLevelWarn, "AAC Audio Plugin :: DoOpen params: bitDepth=%u, isFloat=%u, samplingRate=%u, numChannels=%u, trackIdx=%u, bitrate(kbps)=%d", m_outputBitDepth_, isFloat, m_samplingRate, m_numChannels, trackIdx, m_pSettings->GetBitRate());

    // Now that both the media format and the user settings are known, create the
    // encoder. This produces the AudioSpecificConfig we need below.
    StatusCode sts = InitEncoder();
    if (sts != errNone)
    {
        return sts;
    }

    // Publish the AAC AudioSpecificConfig as the container magic cookie so the
    // muxer writes a proper esds box (mp4a.40.2 / AAC-LC). Without this the MP4
    // shows profile=-1 / mp4a.40.0 and browsers decode it as silence.
    if (!m_magicCookie.empty())
    {
        p_pBuff->SetProperty(pIOPropMagicCookie, propTypeUInt8, m_magicCookie.data(), m_magicCookie.size());
        const uint32_t fourCC = 'esds';
        p_pBuff->SetProperty(pIOPropMagicCookieType, propTypeUInt32, &fourCC, 1);
    }

    return errNone;
}

StatusCode AudioEncoder::DoProcess(HostBufferRef* p_pBuff)
{
    if (!m_ffmpegCtx || !m_ffmpegCtx->codecCtx) {
        return errFail;
    }

    // p_pBuff == NULL signals end-of-stream: encode any buffered tail samples,
    // then flush the encoder's internal delay.
    if (p_pBuff == NULL) {
        if (m_ringBufferFill > 0) {
            PadAndFlushRingBuffer();
            const StatusCode sts = EncodeRingBufferFrame();
            ResetRingBuffer();
            if (sts != errNone) {
                return sts;
            }
        }
        const int ret = avcodec_send_frame(m_ffmpegCtx->codecCtx, nullptr);
        if (ret < 0 && ret != AVERROR_EOF) {
            g_Log(logLevelError, "AAC Audio Plugin :: flush send_frame failed (%d)", ret);
            return errFail;
        }
        return DrainEncoder();
    }

    uint32_t inputBitDepth = 0;
    if (!p_pBuff->GetUINT32(pIOPropBitDepth, inputBitDepth) ||
        (inputBitDepth != 16 && inputBitDepth != 24)) {
        inputBitDepth = m_outputBitDepth_;
    }
    const int numChannels = static_cast<int>(m_channels);
    const int frame_size = static_cast<int>(m_frameSize);

    char* pBuf = NULL;
    size_t bufSize = 0;
    if (!p_pBuff->LockBuffer(&pBuf, &bufSize) || bufSize == 0) {
        return errNone;
    }

    const int bytesPerSample = (inputBitDepth == 16) ? 2 : 3;
    const int totalSamples = static_cast<int>(bufSize / (numChannels * bytesPerSample));
    std::vector<std::vector<float>> planarPCM(numChannels, std::vector<float>(totalSamples, 0.0f));
    if (inputBitDepth == 16) {
        const int16_t* src = reinterpret_cast<const int16_t*>(pBuf);
        for (int i = 0; i < totalSamples; ++i) {
            for (int ch = 0; ch < numChannels; ++ch) {
                planarPCM[ch][i] = src[i * numChannels + ch] / 32768.0f;
            }
        }
    } else { // 24-bit packed, little-endian signed
        const unsigned char* src = reinterpret_cast<const unsigned char*>(pBuf);
        for (int i = 0; i < totalSamples; ++i) {
            for (int ch = 0; ch < numChannels; ++ch) {
                const int idx = (i * numChannels + ch) * 3;
                int32_t sample = (src[idx + 2] << 24) | (src[idx + 1] << 16) | (src[idx] << 8);
                sample >>= 8; // sign-extend the 24-bit value
                planarPCM[ch][i] = sample / 8388608.0f;
            }
        }
    }

    StatusCode sts = errNone;
    int sampleIdx = 0;
    while (sampleIdx < totalSamples) {
        const int chunk = std::min(static_cast<int>(frame_size - m_ringBufferFill), totalSamples - sampleIdx);
        std::vector<const float*> chunkPtrs(numChannels);
        for (int ch = 0; ch < numChannels; ++ch) {
            chunkPtrs[ch] = &planarPCM[ch][sampleIdx];
        }
        AddPCMToRingBuffer(chunkPtrs.data(), chunk);
        if (IsRingBufferFull()) {
            sts = EncodeRingBufferFrame();
            ResetRingBuffer();
            if (sts != errNone) {
                break;
            }
        }
        sampleIdx += chunk;
    }

    p_pBuff->UnlockBuffer();
    return sts;
}

// Encodes exactly one frame worth of samples currently held in the ring buffer
// and forwards the resulting packets to the host.
StatusCode AudioEncoder::EncodeRingBufferFrame()
{
    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        g_Log(logLevelError, "AAC Audio Plugin :: av_frame_alloc failed");
        return errFail;
    }
    frame->format = m_ffmpegCtx->codecCtx->sample_fmt;
    frame->nb_samples = static_cast<int>(m_frameSize);
    av_channel_layout_copy(&frame->ch_layout, &m_ffmpegCtx->codecCtx->ch_layout);
    if (av_frame_get_buffer(frame, 0) < 0) {
        g_Log(logLevelError, "AAC Audio Plugin :: av_frame_get_buffer failed");
        av_frame_free(&frame);
        return errFail;
    }

    GetFrameFromRingBuffer(reinterpret_cast<float**>(frame->extended_data), m_frameSize);
    frame->pts = m_ffmpegCtx->pts;
    m_ffmpegCtx->pts += m_frameSize;

    const int ret = avcodec_send_frame(m_ffmpegCtx->codecCtx, frame);
    av_frame_free(&frame);
    if (ret < 0) {
        g_Log(logLevelError, "AAC Audio Plugin :: avcodec_send_frame failed (%d)", ret);
        return errFail;
    }

    return DrainEncoder();
}

// Pulls every packet currently available from the encoder and forwards each to
// the host.
StatusCode AudioEncoder::DrainEncoder()
{
    for (;;) {
        const int ret = avcodec_receive_packet(m_ffmpegCtx->codecCtx, m_ffmpegCtx->pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return errNone;
        }
        if (ret < 0) {
            g_Log(logLevelError, "AAC Audio Plugin :: avcodec_receive_packet failed (%d)", ret);
            return errFail;
        }
        EmitPacket();
        av_packet_unref(m_ffmpegCtx->pkt);
    }
}

// Copies the current encoder packet into a host buffer and hands it to the
// container, tagging it with the metadata the muxer needs.
void AudioEncoder::EmitPacket()
{
    const AVPacket* pkt = m_ffmpegCtx->pkt;
    HostBufferRef outBuf;
    if (!outBuf.Resize(pkt->size)) {
        g_Log(logLevelError, "AAC Audio Plugin :: failed to allocate output buffer (%d bytes)", pkt->size);
        return;
    }
    char* outData = nullptr;
    size_t outSize = 0;
    if (!outBuf.LockBuffer(&outData, &outSize) || outSize < static_cast<size_t>(pkt->size)) {
        return;
    }
    memcpy(outData, pkt->data, pkt->size);
    outBuf.UnlockBuffer();

    outBuf.SetProperty(pIOPropBitDepth, propTypeUInt32, &m_outputBitDepth_, 1);
    const uint32_t sampleRate = m_ffmpegCtx->codecCtx->sample_rate;
    outBuf.SetProperty(pIOPropSamplingRate, propTypeUInt32, &sampleRate, 1);
    const uint32_t numChannels = m_ffmpegCtx->codecCtx->ch_layout.nb_channels;
    outBuf.SetProperty(pIOPropNumChannels, propTypeUInt32, &numChannels, 1);
    // Every AAC frame is independently decodable, so it is a sync sample. The
    // native encoder sets AV_PKT_FLAG_KEY on every packet; mirror that so the
    // muxer marks audio sync samples correctly (matters for seeking).
    const uint8_t isKey = (pkt->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
    outBuf.SetProperty(pIOPropIsKeyFrame, propTypeUInt8, &isKey, 1);
    const int64_t pkt_pts = pkt->pts;
    outBuf.SetProperty(pIOPropPTS, propTypeInt64, &pkt_pts, 1);
    const int64_t pkt_dur = pkt->duration;
    outBuf.SetProperty(pIOPropDuration, propTypeInt64, &pkt_dur, 1);
    IPluginCodecRef::DoProcess(&outBuf);
}

// --- RINGBUFFER HELPERS ---
void AudioEncoder::AddPCMToRingBuffer(const float** planarPCM, size_t samples) {
    for (size_t i = 0; i < samples; ++i) {
        for (size_t ch = 0; ch < m_channels; ++ch) {
            if (m_ringBufferFill < m_frameSize)
                m_pcmRingBuffer[ch][m_ringBufferFill] = planarPCM[ch][i];
        }
        m_ringBufferFill++;
    }
}

bool AudioEncoder::IsRingBufferFull() const {
    return m_ringBufferFill >= m_frameSize;
}

void AudioEncoder::GetFrameFromRingBuffer(float** out, size_t samples) {
    for (size_t ch = 0; ch < m_channels; ++ch) {
        memcpy(out[ch], m_pcmRingBuffer[ch].data(), samples * sizeof(float));
    }
}

void AudioEncoder::PadAndFlushRingBuffer() {
    if (m_ringBufferFill == 0) return;
    for (size_t ch = 0; ch < m_channels; ++ch) {
        for (size_t i = m_ringBufferFill; i < m_frameSize; ++i) {
            m_pcmRingBuffer[ch][i] = 0.0f;
        }
    }
}

void AudioEncoder::ResetRingBuffer() {
    m_ringBufferFill = 0;
    for (size_t ch = 0; ch < m_channels; ++ch) {
        std::fill(m_pcmRingBuffer[ch].begin(), m_pcmRingBuffer[ch].end(), 0.0f);
    }
}
