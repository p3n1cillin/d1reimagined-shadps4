// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

namespace Core {

/// D1: the Destiny 1 PS4 title ids the D1 behaviour (frame rate, stability, video, signals, input
/// layout, patches) applies to: CUSA00219 (US and Asia English), CUSA00568 (Europe; its update 01.33
/// executable is byte-identical to the US one, per a tester's dump report) and CUSA01000 (Japan,
/// content id JP9200-CUSA01000_00-DESTINYTHEGAME01; its executable is not yet compared).
///
/// A title id is accepted only as a candidate: the executable checks (the patch files' AppElf and
/// APP_VER, the tester setup's executable pin) decide whether the build really matches, so a
/// region whose executable differs is not patched.
inline constexpr std::string_view kDestiny1Serials[] = {"CUSA00219", "CUSA00568", "CUSA01000"};

constexpr bool IsDestiny1Serial(std::string_view serial) {
    for (const std::string_view known : kDestiny1Serials) {
        if (serial == known) {
            return true;
        }
    }
    return false;
}

} // namespace Core
