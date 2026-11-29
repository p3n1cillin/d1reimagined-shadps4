// SPDX-FileCopyrightText: Copyright 2026 d1reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: PC display options, all off unless their D1_* variable is set (d1/README.md, "PC display
// options"). They map onto upstream's own settings wherever one exists.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "core/d1_qol.h"
#include "core/emulator_settings.h"

namespace Core::D1Qol {

namespace {

constexpr int MinDisplayFps = 30;
constexpr int MaxDisplayFps = 240;
constexpr int FallbackDisplayFps = 60;
constexpr float MaxRcasAttenuation = 3.0f; // the range of upstream's settings slider

std::atomic<bool> g_focus_mute{false};
std::atomic<bool> g_focused{true};

bool g_overlay = false;
std::atomic<float> g_avg_ms{0.0f};
std::atomic<float> g_p95_ms{0.0f};

const char* Env(const char* name) {
    const char* s = std::getenv(name);
    return s != nullptr && *s != '\0' ? s : nullptr;
}

bool EqualsNoCase(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

bool IsOn(const char* s) {
    return std::strcmp(s, "0") != 0;
}

void ApplyFullscreen(const char* s) {
    if (EqualsNoCase(s, "off")) {
        EmulatorSettings.SetFullScreen(false, true);
        EmulatorSettings.SetFullScreenMode("Windowed", true);
    } else if (EqualsNoCase(s, "borderless")) {
        EmulatorSettings.SetFullScreen(true, true);
        EmulatorSettings.SetFullScreenMode("Fullscreen (Borderless)", true);
    } else if (EqualsNoCase(s, "exclusive")) {
        EmulatorSettings.SetFullScreen(true, true);
        EmulatorSettings.SetFullScreenMode("Fullscreen", true);
    } else {
        LOG_ERROR(Frontend, "D1_FULLSCREEN={}: expected off, borderless or exclusive; ignored", s);
        return;
    }
    LOG_INFO(Frontend, "D1_FULLSCREEN={}: full_screen={} mode={}", s,
             EmulatorSettings.IsFullScreen(), EmulatorSettings.GetFullScreenMode());
}

void ApplyPresentMode(const char* s) {
    if (EqualsNoCase(s, "mailbox")) {
        EmulatorSettings.SetPresentMode("Mailbox", true);
    } else if (EqualsNoCase(s, "fifo")) {
        EmulatorSettings.SetPresentMode("Fifo", true);
    } else if (EqualsNoCase(s, "immediate")) {
        EmulatorSettings.SetPresentMode("Immediate", true);
    } else {
        LOG_ERROR(Frontend, "D1_PRESENT_MODE={}: expected mailbox, fifo or immediate; ignored", s);
        return;
    }
    LOG_INFO(Frontend, "D1_PRESENT_MODE: {}", EmulatorSettings.GetPresentMode());
}

void ApplyRcasStrength(const char* s) {
    char* end = nullptr;
    const float value = std::strtof(s, &end);
    if (end == s || !std::isfinite(value)) {
        LOG_ERROR(Frontend, "D1_RCAS_STRENGTH={}: not a number; ignored", s);
        return;
    }
    const float attenuation = std::clamp(value, 0.0f, MaxRcasAttenuation);
    EmulatorSettings.SetRcasAttenuation(static_cast<int>(std::lround(attenuation * 1000.0f)), true);
    LOG_INFO(Frontend, "D1_RCAS_STRENGTH: rcas_attenuation {}",
             EmulatorSettings.GetRcasAttenuation());
}

} // namespace

void ApplySettings() {
    if (const char* s = Env("D1_FULLSCREEN")) {
        ApplyFullscreen(s);
    }
    if (const char* s = Env("D1_PRESENT_MODE")) {
        ApplyPresentMode(s);
    }
    if (const char* s = Env("D1_FSR")) {
        EmulatorSettings.SetFsrEnabled(IsOn(s), true);
        LOG_INFO(Frontend, "D1_FSR: {}", EmulatorSettings.IsFsrEnabled());
    }
    if (const char* s = Env("D1_RCAS")) {
        EmulatorSettings.SetRcasEnabled(IsOn(s), true);
        LOG_INFO(Frontend, "D1_RCAS: {}", EmulatorSettings.IsRcasEnabled());
    }
    if (const char* s = Env("D1_RCAS_STRENGTH")) {
        ApplyRcasStrength(s);
    }
    if (const char* s = Env("D1_OVERLAY")) {
        g_overlay = IsOn(s);
        EmulatorSettings.SetShowFpsCounter(g_overlay, true);
        LOG_INFO(Frontend, "D1_OVERLAY: {}", g_overlay);
    }
    if (const char* s = Env("D1_FOCUS_MUTE")) {
        g_focus_mute.store(IsOn(s));
        LOG_INFO(Frontend, "D1_FOCUS_MUTE: {}", g_focus_mute.load());
    }
}

void ResolveDisplayFps(float refresh_rate) {
    const char* s = Env("D1_FPS");
    if (s == nullptr || !EqualsNoCase(s, "display")) {
        return;
    }
    int rate = FallbackDisplayFps;
    if (std::isfinite(refresh_rate) && refresh_rate > 0.0f) {
        rate =
            std::clamp(static_cast<int>(std::lround(refresh_rate)), MinDisplayFps, MaxDisplayFps);
    }
    const std::string value = std::to_string(rate);
#ifdef _WIN32
    _putenv_s("D1_FPS", value.c_str());
#else
    setenv("D1_FPS", value.c_str(), 1);
#endif
    LOG_INFO(Frontend, "D1_FPS=display: display refresh {:.2f} Hz, frame-rate preset {}",
             refresh_rate, rate);
}

void SetFocus(bool focused) {
    g_focused.store(focused);
    if (g_focus_mute.load()) {
        LOG_INFO(Frontend, "D1_FOCUS_MUTE: window {}, audio {}", focused ? "focused" : "unfocused",
                 focused ? "restored" : "muted");
    }
}

float AudioGain() {
    return g_focus_mute.load(std::memory_order_relaxed) &&
                   !g_focused.load(std::memory_order_relaxed)
               ? 0.0f
               : 1.0f;
}

void NoteFrame() {
    if (!g_overlay) {
        return;
    }
    using Clock = std::chrono::steady_clock;
    static std::vector<float> intervals_ms; // the present thread is the only caller
    static Clock::time_point last_frame{};
    static Clock::time_point window_start{};
    static Clock::time_point last_log{};

    const auto now = Clock::now();
    if (last_frame != Clock::time_point{}) {
        intervals_ms.push_back(std::chrono::duration<float, std::milli>(now - last_frame).count());
    }
    last_frame = now;
    if (window_start == Clock::time_point{}) {
        window_start = last_log = now;
    }
    if (now - window_start < std::chrono::seconds(1)) {
        return;
    }
    if (!intervals_ms.empty()) {
        float sum = 0.0f;
        for (const float v : intervals_ms) {
            sum += v;
        }
        const std::size_t p95_index =
            std::min(intervals_ms.size() - 1, intervals_ms.size() * 95 / 100);
        std::nth_element(intervals_ms.begin(), intervals_ms.begin() + p95_index,
                         intervals_ms.end());
        g_avg_ms.store(sum / static_cast<float>(intervals_ms.size()));
        g_p95_ms.store(intervals_ms[p95_index]);
    }
    const std::size_t frames = intervals_ms.size();
    intervals_ms.clear();
    window_start = now;
    if (now - last_log >= std::chrono::seconds(5)) {
        last_log = now;
        LOG_INFO(Frontend, "D1_OVERLAY: {} frames in the last second, avg {:.2f} ms p95 {:.2f} ms",
                 frames, g_avg_ms.load(), g_p95_ms.load());
    }
}

std::string FrameTimeText() {
    if (!g_overlay) {
        return {};
    }
    return fmt::format("avg {:.1f} ms  p95 {:.1f} ms", g_avg_ms.load(), g_p95_ms.load());
}

} // namespace Core::D1Qol
