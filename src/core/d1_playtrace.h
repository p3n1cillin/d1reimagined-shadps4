// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: the play trace (d1-playtrace v1, d1/PLAYTRACE.md). D1_PLAYTRACE=<path> records the pad,
// the D1 PC layer's actions, the mouse motion and the local player's position at a fixed rate;
// D1_PADREPLAY=<trace> feeds such a trace back in place of live input.

#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Core::D1PlayTrace {

/// One `S` line. The position and yaw are empty when they could not be read.
struct Sample {
    std::int64_t t{};
    std::uint64_t frame{};
    std::uint32_t btn{};
    std::uint8_t lx{128}, ly{128}, rx{128}, ry{128}, l2{}, r2{};
    std::uint32_t act{};
    std::int32_t mdx{}, mdy{};
    std::optional<float> ft, x, y, z, yaw;
};

inline void AppendOptional(std::string& out, const std::optional<float>& v, int digits) {
    char buf[48];
    if (v && std::isfinite(*v)) {
        std::snprintf(buf, sizeof(buf), " %.*f", digits, static_cast<double>(*v));
        out += buf;
    } else {
        out += " -";
    }
}

/// The `S` line for a sample, with its trailing LF.
inline std::string FormatSample(const Sample& s) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "S %lld %llu", static_cast<long long>(s.t),
                  static_cast<unsigned long long>(s.frame));
    std::string out = buf;
    AppendOptional(out, s.ft, 1);
    std::snprintf(buf, sizeof(buf), " %x %u %u %u %u %u %u %x %d %d", s.btn,
                  static_cast<unsigned>(s.lx), static_cast<unsigned>(s.ly),
                  static_cast<unsigned>(s.rx), static_cast<unsigned>(s.ry),
                  static_cast<unsigned>(s.l2), static_cast<unsigned>(s.r2), s.act, s.mdx, s.mdy);
    out += buf;
    AppendOptional(out, s.x, 3);
    AppendOptional(out, s.y, 3);
    AppendOptional(out, s.z, 3);
    AppendOptional(out, s.yaw, 4);
    out += '\n';
    return out;
}

namespace Detail {

template <typename T>
bool ParseInt(std::string_view token, T& out, int base = 10) {
    if (token.empty()) {
        return false;
    }
    const auto* end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, out, base);
    return result.ec == std::errc{} && result.ptr == end;
}

inline bool ParseOptional(std::string_view token, std::optional<float>& out) {
    if (token == "-") {
        out.reset();
        return true;
    }
    float v{};
    const auto* end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, v);
    if (token.empty() || result.ec != std::errc{} || result.ptr != end) {
        return false;
    }
    out = v;
    return true;
}

} // namespace Detail

/// Parses an `S` line (with or without its LF). False for any other line or a malformed one.
inline bool ParseSample(std::string_view line, Sample& out) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    std::vector<std::string_view> tokens;
    size_t start = 0;
    while (start <= line.size()) {
        const size_t end = std::min(line.find(' ', start), line.size());
        tokens.push_back(line.substr(start, end - start));
        start = end + 1;
    }
    if (tokens.size() != 18 || tokens[0] != "S") {
        return false;
    }
    Sample s;
    unsigned axes[6]{};
    const bool ok =
        Detail::ParseInt(tokens[1], s.t) && Detail::ParseInt(tokens[2], s.frame) &&
        Detail::ParseOptional(tokens[3], s.ft) && Detail::ParseInt(tokens[4], s.btn, 16) &&
        Detail::ParseInt(tokens[5], axes[0]) && Detail::ParseInt(tokens[6], axes[1]) &&
        Detail::ParseInt(tokens[7], axes[2]) && Detail::ParseInt(tokens[8], axes[3]) &&
        Detail::ParseInt(tokens[9], axes[4]) && Detail::ParseInt(tokens[10], axes[5]) &&
        Detail::ParseInt(tokens[11], s.act, 16) && Detail::ParseInt(tokens[12], s.mdx) &&
        Detail::ParseInt(tokens[13], s.mdy) && Detail::ParseOptional(tokens[14], s.x) &&
        Detail::ParseOptional(tokens[15], s.y) && Detail::ParseOptional(tokens[16], s.z) &&
        Detail::ParseOptional(tokens[17], s.yaw);
    if (!ok) {
        return false;
    }
    for (const unsigned a : axes) {
        if (a > 255) {
            return false;
        }
    }
    s.lx = static_cast<std::uint8_t>(axes[0]);
    s.ly = static_cast<std::uint8_t>(axes[1]);
    s.rx = static_cast<std::uint8_t>(axes[2]);
    s.ry = static_cast<std::uint8_t>(axes[3]);
    s.l2 = static_cast<std::uint8_t>(axes[4]);
    s.r2 = static_cast<std::uint8_t>(axes[5]);
    out = s;
    return true;
}

/// The raw keyboard and mouse events of the `E` lines (`key`, `mbtn`, `wheel`, `cursor`).
struct InputEvent {
    enum class Kind { Key, MouseButton, Wheel, Cursor };
    std::int64_t t{};
    Kind kind{Kind::Key};
    bool down{};
    std::string key; // the SDL key name
    int button{};    // 1 left, 2 middle, 3 right, 4 and 5 the side buttons
    float dy{};
    float x{}, y{};
};

/// The `text` part of an `E` line for an event (after `E <t> `), with no LF.
inline std::string FormatInputEvent(const InputEvent& e) {
    char buf[96];
    switch (e.kind) {
    case InputEvent::Kind::Key:
        return std::string("key ") + (e.down ? "down " : "up ") + e.key;
    case InputEvent::Kind::MouseButton:
        std::snprintf(buf, sizeof(buf), "mbtn %s %d", e.down ? "down" : "up", e.button);
        return buf;
    case InputEvent::Kind::Wheel:
        std::snprintf(buf, sizeof(buf), "wheel %g", static_cast<double>(e.dy));
        return buf;
    case InputEvent::Kind::Cursor:
        std::snprintf(buf, sizeof(buf), "cursor %g %g", static_cast<double>(e.x),
                      static_cast<double>(e.y));
        return buf;
    }
    return {};
}

/// Parses an `E` line (with or without its LF) that is one of the four input kinds. False for any
/// other line, including other `E` kinds.
inline bool ParseInputEvent(std::string_view line, InputEvent& out) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    const auto next = [&line]() {
        const size_t end = std::min(line.find(' '), line.size());
        const std::string_view token = line.substr(0, end);
        line.remove_prefix(std::min(end + 1, line.size()));
        return token;
    };
    InputEvent e;
    if (next() != "E" || !Detail::ParseInt(next(), e.t)) {
        return false;
    }
    const std::string_view kind = next();
    std::optional<float> a, b;
    if (kind == "key") {
        const std::string_view dir = next();
        if ((dir != "down" && dir != "up") || line.empty()) {
            return false;
        }
        e.kind = InputEvent::Kind::Key;
        e.down = dir == "down";
        e.key = std::string(line);
    } else if (kind == "mbtn") {
        const std::string_view dir = next();
        if ((dir != "down" && dir != "up") || !Detail::ParseInt(next(), e.button) || e.button < 1 ||
            e.button > 5) {
            return false;
        }
        e.kind = InputEvent::Kind::MouseButton;
        e.down = dir == "down";
    } else if (kind == "wheel") {
        if (!Detail::ParseOptional(next(), a) || !a) {
            return false;
        }
        e.kind = InputEvent::Kind::Wheel;
        e.dy = *a;
    } else if (kind == "cursor") {
        if (!Detail::ParseOptional(next(), a) || !Detail::ParseOptional(next(), b) || !a || !b) {
            return false;
        }
        e.kind = InputEvent::Kind::Cursor;
        e.x = *a;
        e.y = *b;
    } else {
        return false;
    }
    out = std::move(e);
    return true;
}

/// What the game's scePadRead returns for pad 0 (the latest entry).
struct PadFrame {
    std::uint32_t buttons;
    std::uint8_t lx, ly, rx, ry, l2, r2;
};

/// True when D1_PLAYTRACE, D1_PADREPLAY or D1_PLAYTRACE_SELFTEST is set; cached.
bool Enabled();

/// Pad 0's read: records a sample (rate limited) and, during a replay, overwrites the frame (not
/// when the pad is intercepted by an overlay).
void OnPadRead(PadFrame& frame, bool intercepted);

/// True while D1_PADREPLAY is feeding input.
bool ReplayActive();

/// The D1 PC layer's mouse and Esc actions held now (bit = action index), from the live input.
void NoteAct(std::uint32_t act);

/// The held-action mask the replay feeds in place of NoteAct's live value.
std::uint32_t ReplayAct();

/// Raw mouse counts from the window (the native mouse-look counts), summed until the next sample.
void NoteMouseMotion(float dx, float dy);

void NoteFocus(bool focused);
void NoteMouseLock(bool locked);
void NoteTeleport(float x, float y, float z);

/// The `which` device id the replay gives the SDL events it injects, so the window can tell them
/// from live ones.
inline constexpr std::uint32_t InjectedDeviceId = 0xD1D1D1D1u;

/// Raw host input that reached the game window (from the window's event loop); `E key`, `mbtn`,
/// `wheel` and `cursor`. Text-entry events are never passed in.
void NoteKey(const char* name, bool down);
void NoteMouseButton(int button, bool down);
void NoteWheel(float dy);
void NoteCursor(float x, float y);

/// Where a replay sends its key, button, wheel and cursor events (called from the replay thread).
using InputInjector = void (*)(const InputEvent&);
void SetInputInjector(InputInjector injector);

/// One presented frame (from D1FrameRate::NoteFlip); tracks the longest interval for `ft`.
void NoteFlip();

/// A line the guest wrote to its debug output (stdout/stderr); `Entering state 'X'` becomes `E
/// state X`.
void NoteDebugLine(std::string_view line);

/// A pipeline compile; recorded as `E shader` when it took over 50 ms.
void NoteShaderCompile(std::int64_t ms, std::uint64_t hash);

/// The render size and window mode (windowed, borderless or fullscreen); `E res` on a change.
void NoteResolution(int width, int height, const char* mode);

/// Called by the crash handler: writes `E crash`, `E stop crash` and flushes, without blocking.
void NoteCrash(std::uint32_t code, const void* address) noexcept;

} // namespace Core::D1PlayTrace
