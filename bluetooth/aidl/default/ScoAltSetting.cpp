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

#include "ScoAltSetting.h"

#include <algorithm>
#include <iterator>

#include "log/log.h"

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
constexpr uint8_t kAirModeTransparent = 0x03;

// HCI driver packets (Linux include/net/bluetooth/hci_drv.h, drivers/bluetooth/btusb.c): opcode and length, little
// endian. btusb's commands are in the driver specific group (OGF 0x01): opcode (0x01 << 10) | OCF.
constexpr uint16_t kOpSupportedAltSettings = 0x0400;
constexpr uint16_t kOpSwitchAltSetting = 0x0401;
constexpr uint16_t kEvCommandStatus = 0x0000;
constexpr uint16_t kEvCommandComplete = 0x0001;
constexpr size_t kDriverHeaderSize = 4;
// Event header, then the command's opcode and status, then the reply.
constexpr size_t kReplyOpcodeOffset = 4;
constexpr size_t kReplyStatusOffset = 6;
constexpr size_t kReplyDataOffset = 7;

// btusb_work: CVSD links with 16-bit samples.
constexpr uint8_t kCvsdAltSettings[] = {2, 4, 5};
constexpr uint8_t kTransparentAltSetting = 6;
constexpr uint8_t kTransparentFallbackAltSetting = 1;

uint16_t readLe16(const std::vector<uint8_t>& data, size_t offset) {
    return static_cast<uint16_t>(data[offset] | (data[offset + 1] << 8));
}

std::vector<uint8_t> buildCommand(uint16_t opcode, const std::vector<uint8_t>& params) {
    std::vector<uint8_t> packet = {static_cast<uint8_t>(opcode & 0xff), static_cast<uint8_t>(opcode >> 8),
                                   static_cast<uint8_t>(params.size() & 0xff),
                                   static_cast<uint8_t>(params.size() >> 8)};
    packet.insert(packet.end(), params.begin(), params.end());
    return packet;
}

}  // namespace

ScoAltSetting::ScoAltSetting(Sender send) : mSend(std::move(send)) {}

void ScoAltSetting::start() {
    std::lock_guard<std::mutex> guard(mLock);
    mLinks.clear();
    mSend(buildCommand(kOpSupportedAltSettings, {}));
    switchLocked(0);
}

void ScoAltSetting::onEvent(const std::vector<uint8_t>& event) {
    if (event.empty()) {
        return;
    }
    const uint8_t code = event[0];
    if (code != kSyncConnectionComplete && code != kDisconnectionComplete) {
        return;
    }
    const size_t minSize =
            code == kSyncConnectionComplete ? kSyncConnectionCompleteSize : kDisconnectionCompleteSize;
    if (event.size() < minSize || event[kStatusOffset] != 0) {
        return;
    }
    const uint16_t handle = readLe16(event, kHandleOffset) & kHandleMask;
    std::lock_guard<std::mutex> guard(mLock);
    if (code == kSyncConnectionComplete) {
        mLinks[handle] = event[kAirModeOffset];
    } else if (mLinks.erase(handle) == 0) {
        // An ACL or LE link went down, not a SCO one.
        return;
    }
    applyLocked();
}

void ScoAltSetting::onDriverPacket(const std::vector<uint8_t>& packet) {
    if (packet.size() < kReplyDataOffset) {
        return;
    }
    const uint16_t event = readLe16(packet, 0);
    const uint16_t opcode = readLe16(packet, kReplyOpcodeOffset);
    const uint8_t status = packet[kReplyStatusOffset];
    std::lock_guard<std::mutex> guard(mLock);
    if (event == kEvCommandStatus && opcode == kOpSwitchAltSetting) {
        ALOGI_IF(status == 0, "SCO: USB alternate setting %d", mCurrent);
        ALOGW_IF(status != 0, "SCO: the driver could not switch the USB alternate setting to %d (status %u)",
                 mCurrent, status);
        return;
    }
    if (event != kEvCommandComplete || opcode != kOpSupportedAltSettings || status != 0 ||
        packet.size() < kReplyDataOffset + 1) {
        return;
    }
    const size_t count = std::min<size_t>(packet[kReplyDataOffset], packet.size() - kReplyDataOffset - 1);
    mAltSettings.clear();
    for (size_t i = 0; i < count; i++) {
        mAltSettings.insert(packet[kReplyDataOffset + 1 + i]);
    }
    ALOGI("SCO: the controller has %zu USB alternate settings", mAltSettings.size());
    applyLocked();
}

uint8_t ScoAltSetting::pickLocked() const {
    if (mLinks.empty()) {
        return 0;
    }
    const bool isTransparent = std::any_of(mLinks.begin(), mLinks.end(), [](const auto& link) {
        return link.second == kAirModeTransparent;
    });
    if (!isTransparent) {
        const size_t index = std::min(mLinks.size(), std::size(kCvsdAltSettings)) - 1;
        return kCvsdAltSettings[index];
    }
    return mAltSettings.count(kTransparentAltSetting) ? kTransparentAltSetting
                                                      : kTransparentFallbackAltSetting;
}

void ScoAltSetting::applyLocked() {
    const uint8_t altSetting = pickLocked();
    if (altSetting == mCurrent) {
        return;
    }
    switchLocked(altSetting);
}

void ScoAltSetting::switchLocked(uint8_t altSetting) {
    mCurrent = altSetting;
    mSend(buildCommand(kOpSwitchAltSetting, {altSetting}));
}

}  // namespace aidl::android::hardware::bluetooth::impl
