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
//   D1_HANDLE_SLOT_NULL_GUARD=0
//                            default on for 56578: two more users of the handle-to-slot lookup
//                            (the family guarded at 0x4CD7EA) fault on a null page or object:
//                            - eboot+0x336B67 (`and rcx,[rdi+rdx+8]`, per-entry loop
//                              0x336B10..0x336C6B): rdi is the page pointer loaded at 0x336B4F.
//                              When null, the entry is skipped by jumping to 0x336C60 (`add r14,12;
//                              inc rbx; cmp rbx,[r13+8]; jl 0x336B10`), the loop increment. The
//                              code had overwritten the loop index rbx at 0x336B42, so it is
//                              restored from [rbp-80], as the game's own reload at 0x336C41 does.
//                            - eboot+0xD2348 (`mov edx,[rcx+12]; jmp short 0xD2359`, function
//                              0xD1EF0..0xD23D0): rcx is slot - (rel & mask), the object pointer.
//                              When null, it takes the function's own "no bound object" path at
//                              0xD234D (edx = 0xC0000000 | [rbp-80], the cleared-slot value), which
//                              merges at 0xD2359. Otherwise the load runs and continues at 0xD2359.
//                            One knob for both sites. Set 0 to keep the crashes.
//   D1_STALE_NODE_GUARD=0    default on for 56578: the per-frame cull loop (caller 0x4D2DD1) calls
//                            0x935310, which loads rax=[rdi+0x20] and r15=[rdi+0x30] and reads a
//                            flag byte at +0x28 of each node (`mov cl,[rax+0x28]` at 0x935322,
//                            `cmp byte [r15+0x28],1` at 0x935341). After repeated slice-set changes
//                            a node can dangle (seen: rax = 0x15ffacdb1, unreadable). When the 0x30
//                            bytes at the pointer are not readable, it is replaced by a zeroed
//                            sink, so the flag is not 1 and the code takes its own "no node" path.
//                            Set 0 to keep the crash.
//   D1_HANDLE_UNHOOK_GUARD=0 default on for 56578: FUN_007d6a20 (a handle -> object lookup, then it
//                            unhooks each id of the object's relative array at +0x2c0, count at
//                            +0x2b8, from the hash table at [0x26df170]) loads each id at 0x7D6AA6
//                            (`mov r11d,[rax+r10*8+0x14]`, rax = [r9]+r9, r10 = the index). After
//                            a world change the object can be stale: its count is readable but the
//                            array offset points at unmapped memory (seen twice in orbit). When the
//                            4 bytes are unreadable, the load reads the id 0xFFFFFFFF instead (the
//                            invalid-handle value, which the function itself rejects on entry and
//                            so it should not be a key in the table: the unhook then finds and
//                            writes nothing; reasoned, not proven), and r8 (the count, used only
//                            by the loop test) is set to
//                            r10+1 so the loop ends after that pass. Callee-saved registers and
//                            the stack are untouched; the function returns by its own epilogue.
//                            Set 0 to keep the crash.
//   D1_CAST_OUT_GUARD=0      default on for 56578: the physics cast job (0x20F2D0) ends with
//                            `mov rax,[rbx+8]; test rax,rax; je skip; mov ecx,[rbp-0x24];
//                            mov [rax],ecx` (0x20F34F..0x20F35B). rbx is the context built by
//                            0x4D3BC0 (the job's argument block holds it at +0). That is the only
//                            builder, called once, from the enqueue 0x4D12B0: context =
//                            element+0x70, result struct = element+0x1C0, and it stores [context+8]
//                            = result struct + 0x1C = context+0x16C (0x4D3D56, 0x4D3D8E). The job
//                            id is read only at 0x4D1537 and spawned only at 0x4D159E, so no other
//                            context exists. Seen twice (#666, #662): rax held two packed floats
//                            there, so the field was overwritten after the spawn (writer not
//                            identified). The load and test run first; when rax is neither zero nor
//                            rbx+0x16C, rax is zeroed and ZF set, so the game's own `je` skips the
//                            store. Set 0 to keep the crash.
// Unset D1_HITCH_HALT: no hitch detour; the game halts as on the console.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

#include <fmt/format.h>
#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/d1_stability.h"
#include "core/signals.h"

#ifdef _WIN32
#include <windows.h>
#endif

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

constexpr u64 HandleSlotLoopSite = 0x336B67;
constexpr u64 HandleSlotLoopSkip = 0x336C60;
constexpr std::array<u8, 5> HandleSlotLoopSpan = {0x48, 0x23, 0x4C, 0x17,
                                                  0x08}; // and rcx,[rdi+rdx+8]
constexpr std::array<u8, 14> HandleSlotLoopNext = {
    0x48, 0x01, 0xD7,             // add rdi, rdx
    0x48, 0x29, 0xCF,             // sub rdi, rcx
    0x48, 0x89, 0xFE,             // mov rsi, rdi
    0xE8, 0x26, 0xA6, 0xE9, 0xFF, // call 0x1d11a0
};

constexpr u64 HandleSlotObjSite = 0xD2348;
constexpr u64 HandleSlotObjSkip = 0xD234D;
constexpr std::array<u8, 5> HandleSlotObjSpan = {0x8B, 0x51, 0x0C, 0xEB,
                                                 0x0C}; // mov edx,[rcx+12]; jmp short 0xd2359
constexpr std::array<u8, 15> HandleSlotObjNext = {
    0xBA, 0x00, 0x00, 0x00, 0xC0, // mov edx, 0xC0000000
    0x0B, 0x55, 0xB0,             // or edx, [rbp-80]
    0x4C, 0x8B, 0x7D, 0xA8,       // mov r15, [rbp-88]
    0x8B, 0x5D, 0xA4,             // mov ebx, [rbp-92]
};

constexpr u64 StaleNodeFirst = 0x935322;
constexpr u64 StaleNodeSecond = 0x935341;
constexpr std::array<u8, 5> StaleNodeFirstSpan = {0x8A, 0x48, 0x28, 0x31,
                                                  0xDB}; // mov cl,[rax+0x28]; xor ebx,ebx
constexpr std::array<u8, 8> StaleNodeFirstNext = {0x80, 0xF9, 0x01, 0xBF,
                                                  0x00, 0x00, 0x00, 0x00}; // cmp cl,1; mov edi,0
constexpr std::array<u8, 5> StaleNodeSecondSpan = {0x41, 0x80, 0x7F, 0x28,
                                                   0x01}; // cmp byte [r15+0x28],1
constexpr std::array<u8, 8> StaleNodeSecondNext = {0x75, 0x08, 0x49, 0x0F,
                                                   0xBE, 0x5F, 0x20, 0x4C}; // jne +8; movsx rbx,..
constexpr size_t StaleNodeBytes = 0x30;

constexpr u64 HandleUnhookSite = 0x7D6AA6;
constexpr std::array<u8, 5> HandleUnhookSpan = {0x46, 0x8B, 0x5C, 0xD0,
                                                0x14}; // mov r11d,[rax+r10*8+0x14]
constexpr std::array<u8, 6> HandleUnhookNext = {0x44, 0x89, 0xD8,
                                                0xC1, 0xE8, 0x07}; // mov eax,r11d; shr eax,7
constexpr u64 HandleUnhookIdOffset = 0x14;

constexpr u64 CastOutSite = 0x20F34F;
constexpr std::array<u8, 7> CastOutSpan = {0x48, 0x8B, 0x43, 0x08,
                                           0x48, 0x85, 0xC0}; // mov rax,[rbx+8]; test rax,rax
constexpr std::array<u8, 6> CastOutNext = {0x74, 0x05,        // je +5 (skips the store)
                                           0x8B, 0x4D, 0xDC,  // mov ecx,[rbp-0x24]
                                           0x89};             // mov [rax],ecx
constexpr u64 CastOutOffset = 0x16C;
constexpr u64 ZeroFlag = 0x40;

bool g_skip_halt = false;
alignas(16) std::array<u8, EntrySize> g_quiet_entry{}; // e+1 clear: the report-only branch
alignas(16) std::array<u8, 32> g_sparrow_sink{};       // D1: safe write target when r13 == 0
std::atomic<int> g_sparrow_logs{0};
std::atomic<int> g_entity_bucket_logs{0};
std::atomic<int> g_handle_slot_loop_logs{0};
std::atomic<int> g_handle_slot_obj_logs{0};
alignas(16) std::array<u8, 0x40> g_stale_node_sink{}; // D1: zeroed node, flag byte +0x28 != 1
std::atomic<int> g_stale_node_logs{0};
alignas(16) u32 g_unhook_sink = 0xFFFFFFFF; // D1: the invalid handle the function rejects on entry
std::atomic<int> g_handle_unhook_logs{0};
std::atomic<int> g_cast_out_logs{0};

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

void PS4_SYSV_ABI OnHandleSlotNull1(D1DetourRegisters* regs, u64) {
    // The loop index was overwritten at 0x336b42 (rbx = &global); restore it as 0x336c41 does.
    regs->rbx = Read<u64>(regs->rbp - 80);
    if (g_handle_slot_loop_logs.load(std::memory_order_relaxed) < 5 &&
        g_handle_slot_loop_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core, "D1 handle-slot guard: null page at eboot+0x336b67; skipping entry");
    }
}

void PS4_SYSV_ABI OnHandleSlotNull2(D1DetourRegisters*, u64) {
    if (g_handle_slot_obj_logs.load(std::memory_order_relaxed) < 5 &&
        g_handle_slot_obj_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core, "D1 handle-slot guard: null object at eboot+0xd2348; taking the "
                          "no-object path");
    }
}

void PS4_SYSV_ABI OnCastOut(D1DetourRegisters* regs, u64) {
    if (regs->rax == 0 || regs->rax == regs->rbx + CastOutOffset) {
        return;
    }
    if (g_cast_out_logs.load(std::memory_order_relaxed) < 5 &&
        g_cast_out_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core,
                    "D1 cast-out guard: bad out pointer at eboot+0x20f34f (rax={:#x}, rbx={:#x}); "
                    "skipping the store",
                    regs->rax, regs->rbx);
    }
    regs->rax = 0;
    regs->rflags |= ZeroFlag;
}

#ifdef _WIN32
bool Readable(u64 address, size_t bytes);

void CountStaleNodeCheck() {
    using Clock = std::chrono::steady_clock;
    static const auto start = Clock::now();
    static std::atomic<u64> checks{0};
    static std::atomic<bool> reported{false};
    const u64 n = checks.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!reported.load(std::memory_order_relaxed) &&
        Clock::now() - start >= std::chrono::seconds(60) && !reported.exchange(true)) {
        LOG_INFO(Core, "D1 stale-node guard: {} checks in 60 s ({}/s)", n, n / 60);
    }
}

void PS4_SYSV_ABI OnStaleNodeFirst(D1DetourRegisters* regs, u64) {
    CountStaleNodeCheck();
    if (Readable(regs->rax, StaleNodeBytes)) {
        return;
    }
    if (g_stale_node_logs.load(std::memory_order_relaxed) < 5 &&
        g_stale_node_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core, "D1 stale-node guard: unreadable node at eboot+0x935322 (rax={:#x})",
                    regs->rax);
    }
    regs->rax = reinterpret_cast<u64>(g_stale_node_sink.data());
}

void PS4_SYSV_ABI OnStaleNodeSecond(D1DetourRegisters* regs, u64) {
    CountStaleNodeCheck();
    if (Readable(regs->r15, StaleNodeBytes)) {
        return;
    }
    if (g_stale_node_logs.load(std::memory_order_relaxed) < 5 &&
        g_stale_node_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core, "D1 stale-node guard: unreadable node at eboot+0x935341 (r15={:#x})",
                    regs->r15);
    }
    regs->r15 = reinterpret_cast<u64>(g_stale_node_sink.data());
}

void PS4_SYSV_ABI OnHandleUnhook(D1DetourRegisters* regs, u64) {
    const u64 id_address = regs->rax + regs->r10 * 8 + HandleUnhookIdOffset;
    if (Readable(id_address, sizeof(u32))) {
        return;
    }
    if (g_handle_unhook_logs.load(std::memory_order_relaxed) < 5 &&
        g_handle_unhook_logs.fetch_add(1, std::memory_order_relaxed) < 5) {
        LOG_WARNING(Core,
                    "D1 handle-unhook guard: unreadable id array at eboot+0x7d6aa6 (rax={:#x}, "
                    "r10={}); ending the unhook loop",
                    regs->rax, regs->r10);
    }
    // The relocated load then reads the sink, and the loop ends after this pass.
    regs->rax = reinterpret_cast<u64>(&g_unhook_sink) - regs->r10 * 8 - HandleUnhookIdOffset;
    regs->r8 = (regs->r10 + 1) & 0xFFFFFFFF;
}
#endif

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

// D1 (Platinum Banner): the game's call-stack capture (56578, 0x5D260; its fallback path from
// 0x5D2EF) follows saved-rbp links from its own frame and stops only when a frame's return address
// is zero. It never checks the link itself, so a frame whose rbp is not a frame pointer (a frame
// the emulator made: a callback into the game from host code) sends it into unreadable memory.
// Seen on 2026-11-29 at the same instruction (0x5D3C0) on entering the Divide, on arrival in the
// Tower and at the mission-complete update. When the capture faults reading a link, the link is
// taken as the end of the stack: RAX is pointed at two zero words, so the read yields zero and the
// capture's own end test takes over. The first faults log the frame chain, for diagnosis.
//   D1_STACKWALK_GUARD=0  leaves the fault alone.
constexpr u64 WalkFirst = 0x5D2EF;
constexpr u64 WalkEnd = 0x6494E;
constexpr u64 WalkKnownFault = 0x5D3C0;
constexpr std::array<u8, 4> WalkKnownFaultCode = {0x48, 0x8B, 0x40, 0x08}; // mov rax,[rax+8]
alignas(16) const u64 g_end_of_chain[2] = {0, 0};

#ifdef _WIN32
bool Readable(u64 address, size_t bytes) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof mbi) != sizeof mbi ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    return address + bytes <= reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize;
}

std::string DescribeChain(u64 rbp) {
    const u64 base = MemoryPatcher::g_eboot_address;
    std::string out;
    for (int depth = 0; depth < 12; ++depth) {
        if (!Readable(rbp, 16)) {
            out += fmt::format(" | link {:#x} unreadable", rbp);
            break;
        }
        const u64 ret = Read<u64>(rbp + 8);
        const u64 next = Read<u64>(rbp);
        if (ret >= base && ret < base + 0x1A00000) {
            out += fmt::format(" | eboot+{:#x}", ret - base);
        } else {
            out += fmt::format(" | {:#x}", ret);
        }
        if (ret == 0) {
            break;
        }
        rbp = next;
    }
    return out;
}

bool StackWalkGuard(void* context, void* /*fault_address*/) {
    // The dispatcher passes the EXCEPTION_POINTERS (as Common::GetRip reads it).
    auto* ctx = static_cast<EXCEPTION_POINTERS*>(context)->ContextRecord;
    const u64 base = MemoryPatcher::g_eboot_address;
    const u64 rip = ctx->Rip;
    if (rip < base + WalkFirst || rip >= base + WalkEnd) {
        return false;
    }
    // Only the capture's own link reads: mov rax,[rax] (48 8B 00) or mov rax,[rax+8] (48 8B 40 08).
    const auto* code = reinterpret_cast<const u8*>(rip);
    const bool link = code[0] == 0x48 && code[1] == 0x8B &&
                      (code[2] == 0x00 || (code[2] == 0x40 && code[3] == 0x08));
    if (!link || Readable(ctx->Rax + (code[2] == 0x40 ? 8 : 0), 8)) {
        return false;
    }
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 6) {
        LOG_WARNING(Core,
                    "D1 stack walk guard: the call-stack capture read an unreadable link at "
                    "eboot+{:#x} (rax={:#x}); taken as the end of the stack. Chain from rbp:{}",
                    rip - base, ctx->Rax, DescribeChain(ctx->Rbp));
    }
    ctx->Rax = reinterpret_cast<u64>(g_end_of_chain);
    return true;
}
#endif

// "Banned from patrols" in the Director (14 Nov). Access rules test unlock flags through 0x28CFB0
// (obj, index: [plane + 4 + index] == 2) and 0x28CFE0 (plane, index: [plane + index] == 2); the
// Crucible's ban was flag 3874 set (notes/ps4-56578-blockers-2026-10-14.md). D1_FLAG_PROBE=1 (off
// unless set) logs each distinct (flag, value, caller) once, so the run shows which flags the
// patrol node reads when it is selected. 0x28CFD4 is 0x28CFB0's tail (`add rsp,8; pop rbx`): al =
// the answer, bx = the index; 0x28CFE0's entry (`xor al,al; cmp si,0x1FFF`) reads the byte itself.
constexpr u64 FlagTail = 0x28CFD4;
constexpr std::array<u8, 5> FlagTailSpan = {0x48, 0x83, 0xC4, 0x08, 0x5B};
constexpr u64 FlagBare = 0x28CFE0;
constexpr std::array<u8, 7> FlagBareSpan = {0x30, 0xC0, 0x66, 0x81, 0xFE, 0xFF, 0x1F};
std::mutex g_flag_mutex;
std::set<std::tuple<u32, u32, u64>> g_flag_seen;

// D1_FLAG_TRACE_FILE: when this file appears it is deleted and, for 3 s, every flag read is logged
// (repeats included), so a single click in a menu shows exactly the checks it runs.
std::chrono::steady_clock::time_point g_flag_trace_until{}, g_flag_trace_poll{};
u32 g_flag_trace_lines = 0;

bool FlagTraceActive() {
    static const char* file = std::getenv("D1_FLAG_TRACE_FILE");
    if (file == nullptr || *file == '\0') {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= g_flag_trace_poll) {
        g_flag_trace_poll = now + std::chrono::milliseconds(250);
        std::error_code ec;
        if (std::filesystem::exists(file, ec)) {
            std::filesystem::remove(file, ec);
            // D1: D1_FLAG_TRACE_SECS sets the window (default 3 s).
            static const int secs = [] {
                const char* v = std::getenv("D1_FLAG_TRACE_SECS");
                const int n = v != nullptr ? std::atoi(v) : 0;
                return n > 0 ? n : 3;
            }();
            g_flag_trace_until = now + std::chrono::seconds(secs);
            g_flag_trace_lines = 0;
            LOG_INFO(Core, "D1 flag trace: on");
        }
    }
    return now < g_flag_trace_until;
}

void LogFlag(u32 index, u32 value, u64 caller) {
    const u64 base = MemoryPatcher::g_eboot_address;
    caller = caller >= base ? caller - base : caller;
    std::lock_guard lock(g_flag_mutex);
    if (FlagTraceActive()) {
        if (g_flag_trace_lines++ < 20000) {
            LOG_INFO(Core, "D1 flag trace: flag {} = {} (caller {:#x})", index, value, caller);
        }
        return;
    }
    if (g_flag_seen.size() < 6000 && g_flag_seen.insert({index, value, caller}).second) {
        LOG_INFO(Core, "D1 flag probe: flag {} = {} (caller {:#x})", index, value, caller);
    }
}

void PS4_SYSV_ABI OnFlagTail(D1DetourRegisters* regs, u64) {
    // rbp is 0x28CFB0's own frame: [rbp+8] is its return address.
    const u64 ret = regs->rbp ? reinterpret_cast<const u64*>(regs->rbp)[1] : 0;
    LogFlag(static_cast<u32>(regs->rbx & 0xFFFF), (regs->rax & 0xFF) ? 2u : 0u, ret);
}

void PS4_SYSV_ABI OnFlagBare(D1DetourRegisters* regs, u64) {
    const u32 index = static_cast<u32>(regs->rsi & 0xFFFF);
    if (index > 0x1FFF || regs->rdi == 0) {
        return;
    }
    const u8 value = reinterpret_cast<const u8*>(regs->rdi)[index];
    // A leaf with no frame: rbp is the caller's, [rbp+8] the caller's own return address.
    const u64 ret = regs->rbp ? reinterpret_cast<const u64*>(regs->rbp)[1] : 0;
    LogFlag(index, value, ret);
}

// 0x28E530 evaluates one requirement (ctx, req) and is the only route the 68 requirement sites
// take; 0x28E54A is its `test eax,eax; setne al` after the expression walk. While a flag trace
// runs, each result is logged with the site that asked, so a failing requirement shows the flag
// reads just above it.
constexpr u64 RequirementResult = 0x28E54A;
constexpr std::array<u8, 5> RequirementResultSpan = {0x85, 0xC0, 0x0F, 0x95, 0xC0};

void PS4_SYSV_ABI OnRequirementResult(D1DetourRegisters* regs, u64) {
    std::lock_guard lock(g_flag_mutex);
    if (!FlagTraceActive() || g_flag_trace_lines++ >= 20000) {
        return;
    }
    const u64 base = MemoryPatcher::g_eboot_address;
    u64 ret = regs->rbp ? reinterpret_cast<const u64*>(regs->rbp)[1] : 0;
    ret = ret >= base ? ret - base : ret;
    LOG_INFO(Core, "D1 flag trace: requirement {} (site {:#x}, req {:#x})",
             (regs->rax & 0xFFFFFFFF) ? "met" : "NOT MET", ret, regs->rbx);
}

void InstallFlagProbe() {
    // D1: diagnostic, off unless D1_FLAG_PROBE=1 (two hooks on every unlock-flag read).
    const char* v = std::getenv("D1_FLAG_PROBE");
    if (v == nullptr || std::strcmp(v, "1") != 0) {
        return;
    }
    const bool a = InstallD1Detour(FlagTail, FlagTailSpan, OnFlagTail);
    const bool b = InstallD1Detour(FlagBare, FlagBareSpan, OnFlagBare);
    const bool c = InstallD1Detour(RequirementResult, RequirementResultSpan, OnRequirementResult);
    LOG_INFO(Core, "D1 flag probe: {} of 3 sites listening", int(a) + int(b) + int(c));
}

} // namespace

void InstallStackWalkGuard() {
#ifdef _WIN32
    const char* v = std::getenv("D1_STACKWALK_GUARD");
    if ((v != nullptr && std::strcmp(v, "0") == 0) || !Core::IsSupportedD1Build()) {
        return;
    }
    const auto* at = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address + WalkKnownFault);
    if (std::memcmp(at, WalkKnownFaultCode.data(), WalkKnownFaultCode.size()) != 0) {
        LOG_ERROR(Core, "D1 stack walk guard: the 56578 capture was not found; left alone");
        return;
    }
    Signals::Instance()->RegisterAccessViolationHandler(StackWalkGuard, 2);
    LOG_INFO(Core, "D1 stack walk guard: installed");
#endif
}

void Install() {
    if (!Core::IsSupportedD1Build()) {
        return;
    }
    InstallStackWalkGuard();
    InstallFlagProbe();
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
#ifdef _WIN32
    const char* ng = std::getenv("D1_STALE_NODE_GUARD");
    if (ng == nullptr || std::strcmp(ng, "0") != 0) {
        const auto* base = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address);
        if (std::memcmp(base + StaleNodeFirst + StaleNodeFirstSpan.size(),
                        StaleNodeFirstNext.data(), StaleNodeFirstNext.size()) != 0 ||
            std::memcmp(base + StaleNodeSecond + StaleNodeSecondSpan.size(),
                        StaleNodeSecondNext.data(), StaleNodeSecondNext.size()) != 0 ||
            !InstallD1Detour(StaleNodeFirst, StaleNodeFirstSpan, OnStaleNodeFirst, false) ||
            !InstallD1Detour(StaleNodeSecond, StaleNodeSecondSpan, OnStaleNodeSecond, false)) {
            LOG_ERROR(Core, "D1 stale-node guard: 56578 sites eboot+0x935322/0x935341 were not "
                            "found; left alone");
        } else {
            LOG_INFO(Core, "D1 stale-node guard: unreadable nodes at eboot+0x935322 and "
                           "eboot+0x935341 read a zeroed sink");
        }
    }
    const char* uh = std::getenv("D1_HANDLE_UNHOOK_GUARD");
    if (uh == nullptr || std::strcmp(uh, "0") != 0) {
        const auto* next = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address +
                                                       HandleUnhookSite + HandleUnhookSpan.size());
        if (std::memcmp(next, HandleUnhookNext.data(), HandleUnhookNext.size()) != 0 ||
            !InstallD1Detour(HandleUnhookSite, HandleUnhookSpan, OnHandleUnhook, false)) {
            LOG_ERROR(Core, "D1 handle-unhook guard: 56578 site eboot+0x7d6aa6 was not found; "
                            "left alone");
        } else {
            LOG_INFO(Core, "D1 handle-unhook guard: unreadable id arrays at eboot+0x7d6aa6 end "
                           "the unhook loop");
        }
    }
#endif
    const char* hg = std::getenv("D1_HANDLE_SLOT_NULL_GUARD");
    if (hg == nullptr || std::strcmp(hg, "0") != 0) {
        const auto* loop_next = reinterpret_cast<const u8*>(
            MemoryPatcher::g_eboot_address + HandleSlotLoopSite + HandleSlotLoopSpan.size());
        if (std::memcmp(loop_next, HandleSlotLoopNext.data(), HandleSlotLoopNext.size()) != 0 ||
            !InstallD1NullRdiSkip(HandleSlotLoopSite, HandleSlotLoopSpan, HandleSlotLoopSkip,
                                  OnHandleSlotNull1)) {
            LOG_ERROR(Core, "D1 handle-slot guard: 56578 loop site eboot+0x336b67 was not found; "
                            "left alone");
        } else {
            LOG_INFO(Core, "D1 handle-slot guard: null pages at eboot+0x336b67 skip to "
                           "eboot+0x336c60");
        }
        const auto* obj_next = reinterpret_cast<const u8*>(
            MemoryPatcher::g_eboot_address + HandleSlotObjSite + HandleSlotObjSpan.size());
        if (std::memcmp(obj_next, HandleSlotObjNext.data(), HandleSlotObjNext.size()) != 0 ||
            !InstallD1NullRegSkip(HandleSlotObjSite, HandleSlotObjSpan, HandleSlotObjSkip,
                                  D1NullGuardReg::Rcx, OnHandleSlotNull2)) {
            LOG_ERROR(Core, "D1 handle-slot guard: 56578 object site eboot+0xd2348 was not "
                            "found; left alone");
        } else {
            LOG_INFO(Core, "D1 handle-slot guard: null objects at eboot+0xd2348 take the "
                           "path at eboot+0xd234d");
        }
    }
    const char* cg = std::getenv("D1_CAST_OUT_GUARD");
    if (cg == nullptr || std::strcmp(cg, "0") != 0) {
        const auto* next = reinterpret_cast<const u8*>(MemoryPatcher::g_eboot_address +
                                                       CastOutSite + CastOutSpan.size());
        if (std::memcmp(next, CastOutNext.data(), CastOutNext.size()) != 0 ||
            !InstallD1Detour(CastOutSite, CastOutSpan, OnCastOut, true)) {
            LOG_ERROR(Core, "D1 cast-out guard: 56578 site eboot+0x20f34f was not found; left "
                            "alone");
        } else {
            LOG_INFO(Core, "D1 cast-out guard: out pointers other than context+0x16c at "
                           "eboot+0x20f34f skip the store");
        }
    }
}

} // namespace Core::D1Stability
