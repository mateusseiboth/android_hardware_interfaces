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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace aidl::android::hardware::bluetooth::impl {

// The USB isochronous alternate setting of a btusb controller, for SCO audio under the user channel.
//
// A USB controller carries SCO data on its isochronous interface, which btusb leaves at alternate setting 0 (no
// bandwidth) until a SCO link comes up. btusb follows the links of the kernel's own stack only: under the user
// channel the kernel sees no links, so the interface stayed at 0 and a headset's call link was silent both ways.
// Since Linux 6.15 the user channel can switch it with HCI driver packets (btusb "Supported Altsettings" and
// "Switch Altsetting"). This follows the controller's Synchronous Connection Complete and Disconnection Complete
// events and picks the setting btusb would (btusb_work): CVSD with 16-bit samples, as the stack sets up, 2, 4 or 5
// for one, two or three links; transparent (mSBC, LC3-SWB) 6 when the interface has it, else 3 on a Realtek radio
// whose SCO packets take 72 bytes (BTUSB_USE_ALT3_FOR_WBS), else 1; 0 with no link. The manufacturer and the SCO
// packet length come from the stack's own Read Local Version Information and Read Buffer Size at startup. On a
// Realtek 13d3:3570 setting 1 carried clean mSBC frames, yet the headset's microphone recorded silence (#796).
// On a kernel or driver without the commands the packets are refused or answered "unknown command": nothing changes.
// Settings 1 and 3 carry 24 and 72 bytes of data per HCI packet, not the 60 the stack takes: ScoPacketizer regroups
// them. Each switch to 0 logs "urb ... submission failed (90)" in the kernel once, harmless: btusb_switch_alt_setting
// submits a receive URB on setting 0, whose endpoint has no packet size (btusb_work does not for 0, the driver command
// does).
class ScoAltSetting {
  public:
    // Sends one HCI driver packet (without the packet type byte).
    using Sender = std::function<void(const std::vector<uint8_t>&)>;

    explicit ScoAltSetting(Sender send);

    // Asks which alternate settings the interface has, and starts from 0 (a stack that died in a call left it up).
    void start();

    // Every HCI event from the controller, as the stack gets it (event code, length, parameters).
    void onEvent(const std::vector<uint8_t>& event);

    // Every HCI driver packet from the kernel (opcode, length, parameters).
    void onDriverPacket(const std::vector<uint8_t>& packet);

  private:
    // Keeps the manufacturer and the SCO packet length from the Command Complete events they come in.
    void readControllerLocked(const std::vector<uint8_t>& event);
    uint8_t pickTransparentLocked() const;
    uint8_t pickLocked() const;
    void applyLocked();
    void switchLocked(uint8_t altSetting);

    Sender mSend;
    std::mutex mLock;
    // Open SCO and eSCO links: connection handle -> air mode.
    std::map<uint16_t, uint8_t> mLinks;
    std::set<uint8_t> mAltSettings;
    bool mIsRealtek{false};
    size_t mScoMtu{0};
    int mCurrent{-1};
};

}  // namespace aidl::android::hardware::bluetooth::impl
