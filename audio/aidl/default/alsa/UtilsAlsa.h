/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <aidl/android/media/audio/common/AudioChannelLayout.h>
#include <aidl/android/media/audio/common/AudioFormatDescription.h>
#include <aidl/android/media/audio/common/AudioPort.h>

#include "core-impl/Stream.h"

extern "C" {
#include <tinyalsa/pcm.h>
#include "alsa_device_profile.h"
#include "alsa_device_proxy.h"
}

namespace aidl::android::hardware::audio::core::alsa {

struct DeviceProfile {
    int card;
    int device;
    int direction; /* PCM_OUT or PCM_IN */
    bool isExternal;
};
std::ostream& operator<<(std::ostream& os, const DeviceProfile& device);

class DeviceProxy {
  public:
    DeviceProxy();  // Constructs a "null" proxy.
    explicit DeviceProxy(const DeviceProfile& deviceProfile);
    alsa_device_profile* getProfile() const { return mProfile.get(); }
    alsa_device_proxy* get() const { return mProxy.get(); }

  private:
    static void alsaProxyDeleter(alsa_device_proxy* proxy);
    using AlsaProxy = std::unique_ptr<alsa_device_proxy, decltype(alsaProxyDeleter)*>;

    std::unique_ptr<alsa_device_profile> mProfile;
    AlsaProxy mProxy;
};

void applyGain(void* buffer, float gain, size_t bytesToTransfer, enum pcm_format pcmFormat,
               int channelCount);
::aidl::android::media::audio::common::AudioChannelLayout getChannelLayoutMaskFromChannelCount(
        unsigned int channelCount, int isInput);
::aidl::android::media::audio::common::AudioChannelLayout getChannelIndexMaskFromChannelCount(
        unsigned int channelCount);
::aidl::android::media::audio::common::AudioChannelLayout getChannelAcnMaskFromChannelCount(
        unsigned int channelCount);
unsigned int getChannelCountFromChannelMask(
        const ::aidl::android::media::audio::common::AudioChannelLayout& channelMask, bool isInput);
std::vector<::aidl::android::media::audio::common::AudioChannelLayout> getChannelMasksFromProfile(
        const alsa_device_profile* profile, bool addAcnMasks);
std::optional<DeviceProfile> getDeviceProfile(
        const ::aidl::android::media::audio::common::AudioDevice& audioDevice, bool isInput);
std::optional<DeviceProfile> getDeviceProfile(
        const ::aidl::android::media::audio::common::AudioPort& audioPort);
std::optional<struct pcm_config> getPcmConfig(const StreamContext& context, bool isInput);
std::vector<int> getSampleRatesFromProfile(const alsa_device_profile* profile);
DeviceProxy openProxyForAttachedDevice(const DeviceProfile& deviceProfile,
                                       struct pcm_config* pcmConfig, size_t bufferFrameCount);
DeviceProxy openProxyForExternalDevice(const DeviceProfile& deviceProfile,
                                       struct pcm_config* pcmConfig, bool requireExactMatch);
DeviceProxy readAlsaDeviceInfo(const DeviceProfile& deviceProfile);
void resetTransferredFrames(DeviceProxy& proxy, uint64_t frames);

// The configuration to open a built-in PCM with, in the profile's direction: the wanted one when
// the PCM accepts it, otherwise the closest the PCM supports (a SoundWire or SOF DMIC PCM often
// takes S32_LE only, with 2 or 4 channels; the Steam Deck's NAU8821 playback PCM takes S32_LE
// only). The sample rate is never changed, nothing here resamples.
struct pcm_config pickHwConfig(const DeviceProfile& deviceProfile, const struct pcm_config& wanted);
// Converts `frames` frames from one PCM format and channel count to another, for a capture PCM's
// data going to the stream or the stream's data going to a playback PCM.
// Returns false when one of the formats is not supported.
bool convertPcm(const void* src, enum pcm_format srcFormat, unsigned int srcChannels, void* dst,
                enum pcm_format dstFormat, unsigned int dstChannels, size_t frames);
// A peak limiter for playback that arrives as float. AudioFlinger mixes every track of an output
// and hands a float output its mix with up to +3 dB of headroom; the conversion to the PCM's
// integer format then cut every sample above full scale. Two loud sounds at once (TalkBack's
// speech over its earcons or a notification, #585) came out with crackling. The limiter lowers the
// gain at once on a frame that would go over kLimit and brings it back over about 50 ms, so the
// output never goes over kLimit and a mix that stays under it passes untouched.
//
// What it did is counted for the log, which the stream writes when it stops (#603: a rare crackle
// with several sounds at once, and a log that could not tell whether the mix went over full scale):
// the frames it lowered, the loudest frame it got and its lowest gain. AudioFlinger clamps a float
// mix that went through an effect at 2.0, so a loudest frame of +6 dBFS says the mix was cut there,
// before it reached the limiter.
class PeakLimiter {
  public:
    explicit PeakLimiter(unsigned int sampleRate);
    void reset() {
        mGain = 1.0f;
        mLimitedFrames = 0;
        mFrames = 0;
        mLoudest = 0.0f;
        mLowestGain = 1.0f;
    }
    // Limits `frames` interleaved frames of `channels` float samples in place.
    void process(float* samples, size_t frames, unsigned int channels);
    // What it did since the last reset, one line for the log; empty when no frame went over.
    std::string report() const;
    // The loudest frame it got since the last reset (1.0 is full scale), before its gain.
    float loudest() const { return mLoudest; }

  private:
    static constexpr float kLimit = 0.98f;           // about -0.2 dBFS
    static constexpr float kReleaseSeconds = 0.05f;  // time constant of the gain's return
    const float mRelease;
    float mGain = 1.0f;
    uint64_t mLimitedFrames = 0;
    uint64_t mFrames = 0;
    float mLoudest = 0.0f;
    float mLowestGain = 1.0f;
};
// What a playback PCM went through while a stream played, for the log the stream writes when it
// stops. #603: a rare crackle with several sounds at once, on the laptop's speakers only, and a log
// where the limiter never had anything to do. The sound card can also run dry between two writes:
// tinyalsa restarts it inside the next write and says nothing, and the HAL reported no underrun.
// Before each write the PCM's fill is read: a PCM that is no longer running after the stream's
// first write ran dry (an underrun; one after a buffer with sound is a gap that is heard). A write
// that blocks longer than the whole PCM buffer takes to play, plus two periods, had the card
// stopped or the writer held off the CPU meanwhile. The lowest fill tells how close the card came
// to running dry.
class PlaybackWatch {
  public:
    void reset() { *this = PlaybackWatch(); }
    // A resume after a pause: the PCM ran dry while nothing was written, which is no gap.
    void resume() { mIsResuming = true; }
    // Before writing to `pcm`; `hasSound` is false for a buffer of digital silence.
    void beforeWrite(struct pcm* pcm, bool hasSound);
    // After the write, with how long it blocked.
    void afterWrite(struct pcm* pcm, int64_t elapsedNs, unsigned int sampleRate);
    // One line for the log, with the loudest frame when it is known (1.0 is full scale); empty
    // when nothing was written.
    std::string report(std::optional<float> loudest) const;

  private:
    uint64_t mWrites = 0;
    uint64_t mUnderruns = 0;
    uint64_t mUnderrunsAfterSound = 0;
    uint64_t mLateWrites = 0;
    int64_t mLongestWriteNs = 0;
    unsigned int mBufferFrames = 0;
    unsigned int mLowestFill = 0;
    bool mHasFill = false;
    bool mLastHadSound = false;
    bool mIsResuming = false;
};
// What a recording read from its PCM, per channel, on the 32-bit scale: the loudest sample, and
// the sums that give the mean (a constant offset, which is heard as nothing) and the power around
// the mean (the sound). The same sums are kept for the mean of the first two channels, which is
// what a mono recording keeps: two channels in opposite phase cancel there (#514).
struct CaptureLevels {
    explicit CaptureLevels(unsigned int channels)
        : peaks(channels, 0), sums(channels, 0.0), squares(channels, 0.0) {}
    std::vector<int64_t> peaks;
    std::vector<double> sums;
    std::vector<double> squares;
    double mixSum = 0.0;
    double mixSquares = 0.0;
    uint64_t frames = 0;
};
// Adds `frames` frames of PCM data with one channel per entry of `levels`. Returns false when the
// format is not supported.
bool updateCaptureLevels(const void* src, enum pcm_format format, size_t frames,
                         CaptureLevels* levels);
// The levels in dBFS: "<channel>=<peak>/<offset>/<sound>" for each channel, then the offset and
// the sound of the mean of the first two channels. "silent" stands for a level of zero.
std::string captureLevelsToString(const CaptureLevels& levels);

// A recording that wants the microphone's sound as it is: an unprocessed one (measurement apps),
// or voice recognition, which the CDD wants without automatic gain control or noise reduction.
// A call (VOICE_COMMUNICATION) is processed: the effects configuration gives it only echo
// cancellation and noise suppression, which run after the HAL, and no gain control of its own.
// An app that adds the AutomaticGainControl effect gets at most 9 dB more on top.
bool isRawCaptureRequested(const StreamCommonInterface::Metadata& metadata);

::aidl::android::media::audio::common::AudioFormatDescription
c2aidl_pcm_format_AudioFormatDescription(enum pcm_format legacy);
pcm_format aidl2c_AudioFormatDescription_pcm_format(
        const ::aidl::android::media::audio::common::AudioFormatDescription& aidl);

}  // namespace aidl::android::hardware::audio::core::alsa
