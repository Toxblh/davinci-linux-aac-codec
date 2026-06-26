#pragma once

#include "wrapper/plugin_api.h"
#include <memory>

using namespace IOPlugin;
class UIAudioSettingsController;

struct AudioEncoderFFmpegContext;

class AudioEncoder : public IPluginCodecRef
{
public:
    static const uint8_t s_UUID[];

public:
    AudioEncoder();
    ~AudioEncoder();

    static StatusCode s_RegisterCodecs(HostListRef* p_pList);
    static StatusCode s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList);

protected:
    virtual void DoFlush() override;
    virtual StatusCode DoInit(HostPropertyCollectionRef* p_pProps) override;
    virtual StatusCode DoOpen(HostBufferRef* p_pBuff) override;
    virtual StatusCode DoProcess(HostBufferRef* p_pBuff) override;

private:
    std::unique_ptr<UIAudioSettingsController> m_pSettings;
    HostCodecConfigCommon m_CommonProps;
    std::unique_ptr<AudioEncoderFFmpegContext> m_ffmpegCtx;
    uint32_t m_outputBitDepth_ = 16; // Желаемый bitDepth (выбранный пользователем)

    // Encoder parameters cached from DoInit/DoOpen. The encoder is created lazily
    // in DoOpen() once both the media format (DoInit) and the user settings
    // (DoOpen) are known, so the chosen bit rate is actually applied.
    uint32_t m_samplingRate = 0;
    uint32_t m_numChannels = 0;
    int m_bitRate = 128000;

    // AAC AudioSpecificConfig (codec extradata), handed to the container as the
    // magic cookie so the MP4/MOV gets a proper esds box (mp4a.40.2 / AAC-LC).
    std::vector<uint8_t> m_magicCookie;

    StatusCode InitEncoder();

    // Encode helpers. EncodeRingBufferFrame() pushes one full frame from the
    // ring buffer into the encoder; DrainEncoder() forwards every packet the
    // encoder produces to the host; EmitPacket() forwards the current packet.
    StatusCode EncodeRingBufferFrame();
    StatusCode DrainEncoder();
    void EmitPacket();

    // Ringbuffer для PCM (float planar)
    std::vector<std::vector<float>> m_pcmRingBuffer; // [channel][sample]
    size_t m_ringBufferFill = 0;
    size_t m_channels = 0;
    size_t m_frameSize = 0;

    // Ringbuffer helpers
    void AddPCMToRingBuffer(const float** planarPCM, size_t samples);
    bool IsRingBufferFull() const;
    void GetFrameFromRingBuffer(float** out, size_t samples);
    void PadAndFlushRingBuffer();
    void ResetRingBuffer();
};