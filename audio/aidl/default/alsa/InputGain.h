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

#include <array>
#include <cstddef>
#include <optional>
#include <string>

#include <android-base/properties.h>

#include "alsa/UtilsAlsa.h"

namespace aidl::android::hardware::audio::core::alsa {

// The sensitivity of a microphone, set by the person in the Sound panel (PcSound): a gain in dB for
// one microphone, from kMinDb to kMaxDb, 0 when unset.
//
// PcSound keeps the gain of each microphone and writes those of the connected ones to kProperty,
// "key:dB" pairs separated by commas ("mic:6,headset:-3,usb2_0:12"). The key names the microphone as
// the HAL sees it: "mic" for the built-in one, "headset" for the sound card's jack, "usb<card>_<device>"
// for a USB microphone's PCM. The property is read on every buffer, so a change applies to a recording
// that is already running.
//
// The gain is applied in software, in float, and moves to a new value over kRampSeconds so a change
// does not click. A peak limiter (alsa::PeakLimiter) follows a gain over 0 dB, so a louder microphone
// never clips: close speech or a tap is pulled under full scale instead of being cut. It is a level,
// not processing, so it also applies to a recording that asks for raw sound. It runs on the stream's
// worker thread and allocates nothing after configure().
//
// Why not the codec's own gain controls: they differ on every sound card (HD Audio's "Capture Volume"
// shared by the jack and the built-in microphone plus a "Mic Boost" per pin, SOF's DMIC PGA, a USB
// microphone's "Mic Capture Volume" or none), pc-audio.sh already sets them to the levels Linux uses
// (#514), and a table of them per card would be a per-device list.
class InputGain {
  public:
    static constexpr const char* kProperty = "sys.pc.audio.mic_gain";
    static constexpr float kMinDb = -12.0f;
    static constexpr float kMaxDb = 24.0f;
    static constexpr unsigned int kMaxChannels = 8;

    // Prepares for a recording from the microphone `key` (empty: none of the above, left as it is),
    // in `format` with `channels` interleaved channels. Returns false when it will not process it.
    bool configure(const std::string& key, enum pcm_format format, unsigned int channels,
                   unsigned int sampleRate);
    // Applies the microphone's current gain to `frames` interleaved frames in place.
    void process(void* buffer, size_t frames);
    // Ends the recording; returns one line for the log when a gain was applied, else empty.
    std::string finish();

    // The gain of `key` in `value` (kProperty's format), clamped to the range, 0 when absent.
    static float findGainDb(const std::string& value, const std::string& key);

  private:
    static constexpr float kRampSeconds = 0.02f;
    static constexpr size_t kBlockFrames = 256;

    template <typename Codec>
    void processAs(uint8_t* data, size_t frames);
    float readTargetGain();

    ::android::base::CachedProperty mSetting{kProperty};
    std::string mKey;
    enum pcm_format mFormat = PCM_FORMAT_INVALID;
    unsigned int mChannels = 0;
    bool mIsConfigured = false;
    float mTargetGain = 1.0f;
    float mGain = 1.0f;
    float mRampStep = 0.0f;  // the most the gain moves in one frame
    std::optional<PeakLimiter> mLimiter;
    std::array<float, kBlockFrames * kMaxChannels> mBlock{};

    // For the log.
    float mLowestDb = 0.0f;
    float mHighestDb = 0.0f;
    bool mWasApplied = false;
};

}  // namespace aidl::android::hardware::audio::core::alsa
