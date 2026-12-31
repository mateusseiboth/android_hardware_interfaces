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

#include "ScoLinkEvent.h"

namespace aidl::android::hardware::bluetooth::impl {

namespace {

// HCI events (Bluetooth Core, Vol 4, Part E, 7.7). Offsets count the event code and the length byte.
constexpr uint8_t kDisconnectionComplete = 0x05;
constexpr size_t kDisconnectionCompleteSize = 6;
constexpr uint8_t kSyncConnectionComplete = 0x2c;
constexpr size_t kSyncConnectionCompleteSize = 19;
constexpr size_t kStatusOffset = 2;
constexpr size_t kHandleOffset = 3;
constexpr size_t kAirModeOffset = 18;
constexpr uint16_t kHandleMask = 0x0fff;

}  // namespace

std::optional<ScoLinkEvent> parseScoLinkEvent(const std::vector<uint8_t>& event) {
    if (event.empty()) {
        return std::nullopt;
    }
    const uint8_t code = event[0];
    if (code != kSyncConnectionComplete && code != kDisconnectionComplete) {
        return std::nullopt;
    }
    const bool isUp = code == kSyncConnectionComplete;
    const size_t minSize = isUp ? kSyncConnectionCompleteSize : kDisconnectionCompleteSize;
    if (event.size() < minSize || event[kStatusOffset] != 0) {
        return std::nullopt;
    }
    const uint16_t handle =
            static_cast<uint16_t>(event[kHandleOffset] | (event[kHandleOffset + 1] << 8)) & kHandleMask;
    const uint8_t airMode = isUp ? event[kAirModeOffset] : uint8_t{0};
    return ScoLinkEvent{isUp, handle, airMode};
}

}  // namespace aidl::android::hardware::bluetooth::impl
