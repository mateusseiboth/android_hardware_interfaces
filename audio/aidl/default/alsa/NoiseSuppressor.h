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

#include <cstddef>
#include <cstdint>
#include <vector>

#include <android-base/properties.h>

#include "alsa/UtilsAlsa.h"

struct DenoiseState;
struct resampler_itfe;

namespace aidl::android::hardware::audio::core::alsa {

// The microphone noise cancellation of the desktop effects ("Studio mic" in SystemUI's camera and
// microphone panel, "Mic noise cancellation" in the volume panel). SystemUI keeps it per user in
// Settings.Secure "desktop-effects-studio-mic", which the HAL cannot read; system_server copies the
// current user's choice to kProperty, and this reads that property on every buffer, so the switch
// takes effect in a recording that is already running. Off unless the person turns it on.
//
// While it is on, a recording goes through RNNoise (external/rnnoise, Xiph.Org, BSD-3-Clause): a
// recurrent network that estimates the speech in 10 ms frames of 480 mono samples at 48 kHz and
// takes the rest off. The recording's channels are mixed to mono (the mean of the first two, as a
// mono stream from a stereo PCM), denoised, and the result goes to every channel. A recording at
// another rate is resampled to 48 kHz and back (Speex resampler, through libaudioutils). Reads
// that are not whole frames add one frame of delay (10 ms), the first time the output runs short;
// reads of whole frames at 48 kHz add none. Samples go through 16 bits on the way.
//
// It is set aside while a recording asks for raw sound (UNPROCESSED, or VOICE_RECOGNITION, which
// the CDD wants without noise reduction), like the built-in microphone's processing (#514). It runs
// on the stream's worker thread and allocates only when it is turned on during a recording.
class NoiseSuppressor {
  public:
    static constexpr const char* kProperty = "persist.sys.pc.audio.studio_mic";

    NoiseSuppressor();
    ~NoiseSuppressor();
    NoiseSuppressor(const NoiseSuppressor&) = delete;
    NoiseSuppressor& operator=(const NoiseSuppressor&) = delete;

    // Prepares for a recording in `format` with `channels` interleaved channels at `sampleRate`,
    // read `maxFrames` at a time at most. Returns false for one it does not take; process() then
    // leaves the recording as it is.
    bool configure(enum pcm_format format, unsigned int channels, unsigned int sampleRate,
                   size_t maxFrames);
    // Denoises `frames` interleaved frames in place while the setting is on and the recording
    // does not ask for raw sound.
    void process(void* buffer, size_t frames, bool isRawCapture);
    // Ends the recording and frees what it used; logs what it did when the setting was on during
    // the recording.
    void finish();

  private:
    // Samples waiting between two stages, oldest first.
    struct Fifo {
        std::vector<int16_t> data;
        size_t head = 0;

        size_t size() const { return data.size() - head; }
        const int16_t* front() const { return data.data() + head; }
        void clear();
        void push(const int16_t* samples, size_t count);
        // Puts `count` zeros before the oldest sample.
        void pushFrontZeros(size_t count);
        void pop(int16_t* out, size_t count);
        void drop(size_t count);
    };

    static constexpr unsigned int kRate = 48000;  // RNNoise's only sample rate
    static constexpr size_t kFrame = 480;         // rnnoise_get_frame_size(), 10 ms

    bool isResampled() const { return mSampleRate != kRate; }
    void start();
    void stop(const char* why);
    void release();
    void pushInput(const int16_t* samples, size_t count);
    void denoiseFrames();
    void pullOutput(int16_t* out, size_t count);
    // Resamples all of `in` with `resampler` into `mResampled`, returns the frames it gave.
    size_t resample(resampler_itfe* resampler, const int16_t* in, size_t count);

    ::android::base::CachedBoolProperty mSetting{kProperty};
    bool mIsConfigured = false;
    enum pcm_format mFormat = PCM_FORMAT_S16_LE;
    unsigned int mChannels = 0;
    unsigned int mSampleRate = 0;
    size_t mMaxFrames = 0;

    bool mIsActive = false;
    bool mWasActive = false;  // during this recording, for the log
    DenoiseState* mDenoiser = nullptr;
    resampler_itfe* mUpsampler = nullptr;    // the recording's rate to 48 kHz
    resampler_itfe* mDownsampler = nullptr;  // 48 kHz back to the recording's rate
    // The delay added the first time the output ran short: a frame at the recording's rate, plus
    // the resamplers' rounding.
    size_t mLatencyFrames = 0;
    bool mIsLatencyAdded = false;

    std::vector<int16_t> mMono;       // a buffer of the recording mixed to mono
    std::vector<int16_t> mResampled;  // a resampler's output
    std::vector<int16_t> mDenoised;   // a frame out of RNNoise
    std::vector<float> mFrame;        // the frame RNNoise works on
    Fifo mInput;                      // 48 kHz mono, waiting for a whole frame
    Fifo mOutput;                     // denoised, at the recording's rate

    // For the log.
    size_t mDenoisedFrames = 0;
    double mVoiceProbabilitySum = 0.0;
    size_t mShortOutputs = 0;  // times the output ran short after the delay was added
};

}  // namespace aidl::android::hardware::audio::core::alsa
