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

#define LOG_TAG "AHAL_InputGain"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <Log.h>

#include "alsa/InputGain.h"
#include "alsa/PcmCodecs.h"

namespace aidl::android::hardware::audio::core::alsa {

namespace {

float dbToGain(float db) {
    return std::pow(10.0f, db / 20.0f);
}

float gainToDb(float gain) {
    return 20.0f * std::log10(std::max(gain, 1e-6f));
}

std::string formatDb(float db) {
    char text[16];
    snprintf(text, sizeof(text), "%+.1f", db);
    return text;
}

bool isFormatSupported(enum pcm_format format) {
    return format == PCM_FORMAT_S16_LE || format == PCM_FORMAT_S32_LE ||
           format == PCM_FORMAT_S24_LE || format == PCM_FORMAT_S24_3LE ||
           format == PCM_FORMAT_FLOAT_LE;
}

}  // namespace

float InputGain::findGainDb(const std::string& value, const std::string& key) {
    if (key.empty()) return 0.0f;
    const std::string prefix = key + ":";
    size_t start = 0;
    while (start < value.size()) {
        size_t end = value.find(',', start);
        if (end == std::string::npos) end = value.size();
        if (value.compare(start, prefix.size(), prefix) == 0 && end > start + prefix.size()) {
            const std::string number = value.substr(start + prefix.size(), end - start - prefix.size());
            char* rest = nullptr;
            const float db = std::strtof(number.c_str(), &rest);
            if (rest != number.c_str() && *rest == '\0' && std::isfinite(db)) {
                return std::clamp(db, kMinDb, kMaxDb);
            }
            return 0.0f;
        }
        start = end + 1;
    }
    return 0.0f;
}

bool InputGain::configure(const std::string& key, enum pcm_format format, unsigned int channels,
                          unsigned int sampleRate) {
    mIsConfigured = false;
    if (key.empty() || !isFormatSupported(format) || channels == 0 || channels > kMaxChannels ||
        sampleRate == 0) {
        return false;
    }
    mKey = key;
    mFormat = format;
    mChannels = channels;
    mLimiter.emplace(sampleRate);
    mTargetGain = readTargetGain();
    mGain = mTargetGain;  // a recording starts at the set gain, no ramp
    // From unity to the largest gain in kRampSeconds; smaller changes take less.
    mRampStep = (dbToGain(kMaxDb) - 1.0f) / (kRampSeconds * static_cast<float>(sampleRate));
    mLowestDb = mHighestDb = gainToDb(mGain);
    mWasApplied = false;
    mIsConfigured = true;
    LOG(INFO) << __func__ << ": microphone " << mKey << ", sensitivity "
              << formatDb(gainToDb(mGain)) << " dB";
    return true;
}

float InputGain::readTargetGain() {
    const char* value = mSetting.Get();
    return dbToGain(findGainDb(value != nullptr ? value : "", mKey));
}

void InputGain::process(void* buffer, size_t frames) {
    if (!mIsConfigured) return;
    mTargetGain = readTargetGain();
    // Unity, and nothing to ramp to: the recording is left untouched.
    if (mTargetGain == 1.0f && mGain == 1.0f) return;
    mWasApplied = true;
    auto* data = static_cast<uint8_t*>(buffer);
    switch (mFormat) {
        case PCM_FORMAT_S16_LE:
            processAs<S16Codec>(data, frames);
            break;
        case PCM_FORMAT_S32_LE:
            processAs<S32Codec>(data, frames);
            break;
        case PCM_FORMAT_S24_LE:
            processAs<S24Codec>(data, frames);
            break;
        case PCM_FORMAT_S24_3LE:
            processAs<S24In3Codec>(data, frames);
            break;
        case PCM_FORMAT_FLOAT_LE:
            processAs<FloatCodec>(data, frames);
            break;
        default:
            return;
    }
    const float db = gainToDb(mGain);
    mLowestDb = std::min(mLowestDb, db);
    mHighestDb = std::max(mHighestDb, db);
}

template <typename Codec>
void InputGain::processAs(uint8_t* data, size_t frames) {
    const size_t frameBytes = Codec::kBytes * mChannels;
    while (frames > 0) {
        const size_t count = std::min(frames, kBlockFrames);
        for (size_t f = 0; f < count; ++f) {
            if (mGain < mTargetGain) {
                mGain = std::min(mGain + mRampStep, mTargetGain);
            } else if (mGain > mTargetGain) {
                mGain = std::max(mGain - mRampStep, mTargetGain);
            }
            const uint8_t* frame = data + f * frameBytes;
            float* out = mBlock.data() + f * mChannels;
            for (unsigned int c = 0; c < mChannels; ++c) {
                out[c] = Codec::read(frame + c * Codec::kBytes) * mGain;
            }
        }
        // Only a gain over unity can push a sample over full scale.
        if (mGain > 1.0f || mTargetGain > 1.0f) mLimiter->process(mBlock.data(), count, mChannels);
        for (size_t f = 0; f < count; ++f) {
            uint8_t* frame = data + f * frameBytes;
            const float* in = mBlock.data() + f * mChannels;
            for (unsigned int c = 0; c < mChannels; ++c) Codec::write(frame + c * Codec::kBytes, in[c]);
        }
        data += count * frameBytes;
        frames -= count;
    }
}

std::string InputGain::finish() {
    if (!mIsConfigured) return "";
    mIsConfigured = false;
    if (!mWasApplied) return "";
    std::string line = "microphone " + mKey + ", sensitivity " + formatDb(mLowestDb);
    if (mHighestDb - mLowestDb >= 0.1f) line += " to " + formatDb(mHighestDb);
    line += " dB";
    if (mLimiter.has_value()) {
        if (const std::string limited = mLimiter->report(); !limited.empty()) line += "; " + limited;
    }
    return line;
}

}  // namespace aidl::android::hardware::audio::core::alsa
