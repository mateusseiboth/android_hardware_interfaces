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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace aidl::android::hardware::audio::core::alsa {

// Reading and writing one PCM sample as a float in [-1, 1], for the capture processing (the built-in
// microphone's #514 stages, the microphone sensitivity). Writing clamps to full scale.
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

}  // namespace aidl::android::hardware::audio::core::alsa
