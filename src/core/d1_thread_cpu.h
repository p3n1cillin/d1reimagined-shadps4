// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core::D1ThreadCpu {

/// With D1_DRAW_STATS=1, logs every 5 s the CPU use of the process's busiest threads ("D1
/// threads"), as a share of one core. Does nothing when the stats are off and on other OSes than
/// Windows.
void MaybeLog();

} // namespace Core::D1ThreadCpu
