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
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <variant>

#define LOG_TAG "AHAL_AlsaUtils"
#include <Log.h>
#include <Utils.h>
#include <aidl/android/media/audio/common/AudioFormatType.h>
#include <aidl/android/media/audio/common/PcmType.h>
#include <audio_utils/primitives.h>
#include <cutils/compiler.h>

#include "UtilsAlsa.h"
#include "core-impl/utils.h"

using aidl::android::hardware::audio::common::getChannelCount;
using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::media::audio::common::AudioChannelLayout;
using aidl::android::media::audio::common::AudioDeviceAddress;
using aidl::android::media::audio::common::AudioFormatDescription;
using aidl::android::media::audio::common::AudioFormatType;
using aidl::android::media::audio::common::AudioIoFlags;
using aidl::android::media::audio::common::AudioPortExt;
using aidl::android::media::audio::common::AudioSource;
using aidl::android::media::audio::common::PcmType;

namespace aidl::android::hardware::audio::core::alsa {

const float kUnityGainFloat = 1.0f;

DeviceProxy::DeviceProxy() : mProfile(nullptr), mProxy(nullptr, alsaProxyDeleter) {}

DeviceProxy::DeviceProxy(const DeviceProfile& deviceProfile)
    : mProfile(new alsa_device_profile), mProxy(new alsa_device_proxy, alsaProxyDeleter) {
    profile_init(mProfile.get(), deviceProfile.direction);
    mProfile->card = deviceProfile.card;
    mProfile->device = deviceProfile.device;
    memset(mProxy.get(), 0, sizeof(alsa_device_proxy));
}

void DeviceProxy::alsaProxyDeleter(alsa_device_proxy* proxy) {
    if (proxy != nullptr) {
        proxy_close(proxy);
        delete proxy;
    }
}

namespace {

using AudioChannelCountToMaskMap = std::map<unsigned int, AudioChannelLayout>;
using AudioFormatDescToPcmFormatMap = std::map<AudioFormatDescription, enum pcm_format>;
using PcmFormatToAudioFormatDescMap = std::map<enum pcm_format, AudioFormatDescription>;

AudioChannelLayout getInvalidChannelLayout() {
    static const AudioChannelLayout invalidChannelLayout =
            AudioChannelLayout::make<AudioChannelLayout::Tag::invalid>(0);
    return invalidChannelLayout;
}

static AudioChannelCountToMaskMap make_ChannelCountToMaskMap(
        const std::set<AudioChannelLayout>& channelMasks) {
    AudioChannelCountToMaskMap channelMaskToCountMap;
    for (const auto& channelMask : channelMasks) {
        channelMaskToCountMap.emplace(getChannelCount(channelMask), channelMask);
    }
    return channelMaskToCountMap;
}

#define DEFINE_CHANNEL_LAYOUT_MASK(n) \
    AudioChannelLayout::make<AudioChannelLayout::Tag::layoutMask>(AudioChannelLayout::LAYOUT_##n)

const AudioChannelCountToMaskMap& getSupportedChannelOutLayoutMap() {
    static const std::set<AudioChannelLayout> supportedOutChannelLayouts = {
            DEFINE_CHANNEL_LAYOUT_MASK(MONO),
            DEFINE_CHANNEL_LAYOUT_MASK(STEREO),
    };
    static const AudioChannelCountToMaskMap outLayouts =
            make_ChannelCountToMaskMap(supportedOutChannelLayouts);
    return outLayouts;
}

const AudioChannelCountToMaskMap& getSupportedChannelInLayoutMap() {
    static const std::set<AudioChannelLayout> supportedInChannelLayouts = {
            DEFINE_CHANNEL_LAYOUT_MASK(MONO),
            DEFINE_CHANNEL_LAYOUT_MASK(STEREO),
    };
    static const AudioChannelCountToMaskMap inLayouts =
            make_ChannelCountToMaskMap(supportedInChannelLayouts);
    return inLayouts;
}

#undef DEFINE_CHANNEL_LAYOUT_MASK
#define DEFINE_CHANNEL_INDEX_MASK(n) \
    AudioChannelLayout::make<AudioChannelLayout::Tag::indexMask>(AudioChannelLayout::INDEX_MASK_##n)

const AudioChannelCountToMaskMap& getSupportedChannelIndexLayoutMap() {
    static const std::set<AudioChannelLayout> supportedIndexChannelLayouts = {
            DEFINE_CHANNEL_INDEX_MASK(1),  DEFINE_CHANNEL_INDEX_MASK(2),
            DEFINE_CHANNEL_INDEX_MASK(3),  DEFINE_CHANNEL_INDEX_MASK(4),
            DEFINE_CHANNEL_INDEX_MASK(5),  DEFINE_CHANNEL_INDEX_MASK(6),
            DEFINE_CHANNEL_INDEX_MASK(7),  DEFINE_CHANNEL_INDEX_MASK(8),
            DEFINE_CHANNEL_INDEX_MASK(9),  DEFINE_CHANNEL_INDEX_MASK(10),
            DEFINE_CHANNEL_INDEX_MASK(11), DEFINE_CHANNEL_INDEX_MASK(12),
            DEFINE_CHANNEL_INDEX_MASK(13), DEFINE_CHANNEL_INDEX_MASK(14),
            DEFINE_CHANNEL_INDEX_MASK(15), DEFINE_CHANNEL_INDEX_MASK(16),
            DEFINE_CHANNEL_INDEX_MASK(17), DEFINE_CHANNEL_INDEX_MASK(18),
            DEFINE_CHANNEL_INDEX_MASK(19), DEFINE_CHANNEL_INDEX_MASK(20),
            DEFINE_CHANNEL_INDEX_MASK(21), DEFINE_CHANNEL_INDEX_MASK(22),
            DEFINE_CHANNEL_INDEX_MASK(23), DEFINE_CHANNEL_INDEX_MASK(24),
    };
    static const AudioChannelCountToMaskMap indexLayouts =
            make_ChannelCountToMaskMap(supportedIndexChannelLayouts);
    return indexLayouts;
}

#undef DEFINE_CHANNEL_INDEX_MASK
#define DEFINE_CHANNEL_ACN_FS_MASK(n)                                  \
    common::makeAcnAudioChannelLayout(                                 \
            AudioChannelLayout::Ambisonics::SourceLayout::FULL_SPHERE, \
            AudioChannelLayout::Ambisonics::FULL_SPHERE_CHANNEL_COUNT_ORDER_##n)
#define DEFINE_CHANNEL_ACN_HZ_MASK(n)                                 \
    common::makeAcnAudioChannelLayout(                                \
            AudioChannelLayout::Ambisonics::SourceLayout::HORIZONTAL, \
            AudioChannelLayout::Ambisonics::HORIZONTAL_CHANNEL_COUNT_ORDER_##n)

const AudioChannelCountToMaskMap& getSupportedChannelAcnLayoutMap() {
    static const std::set<AudioChannelLayout> supportedAcnChannelLayouts = {
            DEFINE_CHANNEL_ACN_FS_MASK(0), DEFINE_CHANNEL_ACN_FS_MASK(1),
            DEFINE_CHANNEL_ACN_HZ_MASK(1), DEFINE_CHANNEL_ACN_HZ_MASK(2),
            DEFINE_CHANNEL_ACN_HZ_MASK(3),
    };
    static const AudioChannelCountToMaskMap acnLayouts =
            make_ChannelCountToMaskMap(supportedAcnChannelLayouts);
    return acnLayouts;
}

#undef DEFINE_CHANNEL_ACN_HZ_MASK
#undef DEFINE_CHANNEL_ACN_FS_MASK

AudioFormatDescription make_AudioFormatDescription(AudioFormatType type) {
    AudioFormatDescription result;
    result.type = type;
    return result;
}

AudioFormatDescription make_AudioFormatDescription(PcmType pcm) {
    auto result = make_AudioFormatDescription(AudioFormatType::PCM);
    result.pcm = pcm;
    return result;
}

const AudioFormatDescToPcmFormatMap& getAudioFormatDescriptorToPcmFormatMap() {
    static const AudioFormatDescToPcmFormatMap formatDescToPcmFormatMap = {
            {make_AudioFormatDescription(PcmType::INT_16_BIT), PCM_FORMAT_S16_LE},
            {make_AudioFormatDescription(PcmType::FIXED_Q_8_24), PCM_FORMAT_S24_LE},
            {make_AudioFormatDescription(PcmType::INT_24_BIT), PCM_FORMAT_S24_3LE},
            {make_AudioFormatDescription(PcmType::INT_32_BIT), PCM_FORMAT_S32_LE},
            {make_AudioFormatDescription(PcmType::FLOAT_32_BIT), PCM_FORMAT_FLOAT_LE},
    };
    return formatDescToPcmFormatMap;
}

static PcmFormatToAudioFormatDescMap make_PcmFormatToAudioFormatDescMap(
        const AudioFormatDescToPcmFormatMap& formatDescToPcmFormatMap) {
    PcmFormatToAudioFormatDescMap result;
    for (const auto& formatPair : formatDescToPcmFormatMap) {
        result.emplace(formatPair.second, formatPair.first);
    }
    return result;
}

const PcmFormatToAudioFormatDescMap& getPcmFormatToAudioFormatDescMap() {
    static const PcmFormatToAudioFormatDescMap pcmFormatToFormatDescMap =
            make_PcmFormatToAudioFormatDescMap(getAudioFormatDescriptorToPcmFormatMap());
    return pcmFormatToFormatDescMap;
}

void applyGainToInt16Buffer(void* buffer, const size_t bufferSizeBytes, const float gain,
                            int channelCount) {
    const uint16_t unityGainQ4_12 = u4_12_from_float(kUnityGainFloat);
    const uint16_t vl = u4_12_from_float(gain);
    const uint32_t vrl = (vl << 16) | vl;
    int numFrames = 0;
    if (channelCount == 2) {
        numFrames = bufferSizeBytes / sizeof(uint32_t);
        if (numFrames == 0) {
            return;
        }
        uint32_t* intBuffer = (uint32_t*)buffer;
        if (CC_UNLIKELY(vl > unityGainQ4_12)) {
            do {
                int32_t l = mulRL(1, *intBuffer, vrl) >> 12;
                int32_t r = mulRL(0, *intBuffer, vrl) >> 12;
                l = clamp16(l);
                r = clamp16(r);
                *intBuffer++ = (r << 16) | (l & 0xFFFF);
            } while (--numFrames);
        } else {
            do {
                int32_t l = mulRL(1, *intBuffer, vrl) >> 12;
                int32_t r = mulRL(0, *intBuffer, vrl) >> 12;
                *intBuffer++ = (r << 16) | (l & 0xFFFF);
            } while (--numFrames);
        }
    } else {
        numFrames = bufferSizeBytes / sizeof(uint16_t);
        if (numFrames == 0) {
            return;
        }
        int16_t* intBuffer = (int16_t*)buffer;
        if (CC_UNLIKELY(vl > unityGainQ4_12)) {
            do {
                int32_t mono = mul(*intBuffer, static_cast<int16_t>(vl)) >> 12;
                *intBuffer++ = clamp16(mono);
            } while (--numFrames);
        } else {
            do {
                int32_t mono = mul(*intBuffer, static_cast<int16_t>(vl)) >> 12;
                *intBuffer++ = static_cast<int16_t>(mono & 0xFFFF);
            } while (--numFrames);
        }
    }
}

void applyGainToInt32Buffer(int32_t* typedBuffer, const size_t bufferSizeBytes, const float gain) {
    int numSamples = bufferSizeBytes / sizeof(int32_t);
    if (numSamples == 0) {
        return;
    }
    if (CC_UNLIKELY(gain > kUnityGainFloat)) {
        do {
            float multiplied = (*typedBuffer) * gain;
            if (multiplied > INT32_MAX) {
                *typedBuffer++ = INT32_MAX;
            } else if (multiplied < INT32_MIN) {
                *typedBuffer++ = INT32_MIN;
            } else {
                *typedBuffer++ = multiplied;
            }
        } while (--numSamples);
    } else {
        do {
            *typedBuffer++ = (*typedBuffer) * gain;
        } while (--numSamples);
    }
}

void applyGainToFloatBuffer(float* floatBuffer, const size_t bufferSizeBytes, const float gain) {
    int numSamples = bufferSizeBytes / sizeof(float);
    if (numSamples == 0) {
        return;
    }
    if (CC_UNLIKELY(gain > kUnityGainFloat)) {
        do {
            *floatBuffer++ = std::clamp((*floatBuffer) * gain, -kUnityGainFloat, kUnityGainFloat);
        } while (--numSamples);
    } else {
        do {
            *floatBuffer++ = (*floatBuffer) * gain;
        } while (--numSamples);
    }
}

// The upper limit of a PCM parameter, or no limit when the PCM sets none.
size_t getPcmParamMax(const struct pcm_params* params, enum pcm_param param) {
    const unsigned int max = pcm_params_get_max(params, param);
    return max != 0 ? max : std::numeric_limits<size_t>::max();
}

// A built-in PCM opens with the stream's buffer in DEFAULT_PERIOD_COUNT (4) periods
// (profile_fill_builtin_device_info). A DMA engine with fixed limits refuses that on hw_params
// (EINVAL): the stream failed to start, stayed in its error state and played nothing until
// audioserver restarted. The ACP of AMD's Stoney Ridge Chromebooks takes exactly 2 periods of 1 to
// 4 KiB, 8 KiB in all (acp_st_pcm_hardware_playback and _capture): the speakers and the headphone
// jack of an Acer Spin 311 stayed silent with the card found and its PCMs named (#604, #671). The
// period count, the period size and the buffer are kept within what the PCM takes, as close to the
// wanted ones as it allows. A PCM that takes them as they are keeps them.
void fitPeriodsToPcm(alsa_device_profile* profile) {
    struct pcm_config& config = profile->default_config;
    const size_t frameBytes = pcm_format_to_bits(config.format) / 8 * config.channels;
    if (frameBytes == 0 || config.period_count == 0 || config.period_size == 0) return;
    struct pcm_params* params =
            pcm_params_get(static_cast<unsigned int>(profile->card),
                           static_cast<unsigned int>(profile->device),
                           static_cast<unsigned int>(profile->direction));
    if (params == nullptr) return;
    const size_t minPeriods = std::max(1u, pcm_params_get_min(params, PCM_PARAM_PERIODS));
    const size_t maxPeriods = std::max(minPeriods, getPcmParamMax(params, PCM_PARAM_PERIODS));
    const size_t minPeriodBytes = pcm_params_get_min(params, PCM_PARAM_PERIOD_BYTES);
    const size_t maxPeriodBytes =
            std::max(minPeriodBytes, getPcmParamMax(params, PCM_PARAM_PERIOD_BYTES));
    const size_t maxBufferBytes = getPcmParamMax(params, PCM_PARAM_BUFFER_BYTES);
    pcm_params_free(params);

    const size_t periods = std::clamp<size_t>(config.period_count, minPeriods, maxPeriods);
    const size_t bufferBytes =
            std::min(static_cast<size_t>(config.period_size) * config.period_count * frameBytes,
                     maxBufferBytes);
    const size_t periodBytes = std::clamp(bufferBytes / periods, minPeriodBytes, maxPeriodBytes);
    // Whole frames, and not under the PCM's smallest period.
    size_t periodFrames = periodBytes / frameBytes;
    if (periodFrames * frameBytes < minPeriodBytes) ++periodFrames;
    if (periods == config.period_count && periodFrames == config.period_size) return;
    LOG(INFO) << __func__ << ": card " << profile->card << " device " << profile->device
              << (profile->direction == PCM_IN ? " capture" : " playback") << " takes "
              << minPeriods << "-" << maxPeriods << " periods of " << minPeriodBytes << "-"
              << maxPeriodBytes << " bytes, " << maxBufferBytes << " bytes in all: opens "
              << periods << " periods of " << periodFrames << " frames instead of "
              << config.period_count << " of " << config.period_size;
    config.period_count = static_cast<unsigned int>(periods);
    config.period_size = static_cast<unsigned int>(periodFrames);
    profile->min_period_size = profile->max_period_size = config.period_size;
}

}  // namespace

std::ostream& operator<<(std::ostream& os, const DeviceProfile& device) {
    return os << "<" << device.card << "," << device.device << ">";
}

AudioChannelLayout getChannelLayoutMaskFromChannelCount(unsigned int channelCount, int isInput) {
    return findValueOrDefault(
            isInput ? getSupportedChannelInLayoutMap() : getSupportedChannelOutLayoutMap(),
            channelCount, getInvalidChannelLayout());
}

AudioChannelLayout getChannelIndexMaskFromChannelCount(unsigned int channelCount) {
    return findValueOrDefault(getSupportedChannelIndexLayoutMap(), channelCount,
                              getInvalidChannelLayout());
}

AudioChannelLayout getChannelAcnMaskFromChannelCount(unsigned int channelCount) {
    return findValueOrDefault(getSupportedChannelAcnLayoutMap(), channelCount,
                              getInvalidChannelLayout());
}

unsigned int getChannelCountFromChannelMask(const AudioChannelLayout& channelMask, bool isInput) {
    switch (channelMask.getTag()) {
        case AudioChannelLayout::Tag::layoutMask: {
            return findKeyOrDefault(
                    isInput ? getSupportedChannelInLayoutMap() : getSupportedChannelOutLayoutMap(),
                    static_cast<unsigned>(getChannelCount(channelMask)), 0u /*defaultValue*/);
        }
        case AudioChannelLayout::Tag::indexMask: {
            return findKeyOrDefault(getSupportedChannelIndexLayoutMap(),
                                    static_cast<unsigned>(getChannelCount(channelMask)),
                                    0u /*defaultValue*/);
        }
        case AudioChannelLayout::Tag::acnMask: {
            return findKeyOrDefault(getSupportedChannelAcnLayoutMap(),
                                    static_cast<unsigned>(getChannelCount(channelMask)),
                                    0u /*defaultValue*/);
        }
        case AudioChannelLayout::Tag::none:
        case AudioChannelLayout::Tag::invalid:
        case AudioChannelLayout::Tag::voiceMask:
        default:
            return 0;
    }
}

std::vector<AudioChannelLayout> getChannelMasksFromProfile(const alsa_device_profile* profile,
                                                           bool addAcnMasks) {
    const bool isInput = profile->direction == PCM_IN;
    std::vector<AudioChannelLayout> channels;
    for (size_t i = 0; i < AUDIO_PORT_MAX_CHANNEL_MASKS && profile->channel_counts[i] != 0; ++i) {
        auto layoutMask =
                alsa::getChannelLayoutMaskFromChannelCount(profile->channel_counts[i], isInput);
        if (layoutMask.getTag() == AudioChannelLayout::Tag::layoutMask) {
            channels.push_back(layoutMask);
        }
        auto indexMask = alsa::getChannelIndexMaskFromChannelCount(profile->channel_counts[i]);
        if (indexMask.getTag() == AudioChannelLayout::Tag::indexMask) {
            channels.push_back(indexMask);
        }
        if (addAcnMasks) {
            auto acnMask = alsa::getChannelAcnMaskFromChannelCount(profile->channel_counts[i]);
            if (acnMask.getTag() == AudioChannelLayout::Tag::acnMask) {
                channels.push_back(acnMask);
            }
        }
    }
    return channels;
}

std::optional<DeviceProfile> getDeviceProfile(
        const ::aidl::android::media::audio::common::AudioDevice& audioDevice, bool isInput) {
    if (audioDevice.address.getTag() != AudioDeviceAddress::Tag::alsa) {
        LOG(ERROR) << __func__ << ": not alsa address: " << audioDevice.toString();
        return std::nullopt;
    }
    auto& alsaAddress = audioDevice.address.get<AudioDeviceAddress::Tag::alsa>();
    if (alsaAddress.size() != 2 || alsaAddress[0] < 0 || alsaAddress[1] < 0) {
        LOG(ERROR) << __func__
                   << ": malformed alsa address: " << ::android::internal::ToString(alsaAddress);
        return std::nullopt;
    }
    return DeviceProfile{.card = alsaAddress[0],
                         .device = alsaAddress[1],
                         .direction = isInput ? PCM_IN : PCM_OUT,
                         .isExternal = !audioDevice.type.connection.empty()};
}

std::optional<DeviceProfile> getDeviceProfile(
        const ::aidl::android::media::audio::common::AudioPort& audioPort) {
    if (audioPort.ext.getTag() != AudioPortExt::Tag::device) {
        LOG(ERROR) << __func__ << ": port id " << audioPort.id << " is not a device port";
        return std::nullopt;
    }
    auto& devicePort = audioPort.ext.get<AudioPortExt::Tag::device>();
    return getDeviceProfile(devicePort.device, audioPort.flags.getTag() == AudioIoFlags::input);
}

std::optional<struct pcm_config> getPcmConfig(const StreamContext& context, bool isInput) {
    struct pcm_config config;
    config.channels = alsa::getChannelCountFromChannelMask(context.getChannelLayout(), isInput);
    if (config.channels == 0) {
        LOG(ERROR) << __func__ << ": invalid channel=" << context.getChannelLayout().toString();
        return std::nullopt;
    }
    config.format = alsa::aidl2c_AudioFormatDescription_pcm_format(context.getFormat());
    if (config.format == PCM_FORMAT_INVALID) {
        LOG(ERROR) << __func__ << ": invalid format=" << context.getFormat().toString();
        return std::nullopt;
    }
    config.rate = context.getSampleRate();
    if (config.rate == 0) {
        LOG(ERROR) << __func__ << ": invalid sample rate=" << config.rate;
        return std::nullopt;
    }
    return config;
}

std::vector<int> getSampleRatesFromProfile(const alsa_device_profile* profile) {
    std::vector<int> sampleRates;
    for (int i = 0; i < std::min(MAX_PROFILE_SAMPLE_RATES, AUDIO_PORT_MAX_SAMPLING_RATES) &&
                    profile->sample_rates[i] != 0;
         i++) {
        sampleRates.push_back(profile->sample_rates[i]);
    }
    return sampleRates;
}

DeviceProxy openProxyForAttachedDevice(const DeviceProfile& deviceProfile,
                                       struct pcm_config* pcmConfig, size_t bufferFrameCount) {
    if (deviceProfile.isExternal) {
        LOG(FATAL) << __func__ << ": called for an external device, address=" << deviceProfile;
    }
    DeviceProxy proxy(deviceProfile);
    if (!profile_fill_builtin_device_info(proxy.getProfile(), pcmConfig, bufferFrameCount)) {
        LOG(FATAL) << __func__ << ": failed to init for built-in device, address=" << deviceProfile;
    }
    fitPeriodsToPcm(proxy.getProfile());
    if (int err = proxy_prepare_from_default_config(proxy.get(), proxy.getProfile()); err != 0) {
        LOG(FATAL) << __func__ << ": fail to prepare for device address=" << deviceProfile
                   << " error=" << err;
        return DeviceProxy();
    }
    if (int err = proxy_open(proxy.get()); err != 0) {
        LOG(ERROR) << __func__ << ": failed to open device, address=" << deviceProfile
                   << " error=" << err;
        return DeviceProxy();
    }
    return proxy;
}

DeviceProxy openProxyForExternalDevice(const DeviceProfile& deviceProfile,
                                       struct pcm_config* pcmConfig, bool requireExactMatch) {
    if (!deviceProfile.isExternal) {
        LOG(FATAL) << __func__ << ": called for an attached device, address=" << deviceProfile;
    }
    auto proxy = readAlsaDeviceInfo(deviceProfile);
    if (proxy.get() == nullptr) {
        return proxy;
    }
    if (int err = proxy_prepare(proxy.get(), proxy.getProfile(), pcmConfig, requireExactMatch);
        err != 0) {
        LOG(ERROR) << __func__ << ": fail to prepare for device address=" << deviceProfile
                   << " error=" << err;
        return DeviceProxy();
    }
    if (int err = proxy_open(proxy.get()); err != 0) {
        LOG(ERROR) << __func__ << ": failed to open device, address=" << deviceProfile
                   << " error=" << err;
        return DeviceProxy();
    }
    return proxy;
}

DeviceProxy readAlsaDeviceInfo(const DeviceProfile& deviceProfile) {
    DeviceProxy proxy(deviceProfile);
    if (!profile_read_device_info(proxy.getProfile())) {
        LOG(ERROR) << __func__ << ": unable to read device info, device address=" << deviceProfile;
        return DeviceProxy();
    }
    return proxy;
}

void resetTransferredFrames(DeviceProxy& proxy, uint64_t frames) {
    if (proxy.get() != nullptr) {
        proxy.get()->transferred = frames;
    }
}

AudioFormatDescription c2aidl_pcm_format_AudioFormatDescription(enum pcm_format legacy) {
    return findValueOrDefault(getPcmFormatToAudioFormatDescMap(), legacy, AudioFormatDescription());
}

namespace {

constexpr unsigned int kMaxConvertedChannels = 8;
constexpr float kInt32Scale = 2147483648.0f;

// Every format is read into, and written from, a 32-bit sample holding the value left-aligned.
using ReadSample = int32_t (*)(const uint8_t*);
using WriteSample = void (*)(uint8_t*, int32_t);

struct SampleCodec {
    unsigned int bytes;
    ReadSample read;
    WriteSample write;
};

int32_t readS16(const uint8_t* p) {
    int16_t v;
    memcpy(&v, p, sizeof(v));
    return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint16_t>(v)) << 16);
}
int32_t readS32(const uint8_t* p) {
    int32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
int32_t readS24(const uint8_t* p) {
    return static_cast<int32_t>(static_cast<uint32_t>(readS32(p)) << 8);
}
int32_t readS24In3(const uint8_t* p) {
    return static_cast<int32_t>((static_cast<uint32_t>(p[0]) << 8) |
                                (static_cast<uint32_t>(p[1]) << 16) |
                                (static_cast<uint32_t>(p[2]) << 24));
}
int32_t readFloat(const uint8_t* p) {
    float v;
    memcpy(&v, p, sizeof(v));
    const float scaled = std::clamp(v, -1.0f, 1.0f) * 2147483520.0f;
    return static_cast<int32_t>(scaled);
}
void writeS16(uint8_t* p, int32_t v) {
    const int16_t out = static_cast<int16_t>(v >> 16);
    memcpy(p, &out, sizeof(out));
}
void writeS32(uint8_t* p, int32_t v) {
    memcpy(p, &v, sizeof(v));
}
void writeS24(uint8_t* p, int32_t v) {
    writeS32(p, v >> 8);
}
void writeS24In3(uint8_t* p, int32_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 24);
}
void writeFloat(uint8_t* p, int32_t v) {
    const float out = static_cast<float>(v) / kInt32Scale;
    memcpy(p, &out, sizeof(out));
}

const std::map<enum pcm_format, SampleCodec>& getSampleCodecs() {
    static const std::map<enum pcm_format, SampleCodec> codecs = {
            {PCM_FORMAT_S16_LE, {2, readS16, writeS16}},
            {PCM_FORMAT_S32_LE, {4, readS32, writeS32}},
            {PCM_FORMAT_S24_LE, {4, readS24, writeS24}},
            {PCM_FORMAT_S24_3LE, {3, readS24In3, writeS24In3}},
            {PCM_FORMAT_FLOAT_LE, {4, readFloat, writeFloat}},
    };
    return codecs;
}

// The formats to try, best first, when a PCM does not take the stream's.
const std::vector<enum pcm_format>& getHwFormatPreference() {
    static const std::vector<enum pcm_format> preference = {
            PCM_FORMAT_S16_LE, PCM_FORMAT_S32_LE, PCM_FORMAT_S24_LE, PCM_FORMAT_S24_3LE,
            PCM_FORMAT_FLOAT_LE};
    return preference;
}

unsigned int clampToRange(unsigned int wanted, unsigned int min, unsigned int max) {
    return std::clamp(wanted, min, std::max(min, max));
}

}  // namespace

struct pcm_config pickHwConfig(const DeviceProfile& deviceProfile,
                               const struct pcm_config& wanted) {
    struct pcm_config picked = wanted;
    struct pcm_params* params =
            pcm_params_get(deviceProfile.card, deviceProfile.device, deviceProfile.direction);
    if (params == nullptr) {
        LOG(WARNING) << __func__ << ": cannot read the parameters of " << deviceProfile;
        return picked;
    }
    picked.channels = clampToRange(wanted.channels, pcm_params_get_min(params, PCM_PARAM_CHANNELS),
                                   pcm_params_get_max(params, PCM_PARAM_CHANNELS));
    if (!pcm_params_format_test(params, wanted.format)) {
        for (const auto format : getHwFormatPreference()) {
            if (!pcm_params_format_test(params, format)) continue;
            picked.format = format;
            break;
        }
    }
    LOG(INFO) << __func__ << ": " << deviceProfile
              << (deviceProfile.direction == PCM_IN ? " capture" : " playback") << " wanted format "
              << wanted.format << " channels " << wanted.channels << ", opens format "
              << picked.format << " channels " << picked.channels << " (PCM takes channels "
              << pcm_params_get_min(params, PCM_PARAM_CHANNELS) << "-"
              << pcm_params_get_max(params, PCM_PARAM_CHANNELS) << ", rate "
              << pcm_params_get_min(params, PCM_PARAM_RATE) << "-"
              << pcm_params_get_max(params, PCM_PARAM_RATE) << ")";
    pcm_params_free(params);
    return picked;
}

bool convertPcm(const void* src, enum pcm_format srcFormat, unsigned int srcChannels, void* dst,
                enum pcm_format dstFormat, unsigned int dstChannels, size_t frames) {
    const auto& codecs = getSampleCodecs();
    const auto srcCodec = codecs.find(srcFormat);
    const auto dstCodec = codecs.find(dstFormat);
    if (srcCodec == codecs.end() || dstCodec == codecs.end() || srcChannels == 0 ||
        dstChannels == 0 || srcChannels > kMaxConvertedChannels ||
        dstChannels > kMaxConvertedChannels) {
        return false;
    }
    const auto* in = static_cast<const uint8_t*>(src);
    auto* out = static_cast<uint8_t*>(dst);
    const size_t inFrameBytes = srcCodec->second.bytes * srcChannels;
    const size_t outFrameBytes = dstCodec->second.bytes * dstChannels;
    int32_t samples[kMaxConvertedChannels];
    for (size_t frame = 0; frame < frames; ++frame) {
        for (unsigned int c = 0; c < srcChannels; ++c) {
            samples[c] = srcCodec->second.read(in + frame * inFrameBytes + c * srcCodec->second.bytes);
        }
        // Mono is the mean of the first two channels (microphones, or left and right); otherwise
        // the first channels are kept and a missing one repeats the last (mono plays on both
        // speakers).
        const int32_t mono =
                static_cast<int32_t>((static_cast<int64_t>(samples[0]) +
                                      samples[std::min(1u, srcChannels - 1)]) /
                                     2);
        for (unsigned int c = 0; c < dstChannels; ++c) {
            const int32_t value = dstChannels == 1 ? mono : samples[std::min(c, srcChannels - 1)];
            dstCodec->second.write(out + frame * outFrameBytes + c * dstCodec->second.bytes, value);
        }
    }
    return true;
}

bool updateCaptureLevels(const void* src, enum pcm_format format, size_t frames,
                         CaptureLevels* levels) {
    const auto& codecs = getSampleCodecs();
    const auto codec = codecs.find(format);
    if (codec == codecs.end() || levels == nullptr || levels->peaks.empty()) {
        return false;
    }
    const auto* in = static_cast<const uint8_t*>(src);
    const size_t channels = levels->peaks.size();
    const size_t sampleBytes = codec->second.bytes;
    for (size_t frame = 0; frame < frames; ++frame) {
        double mix = 0.0;
        for (size_t c = 0; c < channels; ++c) {
            const int64_t sample = codec->second.read(in + (frame * channels + c) * sampleBytes);
            levels->peaks[c] = std::max(levels->peaks[c], sample < 0 ? -sample : sample);
            levels->sums[c] += static_cast<double>(sample);
            levels->squares[c] += static_cast<double>(sample) * static_cast<double>(sample);
            mix += c < 2 ? static_cast<double>(sample) : 0.0;
        }
        mix /= static_cast<double>(std::min<size_t>(channels, 2));
        levels->mixSum += mix;
        levels->mixSquares += mix * mix;
    }
    levels->frames += frames;
    return true;
}

PeakLimiter::PeakLimiter(unsigned int sampleRate)
    : mRelease(1.0f - std::exp(-1.0f / (kReleaseSeconds * static_cast<float>(
                                                std::max(sampleRate, 1u))))) {}

void PeakLimiter::process(float* samples, size_t frames, unsigned int channels) {
    for (size_t frame = 0; frame < frames; ++frame) {
        float* sample = samples + frame * channels;
        float peak = 0.0f;
        for (unsigned int c = 0; c < channels; ++c) peak = std::max(peak, std::fabs(sample[c]));
        const float needed = peak > kLimit ? kLimit / peak : 1.0f;
        mGain = std::min(mGain + (1.0f - mGain) * mRelease, needed);
        mLoudest = std::max(mLoudest, peak);
        if (peak > kLimit) ++mLimitedFrames;
        if (mGain >= 1.0f) continue;
        mLowestGain = std::min(mLowestGain, mGain);
        for (unsigned int c = 0; c < channels; ++c) sample[c] *= mGain;
    }
    mFrames += frames;
}

std::string PeakLimiter::report() const {
    if (mLimitedFrames == 0) return "";
    const auto db = [](float value) {
        return std::to_string(std::lround(20.0 * std::log10(std::max(value, 1e-6f))));
    };
    return "limiter: " + std::to_string(mLimitedFrames) + " of " + std::to_string(mFrames) +
           " frames over -0.2 dBFS, loudest " + db(mLoudest) + " dBFS, gain down to " +
           db(mLowestGain) + " dB";
}

void PlaybackWatch::beforeWrite(struct pcm* pcm, bool hasSound) {
    if (pcm == nullptr) return;
    mBufferFrames = pcm_get_buffer_size(pcm);
    unsigned int avail = 0;
    struct timespec timestamp = {};
    // A playback PCM stops when it runs dry (its stop threshold is the whole buffer): the call then
    // fails, or finds the buffer empty. Before the stream's first write it has not started yet.
    const bool isReadable = pcm_get_htimestamp(pcm, &avail, &timestamp) == 0;
    const unsigned int fill = isReadable && avail < mBufferFrames ? mBufferFrames - avail : 0;
    if (mWrites > 0 && !mIsResuming) {
        if (fill == 0) {
            ++mUnderruns;
            if (mLastHadSound) ++mUnderrunsAfterSound;
        }
        mLowestFill = mHasFill ? std::min(mLowestFill, fill) : fill;
        mHasFill = true;
    }
    mLastHadSound = hasSound;
    mIsResuming = false;
}

void PlaybackWatch::afterWrite(struct pcm* pcm, int64_t elapsedNs, unsigned int sampleRate) {
    ++mWrites;
    mLongestWriteNs = std::max(mLongestWriteNs, elapsedNs);
    if (pcm == nullptr || sampleRate == 0) return;
    const struct pcm_config* config = pcm_get_config(pcm);
    const int64_t periodFrames = config != nullptr ? config->period_size : 0;
    // A blocking write waits at most until the whole buffer has played, plus a period's wakeup.
    const int64_t limitNs = (static_cast<int64_t>(mBufferFrames) + 2 * periodFrames) *
                            1000000000LL / sampleRate;
    if (mWrites > 1 && elapsedNs > limitNs) ++mLateWrites;
}

std::string PlaybackWatch::report(std::optional<float> loudest) const {
    if (mWrites == 0) return "";
    const std::string level =
            loudest.has_value()
                    ? ", loudest frame " +
                              std::to_string(std::lround(
                                      20.0 * std::log10(std::max(loudest.value(), 1e-6f)))) +
                              " dBFS"
                    : std::string();
    return "playback: " + std::to_string(mWrites) + " writes to a PCM buffer of " +
           std::to_string(mBufferFrames) + " frames, lowest fill " +
           (mHasFill ? std::to_string(mLowestFill) : std::string("-")) + " frames, " +
           std::to_string(mUnderruns) + " underruns (" + std::to_string(mUnderrunsAfterSound) +
           " after sound), " + std::to_string(mLateWrites) + " late writes, longest " +
           std::to_string(mLongestWriteNs / 1000000) + " ms" + level;
}

namespace {

std::string toDbfs(double amplitude) {
    if (amplitude < 1.0) return "silent";
    return std::to_string(static_cast<int>(std::lround(20.0 * std::log10(amplitude / kInt32Scale))));
}

// The offset (the mean) and the sound (the deviation around the mean) of a channel's sums.
std::string offsetAndSound(double sum, double squares, uint64_t frames) {
    const double count = static_cast<double>(frames);
    const double mean = sum / count;
    const double variance = std::max(squares / count - mean * mean, 0.0);
    return toDbfs(std::fabs(mean)) + "/" + toDbfs(std::sqrt(variance));
}

}  // namespace

std::string captureLevelsToString(const CaptureLevels& levels) {
    if (levels.frames == 0) return "no frames";
    std::string text;
    for (size_t c = 0; c < levels.peaks.size(); ++c) {
        text += " " + std::to_string(c) + "=" +
                toDbfs(static_cast<double>(levels.peaks[c])) + "/" +
                offsetAndSound(levels.sums[c], levels.squares[c], levels.frames);
    }
    return text + ", mean of channels 0 and 1 offset/sound " +
           offsetAndSound(levels.mixSum, levels.mixSquares, levels.frames);
}

pcm_format aidl2c_AudioFormatDescription_pcm_format(const AudioFormatDescription& aidl) {
    return findValueOrDefault(getAudioFormatDescriptorToPcmFormatMap(), aidl, PCM_FORMAT_INVALID);
}

void applyGain(void* buffer, float gain, size_t bufferSizeBytes, enum pcm_format pcmFormat,
               int channelCount) {
    if (channelCount != 1 && channelCount != 2) {
        LOG(WARNING) << __func__ << ": unsupported channel count " << channelCount;
        return;
    }
    if (!getPcmFormatToAudioFormatDescMap().contains(pcmFormat)) {
        LOG(WARNING) << __func__ << ": unsupported pcm format " << pcmFormat;
        return;
    }
    if (std::abs(gain - kUnityGainFloat) < 1e-6) {
        return;
    }
    switch (pcmFormat) {
        case PCM_FORMAT_S16_LE:
            applyGainToInt16Buffer(buffer, bufferSizeBytes, gain, channelCount);
            break;
        case PCM_FORMAT_FLOAT_LE: {
            float* floatBuffer = (float*)buffer;
            applyGainToFloatBuffer(floatBuffer, bufferSizeBytes, gain);
        } break;
        case PCM_FORMAT_S24_LE:
            // PCM_FORMAT_S24_LE buffer is composed of signed fixed-point 32-bit Q8.23 data with
            // min and max limits of the same bit representation as min and max limits of
            // PCM_FORMAT_S32_LE buffer.
        case PCM_FORMAT_S32_LE: {
            int32_t* typedBuffer = (int32_t*)buffer;
            applyGainToInt32Buffer(typedBuffer, bufferSizeBytes, gain);
        } break;
        case PCM_FORMAT_S24_3LE: {
            int numSamples = bufferSizeBytes / (sizeof(uint8_t) * 3);
            if (numSamples == 0) {
                return;
            }
            std::unique_ptr<int32_t[]> typedBuffer(new int32_t[numSamples]);
            memcpy_to_i32_from_p24(typedBuffer.get(), (uint8_t*)buffer, numSamples);
            applyGainToInt32Buffer(typedBuffer.get(), numSamples * sizeof(int32_t), gain);
            memcpy_to_p24_from_i32((uint8_t*)buffer, typedBuffer.get(), numSamples);
        } break;
        default:
            LOG(FATAL) << __func__ << ": unsupported pcm format " << pcmFormat;
            break;
    }
}

bool isRawCaptureRequested(const StreamCommonInterface::Metadata& metadata) {
    const auto* sinkMetadata = std::get_if<SinkMetadata>(&metadata);
    if (sinkMetadata == nullptr) return false;
    return std::any_of(sinkMetadata->tracks.begin(), sinkMetadata->tracks.end(),
                       [](const auto& track) {
                           return track.source == AudioSource::UNPROCESSED ||
                                  track.source == AudioSource::VOICE_RECOGNITION;
                       });
}

}  // namespace aidl::android::hardware::audio::core::alsa
