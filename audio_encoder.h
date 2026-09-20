#pragma once

#include "wrapper/plugin_api.h"

#include <memory>
#include <string>
#include <vector>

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
    // Stream setup
    void LoadStreamProps(IPropertyProvider* p_pProps);
    StatusCode OpenEncoder();
    void CloseEncoder();

    // The AAC decoder configuration (AudioSpecificConfig) that the host has to
    // put into the MP4/MOV 'esds' atom. Without it players cannot set up a
    // decoder and the track comes out silent.
    void BuildCodecConfig();
    void SetupADTS();
    void PublishCodecConfig(IPropertyProvider* p_pProps, const char* p_pWhere);

    // Encoding
    StatusCode EncodePCM(const uint8_t* p_pData, size_t p_Size, uint32_t p_BitDepth);
    StatusCode SendCurrentFrame();
    StatusCode DrainPackets();
    StatusCode EmitPacket();
    StatusCode FinishStream();

private:
    std::unique_ptr<UIAudioSettingsController> m_pSettings;
    HostCodecConfigCommon m_CommonProps;
    std::unique_ptr<AudioEncoderFFmpegContext> m_pCtx;

    // What Resolve said it will feed us
    uint32_t m_SamplingRate = 0;
    uint32_t m_NumChannels = 0;
    uint32_t m_InputBitDepth = 0;
    int32_t m_BitRateKbps = 128;

    std::vector<uint8_t> m_CodecConfig;
    uint32_t m_CodecConfigType = 0;

    size_t m_FrameFill = 0;     // samples buffered in the encoder frame
    int64_t m_StartPTS = 0;     // timestamp of the first sample handed to us
    bool m_HasStartPTS = false;
    int64_t m_PacketIndex = 0;
    int64_t m_InputSamples = 0; // samples handed to the encoder so far
    bool m_IsFinished = false;  // encoder has been drained, no more input
    bool m_LoggedNoEncoder = false;
};
