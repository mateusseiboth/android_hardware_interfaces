/*
 * Copyright (C) 2026 The LineageOS Project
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

#define LOG_TAG "android.hardware.bluetooth.service.default"

#include "ScoVoiceSetting.h"

#include <algorithm>
#include <iterator>

#include "log/log.h"

namespace aidl::android::hardware::bluetooth::impl {

namespace {

// HCI command packet (Bluetooth Core, Vol 4, Part E, 5.4.1): opcode, little endian, and the parameter length.
constexpr size_t kHeaderSize = 3;
constexpr size_t kLengthOffset = 2;

struct VoiceSettingField {
    uint16_t opcode;
    // Offset of the 16-bit voice setting in the command packet, header included.
    size_t offset;
};

// Setup Synchronous Connection (7.1.26): connection handle (2), transmit and receive bandwidth (4 + 4), max latency
// (2), voice setting. Accept Synchronous Connection Request (7.1.27): BD_ADDR (6), then the same fields.
constexpr VoiceSettingField kVoiceSettingFields[] = {
        {0x0428, kHeaderSize + 2 + 4 + 4 + 2},
        {0x0429, kHeaderSize + 6 + 4 + 4 + 2},
};

// Voice setting (6.12): air coding format in bits 0 and 1.
constexpr uint16_t kAirCodingMask = 0x0003;
constexpr uint16_t kAirCodingTransparent = 0x0003;
// Linux BT_VOICE_TRANSPARENT: linear input, 1's complement, 8-bit samples, transparent air coding.
constexpr uint16_t kTransparentVoiceSetting = 0x0003;

uint16_t readLe16(const std::vector<uint8_t>& data, size_t offset) {
    return static_cast<uint16_t>(data[offset] | (data[offset + 1] << 8));
}

}  // namespace

std::optional<std::vector<uint8_t>> withTransparentVoiceSetting(const std::vector<uint8_t>& command) {
    if (command.size() < kHeaderSize || command.size() != kHeaderSize + command[kLengthOffset]) {
        return std::nullopt;
    }
    const uint16_t opcode = readLe16(command, 0);
    const auto field = std::find_if(std::begin(kVoiceSettingFields), std::end(kVoiceSettingFields),
                                    [opcode](const VoiceSettingField& f) { return f.opcode == opcode; });
    if (field == std::end(kVoiceSettingFields) || command.size() < field->offset + 2) {
        return std::nullopt;
    }
    const uint16_t voiceSetting = readLe16(command, field->offset);
    if ((voiceSetting & kAirCodingMask) != kAirCodingTransparent || voiceSetting == kTransparentVoiceSetting) {
        return std::nullopt;
    }
    ALOGI("SCO: voice setting 0x%04x -> 0x%04x for a transparent link (command 0x%04x)", voiceSetting,
          kTransparentVoiceSetting, opcode);
    std::vector<uint8_t> rewritten = command;
    rewritten[field->offset] = static_cast<uint8_t>(kTransparentVoiceSetting & 0xff);
    rewritten[field->offset + 1] = static_cast<uint8_t>(kTransparentVoiceSetting >> 8);
    return rewritten;
}

}  // namespace aidl::android::hardware::bluetooth::impl
