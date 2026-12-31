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

// The voice setting of a transparent (mSBC, LC3-SWB) SCO link, in the commands that set one up.
//
// The stack codes these links itself and asks the controller for transparent air coding with the input fields of a
// 16-bit linear PCM link (voice setting 0x0063: 2's complement, 16-bit samples), because its mSBC eSCO parameters
// keep the coded data size of the offloaded codec. A Qualcomm QCA6174 (USB 0cf3:e500, btusb "ROME") then garbles the
// data both ways: the headset plays a loud buzz as soon as the link opens and nothing it sends decodes. It is the
// failure of Linux bug 215576 on the same chip, where the enhanced command carried a 16-bit coded data size; Linux
// went back to the plain command with BlueZ's transparent setting, 0x0003 (8-bit samples), and mSBC works there
// with PipeWire. The input fields carry no meaning for transparent data (it is neither PCM nor sampled), so this
// sends what Linux sends: Setup and Accept Synchronous Connection with transparent air coding get 0x0003. Coded
// links (CVSD) and the enhanced commands pass unchanged.
//
// The command with the voice setting replaced, or nothing when the command needs no change. Takes an HCI command
// as the stack sends it (opcode, parameter length, parameters).
std::optional<std::vector<uint8_t>> withTransparentVoiceSetting(const std::vector<uint8_t>& command);

}  // namespace aidl::android::hardware::bluetooth::impl
