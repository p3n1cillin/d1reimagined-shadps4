// SPDX-FileCopyrightText: Copyright 2026 Platinum Banner contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core::D1KbmPrompts {

/// D1 (Platinum Banner): installs the keyboard-prompt hooks when D1_KBM_PROMPTS or
/// D1_KBM_PROMPTS_DEBUG is set. Call after the game's patches are applied.
void Install();

} // namespace Core::D1KbmPrompts
