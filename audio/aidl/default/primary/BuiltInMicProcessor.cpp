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

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "primary/BuiltInMicProcessor.h"

namespace aidl::android::hardware::audio::core::primary {

namespace {

constexpr double kPi = 3.14159265358979323846;

// The analog prototype of the high-pass: a 6th order elliptic low-pass with 0.5 dB of ripple, 50 dB
// of stopband attenuation and its passband edge at 1 rad/s (scipy.signal.ellipap(6, 0.5, 50)), as
// three sections, each a pair of zeros on the imaginary axis and a pair of poles.
struct PrototypeSection {
    double zero;  // frequency of the zeros, rad/s
    double pole;  // frequency of the poles, rad/s
    double q;     // quality factor of the poles
};
constexpr PrototypeSection kPrototype[] = {
        {3.824078149518911, 0.5072084678078855, 0.7137998601140139},
        {1.565932248589708, 0.8580728135236441, 2.4711315934702553},
        {1.266365562872364, 1.0084356286373986, 11.507225264332833},
};

// Keeps the filters' state away from denormal numbers on digital silence; a high-pass removes it.
constexpr double kAntiDenormal = 1e-20;

float dbToGain(float db) {
    return std::pow(10.0f, db / 20.0f);
}

float gainToDb(float gain) {
    return 20.0f * std::log10(std::max(gain, 1e-6f));
}

std::string formatDb(float db) {
    char text[16];
    snprintf(text, sizeof(text), "%.1f", db);
    return text;
}

struct S16Codec {
    static constexpr size_t kBytes = 2;
    static float read(const uint8_t* p) {
        int16_t v;
        memcpy(&v, p, sizeof(v));
        return static_cast<float>(v) * (1.0f / 32768.0f);
    }
    static void write(uint8_t* p, float x) {
        const auto v =
                static_cast<int16_t>(std::lrint(std::clamp(x * 32768.0f, -32768.0f, 32767.0f)));
        memcpy(p, &v, sizeof(v));
    }
};

struct S32Codec {
    static constexpr size_t kBytes = 4;
    static float read(const uint8_t* p) {
        int32_t v;
        memcpy(&v, p, sizeof(v));
        return static_cast<float>(static_cast<double>(v) * (1.0 / 2147483648.0));
    }
    static void write(uint8_t* p, float x) {
        const auto v = static_cast<int32_t>(std::llrint(
                std::clamp(static_cast<double>(x) * 2147483648.0, -2147483648.0, 2147483647.0)));
        memcpy(p, &v, sizeof(v));
    }
};

// PCM_FORMAT_S24_LE: 24 bits in the low bytes of 32, the top byte ignored on reading.
struct S24Codec {
    static constexpr size_t kBytes = 4;
    static float read(const uint8_t* p) {
        uint32_t raw;
        memcpy(&raw, p, sizeof(raw));
        const int32_t v = static_cast<int32_t>(raw << 8) >> 8;
        return static_cast<float>(v) * (1.0f / 8388608.0f);
    }
    static void write(uint8_t* p, float x) {
        const auto v = static_cast<int32_t>(
                std::lrint(std::clamp(x * 8388608.0f, -8388608.0f, 8388607.0f)));
        memcpy(p, &v, sizeof(v));
    }
};

struct S24In3Codec {
    static constexpr size_t kBytes = 3;
    static float read(const uint8_t* p) {
        const uint32_t raw = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                             (static_cast<uint32_t>(p[2]) << 16);
        const int32_t v = static_cast<int32_t>(raw << 8) >> 8;
        return static_cast<float>(v) * (1.0f / 8388608.0f);
    }
    static void write(uint8_t* p, float x) {
        const auto v = static_cast<int32_t>(
                std::lrint(std::clamp(x * 8388608.0f, -8388608.0f, 8388607.0f)));
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
        p[2] = static_cast<uint8_t>(v >> 16);
    }
};

struct FloatCodec {
    static constexpr size_t kBytes = 4;
    static float read(const uint8_t* p) {
        float v;
        memcpy(&v, p, sizeof(v));
        return v;
    }
    static void write(uint8_t* p, float x) {
        const float v = std::clamp(x, -1.0f, 1.0f);
        memcpy(p, &v, sizeof(v));
    }
};

bool isFormatSupported(enum pcm_format format) {
    return format == PCM_FORMAT_S16_LE || format == PCM_FORMAT_S32_LE ||
           format == PCM_FORMAT_S24_LE || format == PCM_FORMAT_S24_3LE ||
           format == PCM_FORMAT_FLOAT_LE;
}

}  // namespace

std::atomic<float> BuiltInMicProcessor::sLastGainDb{BuiltInMicProcessor::kInitialGainDb};

bool BuiltInMicProcessor::configure(enum pcm_format format, unsigned int channels,
                                    unsigned int sampleRate) {
    // The filter's corner needs a sample rate well above it; every capture rate is.
    if (!isFormatSupported(format) || channels == 0 || channels > kMaxChannels ||
        sampleRate < 4000) {
        return false;
    }
    mFormat = format;
    mChannels = channels;
    mSampleRate = sampleRate;

    // Each prototype section becomes a high-pass section (s -> wc / s) with the corner prewarped,
    // then a digital one through the bilinear transform. A section's gain is 1 at the Nyquist
    // frequency, the passband's top; the ripple's depth comes off the first so the passband stays
    // between -0.5 and 0 dB.
    const double k = 2.0 * sampleRate;
    const double kk = k * k;
    const double wc = k * std::tan(kPi * kHighPassHz / sampleRate);
    for (size_t i = 0; i < kSections; ++i) {
        const double wz = wc / kPrototype[i].zero;
        const double wp = wc / kPrototype[i].pole;
        const double zeroTerm = wz * wz;
        const double damping = wp / kPrototype[i].q;
        const double poleTerm = wp * wp;
        const double norm = kk + damping * k + poleTerm;
        mSections[i] = Biquad{.b0 = (kk + zeroTerm) / norm,
                              .b1 = 2.0 * (zeroTerm - kk) / norm,
                              .b2 = (kk + zeroTerm) / norm,
                              .a1 = 2.0 * (poleTerm - kk) / norm,
                              .a2 = (kk - damping * k + poleTerm) / norm};
    }
    const double rippleGain = std::pow(10.0, -kPassbandRippleDb / 20.0);
    mSections[0].b0 *= rippleGain;
    mSections[0].b1 *= rippleGain;
    mSections[0].b2 *= rippleGain;

    mLimiter.emplace(sampleRate);
    mBlockFrames = std::max<size_t>(1, std::lround(sampleRate * kBlockSeconds));
    mBlockSeconds = static_cast<float>(mBlockFrames) / static_cast<float>(sampleRate);
    mWarmupBlocks = std::lround(kWarmupSeconds / mBlockSeconds);
    mFloorWindowBlocks = std::max<size_t>(1, std::lround(kFloorWindowSeconds / mBlockSeconds));
    mSpeechAlpha = 1.0f - std::exp(-mBlockSeconds / kSpeechLevelSeconds);
    mGainSmoothing = 1.0f - std::exp(-1.0f / (kGainSmoothingSeconds * sampleRate));
    mReportFrames = std::max<size_t>(1, std::lround(kReportSeconds * sampleRate));

    mGainDb = std::clamp(sLastGainDb.load(), kMinGainDb, kMaxGainDb);
    mTargetGain = dbToGain(mGainDb);
    mSmoothedGain = mTargetGain;
    mLowestGainDb = mGainDb;
    mHighestGainDb = mGainDb;
    mFramesSinceReport = 0;
    mBlocks = 0;
    mSpeechBlocks = 0;
    restart();
    return true;
}

void BuiltInMicProcessor::restart() {
    for (auto& channel : mStates) channel.fill(BiquadState{});
    if (mLimiter.has_value()) mLimiter->reset();
    mFramesInBlock = 0;
    mBlockSquares = 0.0;
    mBlockPeak = 0.0f;
    mNonSilentBlocks = 0;
    mBlocksInFloorWindow = 0;
    mHasFloorWindowMin = false;
    mFloorMinCount = 0;
    mFloorMinNext = 0;
    mHasSpeech = false;
    mBlocksOverCeiling = 0;
}

void BuiltInMicProcessor::process(void* buffer, size_t frames) {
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
            return;  // not configured
    }
    mFramesSinceReport += frames;
}

template <typename Codec>
void BuiltInMicProcessor::processAs(uint8_t* data, size_t frames) {
    const size_t frameBytes = Codec::kBytes * mChannels;
    float frame[kMaxChannels];
    for (size_t f = 0; f < frames; ++f, data += frameBytes) {
        for (unsigned int c = 0; c < mChannels; ++c)
            frame[c] = Codec::read(data + c * Codec::kBytes);
        processFrame(frame);
        for (unsigned int c = 0; c < mChannels; ++c)
            Codec::write(data + c * Codec::kBytes, frame[c]);
    }
}

void BuiltInMicProcessor::processFrame(float* frame) {
    double squares = 0.0;
    float peak = 0.0f;
    for (unsigned int c = 0; c < mChannels; ++c) {
        // Transposed direct form II, in double: the poles sit very close to the unit circle.
        double x = static_cast<double>(frame[c]) + kAntiDenormal;
        for (size_t i = 0; i < kSections; ++i) {
            const Biquad& s = mSections[i];
            BiquadState& st = mStates[c][i];
            const double y = s.b0 * x + st.z1;
            st.z1 = s.b1 * x - s.a1 * y + st.z2;
            st.z2 = s.b2 * x - s.a2 * y;
            x = y;
        }
        frame[c] = static_cast<float>(x);
        squares += x * x;
        peak = std::max(peak, std::fabs(frame[c]));
    }
    mBlockSquares += squares;
    mBlockPeak = std::max(mBlockPeak, peak);
    if (++mFramesInBlock >= mBlockFrames) endBlock();

    mSmoothedGain += (mTargetGain - mSmoothedGain) * mGainSmoothing;
    for (unsigned int c = 0; c < mChannels; ++c) frame[c] *= mSmoothedGain;
    mLimiter->process(frame, 1, mChannels);
}

void BuiltInMicProcessor::endBlock() {
    const double meanSquare = mBlockSquares / static_cast<double>(mFramesInBlock * mChannels);
    const float blockDb = static_cast<float>(10.0 * std::log10(std::max(meanSquare, 1e-12)));
    const float blockPeak = mBlockPeak;
    mBlockSquares = 0.0;
    mBlockPeak = 0.0f;
    mFramesInBlock = 0;
    ++mBlocks;
    if (blockDb > kSilenceDbfs) ++mNonSilentBlocks;
    if (mNonSilentBlocks <= mWarmupBlocks) return;
    updateFloor(blockDb);
    updateGain(blockDb, blockPeak);
    mTargetGain = dbToGain(mGainDb);
    mLowestGainDb = std::min(mLowestGainDb, mGainDb);
    mHighestGainDb = std::max(mHighestGainDb, mGainDb);
}

void BuiltInMicProcessor::updateFloor(float blockDb) {
    if (blockDb > kSilenceDbfs) {
        mFloorWindowMin = mHasFloorWindowMin ? std::min(mFloorWindowMin, blockDb) : blockDb;
        mHasFloorWindowMin = true;
    }
    if (++mBlocksInFloorWindow < mFloorWindowBlocks) return;
    mBlocksInFloorWindow = 0;
    if (!mHasFloorWindowMin) return;
    mHasFloorWindowMin = false;
    mFloorMins[mFloorMinNext] = mFloorWindowMin;
    mFloorMinNext = (mFloorMinNext + 1) % kFloorWindows;
    mFloorMinCount = std::min(mFloorMinCount + 1, kFloorWindows);
    mFloorDb = *std::min_element(mFloorMins.begin(), mFloorMins.begin() + mFloorMinCount);
}

void BuiltInMicProcessor::updateGain(float blockDb, float blockPeak) {
    // Peaks that stay over the ceiling: close speech, not a tap, which the limiter takes.
    const float peakDbfs = gainToDb(blockPeak) + mGainDb;
    mBlocksOverCeiling = peakDbfs > kPeakCeilingDbfs ? mBlocksOverCeiling + 1 : 0;
    if (mBlocksOverCeiling >= kPeakBlocks) {
        mGainDb = std::max(kMinGainDb, mGainDb - std::min(peakDbfs - kPeakCeilingDbfs,
                                                          kPeakFallDbPerSecond * mBlockSeconds));
    }
    // Near the floor the gain holds: raising it there would only raise the noise.
    const bool isSpeech =
            mFloorMinCount > 0 && blockDb > kGateDbfs && blockDb > mFloorDb + kGateMarginDb;
    if (!isSpeech) return;
    ++mSpeechBlocks;
    // Each block moves the speech level by at most kSpeechStepDb, so a tap barely counts.
    const float step =
            mHasSpeech ? std::clamp(blockDb - mSpeechDb, -kSpeechStepDb, kSpeechStepDb) : 0.0f;
    mSpeechDb = mHasSpeech ? mSpeechDb + mSpeechAlpha * step : blockDb;
    mHasSpeech = true;
    const float wanted = std::clamp(kTargetDbfs - mSpeechDb, kMinGainDb, kMaxGainDb);
    mGainDb = std::clamp(wanted, mGainDb - kFallDbPerSecond * mBlockSeconds,
                         mGainDb + kRiseDbPerSecond * mBlockSeconds);
}

std::string BuiltInMicProcessor::describe() const {
    return "built-in microphone: high-pass " + formatDb(kHighPassHz) +
           " Hz (6th order elliptic, -50 dB under 125 Hz), level control to " +
           formatDb(kTargetDbfs) + " dBFS speech with " + formatDb(kMinGainDb) + " to +" +
           formatDb(kMaxGainDb) + " dB, starting at " + formatDb(mGainDb) +
           " dB, limiter at -0.2 dBFS; format " + std::to_string(mFormat) + ", " +
           std::to_string(mChannels) + " channels, " + std::to_string(mSampleRate) + " Hz";
}

std::string BuiltInMicProcessor::state() const {
    const std::string speech = mHasSpeech ? formatDb(mSpeechDb) + " dBFS" : "none yet";
    const std::string floor =
            mFloorMinCount > 0 ? formatDb(mFloorDb) + " dBFS" : "not measured yet";
    const float speechShare = mBlocks > 0 ? 100.0f * mSpeechBlocks / mBlocks : 0.0f;
    return "gain " + formatDb(mGainDb) + " dB (" + formatDb(mLowestGainDb) + " to " +
           formatDb(mHighestGainDb) + "), speech " + speech + ", floor " + floor + ", speech in " +
           formatDb(speechShare) + " % of " + std::to_string(mBlocks) + " blocks";
}

std::string BuiltInMicProcessor::report() {
    mFramesSinceReport = 0;
    sLastGainDb.store(mGainDb);
    return "built-in microphone: " + state();
}

std::string BuiltInMicProcessor::finish() {
    sLastGainDb.store(mGainDb);
    std::string summary = "built-in microphone, recording ended: " + state();
    if (mLimiter.has_value()) {
        if (const std::string limiter = mLimiter->report(); !limiter.empty()) {
            summary += ", " + limiter;
        }
    }
    return summary;
}

}  // namespace aidl::android::hardware::audio::core::primary
