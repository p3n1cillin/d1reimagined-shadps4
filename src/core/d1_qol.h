// SPDX-FileCopyrightText: Copyright 2026 d1reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Core::D1Qol {

/// D1: maps D1_FULLSCREEN, D1_FSR, D1_RCAS, D1_RCAS_STRENGTH, D1_OVERLAY, D1_PRESENT_MODE and
/// D1_FOCUS_MUTE onto upstream's settings (the game-specific layer, so they win over the config).
/// Unset variables change nothing. Call after the settings are loaded and before the window is
/// created.
void ApplySettings();

/// D1: turns D1_FPS=display into the display's refresh rate as a number (30..240; 60 when the rate
/// is unknown, i.e. refresh_rate <= 0) and logs it. Other D1_FPS values are left alone. Call after
/// the window exists and before the frame-rate code reads D1_FPS.
void ResolveDisplayFps(float refresh_rate);

/// D1_FOCUS_MUTE=1: called on window focus changes.
void SetFocus(bool focused);

/// The factor the audio output multiplies its gain by: 0 while D1_FOCUS_MUTE=1 and the window is
/// unfocused, else 1.
float AudioGain();

/// D1_OVERLAY=1: called once per presented frame; keeps the frame-time statistics and logs them
/// every 5 s.
void NoteFrame();

/// The frame-time line for the fps overlay ("avg 6.9 ms  p95 7.4 ms"), empty unless D1_OVERLAY=1.
std::string FrameTimeText();

} // namespace Core::D1Qol
