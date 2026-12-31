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

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace aidl::android::hardware::bluetooth::impl {

// Air mode of a SCO or eSCO link (Bluetooth Core, Vol 4, Part E, 7.7.35): transparent carries the host's own coding
// (mSBC, LC3-SWB); the others are coded by the controller (CVSD, u-law, A-law).
constexpr uint8_t kAirModeTransparent = 0x03;

// A link change read from an HCI event, for the SCO helpers that follow the stack's links under the user channel.
struct ScoLinkEvent {
    // A successful Synchronous Connection Complete: a SCO or eSCO link is up. Otherwise a successful Disconnection
    // Complete: a link went down, SCO or not (the helpers look the handle up in their own links).
    bool isUp;
    uint16_t handle;
    // Only for a link that came up.
    uint8_t airMode;
};

// The link change in one HCI event (event code, length, parameters), if it is one.
std::optional<ScoLinkEvent> parseScoLinkEvent(const std::vector<uint8_t>& event);

}  // namespace aidl::android::hardware::bluetooth::impl
