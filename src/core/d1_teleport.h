// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core::D1Teleport {

bool Enabled();
void DrawTab();
void Press();

/// Read-only: the local Guardian's world position in metres (true when read) and, when it can be
/// read, the facing in radians (NaN otherwise). Never writes; every read is checked.
bool ReadPlayer(float pos[3], float* yaw);

} // namespace Core::D1Teleport
