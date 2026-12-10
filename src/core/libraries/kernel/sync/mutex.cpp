// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mutex.h"

#include <cstdlib>

#include "common/assert.h"

#ifdef _WIN64
#include <immintrin.h>
#pragma comment(lib, "synchronization.lib")
#endif

namespace Libraries::Kernel {

#ifdef _WIN64
/// D1_FAST_LOCKS=1: guest mutexes are locked in user space (see mutex.h).
static bool FastLocks() {
    static const bool on = [] {
        const char* v = std::getenv("D1_FAST_LOCKS");
        return v && v[0] == '1';
    }();
    return on;
}

void TimedMutex::Wait(u32 timeout_ms) {
    u32 contended = Contended;
    WaitOnAddress(&state, &contended, sizeof(contended), timeout_ms);
}
#endif

TimedMutex::TimedMutex() {
#ifdef _WIN64
    fast = FastLocks();
    if (!fast) {
        mtx = CreateMutex(nullptr, false, nullptr);
        ASSERT(mtx);
    }
#endif
}

TimedMutex::~TimedMutex() {
#ifdef _WIN64
    if (mtx) {
        CloseHandle(mtx);
    }
#endif
}

void TimedMutex::lock() {
#ifdef _WIN64
    if (fast) {
        if (try_lock()) {
            return;
        }
        // Holders are usually done within a few hundred cycles: spin briefly before sleeping.
        for (u32 spins = 0; spins < 128; ++spins) {
            _mm_pause();
            if (state.load(std::memory_order_relaxed) == Free && try_lock()) {
                return;
            }
        }
        while (state.exchange(Contended, std::memory_order_acquire) != Free) {
            Wait(INFINITE);
        }
        return;
    }
    for (;;) {
        u64 res = WaitForSingleObjectEx(mtx, INFINITE, true);
        if (res == WAIT_OBJECT_0) {
            return;
        }
    }
#else
    mtx.lock();
#endif
}

bool TimedMutex::try_lock() {
#ifdef _WIN64
    if (fast) {
        u32 expected = Free;
        return state.compare_exchange_strong(expected, Locked, std::memory_order_acquire,
                                             std::memory_order_relaxed);
    }
    return WaitForSingleObjectEx(mtx, 0, true) == WAIT_OBJECT_0;
#else
    return mtx.try_lock();
#endif
}

void TimedMutex::unlock() {
#ifdef _WIN64
    if (fast) {
        if (state.exchange(Free, std::memory_order_release) == Contended) {
            WakeByAddressSingle(&state);
        }
        return;
    }
    ReleaseMutex(mtx);
#else
    mtx.unlock();
#endif
}

} // namespace Libraries::Kernel