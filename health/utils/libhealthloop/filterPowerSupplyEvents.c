/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include <android_bpf_defs.h>
#include <linux/bpf.h>         // struct __sk_buff
#include <linux/netlink.h>     // struct nlmsghdr
#include <stdint.h>

static long (*bpf_skb_load_bytes)(const struct __sk_buff* skb, int off, void* to, int len) =
    (void*)BPF_FUNC_skb_load_bytes;

#define LENGTH_0SUBSYSTEM_EQUAL 11          // length of "\0SUBSYSTEM="
#define LENGTH_POWER_SUPPLY0 13             // length of "power_supply\0"

// Hexadecimal constants representing the strings, assumes little endian format
#define HEX_0SUBSYST 0x5453595342555300uLL  // "\0SUBSYST"
#define HEX_EM_EQUAL 0x00000000003d4d45uLL  // "EM=" + null padding

#define HEX_POWER_SU 0x75735f7265776f70uLL  // "power_su"
#define HEX_PPLY0    0x00000000796c7070uLL  // "pply\0" + null padding

#define HEADER_WORDS 64                     // headers ("ACTION@DEVPATH\0") of up to 512 bytes
#define ONE_BYTES  0x0101010101010101uLL
#define HIGH_BITS  0x8080808080808080uLL

// A kernel uevent starts with the header "ACTION@DEVPATH\0", followed by "ACTION=ACTION\0",
// "DEVPATH=DEVPATH\0" and "SUBSYSTEM=". With h the length of the header including its '\0',
// "\0SUBSYSTEM=" starts at 2 * h + 14: the DEVPATH comes twice before it. A device path of more
// than about 112 characters (the input and hidraw nodes of a Surface's IPTS touch screen, under
// 0000:00:16.4-3e8d0870-271a-4208-8eb5-9acb9402ae04) puts it past the 256 bytes the loop of
// skfilter_power_supply() examines, and such uevents reached healthd: its uevent socket is a
// wakeup source (EPOLLWAKEUP), so their removal during a suspend aborted the suspend.
static inline __attribute__((always_inline)) int filter_by_header(struct __sk_buff* skb) {
    uint64_t word = 0;
    uint64_t at = 0;
    uint64_t found = 0;

    // The 8 bytes that hold the '\0' of the header: (v - 0x01..01) & ~v & 0x80..80 is not zero
    // exactly when one of the bytes of v is zero.
    for (uint64_t w = 0; w < HEADER_WORDS; ++w) {
        if (bpf_skb_load_bytes(skb, w * 8, &word, 8)) return skb->len;
        if ((word - ONE_BYTES) & ~word & HIGH_BITS) {
            at = w * 8;
            found = 1;
            break;
        }
    }
    if (!found) return skb->len;  // no kernel uevent header: let the user space software filter

    // The first '\0' of the word (little endian: byte b is bits 8b to 8b + 7).
    uint64_t h = at + 1;
    for (uint64_t b = 0; b < 8; ++b) {
        if (!((word >> (8 * b)) & 0xff)) break;
        ++h;
    }

    uint64_t i = 2 * h + 14;
    uint64_t buf[2] = {};

    if (bpf_skb_load_bytes(skb, i, &buf, LENGTH_0SUBSYSTEM_EQUAL)) return skb->len;

    uint64_t v = (buf[0] ^ HEX_0SUBSYST) | (buf[1] ^ HEX_EM_EQUAL);
    asm ("" : "+r" (v));  // prevent compiler optimizing ^ | ^ into != || !=
    if (v) return skb->len;  // not where a kernel uevent has it: let the user space software filter

    i += LENGTH_0SUBSYSTEM_EQUAL;

    if (bpf_skb_load_bytes(skb, i, &buf, LENGTH_POWER_SUPPLY0)) return 0;

    v = (buf[0] ^ HEX_POWER_SU) | (buf[1] ^ HEX_PPLY0);
    asm ("" : "+r" (v));  // prevent compiler optimizing ^ | ^ into != || !=
    return v ? 0 : skb->len;
}

DEFINE_BPF_PROG("skfilter/power_supply", AID_ROOT, AID_SYSTEM, skfilter_power_supply)
(struct __sk_buff* skb) {
    // The first character matched is a '\0'. Starting right past the netlink message header
    // is fine since the SUBSYSTEM= text never occurs at the start, as the kernel always
    // adds ACTION=%s DEVPATH=%s SUBSYSTEM=%s first and null terminates each.
    //
    // See also the kobject_uevent_env() implementation:
    // https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/lib/kobject_uevent.c?#n473
    //
    // The upper bound of this loop has been chosen not to exceed the maximum
    // number of instructions in a BPF program (BPF loops are unrolled).
    #define LENGTH_PREFIX 16 // length of "ACTION=\0DEVPATH="
    for (uint64_t i = sizeof(struct nlmsghdr) + LENGTH_PREFIX; i < 256; ++i) {

        // 16 bytes is big enough to cover both
        uint64_t buf[2] = {};

        if (bpf_skb_load_bytes(skb, i, &buf, LENGTH_0SUBSYSTEM_EQUAL))
            break;  // too far -> SUBSYSTEM= not found

        uint64_t v = (buf[0] ^ HEX_0SUBSYST) | (buf[1] ^ HEX_EM_EQUAL);
        asm ("" : "+r" (v));  // prevent compiler optimizing ^ | ^ into != || !=
        if (v) continue;  // no match -> try again at next position

        i += LENGTH_0SUBSYSTEM_EQUAL;

        // No need to zero buffer as second string is not shorter than first

        if (bpf_skb_load_bytes(skb, i, &buf, LENGTH_POWER_SUPPLY0))
            return 0;  // too far -> cannot match -> drop

        v = (buf[0] ^ HEX_POWER_SU) | (buf[1] ^ HEX_PPLY0);
        asm ("" : "+r" (v));  // prevent compiler optimizing ^ | ^ into != || !=
        if (v) return 0;  // did not match -> drop packet

        return skb->len;  // did match -> accept packet
    }

    // The SUBSYSTEM= text has not been found in the bytes that have been
    // examined: it comes after a long DEVPATH, or this is not a kernel uevent.
    return filter_by_header(skb);
}

LICENSE("Apache 2.0");
CRITICAL("healthd");
