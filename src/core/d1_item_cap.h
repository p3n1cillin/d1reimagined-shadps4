// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core::D1ItemCap {

/// D1: installs the Attack/Defense cap (D1_ITEM_LEVEL_CAP, default 60 = 400) and the item-quality
/// probe (D1_QUALITY_PROBE=1); see d1_item_cap.cpp. Call once the game's patches are applied.
void Install();

} // namespace Core::D1ItemCap
