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
#include <map>
#include <mutex>
#include <vector>

namespace aidl::android::hardware::bluetooth::impl {

// SCO data packets of transparent links (mSBC, LC3-SWB) in the sizes each side takes.
//
// The Android stack codes those links itself, one 60-byte frame per HCI SCO packet, and drops a packet of any other
// size (btm_sco_hci.cc enqueue_packet; its HFP HAL reports no packet size on Android, so it always takes 60). It also
// sends only after it receives (the incoming packets clock the outgoing ones), so a dropped stream is silent both
// ways. A USB controller sends what its isochronous alternate setting carries, three USB frames per HCI packet: 24
// bytes of data on alternate setting 1 (9-byte frames, the one btusb picks for mSBC without setting 6), 72 on 3;
// only setting 6 (63-byte frames) makes 60. This regroups the controller's data into 60-byte packets for the stack,
// and the stack's packets into packets of the size the controller sends, which is the size it expects back (Linux
// user space does the same: BlueZ and PipeWire write SCO packets of the size they read). Until the first packet
// from the controller, and for CVSD links (the stack sends those back in the sizes it got), packets pass unchanged.
class ScoPacketizer {
  public:
    using Packets = std::vector<std::vector<uint8_t>>;

    // Forgets every link: a new stack starts.
    void reset();

    // Every HCI event from the controller, as the stack gets it (event code, length, parameters).
    void onEvent(const std::vector<uint8_t>& event);

    // An HCI SCO packet from the controller (handle, length, data): the packets to give the stack, maybe none.
    Packets fromController(const std::vector<uint8_t>& packet);

    // An HCI SCO packet from the stack: the packets to send the controller, maybe none.
    Packets toController(const std::vector<uint8_t>& packet);

  private:
    struct Link {
        // Data from the controller not yet in a packet for the stack, and the first bad status flag among it.
        std::vector<uint8_t> rx;
        uint8_t rxStatus{0};
        // Data from the stack not yet in a packet for the controller.
        std::vector<uint8_t> tx;
        // The data size of the controller's packets on this link, 0 before the first one.
        size_t controllerSize{0};
        // For the log when the link closes: the bytes the controller sent and the mSBC frame starts among them (H2
        // header and sync word), one per 60 bytes when the data arrives clean. The last three bytes seen, to find a
        // frame start that spans two packets.
        size_t rxBytes{0};
        size_t rxFrameStarts{0};
        // And how many of the controller's packets came marked bad (the packet status flag, Bluetooth Core, Vol 4,
        // Part E, 5.4.3): the stack conceals every frame with data from one, so clean frames can still be silence.
        size_t rxPackets{0};
        size_t rxBadPackets{0};
        uint32_t rxLastBytes{0};
    };

    // Counts the mSBC frame starts in data from the controller.
    static void countFrameStarts(Link& link, const uint8_t* data, size_t size);

    std::mutex mLock;
    // Open transparent links by connection handle.
    std::map<uint16_t, Link> mLinks;
};

}  // namespace aidl::android::hardware::bluetooth::impl
