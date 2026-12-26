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
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "alsa/UtilsAlsa.h"

namespace aidl::android::hardware::audio::core::primary {

// What a recording from a PC's built-in microphone goes through before it reaches the app (#514).
//
// A laptop's built-in microphone is often a DMIC with no analog gain in front of it. On the Lenovo
// 500e Gen 2 (Gemini Lake, SOF DMIC, its PGA already at +12 dB) speech at the usual distance came
// in at about -52 dBFS RMS over a -70 dBFS floor, with a steady hum at 111 and 120 Hz at -37 dBFS,
// and close speech or a tap on the chassis still reached 0 dBFS: a fixed gain would have clipped
// those. So, in this order:
//  1. A high-pass filter: a 6th order elliptic, three biquads, flat (0.5 dB ripple) from 150 Hz
//     up and at least 50 dB down at 125 Hz and below. A 4th order Butterworth at 150 Hz takes only
//     8 to 11 dB off 111-120 Hz, which left the hum louder than the voice; the level control would
//     then have measured and raised the hum.
//  2. A level control that brings speech towards kTargetDbfs, with 0 to kMaxGainDb of gain. It
//     measures 10 ms blocks of the filtered sound. A block counts as speech when it is
//     kGateMarginDb over the noise floor (the quietest block of the last 2 s); the gain only moves
//     on speech, so it holds in silence and does not raise the floor. On speech it rises slowly
//     (kRiseDbPerSecond), falls faster when speech is louder than the target (kFallDbPerSecond),
//     and faster still when peaks stay over kPeakCeilingDbfs. A single tap is left to the limiter.
//  3. A peak limiter (alsa::PeakLimiter), so the output never goes over full scale.
//
// The gain a recording ends with is where the next one starts. Everything runs on the stream's
// worker thread and allocates nothing after configure().
class BuiltInMicProcessor {
  public:
    // Prepares for a recording in `format` with `channels` interleaved channels. Returns false for
    // a format or channel count it does not process; the recording is then left as it is.
    bool configure(enum pcm_format format, unsigned int channels, unsigned int sampleRate);
    // Starts the filters and the measurements over, keeping the gain, for audio that does not
    // follow the last processed frame (processing resumed after a raw capture).
    void restart();
    // Processes `frames` interleaved frames in place, in the configured format.
    void process(void* buffer, size_t frames);
    // Saves the gain for the next recording and returns a summary of this one for the log.
    std::string finish();
    // What is applied, one line for the log when a recording starts.
    std::string describe() const;
    // True once every kReportSeconds of processed audio; report() then gives the current state.
    bool isReportDue() const { return mFramesSinceReport >= mReportFrames; }
    std::string report();

    static constexpr unsigned int kMaxChannels = 8;

  private:
    struct Biquad {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    };
    struct BiquadState {
        double z1 = 0.0, z2 = 0.0;
    };
    static constexpr size_t kSections = 3;

    static constexpr float kHighPassHz = 150.0f;
    static constexpr float kPassbandRippleDb = 0.5f;
    static constexpr float kTargetDbfs = -20.0f;
    static constexpr float kMaxGainDb = 30.0f;
    static constexpr float kMinGainDb = 0.0f;
    static constexpr float kInitialGainDb = 8.0f;  // before any recording, as WebRTC's AGC2
    static constexpr float kRiseDbPerSecond = 10.0f;
    static constexpr float kFallDbPerSecond = 20.0f;
    static constexpr float kPeakCeilingDbfs = -3.0f;
    static constexpr float kPeakFallDbPerSecond = 40.0f;
    static constexpr unsigned int kPeakBlocks = 2;  // blocks in a row over the ceiling
    static constexpr float kGateMarginDb = 10.0f;
    static constexpr float kGateDbfs = -80.0f;      // never speech below this
    static constexpr float kSilenceDbfs = -110.0f;  // digital silence, not the floor
    static constexpr float kBlockSeconds = 0.01f;
    static constexpr float kFloorWindowSeconds = 0.25f;
    static constexpr size_t kFloorWindows = 8;
    // The first non-silent half second is not measured: a DMIC's unmute ramp would set the floor.
    static constexpr float kWarmupSeconds = 0.5f;
    static constexpr float kSpeechLevelSeconds = 0.5f;
    static constexpr float kSpeechStepDb = 12.0f;  // most a block moves the speech level
    static constexpr float kGainSmoothingSeconds = 0.01f;
    static constexpr float kReportSeconds = 30.0f;

    // The gain the last recording from the built-in microphone ended with, where the next starts.
    static std::atomic<float> sLastGainDb;

    template <typename Codec>
    void processAs(uint8_t* data, size_t frames);
    void processFrame(float* frame);
    void endBlock();
    void updateFloor(float blockDb);
    void updateGain(float blockDb, float blockPeak);
    std::string state() const;

    enum pcm_format mFormat = PCM_FORMAT_INVALID;
    unsigned int mChannels = 0;
    unsigned int mSampleRate = 0;
    std::array<Biquad, kSections> mSections{};
    std::array<std::array<BiquadState, kSections>, kMaxChannels> mStates{};
    std::optional<alsa::PeakLimiter> mLimiter;

    size_t mBlockFrames = 1;
    float mBlockSeconds = kBlockSeconds;
    size_t mFramesInBlock = 0;
    double mBlockSquares = 0.0;
    float mBlockPeak = 0.0f;
    size_t mWarmupBlocks = 0;
    size_t mNonSilentBlocks = 0;
    size_t mFloorWindowBlocks = 1;
    size_t mBlocksInFloorWindow = 0;
    float mFloorWindowMin = 0.0f;
    bool mHasFloorWindowMin = false;
    std::array<float, kFloorWindows> mFloorMins{};
    size_t mFloorMinCount = 0;
    size_t mFloorMinNext = 0;
    float mFloorDb = 0.0f;
    float mSpeechDb = 0.0f;
    bool mHasSpeech = false;
    float mSpeechAlpha = 0.0f;
    unsigned int mBlocksOverCeiling = 0;

    float mGainDb = kInitialGainDb;
    float mTargetGain = 1.0f;
    float mSmoothedGain = 1.0f;
    float mGainSmoothing = 1.0f;

    // For the log.
    size_t mReportFrames = 1;
    size_t mFramesSinceReport = 0;
    uint64_t mBlocks = 0;
    uint64_t mSpeechBlocks = 0;
    float mLowestGainDb = kInitialGainDb;
    float mHighestGainDb = kInitialGainDb;
};

}  // namespace aidl::android::hardware::audio::core::primary
