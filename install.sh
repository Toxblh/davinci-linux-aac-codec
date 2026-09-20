#!/bin/bash
set -e

PLUGIN_BUNDLE="aac_encoder_plugin.dvcp.bundle"
PLUGIN_BUNDLE_FULL_PATH="$PLUGIN_BUNDLE/Contents/Linux-x86-64/aac_encoder_plugin.dvcp"
IOPLUGINS_DIR="${IOPLUGINS_DIR:-/opt/resolve/IOPlugins}"
PLUGIN_PATH="$IOPLUGINS_DIR/$PLUGIN_BUNDLE/Contents/Linux-x86-64"

if [ ! -f "$PLUGIN_BUNDLE_FULL_PATH" ]; then
  echo "Error: $PLUGIN_BUNDLE_FULL_PATH not found. Please build (./build.sh) or extract the plugin bundle first."
  exit 2
fi

# The plugin calls into FFmpeg at runtime. Check that the exact libraries it was
# built against are present - a missing one means Resolve silently drops the
# codec, and the wrong one means exports come out without audio.
missing=$(ldd "$PLUGIN_BUNDLE_FULL_PATH" | grep "not found" || true)
if [ -n "$missing" ]; then
  echo "Error: the plugin needs libraries that are not installed on this system:"
  echo "$missing" | sed 's/^/  /'
  echo
  echo "Install the matching FFmpeg runtime, or rebuild the plugin from source (./build.sh)."
  exit 10
fi

if ldd "$PLUGIN_BUNDLE_FULL_PATH" | grep -qE "libavcodec\.so\.60|libavutil\.so\.58"; then
  echo "Error: this build links against libavcodec.so.60 / libavutil.so.58 (FFmpeg 6.x)."
  echo "       Resolve ships its own stripped copies of those in /opt/resolve/libs, without"
  echo "       an AAC encoder, and they are loaded before yours - exports would have no audio."
  echo "       Rebuild against FFmpeg 7 or newer: ./build.sh"
  exit 11
fi

SUDO=""
if [ ! -w "$IOPLUGINS_DIR" ] && [ ! -w "$(dirname "$IOPLUGINS_DIR")" ]; then
  SUDO="sudo"
  echo "No write access to $IOPLUGINS_DIR, using sudo..."
fi

$SUDO mkdir -p "$PLUGIN_PATH"
$SUDO cp "$PLUGIN_BUNDLE_FULL_PATH" "$PLUGIN_PATH/"

echo "Plugin installed to $PLUGIN_PATH/aac_encoder_plugin.dvcp"
echo "Restart DaVinci Resolve, then pick AAC in Deliver > Audio > Codec."
