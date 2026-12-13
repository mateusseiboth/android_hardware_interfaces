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

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#define LOG_TAG "AHAL_ModulePrimary"
#include <Log.h>
#include <Utils.h>
#include <tinyalsa/mixer.h>

#include "alsa/UtilsAlsa.h"
#include "core-impl/Configuration.h"
#include "core-impl/ModulePrimary.h"
#include "core-impl/StreamMmapStub.h"
#include "core-impl/StreamOffloadStub.h"
#include "core-impl/StreamPrimary.h"
#include "core-impl/StreamStub.h"
#include "core-impl/Telephony.h"

using aidl::android::hardware::audio::common::areAllBitPositionFlagsSet;
using aidl::android::hardware::audio::common::hasMmapFlag;
using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::hardware::audio::common::SourceMetadata;
using aidl::android::hardware::audio::core::StreamDescriptor;
using aidl::android::media::audio::common::AudioChannelLayout;
using aidl::android::media::audio::common::AudioDeviceAddress;
using aidl::android::media::audio::common::AudioDeviceDescription;
using aidl::android::media::audio::common::AudioInputFlags;
using aidl::android::media::audio::common::AudioIoFlags;
using aidl::android::media::audio::common::AudioOffloadInfo;
using aidl::android::media::audio::common::AudioOutputFlags;
using aidl::android::media::audio::common::AudioPort;
using aidl::android::media::audio::common::AudioPortConfig;
using aidl::android::media::audio::common::AudioPortExt;
using aidl::android::media::audio::common::AudioProfile;
using aidl::android::media::audio::common::FlushFromFrameSupport;
using aidl::android::media::audio::common::MicrophoneInfo;

namespace aidl::android::hardware::audio::core {

namespace {

// HDMI and DisplayPort (#250). The framework (HdmiAudioJackObserver) connects AUDIO_DEVICE_OUT_HDMI with
// the PCM of the display's jack as its address, "CARD_<n>_DEV_<m>", and StreamPrimary opens that PCM.
using AlsaPcm = std::pair<int, int>;

// The display's ELD (EDID-Like Data), kept by the kernel in the "ELD" control of the PCM: byte 4 holds
// the length of the monitor name, which starts at byte 20, and byte 5 the number of short audio
// descriptors that follow the name. A descriptor is 3 bytes: the format and channel count, then the
// sample rates.
constexpr size_t kEldNameOffset = 20;
constexpr size_t kSadSize = 3;
constexpr int kSadFormatLpcm = 1;
constexpr std::array<int, 7> kSadSampleRates = {32000, 44100, 48000, 88200, 96000, 176400, 192000};
// AudioFlinger mixes at the output's rate: above 48 kHz it would mix every sound at the display's
// highest rate (192 kHz on most TVs).
constexpr int kMaxSampleRate = 48000;
// Stereo, and 5.1 and 7.1 when the display takes them.
constexpr std::array<unsigned, 3> kChannelCounts = {2, 6, 8};

struct HdmiCapabilities {
    unsigned maxChannels = 0;
    std::set<int> sampleRates;
};

std::optional<AlsaPcm> getAlsaPcm(const AudioPort& port) {
    const auto& device = port.ext.get<AudioPortExt::device>().device;
    if (device.address.getTag() != AudioDeviceAddress::id) return std::nullopt;
    AlsaPcm pcm;
    if (sscanf(device.address.get<AudioDeviceAddress::id>().c_str(), "CARD_%d_DEV_%d", &pcm.first,
               &pcm.second) != 2) {
        return std::nullopt;
    }
    return pcm;
}

std::vector<uint8_t> readEld(const AlsaPcm& pcm) {
    std::vector<uint8_t> eld;
    struct mixer* mixer = mixer_open(pcm.first);
    if (mixer == nullptr) return eld;
    if (struct mixer_ctl* ctl = mixer_get_ctl_by_name_and_device(mixer, "ELD", pcm.second);
        ctl != nullptr) {
        eld.resize(mixer_ctl_get_num_values(ctl));
        if (eld.empty() || mixer_ctl_get_array(ctl, eld.data(), eld.size()) != 0) eld.clear();
    }
    mixer_close(mixer);
    return eld;
}

HdmiCapabilities getEldCapabilities(const std::vector<uint8_t>& eld) {
    HdmiCapabilities caps;
    if (eld.size() < kEldNameOffset) return caps;
    const size_t sadCount = eld[5] >> 4;
    const size_t sadOffset = kEldNameOffset + (eld[4] & 0x1f);
    for (size_t i = 0; i < sadCount && sadOffset + (i + 1) * kSadSize <= eld.size(); ++i) {
        const uint8_t* sad = &eld[sadOffset + i * kSadSize];
        if (((sad[0] >> 3) & 0xf) != kSadFormatLpcm) continue;
        caps.maxChannels = std::max(caps.maxChannels, (sad[0] & 0x7) + 1u);
        for (size_t r = 0; r < kSadSampleRates.size(); ++r) {
            if (sad[1] & (1 << r)) caps.sampleRates.insert(kSadSampleRates[r]);
        }
    }
    return caps;
}

// A PCM without an ELD control: its own limits, which the HD Audio driver sets from the ELD too.
HdmiCapabilities getPcmCapabilities(const AlsaPcm& pcm) {
    HdmiCapabilities caps;
    auto proxy = alsa::readAlsaDeviceInfo(alsa::DeviceProfile{
            .card = pcm.first, .device = pcm.second, .direction = PCM_OUT, .isExternal = true});
    if (proxy.get() == nullptr) return caps;
    const alsa_device_profile* profile = proxy.getProfile();
    for (int i = 0; i < MAX_PROFILE_CHANNEL_COUNTS && profile->channel_counts[i] != 0; ++i) {
        caps.maxChannels = std::max(caps.maxChannels, profile->channel_counts[i]);
    }
    for (int rate : alsa::getSampleRatesFromProfile(profile)) caps.sampleRates.insert(rate);
    return caps;
}

// One 16-bit LPCM profile with the channel counts and sample rates the display takes.
std::vector<AudioProfile> makeHdmiProfiles(const HdmiCapabilities& caps) {
    std::vector<int> sampleRates;
    for (int rate : caps.sampleRates) {
        if (rate <= kMaxSampleRate) sampleRates.push_back(rate);
    }
    if (caps.maxChannels == 0 || sampleRates.empty()) return {};
    std::vector<AudioChannelLayout> channelMasks;
    for (unsigned count : kChannelCounts) {
        if (count == 2 || count <= caps.maxChannels) {
            channelMasks.push_back(alsa::getChannelLayoutMaskFromChannelCount(count, false));
        }
    }
    return {AudioProfile{.format = alsa::c2aidl_pcm_format_AudioFormatDescription(PCM_FORMAT_S16_LE),
                         .channelMasks = std::move(channelMasks),
                         .sampleRates = std::move(sampleRates)}};
}

}  // namespace

ndk::ScopedAStatus ModulePrimary::populateConnectedDevicePort(AudioPort* audioPort,
                                                              int32_t nextPortId) {
    if (audioPort->ext.getTag() == AudioPortExt::device &&
        audioPort->ext.get<AudioPortExt::device>().device.type.connection ==
                AudioDeviceDescription::CONNECTION_ANALOG) {
        // A wired headset, headphones or headset microphone plugged into the sound card's jack: it is
        // the card's own analog PCM (card 0, device 0), like the speaker, with nothing to learn from
        // the plug.
        return ndk::ScopedAStatus::ok();
    }
    if (audioPort->ext.getTag() != AudioPortExt::device ||
        audioPort->ext.get<AudioPortExt::device>().device.type.connection !=
                AudioDeviceDescription::CONNECTION_HDMI) {
        return Module::populateConnectedDevicePort(audioPort, nextPortId);
    }
    const auto pcm = getAlsaPcm(*audioPort);
    if (!pcm.has_value()) {
        LOG(ERROR) << __func__ << ": no CARD_<n>_DEV_<m> address: " << audioPort->toString();
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    HdmiCapabilities caps = getEldCapabilities(readEld(*pcm));
    if (caps.maxChannels == 0) caps = getPcmCapabilities(*pcm);
    audioPort->profiles = makeHdmiProfiles(caps);
    if (audioPort->profiles.empty()) {
        LOG(ERROR) << __func__ << ": no LPCM on card " << pcm->first << " device " << pcm->second;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    LOG(INFO) << __func__ << ": HDMI on card " << pcm->first << " device " << pcm->second << ": "
              << ::android::internal::ToString(audioPort->profiles);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModulePrimary::getTelephony(std::shared_ptr<ITelephony>* _aidl_return) {
    if (!mTelephony) {
        mTelephony = ndk::SharedRefBase::make<Telephony>();
    }
    *_aidl_return = mTelephony.getInstance();
    LOG(DEBUG) << __func__
               << ": returning instance of ITelephony: " << _aidl_return->get()->asBinder().get();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus ModulePrimary::calculateBufferSizeFrames(
        const ::aidl::android::media::audio::common::AudioFormatDescription& format,
        const ::aidl::android::media::audio::common::AudioIoFlags& flags, int32_t latencyMs,
        int32_t sampleRateHz, int32_t* bufferSizeFrames) {
    if ((format.type != ::aidl::android::media::audio::common::AudioFormatType::PCM &&
         StreamOffloadStub::getSupportedEncodings().count(format.encoding)) ||
        common::isPcmOffload(format, flags)) {
        *bufferSizeFrames = sampleRateHz / 2;  // 1/2 of a second.
        return ndk::ScopedAStatus::ok();
    }
    return Module::calculateBufferSizeFrames(format, flags, latencyMs, sampleRateHz,
                                             bufferSizeFrames);
}

ndk::ScopedAStatus ModulePrimary::createInputStream(StreamContext&& context,
                                                    const SinkMetadata& sinkMetadata,
                                                    const std::vector<MicrophoneInfo>& microphones,
                                                    std::shared_ptr<StreamIn>* result) {
    if (context.isMmap()) {
        // "Stub" is used because there is no support for MMAP audio I/O on CVD.
        return createStreamInstance<StreamInMmapStub>(result, std::move(context), sinkMetadata,
                                                      microphones);
    }
    return createStreamInstance<StreamInPrimary>(result, std::move(context), sinkMetadata,
                                                 microphones);
}

ndk::ScopedAStatus ModulePrimary::createOutputStream(
        StreamContext&& context, const SourceMetadata& sourceMetadata,
        const std::optional<AudioOffloadInfo>& offloadInfo, std::shared_ptr<StreamOut>* result) {
    if (context.isMmap()) {
        // "Stub" is used because there is no support for MMAP audio I/O on CVD.
        return createStreamInstance<StreamOutMmapStub>(result, std::move(context), sourceMetadata,
                                                       offloadInfo);
    } else if (areAllBitPositionFlagsSet(
                       context.getFlags().get<AudioIoFlags::output>(),
                       {AudioOutputFlags::COMPRESS_OFFLOAD, AudioOutputFlags::NON_BLOCKING})) {
        // "Stub" is used because there is no actual decoder. The stream just
        // extracts the clip duration from the media file header and simulates
        // playback over time.
        if (context.getSampleRate() <= 0) {
            LOG(ERROR) << __func__
                       << ": Invalid sample rate for offload stream: " << context.getSampleRate();
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }

        return createStreamInstance<StreamOutOffloadStub>(result, std::move(context),
                                                          sourceMetadata, offloadInfo);
    }

    const auto& activeConfigs = getConfig().portConfigs;
    int32_t handle = context.getMixPortHandle();
    auto it = std::find_if(activeConfigs.begin(), activeConfigs.end(), [&](const auto& config) {
        return config.ext.getTag() == AudioPortExt::Tag::mix &&
               config.ext.template get<AudioPortExt::Tag::mix>().handle == handle;
    });
    if (it != activeConfigs.end()) {
        int32_t portId = it->portId;
        auto& ports = getConfig().ports;
        auto foundPort = findById(ports, portId);
        if (foundPort != ports.end() && foundPort->name == internal::kPortNameTelephonyTx) {
            return createStreamInstance<StreamOutTelephonyStub>(result, std::move(context),
                                                                sourceMetadata, offloadInfo);
        }
    }

    return createStreamInstance<StreamOutPrimary>(result, std::move(context), sourceMetadata,
                                                  offloadInfo);
}

ndk::ScopedAStatus ModulePrimary::createMmapBuffer(const AudioPortConfig& portConfig,
                                                   int32_t bufferSizeFrames, int32_t frameSizeBytes,
                                                   MmapBufferDescriptor* desc) {
    const size_t bufferSizeBytes = static_cast<size_t>(bufferSizeFrames) * frameSizeBytes;
    // The actual mmap buffer for I/O is created after the stream exits standby, via
    // 'IStreamCommon.createMmapBuffer'. But we must return a valid file descriptor here because
    // 'MmapBufferDescriptor' can not contain a "null" fd.
    const std::string regionName =
            std::string("mmap-sim-o-") +
            std::to_string(portConfig.ext.get<AudioPortExt::Tag::mix>().handle);
    int fd = ashmem_create_region(regionName.c_str(), bufferSizeBytes);
    if (fd < 0) {
        PLOG(ERROR) << __func__ << ": failed to create shared memory region of " << bufferSizeBytes
                    << " bytes";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    desc->sharedMemory.fd = ndk::ScopedFileDescriptor(fd);
    desc->sharedMemory.size = bufferSizeBytes;
    desc->burstSizeFrames = bufferSizeFrames / 4;
    desc->flags = 1 << MmapBufferDescriptor::FLAG_INDEX_APPLICATION_SHAREABLE;
    LOG(DEBUG) << __func__ << ": " << desc->toString();
    return ndk::ScopedAStatus::ok();
}

int32_t ModulePrimary::getNominalLatencyMs(const AudioPortConfig& portConfig) {
    static constexpr int32_t kLowLatencyMs = 10;
    // 85 ms is chosen considering 4096 frames @ 48 kHz. This is the value which allows
    // the virtual Android device implementation to pass CTS. Hardware implementations
    // should have significantly lower latency.
    static constexpr int32_t kStandardLatencyMs = 85;
    // A PC's sound card takes the data as it arrives (StreamAlsaMonoPipe writes playback straight
    // to it), so playback uses the buffer AudioFlinger's mixer wants at the least: 20 ms. At 85 ms
    // the mixer, the pipe and the sound card each held a buffer that long and a game's sound came
    // a third of a second late (#167). Capture keeps its buffer, which its own fixes were tuned on.
    static constexpr int32_t kOutputLatencyMs = 20;
    const AudioIoFlags& flags = portConfig.flags.value();
    if (hasMmapFlag(flags)) return kLowLatencyMs;
    return flags.getTag() == AudioIoFlags::Tag::output ? kOutputLatencyMs : kStandardLatencyMs;
}

ndk::ScopedAStatus ModulePrimary::getFlushFromFrameSupport(const AudioPortConfig& in_config,
                                                           FlushFromFrameSupport* _aidl_return) {
    LOG(DEBUG) << __func__ << ": config=" << in_config.toString();
    if (!in_config.flags.has_value() || !in_config.format.has_value()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = common::isPcmOffload(in_config.format.value(), in_config.flags.value())
                            ? FlushFromFrameSupport::SUPPORTED
                            : FlushFromFrameSupport::UNSUPPORTED;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::audio::core
