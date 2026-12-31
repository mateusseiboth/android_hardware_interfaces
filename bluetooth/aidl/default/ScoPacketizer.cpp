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

#include "ScoPacketizer.h"

#include <optional>

#include "ScoLinkEvent.h"
#include "log/log.h"

namespace aidl::android::hardware::bluetooth::impl {

namespace {

// HCI SCO data packet (Bluetooth Core, Vol 4, Part E, 5.4.3): the connection handle with the packet status flag in
// bits 12 and 13, little endian, then the data length in one byte.
constexpr size_t kHeaderSize = 3;
constexpr size_t kLengthOffset = 2;
constexpr uint16_t kHandleMask = 0x0fff;
constexpr unsigned kStatusShift = 12;
constexpr uint16_t kStatusMask = 0x3;

// One mSBC or LC3-SWB frame with its H2 header and padding byte: the only size btm_sco_hci.cc takes on Android
// (BTM_MSBC_PKT_LEN, BTM_LC3_PKT_LEN).
constexpr size_t kStackPacketSize = 60;

bool isScoPacket(const std::vector<uint8_t>& packet) {
    return packet.size() >= kHeaderSize && packet.size() == kHeaderSize + packet[kLengthOffset];
}

uint16_t readHandleAndFlags(const std::vector<uint8_t>& packet) {
    return static_cast<uint16_t>(packet[0] | (packet[1] << 8));
}

std::vector<uint8_t> buildPacket(uint16_t handle, uint8_t status, const std::vector<uint8_t>& data, size_t size) {
    const uint16_t handleAndFlags = static_cast<uint16_t>(handle | (status << kStatusShift));
    std::vector<uint8_t> packet = {static_cast<uint8_t>(handleAndFlags & 0xff),
                                   static_cast<uint8_t>(handleAndFlags >> 8), static_cast<uint8_t>(size)};
    packet.insert(packet.end(), data.begin(), data.begin() + size);
    return packet;
}

void dropFront(std::vector<uint8_t>& data, size_t size) {
    data.erase(data.begin(), data.begin() + size);
}

}  // namespace

void ScoPacketizer::reset() {
    std::lock_guard<std::mutex> guard(mLock);
    mLinks.clear();
}

void ScoPacketizer::onEvent(const std::vector<uint8_t>& event) {
    const std::optional<ScoLinkEvent> link = parseScoLinkEvent(event);
    if (!link) {
        return;
    }
    std::lock_guard<std::mutex> guard(mLock);
    // A handle can come back for a new link: start it empty, or forget it for a coded (CVSD) one.
    mLinks.erase(link->handle);
    if (link->isUp && link->airMode == kAirModeTransparent) {
        mLinks.emplace(link->handle, Link{});
    }
}

ScoPacketizer::Packets ScoPacketizer::fromController(const std::vector<uint8_t>& packet) {
    if (!isScoPacket(packet)) {
        return {packet};
    }
    const uint16_t handleAndFlags = readHandleAndFlags(packet);
    const uint16_t handle = handleAndFlags & kHandleMask;
    const uint8_t status = static_cast<uint8_t>((handleAndFlags >> kStatusShift) & kStatusMask);
    const size_t size = packet.size() - kHeaderSize;

    std::lock_guard<std::mutex> guard(mLock);
    auto found = mLinks.find(handle);
    if (found == mLinks.end()) {
        return {packet};
    }
    Link& link = found->second;
    if (size != 0 && size != link.controllerSize) {
        ALOGI("SCO: the controller sends %zu-byte packets on link 0x%03x, the stack takes %zu", size, handle,
              kStackPacketSize);
        link.controllerSize = size;
    }

    // A packet for the stack is marked bad when any data in it came marked bad (the stack then conceals the frame).
    uint8_t packetStatus = link.rxStatus != 0 ? link.rxStatus : status;
    link.rx.insert(link.rx.end(), packet.begin() + kHeaderSize, packet.end());
    Packets packets;
    while (link.rx.size() >= kStackPacketSize) {
        packets.push_back(buildPacket(handle, packetStatus, link.rx, kStackPacketSize));
        dropFront(link.rx, kStackPacketSize);
        packetStatus = status;
    }
    // What is left came with this packet.
    link.rxStatus = link.rx.empty() ? 0 : status;
    return packets;
}

ScoPacketizer::Packets ScoPacketizer::toController(const std::vector<uint8_t>& packet) {
    if (!isScoPacket(packet)) {
        return {packet};
    }
    const uint16_t handle = readHandleAndFlags(packet) & kHandleMask;

    std::lock_guard<std::mutex> guard(mLock);
    auto found = mLinks.find(handle);
    if (found == mLinks.end() || found->second.controllerSize == 0) {
        return {packet};
    }
    Link& link = found->second;
    link.tx.insert(link.tx.end(), packet.begin() + kHeaderSize, packet.end());
    Packets packets;
    while (link.tx.size() >= link.controllerSize) {
        packets.push_back(buildPacket(handle, 0, link.tx, link.controllerSize));
        dropFront(link.tx, link.controllerSize);
    }
    return packets;
}

}  // namespace aidl::android::hardware::bluetooth::impl
