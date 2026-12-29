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

#define LOG_TAG "AHAL_NoiseSuppressor"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>

#include <Log.h>
#include <audio_utils/resampler.h>
#include <rnnoise.h>

#include "alsa/NoiseSuppressor.h"

namespace aidl::android::hardware::audio::core::alsa {

namespace {

constexpr unsigned int kMinRate = 8000;
constexpr unsigned int kMaxRate = 192000;
constexpr unsigned int kMaxChannels = 8;  // as convertPcm()
// Frames a resampler's output may differ from the exact ratio by, on each call.
constexpr size_t kResamplerSlack = 16;

// RNNoise fills its FFT and DCT tables on the first frame any instance processes, without a lock;
// two recordings starting together would fill them at the same time. Done once here instead.
void initRnnoiseTables() {
    static std::once_flag once;
    std::call_once(once, [] {
        DenoiseState* state = rnnoise_create(nullptr);
        std::vector<float> silence(rnnoise_get_frame_size(), 0.0f);
        rnnoise_process_frame(state, silence.data(), silence.data());
        rnnoise_destroy(state);
    });
}

size_t scaleFrames(size_t frames, unsigned int fromRate, unsigned int toRate) {
    return (frames * toRate + fromRate - 1) / fromRate;
}

int16_t toSample(float value) {
    return static_cast<int16_t>(std::lrint(std::clamp(value, -32768.0f, 32767.0f)));
}

}  // namespace

void NoiseSuppressor::Fifo::clear() {
    data.clear();
    head = 0;
}

void NoiseSuppressor::Fifo::push(const int16_t* samples, size_t count) {
    data.erase(data.begin(), data.begin() + head);
    head = 0;
    data.insert(data.end(), samples, samples + count);
}

void NoiseSuppressor::Fifo::pushFrontZeros(size_t count) {
    data.insert(data.begin() + head, count, 0);
}

void NoiseSuppressor::Fifo::pop(int16_t* out, size_t count) {
    std::copy_n(front(), count, out);
    drop(count);
}

void NoiseSuppressor::Fifo::drop(size_t count) {
    head += count;
}

NoiseSuppressor::NoiseSuppressor() = default;

NoiseSuppressor::~NoiseSuppressor() {
    release();
}

bool NoiseSuppressor::configure(enum pcm_format format, unsigned int channels,
                                unsigned int sampleRate, size_t maxFrames) {
    release();
    mIsConfigured = false;
    // convertPcm() takes the format; it refuses one it does not know on the first buffer.
    if (channels == 0 || channels > kMaxChannels || sampleRate < kMinRate ||
        sampleRate > kMaxRate || maxFrames == 0) {
        return false;
    }
    mFormat = format;
    mChannels = channels;
    mSampleRate = sampleRate;
    mMaxFrames = maxFrames;
    mIsActive = false;
    mWasActive = false;
    mDenoisedFrames = 0;
    mVoiceProbabilitySum = 0.0;
    mShortOutputs = 0;
    mIsConfigured = true;
    return true;
}

void NoiseSuppressor::process(void* buffer, size_t frames, bool isRawCapture) {
    if (!mIsConfigured || frames == 0) return;
    const bool isOn = mSetting.Get(false);
    if (const bool isWanted = isOn && !isRawCapture; isWanted != mIsActive) {
        if (isWanted) {
            start();
        } else {
            stop(isOn ? "set aside, the recording asks for raw sound" : "turned off");
        }
    }
    if (!mIsActive) return;
    if (frames > mMaxFrames) {
        // A larger read than the stream's buffer: the buffers grow, once.
        mMaxFrames = frames;
        mMono.resize(frames);
        mResampled.resize(std::max(mResampled.size(),
                                   scaleFrames(frames, mSampleRate, kRate) + kResamplerSlack));
    }
    if (!convertPcm(buffer, mFormat, mChannels, mMono.data(), PCM_FORMAT_S16_LE, 1, frames)) {
        LOG(WARNING) << __func__ << ": no noise suppression for format " << mFormat;
        stop("not available for this format");
        mIsConfigured = false;
        return;
    }
    pushInput(mMono.data(), frames);
    denoiseFrames();
    pullOutput(mMono.data(), frames);
    convertPcm(mMono.data(), PCM_FORMAT_S16_LE, 1, buffer, mFormat, mChannels, frames);
}

void NoiseSuppressor::finish() {
    if (mWasActive) {
        const double seconds = static_cast<double>(mDenoisedFrames * kFrame) / kRate;
        const double voice =
                mDenoisedFrames > 0 ? 100.0 * mVoiceProbabilitySum / mDenoisedFrames : 0.0;
        char text[160];
        snprintf(text, sizeof(text),
                 "studio mic: %.1f s denoised, voice in %.0f%% of it, %zu short outputs", seconds,
                 voice, mShortOutputs);
        LOG(INFO) << __func__ << ": " << text;
    }
    release();
    mIsActive = false;
    mWasActive = false;
    mIsConfigured = false;
}

void NoiseSuppressor::start() {
    initRnnoiseTables();
    // A new state for each start: rnnoise_init() on a used one would leak its network's state.
    if (mDenoiser != nullptr) rnnoise_destroy(mDenoiser);
    mDenoiser = rnnoise_create(nullptr);
    if (isResampled()) {
        if (mUpsampler == nullptr &&
            create_resampler(mSampleRate, kRate, 1, RESAMPLER_QUALITY_DEFAULT, nullptr,
                             &mUpsampler) != 0) {
            mUpsampler = nullptr;
        }
        if (mDownsampler == nullptr &&
            create_resampler(kRate, mSampleRate, 1, RESAMPLER_QUALITY_DEFAULT, nullptr,
                             &mDownsampler) != 0) {
            mDownsampler = nullptr;
        }
        if (mUpsampler == nullptr || mDownsampler == nullptr) {
            LOG(ERROR) << __func__ << ": no resampler between " << mSampleRate << " and " << kRate
                       << " Hz, the recording stays as it is";
            release();
            mIsConfigured = false;
            return;
        }
        mUpsampler->reset(mUpsampler);
        mDownsampler->reset(mDownsampler);
    }
    const size_t maxFrames48k = scaleFrames(mMaxFrames, mSampleRate, kRate) + kResamplerSlack;
    mLatencyFrames =
            scaleFrames(kFrame, kRate, mSampleRate) + (isResampled() ? kResamplerSlack : 0);
    mMono.resize(mMaxFrames);
    mResampled.resize(std::max(maxFrames48k, scaleFrames(kFrame, kRate, mSampleRate) +
                                                     kResamplerSlack));
    mDenoised.resize(kFrame);
    mFrame.resize(kFrame);
    mInput.clear();
    mInput.data.reserve(maxFrames48k + kFrame);
    mOutput.clear();
    mOutput.data.reserve(mMaxFrames + mLatencyFrames + scaleFrames(kFrame, kRate, mSampleRate) +
                         2 * kResamplerSlack);
    mIsLatencyAdded = false;
    mIsActive = true;
    mWasActive = true;
    LOG(INFO) << __func__ << ": studio mic on, RNNoise on the recording (" << mChannels
              << " channels mixed to mono at " << mSampleRate << " Hz"
              << (isResampled() ? ", resampled to 48000 Hz" : "") << ")";
}

void NoiseSuppressor::stop(const char* why) {
    mIsActive = false;
    mInput.clear();
    mOutput.clear();
    LOG(INFO) << __func__ << ": studio mic " << why;
}

void NoiseSuppressor::release() {
    if (mDenoiser != nullptr) {
        rnnoise_destroy(mDenoiser);
        mDenoiser = nullptr;
    }
    if (mUpsampler != nullptr) {
        release_resampler(mUpsampler);
        mUpsampler = nullptr;
    }
    if (mDownsampler != nullptr) {
        release_resampler(mDownsampler);
        mDownsampler = nullptr;
    }
    mInput.clear();
    mOutput.clear();
}

void NoiseSuppressor::pushInput(const int16_t* samples, size_t count) {
    if (!isResampled()) {
        mInput.push(samples, count);
        return;
    }
    mInput.push(mResampled.data(), resample(mUpsampler, samples, count));
}

void NoiseSuppressor::denoiseFrames() {
    while (mInput.size() >= kFrame) {
        std::copy_n(mInput.front(), kFrame, mFrame.begin());
        mInput.drop(kFrame);
        mVoiceProbabilitySum += rnnoise_process_frame(mDenoiser, mFrame.data(), mFrame.data());
        ++mDenoisedFrames;
        std::transform(mFrame.begin(), mFrame.end(), mDenoised.begin(), toSample);
        if (!isResampled()) {
            mOutput.push(mDenoised.data(), kFrame);
            continue;
        }
        mOutput.push(mResampled.data(), resample(mDownsampler, mDenoised.data(), kFrame));
    }
}

void NoiseSuppressor::pullOutput(int16_t* out, size_t count) {
    // The first time the output runs short, a whole frame of delay goes in front of it, which then
    // covers every buffer size; later, only a resampler's rounding can make it short.
    if (mOutput.size() < count) {
        const size_t missing = count - mOutput.size() + (mIsLatencyAdded ? 0 : mLatencyFrames);
        mShortOutputs += mIsLatencyAdded ? 1 : 0;
        mIsLatencyAdded = true;
        mOutput.pushFrontZeros(missing);
    }
    mOutput.pop(out, count);
}

size_t NoiseSuppressor::resample(resampler_itfe* resampler, const int16_t* in, size_t count) {
    // The Speex resampler takes all the input when the output has room for it, which mResampled
    // has; the loop is for a call that stops short anyway.
    size_t produced = 0;
    while (count > 0 && produced < mResampled.size()) {
        size_t inFrames = count;
        size_t outFrames = mResampled.size() - produced;
        resampler->resample_from_input(resampler, const_cast<int16_t*>(in), &inFrames,
                                       mResampled.data() + produced, &outFrames);
        if (inFrames == 0 && outFrames == 0) break;
        in += inFrames;
        count -= inFrames;
        produced += outFrames;
    }
    return produced;
}

}  // namespace aidl::android::hardware::audio::core::alsa
