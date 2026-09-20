#!/bin/bash
set -e

# Build the plugin and package it into the bundle layout Resolve expects.
make clean
make -j"$(nproc)"
make bundle

BUNDLE="aac_encoder_plugin.dvcp.bundle/Contents/Linux-x86-64/aac_encoder_plugin.dvcp"

echo
echo "Linked against:"
ldd "$BUNDLE" | grep -E "libav(codec|util)" || true

if ldd "$BUNDLE" | grep -qE "libavcodec\.so\.60|libavutil\.so\.58"; then
  echo
  echo "WARNING: this build uses the same FFmpeg SONAMEs that DaVinci Resolve"
  echo "         bundles in /opt/resolve/libs. Resolve's copy has no AAC encoder"
  echo "         and will win at load time, so exports would come out silent."
  exit 1
fi
