// SPDX-FileCopyrightText: Copyright 2026 d1reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 (CUSA00219, executable 56578): the game's frame rate, held at a setting while it runs.
//   D1_FPS=N   hold the rate at N (10..1000); D1_FPS=0 is uncapped (the guard finds the level).
// The rate lives in three values the game sets up once (d1reimagined-source notes/ps4-56578-frame-
// rate-2026-11-02.md):
//   the cadence table [0x26BCD08]: +0x08 the present period in us (1001000/N), +0x38 the rate N,
//                                  +0x40 the tick step in us (1000000/N), which the scheduler ticks
//                                  on;
//   the engine clock  [0x26BC880]: +0x04 the ticks a second N (an integer: the game's helpers at
//                                  0x591BF0-0x591C80 turn seconds into ticks with it, such as a
//                                  weapon's shot interval), +0x08 the tick period in s (1/N),
//                                  +0x0C the tick count.
// The time scale [0x26BC888] +0x04 (1.0) stays as it is: it paces the engine (0.5 halved the
// ticks). Without +0x04 a weapon kept the start-up rate's ticks: booted at 120, a rifle fired every
// 16 ticks at any rate, 112 rounds a minute at 30 and 900 at 240. Written live they switch the rate
// with no restart. Each tick costs CPU, and the engine simulates only so many a second (in the
// mission on the lab PC about 70; in orbit nearly 1000): past that the game slows down. The guard
// lowers the rate to what the engine achieves (never below 30) and raises it back toward the
// setting after a stretch of real time. The presenter's vblank runs at the target rate while D1_FPS
// is set (500 Hz uncapped), so the vblank never holds the rate back.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/d1_frame_rate.h"
#include "core/d1_frame_time.h"
#include "core/d1_jump_timing.h"
#include "core/d1_native_video.h"
#include "core/d1_playtrace.h"
#include "core/d1_video.h"
#include "core/d1_weapon_timing.h"
#include "core/memory/kernel.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Core::D1FrameRate {

namespace {

constexpr u64 CadencePtr = 0x26BCD08;
constexpr u64 ClockPtr = 0x26BC880;
constexpr u32 Uncapped = 1000;
// The guard never goes below the PS4's own 30: at 4K the lab PC presents about 40 frames a second,
// and a floor of 60 held the game at 0.72x real time.
constexpr u32 Floor = 30;
constexpr u32 UncappedStart = 60;

std::atomic<int> g_setting{-1}; // -1: off
std::atomic<u64> g_flips{0};
std::atomic<u32> g_applied{0}; // the rate last written to the game, 0 before the first

template <typename T>
T Read(uintptr_t addr) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(T));
    return v;
}

template <typename T>
void Write(uintptr_t addr, T v) {
    std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(T));
}

// Tester build 0.1.9 crashed the host reading through a game global that held -1 (and one that held
// a stale pointer) during a load or teardown. A pointer is used only when the whole span the caller
// reads is in range of guest memory and, on Windows, committed and readable: a freed region inside
// the guest range passes the range check alone.
bool Mapped(uintptr_t addr, u64 size) {
    if (addr == 0 || size > UINTPTR_MAX - addr) {
        return false;
    }
    auto* memory = Core::Memory::Instance();
    if (memory == nullptr || !memory->IsValidMapping(addr, size)) {
        return false;
    }
#ifdef _WIN32
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    uintptr_t at = addr;
    const uintptr_t end = addr + size;
    while (at < end) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0) {
            return false;
        }
        if (info.State != MEM_COMMIT || info.Protect == 0 ||
            (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 || (info.Protect & readable) == 0) {
            return false;
        }
        const uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= at) {
            return false;
        }
        at = next;
    }
#else
    // Other hosts: the range check only.
#endif
    return true;
}

// The pointer in the eboot global at vaddr, or 0 when it isn't mapped for size bytes. The first bad
// value seen for each kind is logged once.
uintptr_t Pointer(u64 vaddr, u64 size) {
    const uintptr_t p = static_cast<uintptr_t>(Read<u64>(MemoryPatcher::g_eboot_address + vaddr));
    if (p == 0) {
        return 0;
    }
    if (Mapped(p, size)) {
        return p;
    }
    static std::array<std::atomic<bool>, 3> warned{};
    const size_t kind = vaddr == CadencePtr ? 0 : vaddr == ClockPtr ? 1 : 2;
    if (!warned[kind].exchange(true)) {
        LOG_WARNING(Lib_VideoOut,
                    "D1_FPS: game pointer at eboot+{:#x} is {:#x}, not mapped guest memory; "
                    "skipping until it is",
                    vaddr, static_cast<u64>(p));
    }
    return 0;
}

// The spans are what this file reads: the table up to its +0x40 u64, the clock up to its +0x0C u32.
uintptr_t CadenceTable() {
    return Pointer(CadencePtr, 0x40 + sizeof(u64));
}

uintptr_t ClockBlock() {
    return Pointer(ClockPtr, 0x0C + sizeof(u32));
}

// D1_OUTER_CADENCE_FOLLOW=1: the 60 Hz client patch points the present deadline (0x594A3B) at the
// cadence table's +0x28, which stays 16,683 us, so any rate above 60 is held to 60 fps. Following
// the rate there (as +0x08 does) lifts that cap with the 60 Hz patch booted. Default off.
// Only when that patch is in place: 0x594A3B must read add rcx,[rsi+0x28] (48 03 4E 28), so +0x28
// is written only where it is known to be the present deadline.
bool FollowOuterCadence() {
    static const bool on = [] {
        const char* e = std::getenv("D1_OUTER_CADENCE_FOLLOW");
        if (e == nullptr || *e == '\0' || *e == '0') {
            return false;
        }
        constexpr std::array<u8, 4> patched = {0x48, 0x03, 0x4E, 0x28};
        const bool applied =
            std::memcmp(reinterpret_cast<const void*>(MemoryPatcher::g_eboot_address + 0x594A3B),
                        patched.data(), patched.size()) == 0;
        LOG_INFO(Lib_VideoOut, "D1_OUTER_CADENCE_FOLLOW: {}",
                 applied ? "on (60 Hz patch's outer cadence found)"
                         : "ignored: the 60 Hz patch's outer cadence is not applied");
        return applied;
    }();
    return on;
}

void Apply(uintptr_t table, uintptr_t clock, u32 rate) {
    Write<u32>(clock + 0x04, rate);
    Write<u64>(table + 0x08, static_cast<u64>(1001000.0 / rate + 0.5));
    if (FollowOuterCadence()) {
        Write<u64>(table + 0x28, static_cast<u64>(1001000.0 / rate + 0.5));
    }
    Write<u64>(table + 0x38, rate);
    Write<u64>(table + 0x40, static_cast<u64>(1000000.0 / rate + 0.5));
    Write<float>(clock + 0x08, 1.0f / static_cast<float>(rate));
    g_applied.store(rate, std::memory_order_relaxed);
}

void Hold() {
    int setting = g_setting.load();
    u32 target = setting == 0 ? Uncapped : static_cast<u32>(setting);
    uintptr_t table = 0, clock = 0;
    while (table == 0 || clock == 0 || Read<u64>(table + 0x38) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        table = CadenceTable();
        clock = ClockBlock();
    }
    u32 rate = g_setting == 0 ? UncappedStart : target; // uncapped climbs from 60
    Apply(table, clock, rate);
    LOG_INFO(Lib_VideoOut, "D1_FPS: holding {} (setting {})", rate, setting);
    u32 last_ticks = Read<u32>(clock + 0x0C);
    u64 last_flips = g_flips.load();
    int follow = 0;
    // Uncapped: a rate the follower had to come down from is not probed again for 2 min (it
    // flapped 190 -> 228 -> 190 every 10 s in orbit).
    u32 probe_limit = Uncapped + 1;
    auto probe_limit_set = std::chrono::steady_clock::now();
    auto last = std::chrono::steady_clock::now();
    int slow = 0, real = 0;
    // The lowest rate that ran slow lately: climbing stops 10 below it, until it lapses (5 min), as
    // a scene changes what the PC can hold. Without it the guard climbed past and fell back every
    // 30 s.
    u32 ceiling = target + 1;
    auto ceiling_set = std::chrono::steady_clock::now();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        table = CadenceTable();
        clock = ClockBlock();
        if (table == 0 || clock == 0) {
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (const int requested = g_setting.load(); requested != setting) {
            setting = requested;
            target = setting == 0 ? Uncapped : static_cast<u32>(setting);
            rate = setting == 0 ? UncappedStart : target;
            ceiling = target + 1;
            probe_limit = Uncapped + 1;
            ceiling_set = probe_limit_set = now;
            slow = real = follow = 0;
            Apply(table, clock, rate);
            last_ticks = Read<u32>(clock + 0x0C);
            last_flips = g_flips.load();
            last = now;
            LOG_INFO(Lib_VideoOut, "D1_FPS: live setting {} (holding {})", setting, rate);
            continue;
        }
        const u32 ticks = Read<u32>(clock + 0x0C);
        const double seconds = std::chrono::duration<double>(now - last).count();
        // Game time per second: the ticks taken times each tick's length. 1.0 is real time.
        const double achieved = (ticks - last_ticks) / seconds;
        const double game = achieved * Read<float>(clock + 0x08);
        const u64 flips = g_flips.load();
        const double fps = (flips - last_flips) / seconds;
        last_flips = flips;
        last_ticks = ticks;
        last = now;
        // A loading transition may set the clock up again: put the rate back.
        if (Read<u64>(table + 0x38) != rate ||
            Read<u64>(table + 0x40) != static_cast<u64>(1000000.0 / rate + 0.5) ||
            Read<u32>(clock + 0x04) != rate ||
            Read<float>(clock + 0x08) != 1.0f / static_cast<float>(rate)) {
            Apply(table, clock, rate);
            continue;
        }
        // The clock stands still in loading and menus: judge only while it runs.
        if (achieved < 1.0) {
            continue;
        }
        // 0.97: at 0.9 the guard let a rate of 90 run at 0.95x real time (fps-g-guard).
        // Uncapped: one tick per presented frame, as PC games mean it, not as many ticks as the CPU
        // can run (in orbit 990 ticks a second for 192 frames). Every 5 s: presentation at the
        // rate's cap probes 20% higher; a screen below 80% of the rate brings the rate down to it.
        if (g_setting == 0 && ++follow >= 5) {
            follow = 0;
            u32 next = rate;
            if (now - probe_limit_set > std::chrono::minutes(2)) {
                probe_limit = Uncapped + 1;
            }
            if (fps >= 0.95 * rate) {
                next =
                    std::min<u32>({Uncapped, rate + std::max<u32>(10, rate / 5), probe_limit - 1});
                next = std::max(next, rate); // a probe never lowers
            } else if (fps < 0.80 * rate) {
                probe_limit = rate;
                probe_limit_set = now;
                next = std::max<u32>(Floor, static_cast<u32>(fps) / 10 * 10);
            }
            if (next != rate) {
                LOG_INFO(Lib_VideoOut, "D1_FPS uncapped: {:.0f} frames/s at {}; holding {}", fps,
                         rate, next);
                rate = next;
                Apply(table, clock, rate);
                continue;
            }
        }
        if (game < 0.97) {
            real = 0;
            if (++slow >= 2 && rate > Floor) {
                const u32 lower = std::max<u32>(Floor, static_cast<u32>(achieved) / 10 * 10);
                LOG_INFO(Lib_VideoOut, "D1_FPS: {} ran at {:.0f} ticks/s; holding {}", rate,
                         achieved, lower);
                ceiling = std::min(ceiling, rate);
                ceiling_set = now;
                // Uncapped: the follower doesn't probe past what the engine achieved (at 4K it went
                // 40 -> 50 -> 40 every few seconds, then down one step a probe).
                probe_limit =
                    std::min(probe_limit, std::max<u32>(lower + 1, static_cast<u32>(achieved)));
                probe_limit_set = now;
                rate = lower;
                Apply(table, clock, rate);
                slow = 0;
            }
        } else {
            slow = 0;
            // 30 s of real time before trying higher again: rising sooner would only fall back.
            if (now - ceiling_set > std::chrono::minutes(5)) {
                ceiling = target + 1;
            }
            const u32 top = std::min(target, ceiling > Floor + 10 ? ceiling - 10 : Floor);
            if (g_setting != 0 && rate < top && ++real >= 30) {
                rate = std::min<u32>(top, rate + std::max<u32>(10, rate / 5));
                Apply(table, clock, rate);
                real = 0;
            }
        }
    }
}

// D1 (Platinum Banner): D1_FPS_FAST_GUARD=1, a quicker guard for a fixed D1_FPS setting.
// While the engine takes fewer ticks than the held rate, game time runs slow (ticks taken / rate):
// slow motion. Hold() above looks once a second, waits for two slow seconds, and raises the rate
// again by a fifth every 30 s, so a fight that the PC ran at 40 ticks a second was played in slow
// motion for seconds at each step down from 120, and one stall left the rate low for minutes.
// This guard samples four times a second over a sliding second:
//   * two slow samples in a row (about half a second) lower the rate straight to 96% of what the
//     engine achieved in the last half second, so game time is real time again;
//   * a stall (under 10 ticks a second) is not a measure of what the PC can hold and lowers
//   nothing;
//   * after 8 s at real time the rate is raised by an eighth, up to the setting; a rate that ran
//     slow is not tried again for a minute (the raise stops 5 below it).
// D1_FPS_FLOOR=N (10..60, default 30) is the lowest rate it holds: below it the game slows down
// instead. Uncapped (D1_FPS=0) keeps Hold().
void HoldFast() {
    u32 floor_rate = Floor;
    if (const char* f = std::getenv("D1_FPS_FLOOR"); f != nullptr && *f != '\0') {
        floor_rate = static_cast<u32>(std::clamp(std::atoi(f), 10, 60));
    }
    int setting = g_setting.load();
    u32 target = static_cast<u32>(setting);
    uintptr_t table = 0, clock = 0;
    while (table == 0 || clock == 0 || Read<u64>(table + 0x38) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        table = CadenceTable();
        clock = ClockBlock();
    }
    u32 rate = std::max(target, floor_rate);
    Apply(table, clock, rate);
    LOG_INFO(Lib_VideoOut, "D1_FPS: holding {} (setting {}, fast guard, floor {})", rate, setting,
             floor_rate);
    using Clock = std::chrono::steady_clock;
    struct Sample {
        Clock::time_point at;
        u32 ticks;
    };
    std::array<Sample, 5> ring; // the last second, a quarter apart; ring[4] is the newest
    const auto restart = [&](Clock::time_point now) { ring.fill({now, Read<u32>(clock + 0x0C)}); };
    restart(Clock::now());
    u32 ceiling = target + 1;
    auto ceiling_set = Clock::now();
    auto real_since = Clock::now();
    int slow = 0;
    double ran_s = 0.0, behind_s = 0.0;
    auto report_at = Clock::now();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        table = CadenceTable();
        clock = ClockBlock();
        if (table == 0 || clock == 0) {
            continue;
        }
        const auto now = Clock::now();
        if (const int requested = g_setting.load(); requested != setting) {
            if (requested == 0) {
                LOG_INFO(Lib_VideoOut,
                         "D1_FPS: live setting uncapped; the standard guard takes over");
                Hold();
                return;
            }
            setting = requested;
            target = static_cast<u32>(setting);
            rate = std::max(target, floor_rate);
            ceiling = target + 1;
            ceiling_set = real_since = now;
            slow = 0;
            Apply(table, clock, rate);
            restart(now);
            LOG_INFO(Lib_VideoOut, "D1_FPS: live setting {} (holding {})", setting, rate);
            continue;
        }
        // A loading transition may set the clock up again: put the rate back.
        if (Read<u64>(table + 0x38) != rate ||
            Read<u64>(table + 0x40) != static_cast<u64>(1000000.0 / rate + 0.5) ||
            Read<u32>(clock + 0x04) != rate ||
            Read<float>(clock + 0x08) != 1.0f / static_cast<float>(rate)) {
            Apply(table, clock, rate);
            restart(now);
            real_since = now;
            continue;
        }
        std::rotate(ring.begin(), ring.begin() + 1, ring.end());
        ring[4] = {now, Read<u32>(clock + 0x0C)};
        // Bookkeeping for the log: how far game time fell behind real time while the clock ran.
        if (const double step = std::chrono::duration<double>(now - ring[3].at).count();
            step > 0.0 && step < 1.0 && ring[4].ticks != ring[3].ticks) {
            const double game_step = (ring[4].ticks - ring[3].ticks) / static_cast<double>(rate);
            ran_s += step;
            behind_s += std::max(0.0, step - game_step);
        }
        if (now - report_at >= std::chrono::seconds(30)) {
            if (ran_s > 1.0) {
                LOG_INFO(Lib_VideoOut,
                         "D1_FPS: in {:.0f} s of play game time fell {:.2f} s behind; holding {}",
                         ran_s, behind_s, rate);
            }
            ran_s = behind_s = 0.0;
            report_at = now;
        }
        const double long_s = std::chrono::duration<double>(now - ring[0].at).count();
        const double short_s = std::chrono::duration<double>(now - ring[2].at).count();
        if (long_s < 0.9 || short_s < 0.4) {
            continue; // the window is still filling after a change
        }
        const double achieved = (ring[4].ticks - ring[0].ticks) / long_s;
        const double recent = (ring[4].ticks - ring[2].ticks) / short_s;
        // The clock stands still in loading and menus: judge only while it runs.
        if (achieved < 1.0) {
            real_since = now;
            slow = 0;
            continue;
        }
        if (achieved < 0.97 * rate && recent < 0.97 * rate) {
            real_since = now;
            if (++slow >= 2 && rate > floor_rate) {
                slow = 0;
                if (recent < 10.0) {
                    continue; // a stall, not a level the PC holds
                }
                const u32 lower = std::max<u32>(floor_rate, static_cast<u32>(recent * 0.96));
                if (lower < rate) {
                    LOG_INFO(Lib_VideoOut, "D1_FPS: {} ran at {:.0f} ticks/s; holding {}", rate,
                             recent, lower);
                    ceiling = std::min(ceiling, rate);
                    ceiling_set = now;
                    rate = lower;
                    Apply(table, clock, rate);
                    restart(now);
                }
            }
            continue;
        }
        slow = 0;
        if (now - ceiling_set > std::chrono::seconds(60)) {
            ceiling = target + 1;
        }
        const u32 top = std::min(target, ceiling > floor_rate + 5 ? ceiling - 5 : floor_rate);
        if (rate < top && now - real_since >= std::chrono::seconds(8)) {
            const u32 higher = std::min<u32>(top, rate + std::max<u32>(4, rate / 8));
            LOG_INFO(Lib_VideoOut, "D1_FPS: real time at {}; trying {}", rate, higher);
            rate = higher;
            Apply(table, clock, rate);
            restart(now);
            real_since = now;
        }
    }
}

// D1 (Platinum Banner): D1_FPS_FAST_GUARD=2, real time without lowering the frame rate.
// Seen on the owner's PC (2026-11-29): in busy scenes the engine takes 10-15% fewer ticks than
// whatever rate is held (50 ran at 38, 36 at 32, 30 at 28, 26 at 22, 21 at 18). The shortfall
// follows the rate down, as stalls would cause, not a ceiling the PC cannot pass, so a guard that
// lowers the rate to what was achieved never catches it: both guards above walked the game down
// to their floor (20 frames a second here) while it still ran slow.
// This guard leaves the pacing alone: the cadence table keeps the setting, so the engine keeps
// trying for it. What follows the engine is the clock: the tick length (clock + 0x08) and the
// ticks a second (clock + 0x04) are set from the ticks actually taken in the last second, so the
// ticks taken times their length is one second of game time per second.
// D1_FPS_FLOOR=N (10..60, default 30) bounds the tick length: under N ticks a second the game
// slows down instead of taking longer steps.
void HoldFollow() {
    u32 floor_rate = Floor;
    if (const char* f = std::getenv("D1_FPS_FLOOR"); f != nullptr && *f != '\0') {
        floor_rate = static_cast<u32>(std::clamp(std::atoi(f), 10, 60));
    }
    int setting = g_setting.load();
    uintptr_t table = 0, clock = 0;
    while (table == 0 || clock == 0 || Read<u64>(table + 0x38) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        table = CadenceTable();
        clock = ClockBlock();
    }
    u32 cadence = std::max(static_cast<u32>(setting), floor_rate);
    u32 clock_rate = cadence;
    Apply(table, clock, cadence);
    LOG_INFO(Lib_VideoOut, "D1_FPS: pacing {} (setting {}, the clock follows the engine, floor {})",
             cadence, setting, floor_rate);
    using Clock = std::chrono::steady_clock;
    struct Sample {
        Clock::time_point at;
        u32 ticks;
    };
    std::array<Sample, 5> ring; // the last second, a quarter apart; ring[4] is the newest
    const auto restart = [&](Clock::time_point now) { ring.fill({now, Read<u32>(clock + 0x0C)}); };
    const auto set_clock = [&](u32 n) {
        clock_rate = n;
        Write<u32>(clock + 0x04, n);
        Write<float>(clock + 0x08, 1.0f / static_cast<float>(n));
    };
    restart(Clock::now());
    double ran_s = 0.0, behind_s = 0.0;
    u32 lowest = cadence;
    auto report_at = Clock::now();
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        table = CadenceTable();
        clock = ClockBlock();
        if (table == 0 || clock == 0) {
            continue;
        }
        const auto now = Clock::now();
        if (const int requested = g_setting.load(); requested != setting) {
            if (requested == 0) {
                LOG_INFO(Lib_VideoOut,
                         "D1_FPS: live setting uncapped; the standard guard takes over");
                Hold();
                return;
            }
            setting = requested;
            cadence = std::max(static_cast<u32>(setting), floor_rate);
            Apply(table, clock, cadence);
            clock_rate = lowest = cadence;
            restart(now);
            LOG_INFO(Lib_VideoOut, "D1_FPS: live setting {} (pacing {})", setting, cadence);
            continue;
        }
        // A loading transition may set the pacing or the clock up again: put both back.
        if (Read<u64>(table + 0x38) != cadence ||
            Read<u64>(table + 0x40) != static_cast<u64>(1000000.0 / cadence + 0.5) ||
            Read<u32>(clock + 0x04) != clock_rate) {
            Apply(table, clock, cadence);
            clock_rate = cadence;
            restart(now);
            continue;
        }
        std::rotate(ring.begin(), ring.begin() + 1, ring.end());
        ring[4] = {now, Read<u32>(clock + 0x0C)};
        if (const double step = std::chrono::duration<double>(now - ring[3].at).count();
            step > 0.0 && step < 1.0 && ring[4].ticks > ring[3].ticks &&
            ring[4].ticks - ring[3].ticks < 1000) { // the counter restarts with a new activity
            const double game_step =
                (ring[4].ticks - ring[3].ticks) / static_cast<double>(clock_rate);
            ran_s += step;
            behind_s += step - game_step; // negative while the clock runs ahead
        }
        if (now - report_at >= std::chrono::seconds(30)) {
            if (ran_s > 1.0) {
                LOG_INFO(Lib_VideoOut,
                         "D1_FPS: in {:.0f} s of play game time was {:+.2f} s from real time; "
                         "pacing {}, clock {} (lowest {})",
                         ran_s, -behind_s, cadence, clock_rate, lowest);
            }
            ran_s = behind_s = 0.0;
            lowest = clock_rate;
            report_at = now;
        }
        const double long_s = std::chrono::duration<double>(now - ring[0].at).count();
        if (long_s < 0.9) {
            continue; // the window is still filling
        }
        if (ring[4].ticks < ring[0].ticks) {
            restart(now); // the counter restarted
            continue;
        }
        const double achieved = (ring[4].ticks - ring[0].ticks) / long_s;
        u32 want = cadence;
        // The clock stands still in loading and menus: follow only while it runs.
        if (achieved >= 1.0 && achieved < 0.97 * cadence) {
            want = std::clamp(static_cast<u32>(achieved + 0.5), floor_rate, cadence);
        }
        // Two ticks of slack, so the clock does not change on every sample's rounding.
        if (want != clock_rate &&
            (want == cadence || want + 2 <= clock_rate || want >= clock_rate + 2)) {
            set_clock(want);
            lowest = std::min(lowest, want);
        }
    }
}

// The jump's hold boost (0x6F58A0, d1reimagined-source notes/ps4-56578-frame-rate-2026-11-02.md):
// while jump is held, each tick adds curve(t) to the vertical velocity, t = ticks held / 15, the
// ticks held counted up to 15 (0x6F4605). A fresh press also arms a 10-tick buffer (0x6F3C9F). All
// of it assumes 30 ticks a second: at 60 the boost came twice as fast, and a 100-200 ms press
// jumped 15-19% higher than on PS4. At N ticks a second the detours count up to 15 N/30 and arm 10
// N/30, take t at the 30 Hz tick the moment falls in (floor(ticks x 30/N) / 15, so the curve is
// sampled as on PS4). Apply that boost once at each 30 Hz boundary: spreading it over subticks
// delays its position contribution and changes short holds. The takeoff impulse is kept.
constexpr u64 JumpTimeTakeoff = 0x6F5A32; // after vdivss xmm1, count, [15.0] (takeoff path)
constexpr u64 JumpTimeHeld = 0x6F5B04;    // the same, held path
constexpr std::array<u8, 6> JumpTimeSpan = {0x81, 0xCA, 0xFF, 0x03, 0x00, 0x00}; // or edx, 0x3ff
constexpr u64 JumpTakeoffAdd = 0x6F5A97; // xmm0 = curve(t); then xmm0 += takeoff impulse
constexpr std::array<u8, 5> JumpTakeoffSpan = {0xC5, 0xFA, 0x10, 0x4D,
                                               0x9C}; // vmovss xmm1,[rbp-0x64]
constexpr u64 JumpStore = 0x6F5AA0; // both paths store xmm0, the tick's boost, at [r14+0x34]
constexpr std::array<u8, 6> JumpStoreSpan = {0xC4, 0xC1, 0x7A, 0x11, 0x46, 0x34};
constexpr u64 JumpCount = 0x6F4619; // mov [r13+0x1c0], ecx: ecx = min(eax = ticks held, 15)
constexpr std::array<u8, 7> JumpCountSpan = {0x41, 0x89, 0x8D, 0xC0, 0x01, 0x00, 0x00};
constexpr u64 JumpBuffer =
    0x6F3CA9; // mov byte [rbx+0x1bc], 1, after a fresh press armed [rbx+0x1b8]
constexpr std::array<u8, 7> JumpBufferSpan = {0xC6, 0x83, 0xBC, 0x01, 0x00, 0x00, 0x01};

bool g_takeoff_scaled = false; // the jump runs on one game thread

// Tick constants written into the code (immediates) for N ticks a second, as ticks_at_30 x N/30.
// The airborne step (0x4DABB0) keeps the ground path while the ticks since leaving the ground are
// <= 4 (also 0x4DAC10): 133 ms on PS4. The controller's set-up (0x4D3BC0) starts the count at 16,
// outside that window, so it scales with it.
struct TickImmediate {
    u64 vaddr; // the immediate's own address
    u8 width;  // 1: a signed imm8; 4: an imm32
    s32 ticks_at_30;
    std::array<u8, 4> code; // the instruction's first bytes, checked before the first write
    u8 code_len;
};
constexpr std::array<TickImmediate, 3> TickImmediates = {{
    {0x4DABCB, 1, 4, {0x83, 0x7F, 0x50, 0x04}, 4},  // cmp dword [rdi+0x50], 4
    {0x4DAC1B, 1, 4, {0x83, 0x7F, 0x50, 0x04}, 4},  // the same, 0x4DAC10
    {0x4D3D61, 4, 16, {0xC7, 0x43, 0x50, 0x10}, 4}, // mov dword [rbx+0x50], 16
}};

float* SavedXmm(D1DetourRegisters* regs, int i) {
    // InstallD1Detour's trampoline saves ymm0-15 below the registers, 32-aligned, and restores
    // them.
    const uintptr_t area = (reinterpret_cast<uintptr_t>(regs) & ~uintptr_t{31}) - 16 * 32;
    return reinterpret_cast<float*>(area + i * 32);
}

float StepScale() {
    const uintptr_t clock = ClockBlock();
    const u32 n = clock != 0 ? Read<u32>(clock + 0x04) : 0;
    return n != 0 ? 30.0f / static_cast<float>(n) : 1.0f;
}

s32 Ticks(s32 ticks_at_30, float step) {
    return static_cast<s32>(std::lround(ticks_at_30 / step));
}

void PS4_SYSV_ABI ScaleJumpTime(D1DetourRegisters* regs, u64) {
    float* t = SavedXmm(regs, 1); // ticks held / 15
    const float step = StepScale();
    *t = std::floor(*t * 15.0f * step + 1e-3f) / 15.0f;
}

void PS4_SYSV_ABI CapJumpCount(D1DetourRegisters* regs, u64) {
    const s32 held = static_cast<s32>(regs->rax);
    regs->rcx = static_cast<u32>(std::min(held, Ticks(15, StepScale())));
}

void PS4_SYSV_ABI ArmJumpBuffer(D1DetourRegisters* regs, u64) {
    const uintptr_t controller = static_cast<uintptr_t>(regs->rbx);
    if (Read<u8>(controller + 0x1BC) == 0 && Read<s32>(controller + 0x1B8) == 10) { // a fresh press
        Write<s32>(controller + 0x1B8, Ticks(10, StepScale()));
    }
}

void PS4_SYSV_ABI ScaleTakeoffBoost(D1DetourRegisters* regs, u64) {
    // D1 56578: preserve the PS4 integrator's initial half-step. For constant gravity a jump
    // integrated at dt has a peak v^2/(2g) + v*dt/2. Advancing the launch velocity by
    // g*(dt30-dt)/2 restores that half-step at higher rates, without accumulating a new force
    // on every airborne tick. Read g from the same native globals as 0x4DAA60 (+0 * +0x10 on
    // ascent), not a measured height or a guessed gravity. Walking, ledge drops, and falls that
    // did not start with a jump never execute this takeoff-only path. At 30 this is exactly zero.
    const uintptr_t clock = ClockBlock();
    const u32 n = clock != 0 ? Read<u32>(clock + 0x04) : 0;
    const uintptr_t gravity = Pointer(0x2647D10, 0x14);
    if (n > 30 && gravity != 0) {
        const float gravity_scale = Read<float>(gravity + 0x10);
        // 0x6F5B88 multiplies the final boost by sqrt(gravity_scale), so account for it here.
        const float g = Read<float>(gravity) * std::sqrt(gravity_scale);
        if (std::isfinite(g) && g >= 0.0f) {
            *SavedXmm(regs, 0) += g * (1.0f / 30.0f - 1.0f / static_cast<float>(n)) * 0.5f;
        }
    }
    g_takeoff_scaled = true;
}

void PS4_SYSV_ABI ScaleHeldBoost(D1DetourRegisters* regs, u64) {
    if (g_takeoff_scaled) { // the takeoff path's curve part, already scaled
        g_takeoff_scaled = false;
        return;
    }
    // r13 is the native controller in 0x6F58A0; +0x1C0 is its held-tick count. The curve has
    // already been sampled at floor(held*30/N), so only its first subtick supplies the impulse.
    const uintptr_t clock = ClockBlock();
    const u32 n = clock != 0 ? Read<u32>(clock + 0x04) : 0;
    const s32 held = Read<s32>(static_cast<uintptr_t>(regs->r13) + 0x1C0);
    if (!JumpImpulseDue(held, n)) {
        *SavedXmm(regs, 0) = 0.0f;
    }
}

// D1: the 56578 fire gate compares whole elapsed ticks with XMM1's native interval.
// RBX + 0x1440 counts shots in this burst and the first shot bypasses the gate.
constexpr u64 WeaponGate = 0x6FEF7D;
constexpr std::array<u8, 6> WeaponGateSpan = {0x2B, 0x83, 0x34, 0x14, 0x00, 0x00};

void PS4_SYSV_ABI ScaleWeaponInterval(D1DetourRegisters* regs, u64) {
    const uintptr_t clock = ClockBlock();
    const u32 rate = clock != 0 ? Read<u32>(clock + 0x04) : 0;
    if (rate <= 30 || rate % 30 == 0) {
        return;
    }
    const s32 shots = Read<s32>(static_cast<uintptr_t>(regs->rbx) + 0x1440);
    float* interval = SavedXmm(regs, 1);
    *interval = WeaponInterval(*interval, rate, shots);
}

void WriteTickImmediates(u32 n) {
    for (const auto& imm : TickImmediates) {
        const s32 ticks = std::max<s32>(1, Ticks(imm.ticks_at_30, 30.0f / static_cast<float>(n)));
        const uintptr_t at = MemoryPatcher::g_eboot_address + imm.vaddr;
        if (imm.width == 1) {
            Write<s8>(at, static_cast<s8>(std::min(ticks, 127)));
        } else {
            Write<s32>(at, ticks);
        }
    }
}

void FollowTickImmediates() {
    for (const auto& imm : TickImmediates) {
        const auto* start =
            reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address + imm.vaddr - 3);
        if (std::memcmp(start, imm.code.data(), imm.code_len) != 0) {
            LOG_ERROR(Lib_VideoOut,
                      "D1 rate rules: unexpected code at {:#x}; tick constants left alone",
                      imm.vaddr - 3);
            return;
        }
    }
    u32 written = 30;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const uintptr_t clock = ClockBlock();
        const u32 n = clock != 0 ? Read<u32>(clock + 0x04) : 0;
        if (n != 0 && n != written) {
            WriteTickImmediates(n);
            LOG_INFO(Lib_VideoOut, "D1 rate rules: tick constants for {} ticks a second", n);
            written = n;
        }
    }
}

// Render sizes wider than 2048 (experimental, d1reimagined-source
// notes/ps4-56578-resolution-2026-11-03.md): 0x812800 builds a viewport from a view object's width
// [+0x4F6] and height [+0x4F8], and two of those objects stay 2048 wide when the game renders wider
// (d1-res-patch.py), so the picture stops at x = 2048 (and at y = 2048 at 4K). When the render size
// globals (0x18DCC58 / 0x18DCC5C) are larger, a width or height of exactly 2048 there is taken as
// the render width or height.
constexpr u64 ViewportFromView = 0x81280B; // movzx ecx, word [rdi+0x4f8]
constexpr std::array<u8, 7> ViewportFromViewSpan = {0x0F, 0xB7, 0x8F, 0xF8, 0x04, 0x00, 0x00};
constexpr u64 RenderWidth = 0x18DCC58;
constexpr u64 RenderHeight = 0x18DCC5C;

void PS4_SYSV_ABI WidenView(D1DetourRegisters* regs, u64) {
    const u16 width = Read<u16>(MemoryPatcher::g_eboot_address + RenderWidth);
    const u16 height = Read<u16>(MemoryPatcher::g_eboot_address + RenderHeight);
    const uintptr_t view = static_cast<uintptr_t>(regs->rdi);
    if (width > 2048 && Read<u16>(view + 0x4F6) == 2048) {
        Write<u16>(view + 0x4F6, width);
    }
    if (height > 2048 && Read<u16>(view + 0x4F8) == 2048) {
        Write<u16>(view + 0x4F8, height);
    }
}

void InstallWideViews() {
    if (Read<u16>(MemoryPatcher::g_eboot_address + RenderWidth) <= 2048 &&
        Read<u16>(MemoryPatcher::g_eboot_address + RenderHeight) <= 2048) {
        return; // only with a render-size patch larger than 2048
    }
    if (InstallD1Detour(ViewportFromView, ViewportFromViewSpan, WidenView)) {
        LOG_INFO(Lib_VideoOut, "D1 wide views: 2048-wide view objects follow the render width");
    } else {
        LOG_ERROR(Lib_VideoOut, "D1 wide views: the detour was refused");
    }
}

void InstallRateRules() {
    if (const char* s = std::getenv("D1_RATE_RULES"); s != nullptr && std::strcmp(s, "0") == 0) {
        return;
    }
    std::thread(FollowTickImmediates).detach();
    if (InstallD1Detour(WeaponGate, WeaponGateSpan, ScaleWeaponInterval)) {
        LOG_INFO(Lib_VideoOut, "D1 rate rules: weapon interval rounding follows burst boundaries");
    } else {
        LOG_ERROR(Lib_VideoOut, "D1 rate rules: weapon interval detour was refused");
    }
    const bool ok = InstallD1Detour(JumpTimeTakeoff, JumpTimeSpan, ScaleJumpTime) &&
                    InstallD1Detour(JumpTimeHeld, JumpTimeSpan, ScaleJumpTime) &&
                    InstallD1Detour(JumpTakeoffAdd, JumpTakeoffSpan, ScaleTakeoffBoost) &&
                    InstallD1Detour(JumpStore, JumpStoreSpan, ScaleHeldBoost) &&
                    InstallD1Detour(JumpCount, JumpCountSpan, CapJumpCount) &&
                    InstallD1Detour(JumpBuffer, JumpBufferSpan, ArmJumpBuffer);
    if (ok) {
        LOG_INFO(Lib_VideoOut,
                 "D1 rate rules: the jump's hold boost follows the clock's ticks a second");
    } else {
        LOG_ERROR(Lib_VideoOut, "D1 rate rules: a jump detour was refused");
    }
}

} // namespace

void Install() {
    D1Video::Install();       // before wide-view checks and before any guest renderer allocations
    D1NativeVideo::Install(); // opt-in, exact decoded-content comparison before changing root
                              // arrays
    InstallRateRules();
    InstallWideViews();
    if (g_setting.load() < 0) {
        const char* s = std::getenv("D1_FPS");
        if (s != nullptr && *s != '\0' && D1FrameTime::Enabled()) {
            // D1_INTERP keeps the simulation at the patch's fixed rate; a live rate breaks
            // animations (they keep the tick length they started with).
            LOG_WARNING(Lib_VideoOut, "D1_FPS={} ignored: D1_INTERP keeps the fixed rate", s);
        } else if (s != nullptr && *s != '\0') {
            SetRate(std::atoi(s));
        }
    }
    if (g_setting.load() >= 0) {
        // D1 (Platinum Banner): the quicker guard for a fixed setting (see HoldFast).
        const char* fast = std::getenv("D1_FPS_FAST_GUARD");
        if (fast != nullptr && fast[0] == '2' && g_setting.load() > 0) {
            std::thread(HoldFollow).detach();
        } else if (fast != nullptr && fast[0] == '1' && g_setting.load() > 0) {
            std::thread(HoldFast).detach();
        } else {
            std::thread(Hold).detach();
        }
    }
}

void SetRate(int fps) {
    // D1: with D1_INTERP the simulation stays at the patch's fixed rate and only rendering goes
    // faster, so a Frame Rate choice (F10 or Settings -> Display) is kept but not applied: a live
    // rate breaks animations. Resolution choices are unaffected.
    if (D1FrameTime::Enabled()) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) {
            LOG_INFO(Lib_VideoOut, "D1 frame rate {} not applied: D1_INTERP keeps the fixed rate",
                     fps);
        }
        return;
    }
    if (fps == 0 || (fps >= 10 && fps <= 1000)) {
        g_setting.store(fps);
    }
}

u32 AppliedRate() {
    return g_applied.load(std::memory_order_relaxed);
}

void NoteFlip() {
    g_flips.fetch_add(1, std::memory_order_relaxed);
    if (D1PlayTrace::Enabled()) {
        D1PlayTrace::NoteFlip();
    }
}

u64 FlipCount() {
    return g_flips.load(std::memory_order_relaxed);
}

u32 VblankOverride() {
    // D1_FLIP_IMMEDIATE presents flips without waiting for a vblank, so the vblank keeps the
    // configured rate (the game times its loading and menu animations by it).
    if (const char* immediate = std::getenv("D1_FLIP_IMMEDIATE");
        (immediate != nullptr && std::strcmp(immediate, "1") == 0) || D1FrameTime::Enabled()) {
        return 0;
    }
    // The presenter starts before patches are installed. D1 Video needs headroom for every live
    // choice; its game cadence still limits presentation. D1_VIDEO=0 retains the env-only mode.
    const char* video = std::getenv("D1_VIDEO");
    // This runs before the executable is loaded, so it cannot check the build signature: it trusts
    // the title id alone (only a vblank rate; D1 Video's own Install checks the signature).
    if (Core::IsDestiny1Serial(MemoryPatcher::g_game_serial) &&
        !(video && std::strcmp(video, "0") == 0)) {
        return 500;
    }
    // The vblank at the target rate (500 uncapped): fast enough never to hold the rate back,
    // without running the presenter at 1000 Hz for nothing.
    const char* s = std::getenv("D1_FPS");
    if (s == nullptr || *s == '\0') {
        return 0;
    }
    const int n = std::atoi(s);
    return n == 0 ? 500 : static_cast<u32>(std::clamp(n, 60, 1000));
}

} // namespace Core::D1FrameRate
