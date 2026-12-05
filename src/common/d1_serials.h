// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "common/memory_patcher.h"

namespace Core {

/// D1: the known Destiny 1 PS4 title ids, candidates for the D1 behaviour (frame rate, stability,
/// video, signals, input layout, patches; what really decides it is below): CUSA00219 (US and Asia English), CUSA00568 (Europe; its update
/// 01.33 executable is byte-identical to the US one, per a tester's dump report) and CUSA01000
/// (Japan, content id JP9200-CUSA01000_00-DESTINYTHEGAME01; its executable is not yet compared).
///
/// A title id alone is not trusted: CUSA00219 is the build D1 was written against, and every other
/// known id gets the D1 behaviour only when the loaded executable passes the 56578 byte signature
/// (IsSupportedD1Build). The patch files' AppElf only compares the eboot file name and their mask
/// patches ignore APP_VER, so those do not tell builds apart. A gate that runs before the
/// executable is loaded cannot check the signature and says so where it uses the serial alone.
inline constexpr std::string_view kDestiny1Serials[] = {"CUSA00219", "CUSA00568", "CUSA01000"};

constexpr bool IsDestiny1Serial(std::string_view serial) {
    for (const std::string_view known : kDestiny1Serials) {
        if (serial == known) {
            return true;
        }
    }
    return false;
}

/// The exact 56578 instructions (no offsets from 01.29): the build guard for the D1 byte patches.
/// False until the executable is loaded.
inline bool D1Build56578Signature() {
    constexpr std::array<std::uint8_t, 11> display = {0x41, 0xC7, 0x85, 0xF8, 0x28, 0,
                                                      0,    0x80, 0x07, 0,    0};
    constexpr std::array<std::uint8_t, 6> jump = {0x81, 0xCA, 0xFF, 0x03, 0, 0};
    const auto base = MemoryPatcher::g_eboot_address;
    return base != 0 && MemoryPatcher::g_eboot_image_size > 0x18DEC70 &&
           std::memcmp(reinterpret_cast<void*>(base + 0x7E40CF), display.data(), 7) == 0 &&
           std::memcmp(reinterpret_cast<void*>(base + 0x6F5A32), jump.data(), jump.size()) == 0;
}

/// True for CUSA00219 as before (no new check), and for the other known title ids only when the
/// loaded executable passes the 56578 signature. Use only after the executable is loaded.
inline bool IsSupportedD1Build() {
    if (MemoryPatcher::g_game_serial == "CUSA00219") {
        return true;
    }
    return IsDestiny1Serial(MemoryPatcher::g_game_serial) && D1Build56578Signature();
}

} // namespace Core
