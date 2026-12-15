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
#include <cstdint>
#include <limits>

#include <fcntl.h>
#include <sound/asound.h>
#include <sound/tlv.h>
#include <sys/ioctl.h>

#define LOG_TAG "AHAL_AlsaMixer"
#include <Log.h>
#include <android-base/unique_fd.h>
#include <android/binder_status.h>
#include <error/expected_utils.h>

#include "Mixer.h"

namespace ndk {

// This enables use of 'error/expected_utils' for ScopedAStatus.

inline bool errorIsOk(const ScopedAStatus& s) {
    return s.isOk();
}

inline std::string errorToString(const ScopedAStatus& s) {
    return s.getDescription();
}

}  // namespace ndk

namespace aidl::android::hardware::audio::core::alsa {

namespace {

// pc (#355): reading a control's dB scale from its TLV, as alsa-lib's snd_tlv_convert_to_dB does.
// TLV dB values are in hundredths of a dB.
constexpr double kMutedDb = -std::numeric_limits<double>::infinity();
constexpr double kNoDb = std::numeric_limits<double>::quiet_NaN();
// The longest TLV read, in words: a DB_RANGE of several segments fits with room to spare.
constexpr size_t kMaxTlvWords = 256;

// The dB of `raw` for one TLV item's data, on a control whose raw range is [min, max]: kMutedDb
// when `raw` mutes, kNoDb when the item has no dB.
using DbOfItem = double (*)(const unsigned int* data, size_t words, int raw, int min, int max);

double getDbOf(const unsigned int* tlv, size_t words, int raw, int min, int max);

size_t getItemWords(const unsigned int* tlv) {
    return 2 + (tlv[SNDRV_CTL_TLVO_LEN] + sizeof(unsigned int) - 1) / sizeof(unsigned int);
}

double toDb(unsigned int hundredths) {
    return static_cast<int>(hundredths) / 100.0;
}

double getPosition(int raw, int min, int max) {
    if (max <= min) return 1.0;
    return std::clamp((static_cast<double>(raw) - min) / (static_cast<double>(max) - min), 0.0,
                      1.0);
}

// DB_SCALE: {min dB, step dB | mute flag}, the step from one raw value to the next.
double getDbOfScale(const unsigned int* data, size_t words, int raw, int min, int) {
    if (words < 2) return kNoDb;
    if (raw <= min && (data[1] & SNDRV_CTL_TLVD_DB_SCALE_MUTE) != 0) return kMutedDb;
    const double step = (data[1] & SNDRV_CTL_TLVD_DB_SCALE_MASK) / 100.0;
    return toDb(data[0]) + (static_cast<double>(raw) - min) * step;
}

// DB_MINMAX: {min dB, max dB}, spread evenly over the raw range (USB audio volumes).
double getDbOfMinMax(const unsigned int* data, size_t words, int raw, int min, int max) {
    if (words < 2) return kNoDb;
    return toDb(data[0]) + (toDb(data[1]) - toDb(data[0])) * getPosition(raw, min, max);
}

// DB_MINMAX_MUTE: DB_MINMAX whose lowest raw value mutes.
double getDbOfMinMaxMute(const unsigned int* data, size_t words, int raw, int min, int max) {
    if (words >= 2 && raw <= min) return kMutedDb;
    return getDbOfMinMax(data, words, raw, min, max);
}

// DB_LINEAR: {min dB, max dB}, the raw range linear in amplitude.
double getDbOfLinear(const unsigned int* data, size_t words, int raw, int min, int max) {
    if (words < 2) return kNoDb;
    const bool isMinMuted = static_cast<int>(data[0]) <= SNDRV_CTL_TLVD_DB_GAIN_MUTE;
    const double minGain = isMinMuted ? 0.0 : std::pow(10.0, toDb(data[0]) / 20);
    const double maxGain = std::pow(10.0, toDb(data[1]) / 20);
    const double gain = minGain + (maxGain - minGain) * getPosition(raw, min, max);
    return gain > 0 ? 20 * std::log10(gain) : kMutedDb;
}

// DB_RANGE: {min, max, item} entries, each item over its own part of the raw range.
double getDbOfRange(const unsigned int* data, size_t words, int raw, int, int) {
    for (size_t pos = 0; pos + 4 <= words; pos += 2 + getItemWords(data + pos + 2)) {
        const int entryMin = static_cast<int>(data[pos]);
        const int entryMax = static_cast<int>(data[pos + 1]);
        if (raw < entryMin || raw > entryMax) continue;
        return getDbOf(data + pos + 2, words - pos - 2, raw, entryMin, entryMax);
    }
    return kNoDb;
}

// CONTAINER: the first item that has a dB.
double getDbOfContainer(const unsigned int* data, size_t words, int raw, int min, int max) {
    for (size_t pos = 0; pos + 2 <= words; pos += getItemWords(data + pos)) {
        if (const double db = getDbOf(data + pos, words - pos, raw, min, max); !std::isnan(db)) {
            return db;
        }
    }
    return kNoDb;
}

const std::map<unsigned int, DbOfItem> kDbOfItems = {
        {SNDRV_CTL_TLVT_CONTAINER, getDbOfContainer},
        {SNDRV_CTL_TLVT_DB_SCALE, getDbOfScale},
        {SNDRV_CTL_TLVT_DB_LINEAR, getDbOfLinear},
        {SNDRV_CTL_TLVT_DB_RANGE, getDbOfRange},
        {SNDRV_CTL_TLVT_DB_MINMAX, getDbOfMinMax},
        {SNDRV_CTL_TLVT_DB_MINMAX_MUTE, getDbOfMinMaxMute},
};

double getDbOf(const unsigned int* tlv, size_t words, int raw, int min, int max) {
    if (words < 2 || getItemWords(tlv) > words) return kNoDb;
    const auto item = kDbOfItems.find(tlv[SNDRV_CTL_TLVO_TYPE]);
    if (item == kDbOfItems.end()) return kNoDb;
    return item->second(tlv + 2, getItemWords(tlv) - 2, raw, min, max);
}

}  // namespace

// static
std::optional<Mixer::DbScale> Mixer::DbScale::read(int card, struct mixer_ctl* ctl) {
    if (mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_INT) return std::nullopt;
    const std::string path = "/dev/snd/controlC" + std::to_string(card);
    const ::android::base::unique_fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd.get() < 0) {
        PLOG(WARNING) << __func__ << ": failed to open " << path;
        return std::nullopt;
    }
    std::vector<unsigned int> buffer(2 + kMaxTlvWords);
    auto* request = reinterpret_cast<struct snd_ctl_tlv*>(buffer.data());
    request->numid = mixer_ctl_get_id(ctl) + 1;
    request->length = kMaxTlvWords * sizeof(unsigned int);
    // A control without a TLV keeps the percentage of its raw range.
    if (ioctl(fd.get(), SNDRV_CTL_IOCTL_TLV_READ, request) != 0) return std::nullopt;
    DbScale scale(std::vector<unsigned int>(buffer.begin() + 2, buffer.end()),
                  mixer_ctl_get_range_min(ctl), mixer_ctl_get_range_max(ctl));
    if (!std::isfinite(scale.mMaxDb) || std::isnan(scale.getDb(scale.mMin))) return std::nullopt;
    LOG(INFO) << __func__ << ": card=" << card << " \"" << mixer_ctl_get_name(ctl) << "\" "
              << scale.mMin << ".." << scale.mMax << " = " << scale.getDb(scale.mMin) << " dB.."
              << scale.mMaxDb << " dB";
    return scale;
}

Mixer::DbScale::DbScale(std::vector<unsigned int> tlv, int min, int max)
    : mTlv(std::move(tlv)), mMin(min), mMax(max), mMaxDb(getDb(max)) {}

double Mixer::DbScale::getDb(int rawValue) const {
    return getDbOf(mTlv.data(), mTlv.size(), rawValue, mMin, mMax);
}

int Mixer::DbScale::toRawValue(float volume) const {
    if (!(volume > 0.0f)) return mMin;
    const double target = mMaxDb + 20 * std::log10(static_cast<double>(std::min(volume, 1.0f)));
    // The lowest raw value at or above the target, or the one below when it is closer and audible.
    int64_t low = mMin;
    int64_t high = mMax;
    while (low < high) {
        const int64_t middle = low + (high - low) / 2;
        if (getDb(static_cast<int>(middle)) < target) {
            low = middle + 1;
            continue;
        }
        high = middle;
    }
    const int above = static_cast<int>(low);
    if (above <= mMin) return above;
    const double below = getDb(above - 1);
    if (std::isfinite(below) && target - below < getDb(above) - target) return above - 1;
    return above;
}

float Mixer::DbScale::toVolume(int rawValue) const {
    const double db = getDb(rawValue);
    if (!std::isfinite(db)) return 0.0f;
    return std::clamp(static_cast<float>(std::pow(10.0, (db - mMaxDb) / 20)), 0.0f, 1.0f);
}

// static
const std::map<Mixer::Control, std::vector<Mixer::ControlNamesAndExpectedCtlType>>
        Mixer::kPossibleControls = {
                {Mixer::MASTER_SWITCH, {{"Master Playback Switch", MIXER_CTL_TYPE_BOOL}}},
                {Mixer::MASTER_VOLUME, {{"Master Playback Volume", MIXER_CTL_TYPE_INT}}},
                {Mixer::HW_VOLUME,
                 {{"Headphone Playback Volume", MIXER_CTL_TYPE_INT},
                  {"Headset Playback Volume", MIXER_CTL_TYPE_INT},
                  {"PCM Playback Volume", MIXER_CTL_TYPE_INT}}},
                {Mixer::MIC_SWITCH, {{"Capture Switch", MIXER_CTL_TYPE_BOOL}}},
                {Mixer::MIC_GAIN, {{"Capture Volume", MIXER_CTL_TYPE_INT}}}};

// static
Mixer::Controls Mixer::initializeMixerControls(struct mixer* mixer) {
    if (mixer == nullptr) return {};
    Controls mixerControls;
    std::string mixerCtlNames;
    for (const auto& [control, possibleCtls] : kPossibleControls) {
        for (const auto& [ctlName, expectedCtlType] : possibleCtls) {
            struct mixer_ctl* ctl = mixer_get_ctl_by_name(mixer, ctlName.c_str());
            if (ctl != nullptr && mixer_ctl_get_type(ctl) == expectedCtlType) {
                mixerControls.emplace(control, ctl);
                if (!mixerCtlNames.empty()) {
                    mixerCtlNames += ",";
                }
                mixerCtlNames += ctlName;
                break;
            }
        }
    }
    if (auto volume = mixerControls.find(HW_VOLUME); volume != mixerControls.end()) {
        if (struct mixer_ctl* ctl = findSwitchOf(mixer, volume->second); ctl != nullptr) {
            mixerControls.emplace(HW_SWITCH, ctl);
            mixerCtlNames += std::string(",") + mixer_ctl_get_name(ctl);
        }
    }
    LOG(DEBUG) << __func__ << ": available mixer control names=[" << mixerCtlNames << "]";
    return mixerControls;
}

// static
Mixer::DbScales Mixer::initializeDbScales(int card, const Controls& controls) {
    DbScales scales;
    for (const auto& [control, ctl] : controls) {
        if (auto scale = DbScale::read(card, ctl); scale.has_value()) {
            scales.emplace(control, *std::move(scale));
        }
    }
    return scales;
}

// pc (#355): the switch of a "... Playback Volume" control ("PCM Playback Switch" for
// "PCM Playback Volume"): a volume of 0 turns it off, as the volume's lowest step may be audible.
// static
struct mixer_ctl* Mixer::findSwitchOf(struct mixer* mixer, struct mixer_ctl* volumeCtl) {
    static const std::string kVolume = "Volume";
    const std::string volumeName = mixer_ctl_get_name(volumeCtl);
    if (volumeName.size() < kVolume.size() ||
        volumeName.compare(volumeName.size() - kVolume.size(), kVolume.size(), kVolume) != 0) {
        return nullptr;
    }
    const std::string switchName =
            volumeName.substr(0, volumeName.size() - kVolume.size()) + "Switch";
    struct mixer_ctl* ctl = mixer_get_ctl_by_name(mixer, switchName.c_str());
    if (ctl == nullptr || mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_BOOL) return nullptr;
    return ctl;
}

std::ostream& operator<<(std::ostream& s, Mixer::Control c) {
    switch (c) {
        case Mixer::Control::MASTER_SWITCH:
            s << "master mute";
            break;
        case Mixer::Control::MASTER_VOLUME:
            s << "master volume";
            break;
        case Mixer::Control::HW_SWITCH:
            s << "volume switch";
            break;
        case Mixer::Control::HW_VOLUME:
            s << "volume";
            break;
        case Mixer::Control::MIC_SWITCH:
            s << "mic mute";
            break;
        case Mixer::Control::MIC_GAIN:
            s << "mic gain";
            break;
    }
    return s;
}

Mixer::Mixer(int card)
    : mMixer(mixer_open(card)),
      mMixerControls(initializeMixerControls(mMixer)),
      mDbScales(initializeDbScales(card, mMixerControls)) {
    if (!isValid()) {
        PLOG(ERROR) << __func__ << ": failed to open mixer for card=" << card;
    }
}

Mixer::~Mixer() {
    if (isValid()) {
        std::lock_guard l(mMixerAccess);
        mixer_close(mMixer);
    }
}

ndk::ScopedAStatus Mixer::getMasterMute(bool* muted) {
    return getMixerControlMute(MASTER_SWITCH, muted);
}

ndk::ScopedAStatus Mixer::getMasterVolume(float* volume) {
    return getMixerControlVolume(MASTER_VOLUME, volume);
}

ndk::ScopedAStatus Mixer::getMicGain(float* gain) {
    return getMixerControlVolume(MIC_GAIN, gain);
}

ndk::ScopedAStatus Mixer::getMicMute(bool* muted) {
    return getMixerControlMute(MIC_SWITCH, muted);
}

ndk::ScopedAStatus Mixer::getVolumes(std::vector<float>* volumes) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(Mixer::HW_VOLUME, &mctl));
    std::lock_guard l(mMixerAccess);
    if (int err = getMixerControlVolumes(Mixer::HW_VOLUME, mctl, volumes); err != 0) {
        LOG(ERROR) << __func__ << ": failed to get volume, err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Mixer::setMasterMute(bool muted) {
    return setMixerControlMute(MASTER_SWITCH, muted);
}

ndk::ScopedAStatus Mixer::setMasterVolume(float volume) {
    return setMixerControlVolume(MASTER_VOLUME, volume);
}

ndk::ScopedAStatus Mixer::setMicGain(float gain) {
    return setMixerControlVolume(MIC_GAIN, gain);
}

ndk::ScopedAStatus Mixer::setMicMute(bool muted) {
    return setMixerControlMute(MIC_SWITCH, muted);
}

ndk::ScopedAStatus Mixer::setVolumes(const std::vector<float>& volumes) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(Mixer::HW_VOLUME, &mctl));
    std::lock_guard l(mMixerAccess);
    if (int err = setMixerControlVolumes(Mixer::HW_VOLUME, mctl, volumes); err != 0) {
        LOG(ERROR) << __func__ << ": failed to set volume, err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (int err = setHwVolumeSwitch(volumes); err != 0) {
        LOG(ERROR) << __func__ << ": failed to set volume switch, err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Mixer::findControl(Control ctl, struct mixer_ctl** result) {
    if (!isValid()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (auto it = mMixerControls.find(ctl); it != mMixerControls.end()) {
        *result = it->second;
        return ndk::ScopedAStatus::ok();
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Mixer::getMixerControlMute(Control ctl, bool* muted) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(ctl, &mctl));
    std::lock_guard l(mMixerAccess);
    std::vector<int> mutedValues;
    if (int err = getMixerControlValues(mctl, &mutedValues); err != 0) {
        LOG(ERROR) << __func__ << ": failed to get " << ctl << ", err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (mutedValues.empty()) {
        LOG(ERROR) << __func__ << ": got no values for " << ctl;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    *muted = mutedValues[0] != 0;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Mixer::getMixerControlVolume(Control ctl, float* volume) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(ctl, &mctl));
    std::lock_guard l(mMixerAccess);
    std::vector<float> volumes;
    if (int err = getMixerControlVolumes(ctl, mctl, &volumes); err != 0) {
        LOG(ERROR) << __func__ << ": failed to get " << ctl << ", err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    if (volumes.empty()) {
        LOG(ERROR) << __func__ << ": got no values for " << ctl;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    *volume = volumes[0];
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Mixer::setMixerControlMute(Control ctl, bool muted) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(ctl, &mctl));
    std::lock_guard l(mMixerAccess);
    if (int err = setMixerControlValue(mctl, muted ? 0 : 1); err != 0) {
        LOG(ERROR) << __func__ << ": failed to set " << ctl << " to " << muted << ", err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Mixer::setMixerControlVolume(Control ctl, float volume) {
    struct mixer_ctl* mctl;
    RETURN_STATUS_IF_ERROR(findControl(ctl, &mctl));
    volume = std::clamp(volume, 0.0f, 1.0f);
    std::lock_guard l(mMixerAccess);
    if (int err = setMixerControlVolumes(
                ctl, mctl, std::vector<float>(mixer_ctl_get_num_values(mctl), volume));
        err != 0) {
        LOG(ERROR) << __func__ << ": failed to set " << ctl << " to " << volume << ", err=" << err;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    return ndk::ScopedAStatus::ok();
}

int Mixer::getMixerControlPercent(struct mixer_ctl* ctl, std::vector<int>* percents) {
    const unsigned int n = mixer_ctl_get_num_values(ctl);
    percents->resize(n);
    for (unsigned int id = 0; id < n; id++) {
        if (int valueOrError = mixer_ctl_get_percent(ctl, id); valueOrError >= 0) {
            (*percents)[id] = valueOrError;
        } else {
            return valueOrError;
        }
    }
    return 0;
}

int Mixer::getMixerControlValues(struct mixer_ctl* ctl, std::vector<int>* values) {
    const unsigned int n = mixer_ctl_get_num_values(ctl);
    values->resize(n);
    for (unsigned int id = 0; id < n; id++) {
        if (int valueOrError = mixer_ctl_get_value(ctl, id); valueOrError >= 0) {
            (*values)[id] = valueOrError;
        } else {
            return valueOrError;
        }
    }
    return 0;
}

int Mixer::getMixerControlVolumes(Control ctl, struct mixer_ctl* mctl,
                                  std::vector<float>* volumes) {
    const auto scale = mDbScales.find(ctl);
    if (scale == mDbScales.end()) {
        std::vector<int> percents;
        if (int err = getMixerControlPercent(mctl, &percents); err != 0) return err;
        volumes->clear();
        std::transform(percents.begin(), percents.end(), std::back_inserter(*volumes),
                       [](int percent) { return std::clamp(percent / 100.0f, 0.0f, 1.0f); });
        return 0;
    }
    std::vector<int> values;
    if (int err = getMixerControlValues(mctl, &values); err != 0) return err;
    volumes->clear();
    std::transform(values.begin(), values.end(), std::back_inserter(*volumes),
                   [&scale](int value) { return scale->second.toVolume(value); });
    return 0;
}

int Mixer::setHwVolumeSwitch(const std::vector<float>& volumes) {
    const auto it = mMixerControls.find(HW_SWITCH);
    if (it == mMixerControls.end()) return 0;
    const bool isAudible =
            std::any_of(volumes.begin(), volumes.end(), [](float volume) { return volume > 0.0f; });
    return setMixerControlValue(it->second, isAudible ? 1 : 0);
}

int Mixer::setMixerControlPercent(struct mixer_ctl* ctl, const std::vector<int>& percents) {
    const unsigned int n = mixer_ctl_get_num_values(ctl);
    for (unsigned int id = 0; id < n; id++) {
        if (int error = mixer_ctl_set_percent(ctl, id, id < percents.size() ? percents[id] : 0);
            error != 0) {
            return error;
        }
    }
    return 0;
}

int Mixer::setMixerControlValue(struct mixer_ctl* ctl, int value) {
    const unsigned int n = mixer_ctl_get_num_values(ctl);
    for (unsigned int id = 0; id < n; id++) {
        if (int error = mixer_ctl_set_value(ctl, id, value); error != 0) {
            return error;
        }
    }
    return 0;
}

int Mixer::setMixerControlVolumes(Control ctl, struct mixer_ctl* mctl,
                                  const std::vector<float>& volumes) {
    const auto scale = mDbScales.find(ctl);
    if (scale == mDbScales.end()) {
        std::vector<int> percents;
        std::transform(volumes.begin(), volumes.end(), std::back_inserter(percents),
                       [](float volume) -> int {
                           return std::floor(std::clamp(volume, 0.0f, 1.0f) * 100);
                       });
        return setMixerControlPercent(mctl, percents);
    }
    const unsigned int n = mixer_ctl_get_num_values(mctl);
    for (unsigned int id = 0; id < n; id++) {
        const float volume = id < volumes.size() ? volumes[id] : 0.0f;
        if (int error = mixer_ctl_set_value(mctl, id, scale->second.toRawValue(volume));
            error != 0) {
            return error;
        }
    }
    return 0;
}

}  // namespace aidl::android::hardware::audio::core::alsa
