// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 (CUSA00219, executable 56578): the game's own hitch detector, the thread BLOCK_DETECT
// (0x92A3D0). Each pass checks four watched entries of 0x38 bytes. For an entry e ([rsp+0xF0]),
// with its limit e+4 (s32) above zero and the global byte 0x27411C8 clear, it fires once the time
// since e+8 (from the clock at 0x694D0) reaches e+4 + e+0x20 while e+0x10 is zero. Then:
//   e+1 set (and e+0x30 clear): it halts. It writes "RELEASE_VHALT hitch detected: ... stalled"
//       through the fatal-error handler [0x1A231F0], which writes a crash folder and ends the
//       process (0xBE970: remove the SIGILL handler, then ud2);
//   otherwise e+0 set (and e+0x28 clear): a report only, once.
// On a console the watched main loop never stalls for long. On a PC the emulator can: under heavy
// disk load cine-live10 (5 November) stalled 53 s, lost its activity host, recovered into the
// repair state machine, and was then halted by this detector.
//   D1_HITCH_HALT=0  at 0x92A869 (mov rax,[rsp+0xF0], just before `test byte [rax+1],1`) the halt
//                    test reads a zeroed entry, so the detector takes its report-only branch and
//                    the game carries on with its own recovery. Logged once per stall.
//   D1_HITCH_HALT=1  the same detour, logging only (the game still halts).
//   D1_SPARROW_NULL_GUARD=0  default on for 56578: at 0x7423DF (`mov byte [r13+0xc],1`) in the
//                            Sparrow summon path, component lookup 0x3090d0 can return r13 = 0;
//                            when null, redirect r13 to a scratch sink instead of faulting (r13 is
//                            never read again before being overwritten). Set 0 to keep the crash.
//   D1_ENTITY_BUCKET_NULL_GUARD=0
//                            default on for 56578: at 0x4CD7EA (`and rbx,[rdi+rax+8]`) in the
//                            pending entity-bucket update loop, an unbacked bucket slot yields
//                            rdi = 0; when null, skip the entry update (`0x4CD7EA..0x4CD7FA`) and
//                            advance to the next loop item. Set 0 to keep the crash.
// Unset D1_HITCH_HALT: no hitch detour; the game halts as on the console.

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/d1_stability.h"

namespace Core::D1Stability {

namespace {

constexpr u64 HitchHaltTest = 0x92A869;
constexpr std::array<u8, 8> HitchHaltTestSpan = {0x48, 0x8B, 0x84, 0x24,
                                                 0xF0, 0x00, 0x00, 0x00}; // mov rax,[rsp+0xf0]
constexpr std::array<u8, 6> HitchHaltTestNext = {0xF6, 0x40, 0x01, 0x01,  // test byte [rax+1],1
                                                 0x0F, 0x84};             // je (report path)
constexpr size_t EntrySize = 0x38;

constexpr u64 SparrowNullWrite = 0x7423DF;
constexpr std::array<u8, 5> SparrowNullWriteSpan = {0x41, 0xC6, 0x45, 0x0C,
                                                    0x01}; // mov byte [r13+0xc],1
constexpr std::array<u8, 7> SparrowNullWriteNext = {0x41, 0x8B, 0x87, 0xBC,
                                                    0x04, 0x00, 0x00}; // mov eax,[r15+0x4bc]

constexpr u64 EntityBucketSite = 0x4CD7EA;
constexpr u64 EntityBucketContinue = 0x4CD7FA;
constexpr std::array<u8, 5> EntityBucketSpan = {0x48, 0x23, 0x5C, 0x07,
                                                0x08}; // and rbx,[rdi+rax+8]
constexpr std::array<u8, 15> EntityBucketNext = {
    0x48, 0x01, 0xC7,             // add rdi, rax
    0x48, 0x29, 0xDF,             // sub rdi, rbx
    0xE8, 0x66, 0x00, 0x00, 0x00, // call 0x4cd860
    0x49, 0x83, 0xC5, 0x04,       // add r13, 4
};

bool g_skip_halt = false;
alignas(16) std::array<u8, EntrySize> g_quiet_entry{}; // e+1 clear: the report-only branch
alignas(16) std::array<u8, 32> g_sparrow_sink{};       // D1: safe write target when r13 == 0
std::atomic<int> g_sparrow_logs{0};
std::atomic<int> g_entity_bucket_logs{0};

template <typename T>
T Read(u64 address) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(address), sizeof(T));
    return v;
}

void PS4_SYSV_ABI OnSparrowNullWrite(D1DetourRegisters* regs, u64) {
    if (regs->r13 != 0) {
        return;
    }
    if (g_sparrow_logs.load(std::memory_order_relaxed) < 5 &&
        g_sparrow_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core, "D1 Sparrow guard: null component at eboot+0x7423df; redirected write");
    }
    regs->r13 = reinterpret_cast<u64>(g_sparrow_sink.data());
}

void PS4_SYSV_ABI OnEntityBucketNull(D1DetourRegisters* regs, u64) {
    if (g_entity_bucket_logs.load(std::memory_order_relaxed) < 5 &&
        g_entity_bucket_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(
            Core,
            "D1 entity bucket guard: null bucket pointer at eboot+0x4cd7ea (rcx={:#x}, r12={}); "
            "skipping entry",
            regs->rcx, regs->r12);
    }
}

void PS4_SYSV_ABI OnHitch(D1DetourRegisters* regs, u64) {
    static u64 last_entry = 0;
    static s64 last_since = 0;
    const u64 entry = regs->rax;
    if (entry == 0 || (Read<u8>(entry + 1) & 1) == 0) {
        return; // no halt is due for this entry
    }
    const s64 since = Read<s64>(entry + 8);
    if (entry != last_entry || since != last_since) {
        last_entry = entry;
        last_since = since;
        LOG_WARNING(Core,
                    "D1 hitch detector: a watched job passed its limit ({} + {}; last update {}); "
                    "{}",
                    Read<s32>(entry + 4), Read<s64>(entry + 0x20), since,
                    g_skip_halt ? "halt skipped (D1_HITCH_HALT=0), the game carries on"
                                : "the game halts (D1_HITCH_HALT=1 logs only)");
    }
    if (g_skip_halt) {
        regs->rax = reinterpret_cast<u64>(g_quiet_entry.data());
    }
}

} // namespace

void Install() {
    if (!Core::IsSupportedD1Build()) {
        return;
    }
    if (const char* v = std::getenv("D1_HITCH_HALT"); v != nullptr && *v != '\0') {
        g_skip_halt = std::strcmp(v, "0") == 0;
        const auto* next = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address +
                                                       HitchHaltTest + HitchHaltTestSpan.size());
        if (std::memcmp(next, HitchHaltTestNext.data(), HitchHaltTestNext.size()) != 0 ||
            !InstallD1Detour(HitchHaltTest, HitchHaltTestSpan, OnHitch, true)) {
            LOG_ERROR(Core, "D1 hitch detector: the 56578 halt test was not found; left alone");
        } else {
            LOG_INFO(Core, "D1 hitch detector: {}",
                     g_skip_halt ? "halts skipped, reports kept" : "halts logged");
        }
    }
    const char* sg = std::getenv("D1_SPARROW_NULL_GUARD");
    if (sg == nullptr || std::strcmp(sg, "0") != 0) {
        const auto* next = reinterpret_cast<const u8*>(
            MemoryPatcher::g_eboot_address + SparrowNullWrite + SparrowNullWriteSpan.size());
        if (std::memcmp(next, SparrowNullWriteNext.data(), SparrowNullWriteNext.size()) != 0 ||
            !InstallD1Detour(SparrowNullWrite, SparrowNullWriteSpan, OnSparrowNullWrite, false)) {
            LOG_ERROR(Core, "D1 Sparrow guard: 56578 write site was not found; left alone");
        } else {
            LOG_INFO(Core, "D1 Sparrow guard: null component writes at eboot+0x7423df redirected");
        }
    }
    const char* eg = std::getenv("D1_ENTITY_BUCKET_NULL_GUARD");
    if (eg == nullptr || std::strcmp(eg, "0") != 0) {
        const auto* next = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address +
                                                       EntityBucketSite + EntityBucketSpan.size());
        if (std::memcmp(next, EntityBucketNext.data(), EntityBucketNext.size()) != 0 ||
            !InstallD1NullRdiSkip(EntityBucketSite, EntityBucketSpan, EntityBucketContinue,
                                  OnEntityBucketNull)) {
            LOG_ERROR(Core, "D1 entity bucket guard: 56578 loop site was not found; left alone");
        } else {
            LOG_INFO(Core, "D1 entity bucket guard: null bucket reads at eboot+0x4cd7ea skip to "
                           "eboot+0x4cd7fa");
        }
    }
}

} // namespace Core::D1Stability
