# DaVinci Resolve AAC Plugin - Crash Fixes

## Summary
This document describes the critical bugs that were fixed to prevent DaVinci Resolve from crashing when loading the AAC audio encoder plugin.

## Fixed Issues

### 1. Critical Ring Buffer Overflow Bug
**Location:** `audio_encoder.cpp` - `AddPCMToRingBuffer()` function

**Problem:**
The ring buffer fill counter (`m_ringBufferFill`) was incrementing beyond bounds. The original logic was:
```cpp
for (size_t i = 0; i < samples; ++i) {
    for (size_t ch = 0; ch < m_channels; ++ch) {
        if (m_ringBufferFill < m_frameSize)
            m_pcmRingBuffer[ch][m_ringBufferFill] = planarPCM[ch][i];
    }
    m_ringBufferFill++;  // ALWAYS incremented, even when buffer was full!
}
```

This caused `m_ringBufferFill` to grow unbounded, leading to memory corruption and crashes.

**Fix:**
```cpp
for (size_t i = 0; i < samples; ++i) {
    if (m_ringBufferFill < m_frameSize) {
        for (size_t ch = 0; ch < m_channels; ++ch) {
            m_pcmRingBuffer[ch][m_ringBufferFill] = planarPCM[ch][i];
        }
        m_ringBufferFill++;  // Only increment when we actually write data
    }
}
```

### 2. Missing NULL Checks for FFmpeg Allocations
**Location:** `audio_encoder.cpp` - `DoInit()` function

**Problem:**
FFmpeg allocation functions (`av_frame_alloc()`, `av_packet_alloc()`, `avcodec_alloc_context3()`) can return NULL on failure, but the code didn't check for this before using the pointers.

**Fix:**
Added proper NULL checks and error handling for:
- `avcodec_alloc_context3()` - codec context allocation
- `av_frame_alloc()` - frame allocation
- `av_packet_alloc()` - packet allocation
- `av_channel_layout_copy()` - channel layout copy
- `av_frame_get_buffer()` - frame buffer allocation

All failures now properly clean up allocated resources and return `errFail`.

### 3. Missing NULL Checks in DoProcess()
**Location:** `audio_encoder.cpp` - `DoProcess()` function

**Problem:**
Temporary frames allocated with `av_frame_alloc()` during processing weren't checked for NULL before use.

**Fix:**
Added NULL checks after every `av_frame_alloc()` call with proper error logging and cleanup.

### 4. Duplicate Initialization Code
**Location:** `audio_encoder.cpp` - `DoInit()` function (lines 197-200)

**Problem:**
The following lines were duplicated, setting values that were already set:
```cpp
m_ffmpegCtx->frame_size = m_ffmpegCtx->codecCtx->frame_size;
m_ffmpegCtx->pts = 0;
```

**Fix:**
Removed the duplicate lines.

### 5. Added Safety Validation in DoProcess()
**Location:** `audio_encoder.cpp` - `DoProcess()` function

**Problem:**
No validation that initialization was properly completed before processing.

**Fix:**
Added validation checks:
- Verify FFmpeg context exists
- Verify channels and frame size are valid (non-zero)
- Verify ring buffer is properly initialized
- Added NULL checks in ring buffer helper functions

### 6. Build System Fix
**Location:** `.mk.defs` and `Makefile`

**Problem:**
Build system was configured for `clang++` but used g++-specific flags.

**Fix:**
- Changed compiler from `clang++` to `g++` in `.mk.defs`
- Removed clang-specific `-stdlib=libstdc++` flag from Makefile
- Removed unnecessary C++ include paths

## Testing Recommendations

After installing the fixed plugin:

1. **Basic Load Test:** Open DaVinci Resolve and verify it doesn't crash on startup
2. **Codec Selection Test:** Try to select the AAC codec in export settings
3. **Export Test:** Export a simple video with AAC audio encoding
4. **Edge Cases:** Test with various sample rates (44100, 48000) and bit depths (16, 24)

## Installation

To install the fixed plugin:

```bash
sudo ./install.sh
```

The plugin will be installed to `/opt/resolve/IOPlugins/`.

## Notes

- All fixes maintain backward compatibility with the plugin API
- Error logging has been improved for debugging
- Memory management is now safer with proper cleanup on failure paths
- The plugin should now load and run without crashing DaVinci Resolve