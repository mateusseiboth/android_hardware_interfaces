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

#include <algorithm>
#include <iterator>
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

// The start of an mSBC frame (HFP 1.9, 5.7.4 and Appendix A): the H2 header, 0x01 and 0x08 with a 2-bit sequence
// number repeated in the high nibble, then the SBC sync word 0xad.
constexpr uint8_t kH2Header0 = 0x01;
constexpr uint8_t kH2Header1[] = {0x08, 0x38, 0xc8, 0xf8};
constexpr uint8_t kMsbcSyncWord = 0xad;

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

void ScoPacketizer::countFrameStarts(Link& link, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        link.rxLastBytes = ((link.rxLastBytes << 8) | data[i]) & 0xffffff;
        const uint8_t first = static_cast<uint8_t>(link.rxLastBytes >> 16);
        const uint8_t second = static_cast<uint8_t>(link.rxLastBytes >> 8);
        const uint8_t third = static_cast<uint8_t>(link.rxLastBytes);
        const bool isH2Header1 =
                std::find(std::begin(kH2Header1), std::end(kH2Header1), second) != std::end(kH2Header1);
        link.rxFrameStarts += first == kH2Header0 && isH2Header1 && third == kMsbcSyncWord;
    }
    link.rxBytes += size;
}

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
    const auto closed = mLinks.find(link->handle);
    if (closed != mLinks.end()) {
        ALOGI("SCO: link 0x%03x closed, the controller sent %zu bytes with %zu mSBC frame starts (%zu if clean), "
              "%zu of %zu packets marked bad",
              link->handle, closed->second.rxBytes, closed->second.rxFrameStarts,
              closed->second.rxBytes / kStackPacketSize, closed->second.rxBadPackets, closed->second.rxPackets);
        mLinks.erase(closed);
    }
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
    countFrameStarts(link, packet.data() + kHeaderSize, size);
    link.rxPackets++;
    link.rxBadPackets += status != 0;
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
