AAC Encoder Plugin for DaVinci Resolve (Linux)
===============================================

This archive contains:
- aac_encoder_plugin.dvcp.bundle/ (plugin bundle folder)
- install.sh (installer script)
- README.txt (this file)

How to install:
---------------
Run the installer. The plugin will be installed to /opt/resolve/IOPlugins:
   ./install.sh

Or copy the aac_encoder_plugin.dvcp.bundle folder to /opt/resolve/IOPlugins yourself.

Restart DaVinci Resolve afterwards, then pick "AAC (FFMpeg Plugin)" in
Deliver > Audio > Codec.

Requirements:
-------------
- DaVinci Resolve Studio (FREE does NOT support plugins!)
- FFmpeg shared libraries, any major version except 6.x

About the FFmpeg version:
-------------------------
Resolve bundles its own stripped FFmpeg 6.x (libavcodec.so.60 / libavutil.so.58)
in /opt/resolve/libs, and that copy has no AAC encoder. A plugin built against
FFmpeg 6.x ends up using Resolve's copy and exports come out silent, so this
build deliberately links against a different FFmpeg major version.

install.sh checks this for you. If it reports missing libraries, build the
plugin from source against your own distribution's FFmpeg:

   https://github.com/Toxblh/davinci-linux-aac-codec
   ./build.sh && ./install.sh
