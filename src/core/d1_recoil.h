// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core::D1Recoil {

/// D1: installs the recoil fix (D1_RECOIL_FIX, default on) and the recoil probe
/// (D1_RECOIL_PROBE=1); see d1_recoil.cpp. Call once the game's patches are applied.
void Install();

} // namespace Core::D1Recoil
