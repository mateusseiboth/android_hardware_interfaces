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

#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <android-base/thread_annotations.h>
#include <android/binder_auto_utils.h>

extern "C" {
#include <tinyalsa/mixer.h>
}

namespace aidl::android::hardware::audio::core::alsa {

class Mixer {
  public:
    explicit Mixer(int card);
    ~Mixer();

    bool isValid() const { return mMixer != nullptr; }

    ndk::ScopedAStatus getMasterMute(bool* muted);
    ndk::ScopedAStatus getMasterVolume(float* volume);
    ndk::ScopedAStatus getMicGain(float* gain);
    ndk::ScopedAStatus getMicMute(bool* muted);
    ndk::ScopedAStatus getVolumes(std::vector<float>* volumes);
    ndk::ScopedAStatus setMasterMute(bool muted);
    ndk::ScopedAStatus setMasterVolume(float volume);
    ndk::ScopedAStatus setMicGain(float gain);
    ndk::ScopedAStatus setMicMute(bool muted);
    ndk::ScopedAStatus setVolumes(const std::vector<float>& volumes);

  private:
    enum Control {
        MASTER_SWITCH,
        MASTER_VOLUME,
        HW_SWITCH,
        HW_VOLUME,
        MIC_SWITCH,
        MIC_GAIN,
    };
    using ControlNamesAndExpectedCtlType = std::pair<std::string, enum mixer_ctl_type>;
    using Controls = std::map<Control, struct mixer_ctl*>;

    // pc (#355): the dB scale a volume control declares in its TLV. A volume (an amplitude in
    // [0, 1], 1 being the control's maximum) goes to the raw value with that attenuation, instead
    // of the same percentage of the raw range: on a dB-stepped control (USB DACs) that put the
    // first volume step at half the range and the rest of the curve in the last few steps.
    class DbScale {
      public:
        static std::optional<DbScale> read(int card, struct mixer_ctl* ctl);

        double getDb(int rawValue) const;
        int toRawValue(float volume) const;
        float toVolume(int rawValue) const;

      private:
        DbScale(std::vector<unsigned int> tlv, int min, int max);

        std::vector<unsigned int> mTlv;
        int mMin;
        int mMax;
        double mMaxDb;
    };
    using DbScales = std::map<Control, DbScale>;

    friend std::ostream& operator<<(std::ostream&, Control);
    static const std::map<Control, std::vector<ControlNamesAndExpectedCtlType>> kPossibleControls;
    static Controls initializeMixerControls(struct mixer* mixer);
    static DbScales initializeDbScales(int card, const Controls& controls);
    static struct mixer_ctl* findSwitchOf(struct mixer* mixer, struct mixer_ctl* volumeCtl);

    ndk::ScopedAStatus findControl(Control ctl, struct mixer_ctl** result);
    ndk::ScopedAStatus getMixerControlMute(Control ctl, bool* muted);
    ndk::ScopedAStatus getMixerControlVolume(Control ctl, float* volume);
    ndk::ScopedAStatus setMixerControlMute(Control ctl, bool muted);
    ndk::ScopedAStatus setMixerControlVolume(Control ctl, float volume);

    int getMixerControlPercent(struct mixer_ctl* ctl, std::vector<int>* percents)
            REQUIRES(mMixerAccess);
    int getMixerControlValues(struct mixer_ctl* ctl, std::vector<int>* values)
            REQUIRES(mMixerAccess);
    int getMixerControlVolumes(Control ctl, struct mixer_ctl* mctl, std::vector<float>* volumes)
            REQUIRES(mMixerAccess);
    int setHwVolumeSwitch(const std::vector<float>& volumes) REQUIRES(mMixerAccess);
    int setMixerControlPercent(struct mixer_ctl* ctl, const std::vector<int>& percents)
            REQUIRES(mMixerAccess);
    int setMixerControlValue(struct mixer_ctl* ctl, int value) REQUIRES(mMixerAccess);
    int setMixerControlVolumes(Control ctl, struct mixer_ctl* mctl,
                               const std::vector<float>& volumes) REQUIRES(mMixerAccess);

    // Since ALSA functions do not use internal locking, enforce thread safety at our level.
    std::mutex mMixerAccess;
    // The mixer object is owned by ALSA and will be released when the mixer is closed.
    struct mixer* const mMixer;
    // `mMixerControls` will only be initialized in constructor. After that, it will only be
    // read but not be modified. Each mixer_ctl object is owned by ALSA, it's life span is
    // the same as of the mixer itself.
    const Controls mMixerControls;
    // pc (#355): the dB scales of the volume controls that declare one, read in the constructor.
    // A control without one keeps the percentage of its raw range.
    const DbScales mDbScales;
};

}  // namespace aidl::android::hardware::audio::core::alsa
