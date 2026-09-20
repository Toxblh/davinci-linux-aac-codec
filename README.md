# DaVinci Resolve FFmpeg AAC Audio Encoder Plugin

This project is a DaVinci Resolve audio encoder plugin for AAC using FFmpeg.
It builds a plugin compatible with the IOPlugins system of DaVinci Resolve Studio (Free doesn't support plugins) for Linux.

<p align="center">  
  <img style="width:400px;" src="./image.png" />
</p>

<p align="center">
  <a href="https://www.paypal.com/cgi-bin/webscr?cmd=_s-xclick&hosted_button_id=WUAAG2HH58WE4" title="Donate via Paypal"><img height="36px" src="https://github.com/Toxblh/MTMR/raw/master/Resources/support_paypal.svg" alt="PayPal donate button" /></a>
  <a href="https://www.buymeacoffee.com/toxblh" target="_blank"><img src="https://www.buymeacoffee.com/assets/img/custom_images/orange_img.png" alt="Buy Me A Coffee" height="36px" ></a>
  <a href="https://www.patreon.com/bePatron?u=9900748"><img height="36px"  src="https://c5.patreon.com/external/logo/become_a_patron_button.png" srcset="https://c5.patreon.com/external/logo/become_a_patron_button@2x.png 2x"></a>
</p>
<p align="center">
  <a href="https://www.donationalerts.com/r/toxblh" target="_blank"><img src="https://github.com/user-attachments/assets/84b50c9c-f135-4f88-97b4-3a9efe53e48f" alt="Donation Alrets" height="36px" ></a>
  <a href="https://boosty.to/toxblh" target="_blank"><img src="https://github.com/user-attachments/assets/4a6113a6-fd33-4f69-a104-5a61bd230e3e" alt="Boosty" height="36px" ></a>
</p>

## Features
- AAC-LC encoding using FFmpeg, in MP4 / MOV / MKV
- Bit rate selectable from 64 to 512 kbps
- 16 and 24 bit PCM input, 44.1 and 48 kHz, mono up to 5.1

## Requirements
- DaVinci Resolve Studio (FREE does NOT support plugins!)
- FFmpeg libraries — **any major version except 6.x** (see [FFmpeg version](#ffmpeg-version-matters))

## Install
- Download `aac_encoder_plugin-linux-bundle.tar.gz` from [Releases](https://github.com/Toxblh/davinci-linux-aac-codec/releases)
- Unpack
- Run `./install.sh`
- Restart Resolve, then choose **AAC (FFMpeg Plugin)** under Deliver → Audio → Codec

If the release binary does not match the FFmpeg on your distribution, build from source instead — it takes a few seconds.

------------

## Build

### Dependencies

```bash
# Debian / Ubuntu
sudo apt install build-essential pkg-config libavcodec-dev libavutil-dev

# Fedora
sudo dnf install gcc-c++ make pkgconf-pkg-config ffmpeg-devel

# Arch / CachyOS
sudo pacman -S base-devel ffmpeg
```

### Build and install

```bash
./build.sh      # builds bin/aac_encoder_plugin.dvcp and the .dvcp.bundle
./install.sh    # copies the bundle into /opt/resolve/IOPlugins
```

`make CXX=clang++ EXTRA_CXXFLAGS=-stdlib=libstdc++` builds with clang instead of g++.

### FFmpeg version matters

Resolve ships its own, cut-down FFmpeg in `/opt/resolve/libs`:

```
libavcodec.so.60    <- FFmpeg 6.x, with the AAC encoder removed
libavutil.so.58
```

Those libraries are loaded by the Resolve executable itself, before any plugin.
A plugin built against FFmpeg 6.x asks the loader for the same SONAMEs, gets
Resolve's copies, and `avcodec_find_encoder(AV_CODEC_ID_AAC)` returns NULL:

```
Plugin Error :: no AAC encoder in the loaded libavcodec...
Plugin Repository :: Failed to init the codec object ... with error -1
```

Resolve then renders the file **without an audio track**, which is what the
"AAC option is there but there is no sound" reports were.

Building against any other FFmpeg major version (5.1.x, 7.x, 8.x, 9.x) keeps the
SONAMEs distinct, both libraries live side by side, and the plugin uses the
system one. The build refuses FFmpeg 6.x with an explanatory `#error`, and
`build.sh` / `install.sh` check the linked libraries too.

## Verifying without Resolve

`tools/test_host` is a small stand-alone host: it loads the plugin through the
same IOPlugin message API Resolve uses, runs a complete encode and reports
everything the plugin publishes back to the host.

```bash
make test-host
./tools/run_tests.sh          # full matrix: rates, channel counts, bit depths, bit rates
```

A single run, with playable output:

```bash
bin/test_host --out /tmp/aactest --rate 48000 --channels 2 --bitrate 192
ffplay /tmp/aactest.adts.aac
```

## Troubleshooting

**Exported file has an AAC track but no sound anywhere except ffplay.**
Check the decoder configuration in the file:

```bash
ffprobe -v error -select_streams a:0 \
        -show_entries stream=codec_name,profile,extradata_size out.mp4
```

`profile=-1` and `extradata_size=0` mean the MP4 `esds` atom has no
AudioSpecificConfig — a player cannot set up an AAC decoder from that. A
working export reports `profile=LC` with a non-zero `extradata_size`.

**Resolve's log** is at `/opt/resolve/logs/rollinglog.txt`; the plugin writes
lines prefixed `AAC Plugin ::` there, including which libavcodec it ended up
using and the AudioSpecificConfig it handed to Resolve.

### Debug environment variables

Set these before starting Resolve.

| Variable | Default | Effect |
| --- | --- | --- |
| `DVAAC_ADTS` | `1` | Frame packets as ADTS so the muxer can recover the decoder config. `0` emits raw AAC frames, which only works if the host honours the magic cookie |
| `DVAAC_COOKIE` | `esds` | How the decoder config is published: `esds` (fourCC `'esds'`), `raw` (fourCC 0), `none` (do not publish) |
| `DVAAC_BITEXACT` | `1` | Keeps the encoder's version string out of the first packet and makes exports reproducible. `0` restores FFmpeg's default |
| `DVAAC_OPTS` | — | Extra encoder options, e.g. `DVAAC_OPTS="aac_pns=0,aac_is=0"` |
| `DVAAC_DUMP` | — | Path prefix; writes `<prefix>.aac` (the elementary stream) and `<prefix>.asc` (the codec config) during the render |

## How the audio path works

1. Resolve calls `DoInit` with the PCM format it will deliver, then `DoOpen`
   with the render settings. `DoOpen` is where the encoder is created — that is
   the first moment the user's bit rate is known.
2. Packets are framed as **ADTS**. This is the part that makes the export
   decodable, and it deserves an explanation — see below.
3. The encoder's `extradata` (the AAC AudioSpecificConfig) is also published as
   `pIOPropMagicCookie` + `pIOPropMagicCookieType`, which is the documented
   channel for codec configuration. Resolve 20 does not forward it for audio
   codecs, but it costs nothing and is what a correct host would use.
4. Interleaved PCM arrives through `DoProcess`, is converted to planar float,
   buffered into 1024-sample frames and encoded.
5. End of stream arrives as an *invalid* buffer object (not a NULL pointer),
   and `DoFlush` follows. Both drain the encoder, which otherwise drops the
   last packets of every export.
6. Packets are sent back with timestamps, duration and a key-frame flag, and
   with no PCM-only properties on them. The AAC priming delay is reported once,
   through `pIOPropDecoderDelay`.

### Why the packets are ADTS framed

An MP4 audio track keeps the AAC decoder configuration in the `esds` atom.
Resolve accepts `pIOPropMagicCookie` from the plugin — `SetProperty` returns
`errNone` — but never hands it to its muxer for an audio track, so the `esds`
comes out without a `DecoderSpecificInfo`:

```
03 80 80 80 1b 00 02 00 04 80 80 80 0d 40 15 ... 06 80 80 80 01 02
ES_Descriptor        DecoderConfigDescriptor        SLConfigDescriptor
                                            no tag 05 in between
```

`ffprobe` reports that as `profile=-1, extradata_size=0`. FFmpeg can still
guess a configuration from the raw frames, which is why such files play in
ffplay — VLC, Resolve's own importer and most other players cannot, and the
track is silent.

The `03 80 80 80` descriptor length encoding above is FFmpeg's, from
`libavformat/movenc.c`: Resolve muxes MP4/MOV with the FFmpeg it bundles in
`/opt/resolve/libs`. That muxer inspects the first packets of an AAC track,
and when it finds ADTS headers it inserts the `aac_adtstoasc` bitstream filter
— which strips the headers, derives the AudioSpecificConfig from them and
hands it back to the muxer for the `esds`.

So the plugin puts the configuration where the muxer will definitely look: in
the bitstream. The file that comes out is ordinary, standard MP4 with a
complete `esds` and no ADTS headers left in it. `DVAAC_ADTS=0` turns the
framing off for a host that does honour the magic cookie.

---

## License
GPLv3
