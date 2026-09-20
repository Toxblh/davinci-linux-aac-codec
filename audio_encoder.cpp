#include "audio_encoder.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// FFMpeg includes
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
}

#if LIBAVCODEC_VERSION_MAJOR < 59
#error "FFmpeg 5.1 or newer is required (the AVChannelLayout API is used)."
#endif

// DaVinci Resolve ships its own, stripped down FFmpeg in /opt/resolve/libs:
// libavcodec.so.60 and libavutil.so.58 (FFmpeg 6.x), and those libraries have
// no AAC encoder in them. They are loaded by the Resolve executable itself
// before any plugin, so a plugin built against FFmpeg 6.x ends up using
// Resolve's copy - avcodec_find_encoder(AV_CODEC_ID_AAC) then returns NULL and
// the export silently comes out with no audio. Building against any other
// FFmpeg major version keeps the SONAMEs distinct and avoids the collision.
#if !defined(DVAAC_ALLOW_FFMPEG6)
  #if (LIBAVCODEC_VERSION_MAJOR == 60) || (LIBAVUTIL_VERSION_MAJOR == 58)
  #error "Refusing to build against FFmpeg 6.x: Resolve bundles its own stripped libavcodec.so.60/libavutil.so.58 without an AAC encoder, and the plugin would load those instead of yours. Install FFmpeg 7 or newer (or 5.1.x) development packages, or build with -DDVAAC_ALLOW_FFMPEG6 if you know your setup avoids the clash."
  #endif
#endif

#ifndef AV_PROFILE_AAC_LOW
#define AV_PROFILE_AAC_LOW FF_PROFILE_AAC_LOW
#endif

// NOTE: When creating a plugin for release, please generate a new Codec UUID in order to prevent conflicts with other third-party plugins.
const uint8_t AudioEncoder::s_UUID[] = { 0x6a, 0x88, 0xe8, 0x41, 0xd8, 0xe4, 0x41, 0x4b, 0x87, 0x9e, 0xa4, 0x80, 0xfc, 0x90, 0xda, 0xb5 };

namespace {

const uint32_t kMagicCookieTypeESDS = 0x65736473; // 'esds'

std::string FFErrStr(int p_Err)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
    av_strerror(p_Err, buf, sizeof(buf));

    return std::string(buf);
}

const char* EnvOr(const char* p_pName, const char* p_pDefault)
{
    const char* pVal = getenv(p_pName);

    return ((pVal != NULL) && (pVal[0] != '\0')) ? pVal : p_pDefault;
}

std::string HexString(const uint8_t* p_pData, size_t p_Size)
{
    std::string out;
    char buf[8];
    for (size_t i = 0; i < p_Size; ++i)
    {
        snprintf(buf, sizeof(buf), "%s%02x", i ? " " : "", p_pData[i]);
        out += buf;
    }

    return out;
}

// Which library did we actually end up bound to? When Resolve's own stripped
// FFmpeg wins the symbol lookup this is the only way to tell from a log.
void LogFFmpegIdentity()
{
    static bool s_Logged = false;
    if (s_Logged)
    {
        return;
    }
    s_Logged = true;

    const unsigned int ver = avcodec_version();
    const char* pPath = "<unknown>";
    Dl_info info;
    if ((dladdr(reinterpret_cast<const void*>(&avcodec_version), &info) != 0) && (info.dli_fname != NULL))
    {
        pPath = info.dli_fname;
    }

    g_Log(logLevelInfo, "AAC Plugin :: libavcodec %u.%u.%u in use (built against %d.%d.%d), loaded from %s",
          (ver >> 16) & 0xFF, (ver >> 8) & 0xFF, ver & 0xFF,
          LIBAVCODEC_VERSION_MAJOR, LIBAVCODEC_VERSION_MINOR, LIBAVCODEC_VERSION_MICRO, pPath);
}

// Optional debug dump of the elementary stream, enabled with DVAAC_DUMP=/path/prefix.
class StreamDump
{
public:
    void Open(const char* p_pSuffix)
    {
        const char* pPrefix = EnvOr("DVAAC_DUMP", "");
        if (pPrefix[0] == '\0')
        {
            return;
        }

        Close();
        const std::string path = std::string(pPrefix) + p_pSuffix;
        m_pFile = fopen(path.c_str(), "wb");
        g_Log(logLevelWarn, "AAC Plugin :: DVAAC_DUMP writing %s (%s)", path.c_str(), (m_pFile != NULL) ? "ok" : "failed");
    }

    void Write(const void* p_pData, size_t p_Size)
    {
        if ((m_pFile != NULL) && (p_Size > 0))
        {
            fwrite(p_pData, 1, p_Size, m_pFile);
        }
    }

    void Close()
    {
        if (m_pFile != NULL)
        {
            fclose(m_pFile);
            m_pFile = NULL;
        }
    }

    ~StreamDump()
    {
        Close();
    }

    bool IsOpen() const
    {
        return (m_pFile != NULL);
    }

private:
    FILE* m_pFile = NULL;
};

} // namespace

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
        item.MakeSlider("Bit Rate", "kbps", m_BitRate, 64, 512, 128, 32);

        item.SetTriggersUpdate(true);
        if (!item.IsSuccess() || !p_pSettingsList->Append(&item))
        {
            g_Log(logLevelError, "AAC Plugin :: Failed to populate bitrate slider UI entry");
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
struct AudioEncoderFFmpegContext
{
    AVCodecContext* codecCtx = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    int frame_size = 0;
    int initial_padding = 0;
    bool adts = false;      // emit packets with ADTS headers
    uint8_t adtsHeader[7] = { 0 };
    StreamDump dump;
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

    // PCM formats we accept from Resolve. (If ieeefloat is ever needed, set
    // pIOPropIsFloat to 1 with a single bit depth of 32.)
    std::vector<uint32_t> bitDepths({16, 24});
    codecInfo.SetProperty(pIOPropBitDepth, propTypeUInt32, bitDepths.data(), bitDepths.size());

    // Bits per sample of the *stream entry*, not the codec direction enum that
    // used to be left in this variable by accident.
    val = 16;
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
}

AudioEncoder::~AudioEncoder()
{
    CloseEncoder();
}

void AudioEncoder::CloseEncoder()
{
    if (!m_pCtx)
    {
        return;
    }

    if (m_pCtx->frame != nullptr)
    {
        av_frame_free(&m_pCtx->frame);
    }
    if (m_pCtx->pkt != nullptr)
    {
        av_packet_free(&m_pCtx->pkt);
    }
    if (m_pCtx->codecCtx != nullptr)
    {
        avcodec_free_context(&m_pCtx->codecCtx);
    }
    m_pCtx->dump.Close();
    m_pCtx.reset();

    m_FrameFill = 0;
    m_IsFinished = false;
}

void AudioEncoder::LoadStreamProps(IPropertyProvider* p_pProps)
{
    if (p_pProps == NULL)
    {
        return;
    }

    uint32_t val = 0;
    if (p_pProps->GetUINT32(pIOPropBitDepth, val) && (val != 0))
    {
        m_InputBitDepth = val;
    }

    val = 0;
    if (p_pProps->GetUINT32(pIOPropSamplingRate, val) && (val != 0))
    {
        m_SamplingRate = val;
    }

    val = 0;
    if (p_pProps->GetUINT32(pIOPropNumChannels, val) && (val != 0))
    {
        m_NumChannels = val;
    }
}

StatusCode AudioEncoder::OpenEncoder()
{
    LogFFmpegIdentity();

    CloseEncoder();

    if ((m_SamplingRate == 0) || (m_NumChannels == 0))
    {
        g_Log(logLevelError, "AAC Plugin :: cannot open the encoder, the host did not provide a sampling rate (%u) / channel count (%u)",
              m_SamplingRate, m_NumChannels);
        return errNoParam;
    }

    const AVCodec* pCodec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (pCodec == NULL)
    {
        // Almost always means the plugin got bound to Resolve's own stripped
        // libavcodec instead of the system one - see the SONAME note at the top.
        g_Log(logLevelError, "AAC Plugin :: no AAC encoder in the loaded libavcodec. "
                             "The plugin is most likely using Resolve's own stripped FFmpeg from /opt/resolve/libs "
                             "instead of the system one. Rebuild the plugin against an FFmpeg major version other than 6.x.");
        return errFail;
    }

    m_pCtx.reset(new AudioEncoderFFmpegContext());

    m_pCtx->codecCtx = avcodec_alloc_context3(pCodec);
    if (m_pCtx->codecCtx == nullptr)
    {
        g_Log(logLevelError, "AAC Plugin :: could not allocate AVCodecContext");
        CloseEncoder();
        return errAlloc;
    }

    AVCodecContext* pCtx = m_pCtx->codecCtx;
    pCtx->bit_rate = static_cast<int64_t>(m_BitRateKbps) * 1000;
    pCtx->sample_fmt = AV_SAMPLE_FMT_FLTP; // the native AAC encoder only takes planar float
    pCtx->sample_rate = static_cast<int>(m_SamplingRate);
    pCtx->time_base.num = 1;
    pCtx->time_base.den = static_cast<int>(m_SamplingRate);
    pCtx->profile = AV_PROFILE_AAC_LOW; // AAC-LC, the only profile players can be relied on to decode
    av_channel_layout_default(&pCtx->ch_layout, static_cast<int>(m_NumChannels));

    // The stream goes into MP4/MOV/MKV, so the decoder config belongs in the
    // container (extradata) and not in-band.
    pCtx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    // Keeps the encoder from putting its version string into a fill element in
    // the very first packet, which makes the start of the stream plain AAC
    // frames and the whole export reproducible. DVAAC_BITEXACT=0 turns it off.
    if (atoi(EnvOr("DVAAC_BITEXACT", "1")) != 0)
    {
        pCtx->flags |= AV_CODEC_FLAG_BITEXACT;
    }

    // Escape hatch for encoder tuning without a rebuild: DVAAC_OPTS="aac_pns=0,aac_is=0"
    const std::string opts = EnvOr("DVAAC_OPTS", "");
    size_t pos = 0;
    while (pos < opts.size())
    {
        const size_t end = std::min(opts.find(',', pos), opts.size());
        const std::string entry = opts.substr(pos, end - pos);
        const size_t eq = entry.find('=');
        if (eq != std::string::npos)
        {
            const std::string key = entry.substr(0, eq);
            const std::string value = entry.substr(eq + 1);
            const int err = av_opt_set(pCtx, key.c_str(), value.c_str(), AV_OPT_SEARCH_CHILDREN);
            g_Log((err < 0) ? logLevelError : logLevelWarn, "AAC Plugin :: DVAAC_OPTS %s=%s -> %s",
                  key.c_str(), value.c_str(), (err < 0) ? FFErrStr(err).c_str() : "ok");
        }
        pos = end + 1;
    }

    int err = avcodec_open2(pCtx, pCodec, nullptr);
    if (err == AVERROR_EXPERIMENTAL)
    {
        // Older FFmpeg builds still flag the native AAC encoder as experimental.
        g_Log(logLevelWarn, "AAC Plugin :: the encoder is marked experimental, retrying with relaxed compliance");
        pCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
        err = avcodec_open2(pCtx, pCodec, nullptr);
    }

    if (err < 0)
    {
        g_Log(logLevelError, "AAC Plugin :: could not open the AAC encoder: %s (%d Hz, %u ch, %d kbps)",
              FFErrStr(err).c_str(), pCtx->sample_rate, m_NumChannels, m_BitRateKbps);
        CloseEncoder();
        return errFail;
    }

    m_pCtx->frame_size = (pCtx->frame_size > 0) ? pCtx->frame_size : 1024;
    m_pCtx->initial_padding = pCtx->initial_padding;

    m_pCtx->frame = av_frame_alloc();
    if (m_pCtx->frame == nullptr)
    {
        CloseEncoder();
        return errAlloc;
    }
    m_pCtx->frame->nb_samples = m_pCtx->frame_size;
    m_pCtx->frame->format = pCtx->sample_fmt;
    m_pCtx->frame->sample_rate = pCtx->sample_rate;
    av_channel_layout_copy(&m_pCtx->frame->ch_layout, &pCtx->ch_layout);
    err = av_frame_get_buffer(m_pCtx->frame, 0);
    if (err < 0)
    {
        g_Log(logLevelError, "AAC Plugin :: could not allocate the encoder frame: %s", FFErrStr(err).c_str());
        CloseEncoder();
        return errAlloc;
    }

    m_pCtx->pkt = av_packet_alloc();
    if (m_pCtx->pkt == nullptr)
    {
        CloseEncoder();
        return errAlloc;
    }

    m_FrameFill = 0;
    m_PacketIndex = 0;
    m_InputSamples = 0;
    m_StartPTS = 0;
    m_HasStartPTS = false;
    m_IsFinished = false;
    m_LoggedNoEncoder = false;
    m_pCtx->dump.Open(".aac");

    BuildCodecConfig();
    SetupADTS();

    g_Log(logLevelWarn, "AAC Plugin :: encoder open - %d Hz, %u ch, %d kbps, frame %d samples, priming %d samples",
          pCtx->sample_rate, m_NumChannels, m_BitRateKbps, m_pCtx->frame_size, m_pCtx->initial_padding);

    return errNone;
}

// Resolve does not pass an audio codec's magic cookie on to its muxer, so the
// MP4 'esds' atom ends up without an AudioSpecificConfig and the track cannot
// be decoded. Framing the packets as ADTS instead puts the configuration into
// the bitstream: Resolve muxes with FFmpeg's mov muxer, which spots ADTS data,
// inserts the 'aac_adtstoasc' bitstream filter, strips the headers again and
// writes the decoder config it derived into a proper esds.
void AudioEncoder::SetupADTS()
{
    m_pCtx->adts = false;

    if (atoi(EnvOr("DVAAC_ADTS", "1")) == 0)
    {
        g_Log(logLevelWarn, "AAC Plugin :: DVAAC_ADTS=0, emitting raw AAC frames "
                            "(the container then needs the codec config from the magic cookie)");
        return;
    }

    const AVCodecContext* pCtx = m_pCtx->codecCtx;
    if ((pCtx->extradata == nullptr) || (pCtx->extradata_size < 2))
    {
        g_Log(logLevelError, "AAC Plugin :: no AudioSpecificConfig to build ADTS headers from");
        return;
    }

    const uint32_t objectType = static_cast<uint32_t>(pCtx->extradata[0] >> 3);
    const uint32_t freqIdx = static_cast<uint32_t>(((pCtx->extradata[0] & 0x07) << 1) | (pCtx->extradata[1] >> 7));
    const uint32_t chanCfg = static_cast<uint32_t>((pCtx->extradata[1] >> 3) & 0x0F);

    // A channel layout that needs a programme config element cannot be
    // described by an ADTS header - leave those streams raw.
    if ((objectType < 1) || (objectType > 4) || (freqIdx > 12) || (chanCfg < 1) || (chanCfg > 7))
    {
        g_Log(logLevelWarn, "AAC Plugin :: stream cannot be described by an ADTS header "
                            "(objectType %u, freqIdx %u, channelConfig %u), emitting raw AAC frames",
              objectType, freqIdx, chanCfg);
        return;
    }

    uint8_t* pHdr = m_pCtx->adtsHeader;
    pHdr[0] = 0xFF;
    pHdr[1] = 0xF1; // MPEG-4, layer 0, no CRC
    pHdr[2] = static_cast<uint8_t>(((objectType - 1) << 6) | (freqIdx << 2) | ((chanCfg >> 2) & 0x01));
    pHdr[3] = static_cast<uint8_t>((chanCfg & 0x03) << 6); // + frame length, filled in per packet
    pHdr[4] = 0;
    pHdr[5] = 0x1F; // + frame length, buffer fullness = VBR
    pHdr[6] = 0xFC;

    m_pCtx->adts = true;

    g_Log(logLevelWarn, "AAC Plugin :: ADTS framing on (objectType %u, freqIdx %u, channelConfig %u)",
          objectType, freqIdx, chanCfg);
}

// The AudioSpecificConfig the encoder produced. Resolve muxes MP4/MOV with
// FFmpeg's mov muxer, which builds the 'esds' atom out of the stream's
// extradata - so this blob is exactly what has to reach the host, otherwise
// the esds ends up without a DecoderSpecificInfo and the track is undecodable.
void AudioEncoder::BuildCodecConfig()
{
    m_CodecConfig.clear();
    m_CodecConfigType = 0;

    if (!m_pCtx || (m_pCtx->codecCtx == nullptr))
    {
        return;
    }

    const AVCodecContext* pCtx = m_pCtx->codecCtx;
    if ((pCtx->extradata == nullptr) || (pCtx->extradata_size <= 0))
    {
        g_Log(logLevelError, "AAC Plugin :: the encoder produced no AudioSpecificConfig - the file will have an incomplete 'esds' atom");
        return;
    }

    const std::string mode = EnvOr("DVAAC_COOKIE", "esds");
    if (mode == "none")
    {
        g_Log(logLevelWarn, "AAC Plugin :: DVAAC_COOKIE=none, not publishing any codec config");
        return;
    }

    m_CodecConfig.assign(pCtx->extradata, pCtx->extradata + pCtx->extradata_size);
    m_CodecConfigType = (mode == "raw") ? 0 : kMagicCookieTypeESDS;

    g_Log(logLevelWarn, "AAC Plugin :: AudioSpecificConfig (%d bytes): %s",
          pCtx->extradata_size, HexString(pCtx->extradata, pCtx->extradata_size).c_str());

    const char* pDumpPrefix = EnvOr("DVAAC_DUMP", "");
    if (pDumpPrefix[0] != '\0')
    {
        const std::string path = std::string(pDumpPrefix) + ".asc";
        FILE* pFile = fopen(path.c_str(), "wb");
        if (pFile != NULL)
        {
            fwrite(pCtx->extradata, 1, pCtx->extradata_size, pFile);
            fclose(pFile);
        }
    }
}

void AudioEncoder::PublishCodecConfig(IPropertyProvider* p_pProps, const char* p_pWhere)
{
    if ((p_pProps == NULL) || m_CodecConfig.empty())
    {
        return;
    }

    // Resolve only keeps the cookie when the type property is there as well.
    const StatusCode sts1 = p_pProps->SetProperty(pIOPropMagicCookie, propTypeUInt8, &m_CodecConfig[0], m_CodecConfig.size());
    const StatusCode sts2 = p_pProps->SetProperty(pIOPropMagicCookieType, propTypeUInt32, &m_CodecConfigType, 1);

    g_Log(((sts1 == errNone) && (sts2 == errNone)) ? logLevelWarn : logLevelError,
          "AAC Plugin :: published codec config on %s (%zu bytes, type 0x%08x) -> %d/%d",
          p_pWhere, m_CodecConfig.size(), m_CodecConfigType, static_cast<int>(sts1), static_cast<int>(sts2));
}

StatusCode AudioEncoder::DoInit(HostPropertyCollectionRef* p_pProps)
{
    LoadStreamProps(p_pProps);

    uint32_t trackIdx = 0xFFFFFFFF;
    p_pProps->GetUINT32(pIOPropTrackIdx, trackIdx);
    uint8_t isFloat = 0;
    p_pProps->GetUINT8(pIOPropIsFloat, isFloat);

    g_Log(logLevelWarn, "AAC Plugin :: Init - bit depth %u, isFloat %u, %u Hz, %u channels, track %u",
          m_InputBitDepth, isFloat, m_SamplingRate, m_NumChannels, trackIdx);

    if (m_InputBitDepth == 0)
    {
        g_Log(logLevelWarn, "AAC Plugin :: the host did not state a PCM bit depth, assuming 16");
        m_InputBitDepth = 16;
    }
    else if ((m_InputBitDepth != 16) && (m_InputBitDepth != 24) && (m_InputBitDepth != 32))
    {
        g_Log(logLevelError, "AAC Plugin :: only 16/24 bit PCM input is supported, the host asked for %u", m_InputBitDepth);
        return errFail;
    }

    LogFFmpegIdentity();
    if (avcodec_find_encoder(AV_CODEC_ID_AAC) == NULL)
    {
        g_Log(logLevelError, "AAC Plugin :: no AAC encoder in the loaded libavcodec. "
                             "The plugin is most likely using Resolve's own stripped FFmpeg from /opt/resolve/libs "
                             "instead of the system one. Rebuild the plugin against an FFmpeg major version other than 6.x.");
        return errFail;
    }

    if ((m_SamplingRate == 0) || (m_NumChannels == 0))
    {
        // Nothing to open yet - Resolve is only probing the codec. The real
        // parameters arrive with the open buffer.
        g_Log(logLevelWarn, "AAC Plugin :: no stream parameters at init time, deferring the encoder open");
        return errNone;
    }

    const StatusCode sts = OpenEncoder();
    if (sts != errNone)
    {
        return sts;
    }

    // Harmless if the host ignores it here, but it covers hosts that read the
    // stream description straight back out of the init properties.
    PublishCodecConfig(p_pProps, "init");

    return errNone;
}

StatusCode AudioEncoder::DoOpen(HostBufferRef* p_pBuff)
{
    if ((p_pBuff == NULL) || !p_pBuff->IsValid())
    {
        return errInvalidParam;
    }

    m_CommonProps.Load(p_pBuff);

    m_pSettings.reset(new UIAudioSettingsController());
    m_pSettings->Load(p_pBuff);

    const int32_t uiBitRate = m_pSettings->GetBitRate();
    if (uiBitRate > 0)
    {
        m_BitRateKbps = uiBitRate;
    }

    // The open buffer carries the final stream parameters as well, and it is
    // the first point where the user's bit rate is known - so this is where the
    // encoder gets its real configuration.
    LoadStreamProps(p_pBuff);

    uint32_t trackIdx = 0xFFFFFFFF;
    p_pBuff->GetUINT32(pIOPropTrackIdx, trackIdx);

    g_Log(logLevelWarn, "AAC Plugin :: Open - bit depth %u, %u Hz, %u channels, track %u, %d kbps",
          m_InputBitDepth, m_SamplingRate, m_NumChannels, trackIdx, m_BitRateKbps);

    // Reopen unless we are already in the middle of a stream: this is the first
    // point where the user's bit rate is known, and the object may be reused
    // for a second render.
    const bool haveParams = (m_SamplingRate != 0) && (m_NumChannels != 0);
    const bool encodeInProgress = m_pCtx && !m_IsFinished && ((m_PacketIndex != 0) || (m_FrameFill != 0));
    if (haveParams && !encodeInProgress)
    {
        const StatusCode sts = OpenEncoder();
        if (sts != errNone)
        {
            return sts;
        }
    }

    if (!m_pCtx || (m_pCtx->codecCtx == nullptr))
    {
        g_Log(logLevelError, "AAC Plugin :: no encoder at open time");
        return errFail;
    }

    // Bit rate hint for the container (this is what ends up in the esds
    // max/avg bitrate fields).
    const uint64_t bitRate = static_cast<uint64_t>(m_BitRateKbps) * 1000;
    StatusCode sts = p_pBuff->SetProperty(pIOPropBitRate, propTypeUInt32, &bitRate, 1);
    if (sts != errNone)
    {
        return sts;
    }

    // Audio timestamps are counted in samples.
    const uint32_t timeBase[2] = { 1, static_cast<uint32_t>(m_pCtx->codecCtx->sample_rate) };
    p_pBuff->SetProperty(pIOPropTimeBase, propTypeUInt32, timeBase, 2);

    // AAC starts with a priming frame that is not part of the programme. Tell
    // the host how many samples to drop so audio and video stay lined up.
    if (m_pCtx->initial_padding > 0)
    {
        const uint32_t delay = static_cast<uint32_t>(m_pCtx->initial_padding);
        p_pBuff->SetProperty(pIOPropDecoderDelay, propTypeUInt32, &delay, 1);
    }

    PublishCodecConfig(p_pBuff, "open");

    return errNone;
}

StatusCode AudioEncoder::DoProcess(HostBufferRef* p_pBuff)
{
    // Resolve signals end of stream with an invalid buffer object, not with a
    // NULL pointer - the wrapper always hands us a valid HostBufferRef.
    if ((p_pBuff == NULL) || !p_pBuff->IsValid())
    {
        return FinishStream();
    }

    if (!m_pCtx || (m_pCtx->codecCtx == nullptr))
    {
        if (!m_LoggedNoEncoder)
        {
            m_LoggedNoEncoder = true;
            g_Log(logLevelError, "AAC Plugin :: dropping audio, the encoder was never opened");
        }
        return errFail;
    }

    if (m_IsFinished)
    {
        g_Log(logLevelError, "AAC Plugin :: audio received after the stream was finished, ignoring");
        return errNone;
    }

    if (!m_HasStartPTS)
    {
        int64_t pts = 0;
        if (p_pBuff->GetINT64(pIOPropPTS, pts) && (pts > 0))
        {
            m_StartPTS = pts;
        }
        m_HasStartPTS = true;
    }

    uint32_t bitDepth = 0;
    if (!p_pBuff->GetUINT32(pIOPropBitDepth, bitDepth) || ((bitDepth != 16) && (bitDepth != 24) && (bitDepth != 32)))
    {
        bitDepth = m_InputBitDepth;
    }

    char* pBuf = NULL;
    size_t bufSize = 0;
    if (!p_pBuff->LockBuffer(&pBuf, &bufSize) || (pBuf == NULL) || (bufSize == 0))
    {
        return errNone;
    }

    const StatusCode sts = EncodePCM(reinterpret_cast<const uint8_t*>(pBuf), bufSize, bitDepth);

    p_pBuff->UnlockBuffer();

    return sts;
}

StatusCode AudioEncoder::EncodePCM(const uint8_t* p_pData, size_t p_Size, uint32_t p_BitDepth)
{
    const int numChannels = m_pCtx->codecCtx->ch_layout.nb_channels;
    const size_t bytesPerSample = p_BitDepth / 8;
    const size_t frameBytes = bytesPerSample * static_cast<size_t>(numChannels);
    if (frameBytes == 0)
    {
        return errFail;
    }

    const size_t totalSamples = p_Size / frameBytes;
    const size_t frameSize = static_cast<size_t>(m_pCtx->frame_size);

    size_t done = 0;
    while (done < totalSamples)
    {
        if (m_FrameFill == 0)
        {
            // The encoder may still hold a reference to the previous frame.
            const int err = av_frame_make_writable(m_pCtx->frame);
            if (err < 0)
            {
                g_Log(logLevelError, "AAC Plugin :: av_frame_make_writable failed: %s", FFErrStr(err).c_str());
                return errFail;
            }
        }

        const size_t chunk = std::min(frameSize - m_FrameFill, totalSamples - done);
        float** ppPlanes = reinterpret_cast<float**>(m_pCtx->frame->extended_data);

        // Resolve hands over interleaved integer PCM, the encoder wants planar float.
        for (int ch = 0; ch < numChannels; ++ch)
        {
            float* pDst = ppPlanes[ch] + m_FrameFill;
            const uint8_t* pSrc = p_pData + ((done * static_cast<size_t>(numChannels)) + static_cast<size_t>(ch)) * bytesPerSample;

            if (p_BitDepth == 16)
            {
                for (size_t i = 0; i < chunk; ++i, pSrc += frameBytes)
                {
                    int16_t sample;
                    memcpy(&sample, pSrc, sizeof(sample));
                    pDst[i] = static_cast<float>(sample) / 32768.0f;
                }
            }
            else if (p_BitDepth == 24)
            {
                for (size_t i = 0; i < chunk; ++i, pSrc += frameBytes)
                {
                    const int32_t sample = static_cast<int32_t>((static_cast<uint32_t>(pSrc[0]) << 8) |
                                                                (static_cast<uint32_t>(pSrc[1]) << 16) |
                                                                (static_cast<uint32_t>(pSrc[2]) << 24)) >> 8;
                    pDst[i] = static_cast<float>(sample) / 8388608.0f;
                }
            }
            else
            {
                for (size_t i = 0; i < chunk; ++i, pSrc += frameBytes)
                {
                    int32_t sample;
                    memcpy(&sample, pSrc, sizeof(sample));
                    pDst[i] = static_cast<float>(sample) / 2147483648.0f;
                }
            }
        }

        m_FrameFill += chunk;
        done += chunk;

        if (m_FrameFill == frameSize)
        {
            const StatusCode sts = SendCurrentFrame();
            if (sts != errNone)
            {
                return sts;
            }
        }
    }

    return errNone;
}

StatusCode AudioEncoder::SendCurrentFrame()
{
    AVFrame* pFrame = m_pCtx->frame;

    // A short final frame is legal, the encoder pads it itself.
    pFrame->nb_samples = static_cast<int>(m_FrameFill);
    pFrame->pts = m_InputSamples;
    m_InputSamples += static_cast<int64_t>(m_FrameFill);

    const int err = avcodec_send_frame(m_pCtx->codecCtx, pFrame);

    pFrame->nb_samples = m_pCtx->frame_size;
    m_FrameFill = 0;

    if (err < 0)
    {
        g_Log(logLevelError, "AAC Plugin :: avcodec_send_frame failed: %s", FFErrStr(err).c_str());
        return errFail;
    }

    return DrainPackets();
}

StatusCode AudioEncoder::DrainPackets()
{
    while (true)
    {
        const int err = avcodec_receive_packet(m_pCtx->codecCtx, m_pCtx->pkt);
        if ((err == AVERROR(EAGAIN)) || (err == AVERROR_EOF))
        {
            return errNone;
        }

        if (err < 0)
        {
            g_Log(logLevelError, "AAC Plugin :: avcodec_receive_packet failed: %s", FFErrStr(err).c_str());
            return errFail;
        }

        const StatusCode sts = EmitPacket();
        av_packet_unref(m_pCtx->pkt);

        if (sts != errNone)
        {
            return sts;
        }
    }
}

StatusCode AudioEncoder::EmitPacket()
{
    const AVPacket* pPkt = m_pCtx->pkt;

    const size_t headerSize = m_pCtx->adts ? sizeof(m_pCtx->adtsHeader) : 0;
    const size_t outSize = headerSize + static_cast<size_t>(pPkt->size);

    HostBufferRef outBuf;
    if (!outBuf.IsValid() || !outBuf.Resize(outSize))
    {
        return errAlloc;
    }

    char* pData = NULL;
    size_t size = 0;
    if (!outBuf.LockBuffer(&pData, &size) || (pData == NULL) || (size < outSize))
    {
        return errFail;
    }

    if ((headerSize != 0) && (outSize > 0x1FFF))
    {
        // Cannot happen for AAC-LC (max 768 bytes per channel), but a wrapped
        // length field would corrupt the stream, so say so instead.
        g_Log(logLevelError, "AAC Plugin :: packet of %zu bytes does not fit an ADTS frame length", outSize);
        return errFail;
    }

    if (headerSize != 0)
    {
        // aac_frame_length covers the header as well and is 13 bits wide.
        memcpy(pData, m_pCtx->adtsHeader, headerSize);
        const uint32_t frameLen = static_cast<uint32_t>(outSize) & 0x1FFF;
        pData[3] = static_cast<char>((m_pCtx->adtsHeader[3] & 0xFC) | ((frameLen >> 11) & 0x03));
        pData[4] = static_cast<char>((frameLen >> 3) & 0xFF);
        pData[5] = static_cast<char>(((frameLen & 0x07) << 5) | 0x1F);
    }

    memcpy(pData + headerSize, pPkt->data, pPkt->size);
    outBuf.UnlockBuffer();

    m_pCtx->dump.Write(pData, outSize);

    // The encoder timestamps the priming frame at -initial_padding. Shift the
    // stream so it starts at the timestamp the host gave us and report the
    // priming separately (pIOPropDecoderDelay, set at open).
    const int64_t frameSize = static_cast<int64_t>(m_pCtx->frame_size);
    const int64_t encPTS = (pPkt->pts == AV_NOPTS_VALUE) ? ((m_PacketIndex * frameSize) - m_pCtx->initial_padding) : pPkt->pts;
    const int64_t pts = m_StartPTS + encPTS + m_pCtx->initial_padding;
    const int64_t duration = (pPkt->duration > 0) ? pPkt->duration : frameSize;

    // Compressed packets only carry stream level metadata - no bit depth, no
    // sample bits, no float flag: those describe PCM and confuse the muxer.
    const uint32_t sampleRate = static_cast<uint32_t>(m_pCtx->codecCtx->sample_rate);
    outBuf.SetProperty(pIOPropSamplingRate, propTypeUInt32, &sampleRate, 1);

    const uint32_t numChannels = static_cast<uint32_t>(m_pCtx->codecCtx->ch_layout.nb_channels);
    outBuf.SetProperty(pIOPropNumChannels, propTypeUInt32, &numChannels, 1);

    // Every AAC frame decodes on its own, so every packet is a sync sample.
    const uint8_t isKeyFrame = 1;
    outBuf.SetProperty(pIOPropIsKeyFrame, propTypeUInt8, &isKeyFrame, 1);

    outBuf.SetProperty(pIOPropPTS, propTypeInt64, &pts, 1);
    outBuf.SetProperty(pIOPropDTS, propTypeInt64, &pts, 1);
    outBuf.SetProperty(pIOPropDuration, propTypeInt64, &duration, 1);

    ++m_PacketIndex;

    return IPluginCodecRef::DoProcess(&outBuf);
}

StatusCode AudioEncoder::FinishStream()
{
    if (!m_pCtx || (m_pCtx->codecCtx == nullptr) || m_IsFinished)
    {
        return errNone;
    }

    m_IsFinished = true;

    // Whatever is left in the frame buffer is a short frame - encode it, then
    // drain the encoder so the last packets (AAC runs one frame behind) are not
    // lost. Skipping this cuts the tail off every export.
    StatusCode sts = errNone;
    if (m_FrameFill > 0)
    {
        sts = SendCurrentFrame();
    }

    const int err = avcodec_send_frame(m_pCtx->codecCtx, nullptr);
    if ((err < 0) && (err != AVERROR_EOF))
    {
        g_Log(logLevelError, "AAC Plugin :: could not flush the encoder: %s", FFErrStr(err).c_str());
        return errFail;
    }

    const StatusCode drainSts = DrainPackets();
    if (sts == errNone)
    {
        sts = drainSts;
    }

    m_pCtx->dump.Close();

    g_Log(logLevelWarn, "AAC Plugin :: stream finished, %lld packets written", static_cast<long long>(m_PacketIndex));

    return sts;
}

void AudioEncoder::DoFlush()
{
    // Resolve calls this at the end of the render. Drain instead of throwing
    // the buffered frames away - avcodec_flush_buffers() would discard them.
    FinishStream();
}
