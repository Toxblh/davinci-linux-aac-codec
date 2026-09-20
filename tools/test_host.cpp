// Stand-alone host for the AAC encoder plugin.
//
// It implements just enough of the DaVinci Resolve IOPlugin host API to load
// the plugin exactly the way Resolve does (dlopen + pluginInit + the message
// based object protocol), drive a full encode and report everything the plugin
// publishes back to the host. That makes it possible to verify the encoder
// without starting Resolve:
//
//   bin/test_host --plugin bin/aac_encoder_plugin.dvcp --out /tmp/out
//
// It writes <out>.aac (the raw elementary stream the host would have muxed),
// <out>.adts.aac (the same stream with ADTS headers, playable in any player),
// <out>.cookie (the codec config the plugin published) and prints a report.
//
// Run it under LD_LIBRARY_PATH=/opt/resolve/libs to reproduce Resolve's own
// library search path, which is how the "AAC encoder not found" failure shows
// up when the plugin was built against FFmpeg 6.x.

#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "IOPluginDefs.h"
#include "IOPluginProps.h"

using namespace IOPlugin;

namespace {

int g_ExitCode = 0;

void Fail(const char* p_pFmt, ...)
{
    va_list args;
    va_start(args, p_pFmt);
    fprintf(stderr, "FAIL: ");
    vfprintf(stderr, p_pFmt, args);
    fprintf(stderr, "\n");
    va_end(args);
    g_ExitCode = 1;
}

std::string HexDump(const std::vector<uint8_t>& p_Data, size_t p_MaxBytes = 64)
{
    std::string out;
    char buf[8];
    const size_t count = (p_Data.size() < p_MaxBytes) ? p_Data.size() : p_MaxBytes;
    for (size_t i = 0; i < count; ++i)
    {
        snprintf(buf, sizeof(buf), "%s%02x", i ? " " : "", p_Data[i]);
        out += buf;
    }
    if (count < p_Data.size())
    {
        out += " ...";
    }

    return out;
}

// Wrap raw AAC packets in ADTS headers so the elementary stream can be played
// and remuxed by ordinary tools. The parameters come from the plugin's own
// AudioSpecificConfig, so this doubles as a check that the config is right.
bool IsADTS(const std::vector<char>& p_Packet)
{
    return (p_Packet.size() > 7) &&
           (static_cast<uint8_t>(p_Packet[0]) == 0xFF) &&
           ((static_cast<uint8_t>(p_Packet[1]) & 0xF0) == 0xF0);
}

// Frame length as declared in an ADTS header.
size_t ADTSFrameLength(const std::vector<char>& p_Packet)
{
    return ((static_cast<size_t>(static_cast<uint8_t>(p_Packet[3]) & 0x03) << 11) |
            (static_cast<size_t>(static_cast<uint8_t>(p_Packet[4])) << 3) |
            (static_cast<size_t>(static_cast<uint8_t>(p_Packet[5]) & 0xE0) >> 5));
}

bool WriteADTS(FILE* p_pFile, const std::vector<uint8_t>& p_Cookie, const std::vector<char>& p_Packet)
{
    // Already framed by the plugin - pass it through untouched.
    if (IsADTS(p_Packet))
    {
        fwrite(p_Packet.data(), 1, p_Packet.size(), p_pFile);
        return true;
    }

    if (p_Cookie.size() < 2)
    {
        return false;
    }

    const uint32_t objectType = static_cast<uint32_t>(p_Cookie[0] >> 3);
    const uint32_t freqIdx = static_cast<uint32_t>(((p_Cookie[0] & 0x07) << 1) | (p_Cookie[1] >> 7));
    const uint32_t chanCfg = static_cast<uint32_t>((p_Cookie[1] >> 3) & 0x0F);
    const size_t frameLen = p_Packet.size() + 7;

    uint8_t hdr[7];
    hdr[0] = 0xFF;
    hdr[1] = 0xF1; // MPEG-4, no CRC
    hdr[2] = static_cast<uint8_t>((((objectType - 1) & 0x03) << 6) | ((freqIdx & 0x0F) << 2) | ((chanCfg >> 2) & 0x01));
    hdr[3] = static_cast<uint8_t>(((chanCfg & 0x03) << 6) | ((frameLen >> 11) & 0x03));
    hdr[4] = static_cast<uint8_t>((frameLen >> 3) & 0xFF);
    hdr[5] = static_cast<uint8_t>(((frameLen & 0x07) << 5) | 0x1F);
    hdr[6] = 0xFC;

    fwrite(hdr, 1, sizeof(hdr), p_pFile);
    fwrite(p_Packet.data(), 1, p_Packet.size(), p_pFile);

    return true;
}

std::string FourCCToString(uint32_t p_Val)
{
    if (p_Val == 0)
    {
        return "0 (raw codec config)";
    }

    char buf[8] = { 0 };
    buf[0] = static_cast<char>((p_Val >> 24) & 0xFF);
    buf[1] = static_cast<char>((p_Val >> 16) & 0xFF);
    buf[2] = static_cast<char>((p_Val >> 8) & 0xFF);
    buf[3] = static_cast<char>(p_Val & 0xFF);

    return std::string("'") + buf + "'";
}

////////////////////////////////////////////////////////////////////////////////
// Host side objects
////////////////////////////////////////////////////////////////////////////////

struct Property
{
    PropertyType type = propTypeNull;
    int numValues = 0;
    std::vector<uint8_t> data;

    uint32_t AsUInt32() const
    {
        uint32_t val = 0;
        if (data.size() >= sizeof(val)) memcpy(&val, data.data(), sizeof(val));
        return val;
    }

    uint64_t AsUInt64() const
    {
        uint64_t val = 0;
        if (data.size() >= sizeof(val)) memcpy(&val, data.data(), sizeof(val));
        return val;
    }

    int64_t AsInt64() const
    {
        int64_t val = 0;
        if (data.size() >= sizeof(val)) memcpy(&val, data.data(), sizeof(val));
        return val;
    }

    uint8_t AsUInt8() const
    {
        return data.empty() ? 0 : data[0];
    }

    std::string AsString() const
    {
        return std::string(reinterpret_cast<const char*>(data.data()), data.size());
    }
};

enum ObjectType
{
    objProps,
    objBuffer,
    objList,
    objCallback,
};

struct HostObject
{
    explicit HostObject(ObjectType p_Type)
        : type(p_Type)
    {
    }

    ObjectType type;
    int refCount = 1;

    // property bag (all object types carry one, buffers included)
    std::map<std::string, Property> props;
    std::vector<std::string> propOrder;

    // buffer payload
    std::vector<char> buffer;

    // list entries
    std::vector<HostObject*> entries;

    const Property* Find(const char* p_pID) const
    {
        std::map<std::string, Property>::const_iterator it = props.find(p_pID);
        return (it == props.end()) ? NULL : &it->second;
    }
};

// A single output packet as it arrives from the plugin.
struct OutputPacket
{
    std::vector<char> data;
    std::map<std::string, Property> props;
};

struct HostState
{
    std::vector<OutputPacket> packets;
    std::vector<std::string> log;
    HostObject callbackObj{ objCallback };
    bool verbose = true;
};

HostState g_Host;

const char* LogLevelName(uint32_t p_Level)
{
    switch (p_Level)
    {
        case logLevelError: return "ERROR";
        case logLevelWarn:  return "WARN ";
        default:            return "INFO ";
    }
}

void SetProp(HostObject* p_pObj, PropertyID p_ID, PropertyType p_Type, const void* p_pValue, int p_NumValues)
{
    size_t elemSize = 0;
    switch (p_Type)
    {
        case propTypeInt8:
        case propTypeUInt8:
        case propTypeString: elemSize = 1; break;
        case propTypeInt16:
        case propTypeUInt16: elemSize = 2; break;
        case propTypeInt32:
        case propTypeUInt32: elemSize = 4; break;
        case propTypeInt64:
        case propTypeUInt64:
        case propTypeDouble: elemSize = 8; break;
        default: elemSize = 0; break;
    }

    Property prop;
    prop.type = p_Type;
    prop.numValues = p_NumValues;
    prop.data.resize(elemSize * static_cast<size_t>(p_NumValues < 0 ? 0 : p_NumValues));
    if (!prop.data.empty() && (p_pValue != NULL))
    {
        memcpy(prop.data.data(), p_pValue, prop.data.size());
    }

    if (p_pObj->props.find(p_ID) == p_pObj->props.end())
    {
        p_pObj->propOrder.push_back(p_ID);
    }
    p_pObj->props[p_ID] = prop;
}

////////////////////////////////////////////////////////////////////////////////
// Host message dispatch - this is what the plugin calls into.
////////////////////////////////////////////////////////////////////////////////

StatusCode HostHandleMessage(MessageID p_MsgID, ...)
{
    va_list args;
    va_start(args, p_MsgID);

    StatusCode err = errUnsupported;
    switch (p_MsgID)
    {
        case msgCreate:
        {
            const unsigned char* pUUID = va_arg(args, const unsigned char*);
            ObjectRef* ppObj = va_arg(args, ObjectRef*);
            if (memcmp(pUUID, UUID_PropertyCollection, 16) == 0)
            {
                *ppObj = new HostObject(objProps);
                err = errNone;
            }
            else if ((memcmp(pUUID, UUID_UnpinnedBuffer, 16) == 0) || (memcmp(pUUID, UUID_PinnedBuffer, 16) == 0))
            {
                *ppObj = new HostObject(objBuffer);
                err = errNone;
            }
            else
            {
                err = errUnsupported;
            }
            break;
        }
        case msgRetain:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            int* pNewRef = va_arg(args, int*);
            *pNewRef = ++pObj->refCount;
            err = errNone;
            break;
        }
        case msgRelease:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            int* pNewRef = va_arg(args, int*);
            *pNewRef = --pObj->refCount;
            if (pObj->refCount == 0)
            {
                // The callback object is owned by the host, everything else is
                // handed out to the plugin.
                if (pObj != &g_Host.callbackObj)
                {
                    delete pObj;
                }
            }
            err = errNone;
            break;
        }
        case msgPropSet:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            PropertyID propID = va_arg(args, PropertyID);
            PropertyType propType = static_cast<PropertyType>(va_arg(args, int));
            const void* pValue = va_arg(args, const void*);
            const int numValues = va_arg(args, int);
            SetProp(pObj, propID, propType, pValue, numValues);
            err = errNone;
            break;
        }
        case msgPropGet:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            PropertyID propID = va_arg(args, PropertyID);
            PropertyType* pPropType = va_arg(args, PropertyType*);
            const void** ppValue = va_arg(args, const void**);
            int* pNumValues = va_arg(args, int*);

            const Property* pProp = pObj->Find(propID);
            if (pProp == NULL)
            {
                err = errNoParam;
            }
            else
            {
                *pPropType = pProp->type;
                *ppValue = pProp->data.empty() ? NULL : pProp->data.data();
                *pNumValues = pProp->numValues;
                err = errNone;
            }
            break;
        }
        case msgPropClear:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            pObj->props.clear();
            pObj->propOrder.clear();
            err = errNone;
            break;
        }
        case msgListAppend:
        {
            HostObject* pList = static_cast<HostObject*>(va_arg(args, ObjectRef));
            HostObject* pEntry = static_cast<HostObject*>(va_arg(args, ObjectRef));
            ++pEntry->refCount;
            pList->entries.push_back(pEntry);
            err = errNone;
            break;
        }
        case msgBufferResize:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            const size_t newSize = va_arg(args, size_t);
            pObj->buffer.resize(newSize);
            err = errNone;
            break;
        }
        case msgBufferLock:
        {
            HostObject* pObj = static_cast<HostObject*>(va_arg(args, ObjectRef));
            char** ppBuf = va_arg(args, char**);
            size_t* pSize = va_arg(args, size_t*);
            *ppBuf = pObj->buffer.empty() ? NULL : pObj->buffer.data();
            *pSize = pObj->buffer.size();
            err = errNone;
            break;
        }
        case msgBufferUnlock:
        {
            err = errNone;
            break;
        }
        case msgResolveLog:
        {
            const uint32_t level = va_arg(args, uint32_t);
            const char* pMsg = va_arg(args, const char*);
            char line[0x1100];
            snprintf(line, sizeof(line), "[plugin %s] %s", LogLevelName(level), pMsg);
            g_Host.log.push_back(line);
            if (g_Host.verbose)
            {
                printf("%s\n", line);
            }
            err = errNone;
            break;
        }
        case msgCodecProcessData:
        {
            // the plugin sending an encoded packet back to the host
            va_arg(args, ObjectRef); // callback object
            HostObject* pBuf = static_cast<HostObject*>(va_arg(args, ObjectRef));
            OutputPacket pkt;
            pkt.data = pBuf->buffer;
            pkt.props = pBuf->props;
            g_Host.packets.push_back(pkt);
            err = errNone;
            break;
        }
        case msgCodecAcceptFramePTS:
        {
            va_arg(args, ObjectRef);
            va_arg(args, int64_t);
            uint8_t* pIsAccepting = va_arg(args, uint8_t*);
            *pIsAccepting = 1;
            err = errNone;
            break;
        }
        default:
            break;
    }

    va_end(args);
    return err;
}

////////////////////////////////////////////////////////////////////////////////
// Test driver
////////////////////////////////////////////////////////////////////////////////

struct Options
{
    std::string pluginPath = "bin/aac_encoder_plugin.dvcp";
    std::string outPrefix = "/tmp/aac_plugin_test";
    uint32_t samplingRate = 48000;
    uint32_t numChannels = 2;
    uint32_t bitDepth = 16;
    int32_t bitRateKbps = 128;
    double durationSec = 2.0;
    double amplitude = 0.5;
    size_t chunkSamples = 1024; // how many samples per host buffer
};

// Resolve hands the encoder interleaved integer PCM.
void FillPCM(std::vector<char>& p_Buf, const Options& p_Opts, uint64_t p_StartSample, size_t p_NumSamples)
{
    const size_t bytesPerSample = (p_Opts.bitDepth == 16) ? 2 : 3;
    p_Buf.resize(p_NumSamples * p_Opts.numChannels * bytesPerSample);

    for (size_t i = 0; i < p_NumSamples; ++i)
    {
        const double t = static_cast<double>(p_StartSample + i) / p_Opts.samplingRate;
        for (uint32_t ch = 0; ch < p_Opts.numChannels; ++ch)
        {
            const double freq = (ch == 0) ? 440.0 : 660.0;
            const double value = p_Opts.amplitude * sin(2.0 * M_PI * freq * t);
            const size_t idx = (i * p_Opts.numChannels + ch) * bytesPerSample;
            if (bytesPerSample == 2)
            {
                const int16_t s = static_cast<int16_t>(value * 32767.0);
                memcpy(&p_Buf[idx], &s, 2);
            }
            else
            {
                const int32_t s = static_cast<int32_t>(value * 8388607.0);
                p_Buf[idx + 0] = static_cast<char>(s & 0xFF);
                p_Buf[idx + 1] = static_cast<char>((s >> 8) & 0xFF);
                p_Buf[idx + 2] = static_cast<char>((s >> 16) & 0xFF);
            }
        }
    }
}

void PrintProps(const HostObject* p_pObj, const char* p_pTitle)
{
    printf("  %s:\n", p_pTitle);
    for (size_t i = 0; i < p_pObj->propOrder.size(); ++i)
    {
        const std::string& id = p_pObj->propOrder[i];
        const Property& prop = p_pObj->props.at(id);
        printf("    %-16s type=%d n=%d", id.c_str(), static_cast<int>(prop.type), prop.numValues);
        switch (prop.type)
        {
            case propTypeUInt32:
                if (prop.numValues == 1) printf("  value=%u", prop.AsUInt32());
                break;
            case propTypeUInt64:
                if (prop.numValues == 1) printf("  value=%llu", static_cast<unsigned long long>(prop.AsUInt64()));
                break;
            case propTypeInt64:
                if (prop.numValues == 1) printf("  value=%lld", static_cast<long long>(prop.AsInt64()));
                break;
            case propTypeUInt8:
                if (prop.numValues == 1) printf("  value=%u", prop.AsUInt8());
                break;
            case propTypeString:
                printf("  value=\"%s\"", prop.AsString().c_str());
                break;
            default:
                break;
        }
        if (prop.numValues > 1 || prop.type == propTypeUInt8)
        {
            printf("  bytes=[%s]", HexDump(prop.data).c_str());
        }
        printf("\n");
    }
}

} // namespace

int main(int argc, char** argv)
{
    Options opts;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        const bool hasNext = (i + 1) < argc;
        if ((arg == "--plugin") && hasNext) opts.pluginPath = argv[++i];
        else if ((arg == "--out") && hasNext) opts.outPrefix = argv[++i];
        else if ((arg == "--rate") && hasNext) opts.samplingRate = static_cast<uint32_t>(atoi(argv[++i]));
        else if ((arg == "--channels") && hasNext) opts.numChannels = static_cast<uint32_t>(atoi(argv[++i]));
        else if ((arg == "--bitdepth") && hasNext) opts.bitDepth = static_cast<uint32_t>(atoi(argv[++i]));
        else if ((arg == "--bitrate") && hasNext) opts.bitRateKbps = atoi(argv[++i]);
        else if ((arg == "--duration") && hasNext) opts.durationSec = atof(argv[++i]);
        else if ((arg == "--amplitude") && hasNext) opts.amplitude = atof(argv[++i]);
        else if ((arg == "--chunk") && hasNext) opts.chunkSamples = static_cast<size_t>(atoi(argv[++i]));
        else if (arg == "--quiet") g_Host.verbose = false;
        else
        {
            fprintf(stderr, "usage: %s [--plugin PATH] [--out PREFIX] [--rate HZ] [--channels N]\n"
                            "          [--bitdepth 16|24] [--bitrate KBPS] [--duration SEC]\n"
                            "          [--amplitude 0..1] [--chunk SAMPLES] [--quiet]\n", argv[0]);
            return 2;
        }
    }

    printf("=== plugin: %s ===\n", opts.pluginPath.c_str());

    void* pLib = dlopen(opts.pluginPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (pLib == NULL)
    {
        Fail("dlopen: %s", dlerror());
        return 1;
    }

    pluginInitFunc pInit = reinterpret_cast<pluginInitFunc>(dlsym(pLib, "pluginInit"));
    if (pInit == NULL)
    {
        Fail("pluginInit not exported: %s", dlerror());
        return 1;
    }

    APIContext hostAPI = { IOPlugin::version, HostHandleMessage };
    APIContext pluginAPI = { 0, NULL };
    if (pInit(&hostAPI, &pluginAPI) != errNone)
    {
        Fail("pluginInit returned an error");
        return 1;
    }
    printf("plugin api version: 0x%08x\n", pluginAPI.version);

    StatusCode (*pMsg)(MessageID, ...) = pluginAPI.pHandleMessage;
    pMsg(msgPluginStart);

    // --- what does the plugin register? ---
    HostObject codecList(objList);
    if (pMsg(msgPluginListCodecs, &codecList) != errNone || codecList.entries.empty())
    {
        Fail("no codecs registered");
        return 1;
    }

    HostObject* pCodecInfo = codecList.entries[0];
    printf("\n--- registered codec ---\n");
    PrintProps(pCodecInfo, "codec info");

    const Property* pUUIDProp = pCodecInfo->Find(pIOPropUUID);
    if ((pUUIDProp == NULL) || (pUUIDProp->data.size() != 16))
    {
        Fail("codec entry has no UUID");
        return 1;
    }

    {
        const Property* pSampleBits = pCodecInfo->Find(pIOPropBitsPerSample);
        if (pSampleBits != NULL)
        {
            const uint32_t bits = pSampleBits->AsUInt32();
            if ((bits != 16) && (bits != 24) && (bits != 32))
            {
                Fail("registered '%s' is %u - Resolve writes this into the MP4/MOV sample entry",
                     pIOPropBitsPerSample, bits);
            }
        }
    }

    // --- create the codec object ---
    ObjectRef codecObj = NULL;
    if (pMsg(msgCreate, const_cast<unsigned char*>(pUUIDProp->data.data()), &codecObj) != errNone || codecObj == NULL)
    {
        Fail("failed to create the codec object");
        return 1;
    }

    pMsg(msgCodecSetCallback, codecObj, &g_Host.callbackObj);

    // --- init: Resolve tells the codec what PCM it will get ---
    printf("\n--- msgCodecInit ---\n");
    HostObject initProps(objProps);
    SetProp(&initProps, pIOPropBitDepth, propTypeUInt32, &opts.bitDepth, 1);
    SetProp(&initProps, pIOPropSamplingRate, propTypeUInt32, &opts.samplingRate, 1);
    SetProp(&initProps, pIOPropNumChannels, propTypeUInt32, &opts.numChannels, 1);
    uint32_t trackIdx = 0;
    SetProp(&initProps, pIOPropTrackIdx, propTypeUInt32, &trackIdx, 1);
    uint8_t isFloat = 0;
    SetProp(&initProps, pIOPropIsFloat, propTypeUInt8, &isFloat, 1);

    StatusCode sts = pMsg(msgCodecInit, codecObj, &initProps);
    if (sts != errNone)
    {
        Fail("msgCodecInit returned %d - Resolve logs this as "
             "'Failed to init the codec object' and renders the file without audio", static_cast<int>(sts));
        return 1;
    }

    // --- open: the settings buffer, and where the codec config comes back ---
    printf("\n--- msgCodecOpen ---\n");
    HostObject openBuf(objBuffer);
    SetProp(&openBuf, "aud_enc_bitrate", propTypeInt32, &opts.bitRateKbps, 1);
    SetProp(&openBuf, pIOPropBitDepth, propTypeUInt32, &opts.bitDepth, 1);
    SetProp(&openBuf, pIOPropSamplingRate, propTypeUInt32, &opts.samplingRate, 1);
    SetProp(&openBuf, pIOPropNumChannels, propTypeUInt32, &opts.numChannels, 1);
    SetProp(&openBuf, pIOPropTrackIdx, propTypeUInt32, &trackIdx, 1);
    SetProp(&openBuf, pIOPropIsFloat, propTypeUInt8, &isFloat, 1);
    const std::string path = opts.outPrefix + ".mp4";
    SetProp(&openBuf, pIOPropPath, propTypeString, path.c_str(), static_cast<int>(path.size()));

    sts = pMsg(msgCodecOpen, codecObj, &openBuf);
    if (sts != errNone)
    {
        Fail("msgCodecOpen returned %d", static_cast<int>(sts));
        return 1;
    }
    PrintProps(&openBuf, "properties after open");

    // The codec config is what ends up in the MP4 'esds' atom. Without it
    // players cannot set up an AAC decoder and the track plays silent.
    std::vector<uint8_t> cookie;
    const Property* pCookie = openBuf.Find(pIOPropMagicCookie);
    if (pCookie == NULL || pCookie->data.empty())
    {
        Fail("the plugin published no '%s' - the MP4 'esds' atom will have no "
             "AudioSpecificConfig and VLC/Resolve will not decode the track", pIOPropMagicCookie);
    }
    else
    {
        cookie = pCookie->data;
        const Property* pCookieType = openBuf.Find(pIOPropMagicCookieType);
        printf("\n  codec config: %zu bytes [%s], type %s\n", cookie.size(), HexDump(cookie).c_str(),
               (pCookieType != NULL) ? FourCCToString(pCookieType->AsUInt32()).c_str() : "<missing>");

        // Decode the AudioSpecificConfig header so the report shows whether it
        // actually describes the stream we are encoding.
        if (cookie.size() >= 2)
        {
            static const uint32_t s_Rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
                                                16000, 12000, 11025, 8000, 7350, 0, 0, 0 };
            const uint32_t objectType = static_cast<uint32_t>(cookie[0] >> 3);
            const uint32_t freqIdx = static_cast<uint32_t>(((cookie[0] & 0x07) << 1) | (cookie[1] >> 7));
            const uint32_t chanCfg = static_cast<uint32_t>((cookie[1] >> 3) & 0x0F);
            printf("  AudioSpecificConfig: objectType=%u (2 = AAC-LC), samplingFrequencyIndex=%u (%u Hz), channelConfiguration=%u\n",
                   objectType, freqIdx, (freqIdx < 16) ? s_Rates[freqIdx] : 0, chanCfg);
            if (objectType != 2)
            {
                Fail("codec config does not describe AAC-LC (objectType=%u)", objectType);
            }
            if ((freqIdx < 16) && (s_Rates[freqIdx] != opts.samplingRate))
            {
                Fail("codec config sampling rate %u does not match the stream (%u)",
                     (freqIdx < 16) ? s_Rates[freqIdx] : 0, opts.samplingRate);
            }
            if ((chanCfg != opts.numChannels) && (chanCfg != 0))
            {
                Fail("codec config channel configuration %u does not match the stream (%u)", chanCfg, opts.numChannels);
            }
        }
    }

    // --- feed PCM ---
    printf("\n--- encoding %.2fs of %u Hz / %u ch / %u bit PCM ---\n",
           opts.durationSec, opts.samplingRate, opts.numChannels, opts.bitDepth);

    const uint64_t totalSamples = static_cast<uint64_t>(opts.durationSec * opts.samplingRate);
    uint64_t sent = 0;
    while (sent < totalSamples)
    {
        const size_t chunk = static_cast<size_t>(((totalSamples - sent) < opts.chunkSamples) ? (totalSamples - sent) : opts.chunkSamples);
        HostObject* pBuf = new HostObject(objBuffer);
        FillPCM(pBuf->buffer, opts, sent, chunk);

        const int64_t pts = static_cast<int64_t>(sent);
        const int64_t duration = static_cast<int64_t>(chunk);
        SetProp(pBuf, pIOPropPTS, propTypeInt64, &pts, 1);
        SetProp(pBuf, pIOPropDuration, propTypeInt64, &duration, 1);
        SetProp(pBuf, pIOPropBitDepth, propTypeUInt32, &opts.bitDepth, 1);
        SetProp(pBuf, pIOPropSamplingRate, propTypeUInt32, &opts.samplingRate, 1);
        SetProp(pBuf, pIOPropNumChannels, propTypeUInt32, &opts.numChannels, 1);

        sts = pMsg(msgCodecProcessData, codecObj, pBuf);
        if (sts != errNone)
        {
            Fail("msgCodecProcessData returned %d at sample %llu", static_cast<int>(sts),
                 static_cast<unsigned long long>(sent));
            break;
        }

        int newRef = 0;
        HostHandleMessage(msgRelease, pBuf, &newRef);
        sent += chunk;
    }

    const size_t packetsBeforeFlush = g_Host.packets.size();

    // End of stream. Resolve signals it with an invalid buffer object and then
    // flushes the codec.
    printf("\n--- end of stream (null buffer + msgCodecFlush) ---\n");
    pMsg(msgCodecProcessData, codecObj, static_cast<ObjectRef>(NULL));
    pMsg(msgCodecFlush, codecObj);

    const size_t flushPackets = g_Host.packets.size() - packetsBeforeFlush;

    // --- report ---
    printf("\n--- results ---\n");
    printf("  input:   %llu samples\n", static_cast<unsigned long long>(totalSamples));
    printf("  packets: %zu (%zu emitted during flush)\n", g_Host.packets.size(), flushPackets);

    if (g_Host.packets.empty())
    {
        Fail("the encoder produced no packets at all");
        return g_ExitCode;
    }

    size_t totalBytes = 0;
    size_t keyFrames = 0;
    size_t withPCMProps = 0;
    int64_t lastPTS = -1;
    bool ptsMonotonic = true;
    for (size_t i = 0; i < g_Host.packets.size(); ++i)
    {
        const OutputPacket& pkt = g_Host.packets[i];
        totalBytes += pkt.data.size();

        std::map<std::string, Property>::const_iterator it = pkt.props.find(pIOPropIsKeyFrame);
        if ((it != pkt.props.end()) && (it->second.AsUInt8() != 0))
        {
            ++keyFrames;
        }

        if ((pkt.props.find(pIOPropBitDepth) != pkt.props.end()) ||
            (pkt.props.find(pIOPropBitsPerSample) != pkt.props.end()) ||
            (pkt.props.find(pIOPropIsFloat) != pkt.props.end()))
        {
            ++withPCMProps;
        }

        it = pkt.props.find(pIOPropPTS);
        if (it != pkt.props.end())
        {
            const int64_t pts = it->second.AsInt64();
            if (pts <= lastPTS)
            {
                ptsMonotonic = false;
            }
            lastPTS = pts;
        }
    }

    const double encodedSeconds = static_cast<double>(g_Host.packets.size() * 1024) / opts.samplingRate;
    printf("  bytes:   %zu (%.0f kbps over %.2fs)\n", totalBytes,
           (totalBytes * 8.0 / 1000.0) / encodedSeconds, encodedSeconds);
    printf("  key frames: %zu / %zu\n", keyFrames, g_Host.packets.size());

    // Packets framed as ADTS carry the decoder configuration in the bitstream,
    // which is how the config survives hosts that drop the magic cookie.
    size_t adtsPackets = 0;
    size_t adtsBadLength = 0;
    for (size_t i = 0; i < g_Host.packets.size(); ++i)
    {
        if (IsADTS(g_Host.packets[i].data))
        {
            ++adtsPackets;
            if (ADTSFrameLength(g_Host.packets[i].data) != g_Host.packets[i].data.size())
            {
                ++adtsBadLength;
            }
        }
    }
    printf("  ADTS framed: %zu / %zu\n", adtsPackets, g_Host.packets.size());
    if ((adtsPackets != 0) && (adtsPackets != g_Host.packets.size()))
    {
        Fail("only %zu of %zu packets are ADTS framed - the framing must be consistent",
             adtsPackets, g_Host.packets.size());
    }
    if (adtsBadLength != 0)
    {
        Fail("%zu ADTS headers declare the wrong frame length", adtsBadLength);
    }

    printf("\n  first packet properties:\n");
    {
        HostObject tmp(objBuffer);
        tmp.props = g_Host.packets[0].props;
        for (std::map<std::string, Property>::const_iterator it = tmp.props.begin(); it != tmp.props.end(); ++it)
        {
            tmp.propOrder.push_back(it->first);
        }
        PrintProps(&tmp, "packet 0");
    }

    if (keyFrames != g_Host.packets.size())
    {
        Fail("only %zu of %zu packets are flagged as key frames - every AAC frame is a "
             "sync sample, a container that marks none of them can stop players from decoding the track",
             keyFrames, g_Host.packets.size());
    }

    if (withPCMProps != 0)
    {
        Fail("%zu compressed packets carry PCM-only properties (bitDepth/sampleBits/isFloat)", withPCMProps);
    }

    if (!ptsMonotonic)
    {
        Fail("packet timestamps are not strictly increasing");
    }

    // Every input sample must come back out: AAC frames hold 1024 samples, so
    // the packet count has to cover the input plus the encoder's priming frame.
    const uint64_t expectedMin = (totalSamples + 1023) / 1024;
    if (g_Host.packets.size() < expectedMin)
    {
        Fail("expected at least %llu packets for %llu samples, got %zu - the tail of the "
             "audio was dropped because the encoder was never drained",
             static_cast<unsigned long long>(expectedMin), static_cast<unsigned long long>(totalSamples),
             g_Host.packets.size());
    }

    // --- write the elementary stream so it can be inspected/remuxed ---
    const std::string esPath = opts.outPrefix + ".aac";
    FILE* pFile = fopen(esPath.c_str(), "wb");
    if (pFile != NULL)
    {
        for (size_t i = 0; i < g_Host.packets.size(); ++i)
        {
            fwrite(g_Host.packets[i].data.data(), 1, g_Host.packets[i].data.size(), pFile);
        }
        fclose(pFile);
        printf("\n  raw AAC written to %s\n", esPath.c_str());
    }

    if (!cookie.empty())
    {
        const std::string adtsPath = opts.outPrefix + ".adts.aac";
        pFile = fopen(adtsPath.c_str(), "wb");
        if (pFile != NULL)
        {
            for (size_t i = 0; i < g_Host.packets.size(); ++i)
            {
                WriteADTS(pFile, cookie, g_Host.packets[i].data);
            }
            fclose(pFile);
            printf("  playable ADTS stream written to %s\n", adtsPath.c_str());
        }
    }

    if (!cookie.empty())
    {
        const std::string cookiePath = opts.outPrefix + ".cookie";
        pFile = fopen(cookiePath.c_str(), "wb");
        if (pFile != NULL)
        {
            fwrite(cookie.data(), 1, cookie.size(), pFile);
            fclose(pFile);
            printf("  codec config written to %s\n", cookiePath.c_str());
        }
    }

    int newRef = 0;
    pMsg(msgRelease, codecObj, &newRef);
    pMsg(msgPluginTerminate);

    printf("\n%s\n", (g_ExitCode == 0) ? "PASS" : "FAILED");
    return g_ExitCode;
}
