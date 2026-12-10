// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// D1: D1_FRAME_TRACE=1 records a frame timeline: every 10 s, one second of timestamped events
// (guest GPU submits and flips, the guest's waits on GPU events, semaphores and sleeps, the GPU
// command decoder's waits and drains, the execution thread's draws) from every thread, written
// to d1_frame_trace_N.json (N = 0-5) in the working directory in Chrome's trace event format
// (Perfetto / chrome://tracing open it). Off, each event site costs one relaxed atomic load.

#include <atomic>
#include <cstdint>

namespace D1Trace {

namespace detail {
inline std::atomic<bool> g_active{false};
void Record(const char* name, std::uint64_t arg, char phase);
} // namespace detail

/// Starts the recorder thread when D1_FRAME_TRACE=1 (once).
void Start();

inline bool Active() {
    return detail::g_active.load(std::memory_order_relaxed);
}

/// An instant event.
inline void Mark(const char* name, std::uint64_t arg = 0) {
    if (Active()) {
        detail::Record(name, arg, 'i');
    }
}

/// A begin/end pair around a scope (`name` must be a string literal).
class Scope {
public:
    explicit Scope(const char* name_, std::uint64_t arg = 0) : name{name_} {
        if (Active()) {
            on = true;
            detail::Record(name, arg, 'B');
        }
    }
    ~Scope() {
        if (on) {
            detail::Record(name, 0, 'E');
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    const char* name;
    bool on = false;
};

} // namespace D1Trace
