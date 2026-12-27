/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <atomic>
#include <optional>
#include <vector>

#include "Stream.h"
#include "alsa/UtilsAlsa.h"

namespace aidl::android::hardware::audio::core {

// Base class for implementations that use TinyAlsa.
// Contains code common to both the direct ALSA path (StreamAlsa) and the
// MonoPipe + I/O thread path (StreamAlsaMonoPipe).
// This class does not define a complete stream implementation and should never
// be used on its own. Derived classes must provide implementations for
// standby(), start(), transfer(), and shutdown().
class StreamAlsaBase : public StreamCommonImpl {
  public:
    StreamAlsaBase(StreamContext* context, const Metadata& metadata, int readWriteRetries);
    ~StreamAlsaBase();

    // Methods of 'DriverInterface'.
    ::android::status_t init(DriverCallbackInterface* callback) override;
    ::android::status_t drain(StreamDescriptor::DrainMode) override;
    ::android::status_t flush() override;
    ::android::status_t pause() override;
    ::android::status_t standby() override = 0;
    ::android::status_t start() override = 0;
    ::android::status_t transfer(void* buffer, size_t frameCount, size_t* actualFrameCount,
                                 int32_t* latencyMs) override = 0;
    ::android::status_t refinePosition(StreamDescriptor::Position* position) override;
    void shutdown() override = 0;
    ndk::ScopedAStatus setGain(float gain) override;

  protected:
    // Called from 'start' to initialize 'mAlsaDeviceProxies', the vector must be non-empty.
    virtual std::vector<alsa::DeviceProfile> getDeviceProfiles() = 0;

    // Helper used by subclass start() implementations to open ALSA device proxies.
    // Returns ::android::NO_INIT if no proxies could be opened, ::android::OK otherwise.
    ::android::status_t openDeviceProxies(std::vector<alsa::DeviceProxy>* proxies);
    // Whether the opened built-in PCM takes another format or channel count than the stream's, so
    // the data is converted on its way.
    bool isHwConversionNeeded() const;
    // The size of a frame as the opened PCM takes it, valid when 'isHwConversionNeeded'.
    size_t getHwFrameSizeBytes() const;
    // The frames a built-in PCM's buffer holds: the stream's buffer for capture, and
    // 'kOutputPcmBuffers' of them for playback.
    size_t getPcmBufferFrames() const;

    // A built-in playback PCM holds two of the stream's buffers. AudioFlinger writes one buffer
    // (20 ms) at a time, and the write blocks until the PCM has room for it. When one of its
    // tracks has nothing ready (speech at the end of a sentence, a game's sound starting late),
    // AudioFlinger waits a whole buffer before it writes the mix, for that track to catch up. A PCM
    // that held a single buffer ran dry during that wait and the sound card restarted, a click
    // right after speech with other sounds playing (#603: one every few seconds in a game for the
    // blind, on the speakers and the headphone jack alike). The second buffer outlasts the wait,
    // for 20 ms more delay.
    static constexpr size_t kOutputPcmBuffers = 2;

    const size_t mBufferSizeFrames;
    const size_t mFrameSizeBytes;
    const int mSampleRate;
    const bool mIsInput;
    const std::optional<struct pcm_config> mConfig;
    const int mReadWriteRetries;
    // What a built-in PCM was opened with, which can differ from the stream's format or channel
    // count (SOF DMICs, the Steam Deck's S32-only NAU8821 playback); the data is converted on its
    // way. Set by openDeviceProxies() for an attached device, empty for an external one.
    std::optional<struct pcm_config> mHwConfig;

    std::atomic<float> mGain = 1.0;

    // Opened ALSA device proxies. Populated by start(), cleared by standby()/shutdown().
    std::vector<alsa::DeviceProxy> mAlsaDeviceProxies;
};

}  // namespace aidl::android::hardware::audio::core
