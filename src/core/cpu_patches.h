// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "common/types.h"

// ============================================================================
// Windows static guest red-zone protection
// ============================================================================

enum class WindowsGuestRedZoneProtectionMode : u32 {
    Disabled,
    StaticPatching,
};

namespace Core::WindowsGuestRedZoneProtection {

void SetActiveMode(WindowsGuestRedZoneProtectionMode mode) noexcept;
WindowsGuestRedZoneProtectionMode GetActiveMode() noexcept;
bool IsStaticPatchingEnabled() noexcept;

} // namespace Core::WindowsGuestRedZoneProtection

// ============================================================================
// End Windows static guest red-zone protection
// ============================================================================

namespace Core {

// Windows static guest red-zone protection
struct RedZonePatchResult {
    u64 function_count{};
    u64 instruction_count{};
    u64 red_zone_function_count{};
    u64 memory_instruction_count{};
    u64 short_memory_instruction_count{};
    u64 patched_memory_instruction_count{};
    u64 stack_dependent_memory_instruction_count{};
    u64 control_flow_memory_instruction_count{};
    u64 unrelocatable_memory_instruction_count{};
    u64 indirect_red_zone_function_count{};
    u64 cpu_patch_instruction_count{};
    u64 patched_cpu_patch_instruction_count{};
    u64 unsupported_cpu_patch_instruction_count{};
    u64 inplace_cpu_patch_instruction_count{};
    u64 uncovered_inplace_cpu_patch_instruction_count{};
    u64 uncovered_unsupported_cpu_patch_instruction_count{};

    RedZonePatchResult& operator+=(const RedZonePatchResult& other) {
        function_count += other.function_count;
        instruction_count += other.instruction_count;
        red_zone_function_count += other.red_zone_function_count;
        memory_instruction_count += other.memory_instruction_count;
        short_memory_instruction_count += other.short_memory_instruction_count;
        patched_memory_instruction_count += other.patched_memory_instruction_count;
        stack_dependent_memory_instruction_count += other.stack_dependent_memory_instruction_count;
        control_flow_memory_instruction_count += other.control_flow_memory_instruction_count;
        unrelocatable_memory_instruction_count += other.unrelocatable_memory_instruction_count;
        indirect_red_zone_function_count += other.indirect_red_zone_function_count;
        cpu_patch_instruction_count += other.cpu_patch_instruction_count;
        patched_cpu_patch_instruction_count += other.patched_cpu_patch_instruction_count;
        unsupported_cpu_patch_instruction_count += other.unsupported_cpu_patch_instruction_count;
        inplace_cpu_patch_instruction_count += other.inplace_cpu_patch_instruction_count;
        uncovered_inplace_cpu_patch_instruction_count +=
            other.uncovered_inplace_cpu_patch_instruction_count;
        uncovered_unsupported_cpu_patch_instruction_count +=
            other.uncovered_unsupported_cpu_patch_instruction_count;
        return *this;
    }
};

/// Registers a module for patching, providing an area to generate trampoline code.
void RegisterPatchModule(void* module_ptr, u64 module_size, void* trampoline_area_ptr,
                         u64 trampoline_area_size);

/// Fixed-point bit shift for guest TSC frequency scaling factor (4.60 fixed-point).
constexpr u32 GuestTscMultiplierShift = 60;

/// Updates the guest TSC scaling factor when CPU/TSC frequency changes.
void UpdateGuestTscMultiplier();
const u64* GetGuestTscMultiplierPtr();
u64 GetGuestTscMultiplier();

/// Applies CPU patches that need to be done before beginning executions.
void PrePatchInstructions(u64 segment_addr, u64 segment_size);

// D1: detours. A host callback runs at a pinned guest instruction span with the guest's registers,
// then the span's own instructions run (relocated) and execution continues after it.

/// The guest's general registers and flags at the detour, in the trampoline's push order. A
/// callback may change them; they are restored from here.
struct D1DetourRegisters {
    u64 rflags, r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rbx, rdx, rcx, rax;
};
using D1DetourCallback = void(PS4_SYSV_ABI*)(D1DetourRegisters* regs, u64 site_vaddr);

/// Installs a detour at the main executable's virtual address `site_vaddr` (as in the patch files,
/// without the 0x400000 bias). Refuses, returning false, unless the bytes there equal `span`, the
/// instructions covering at least a near jump decode and relocate, and the module has trampoline
/// space. Call before the guest runs the site (e.g. right after the game's patches are applied).
/// callback_after runs the displaced instructions first, so a callback can adjust their result.
bool InstallD1Detour(u64 site_vaddr, std::span<const u8> span, D1DetourCallback callback,
                     bool callback_after = false);

/// D1: the register a null-guard tests.
enum class D1NullGuardReg { Rdi, Rcx };

/// D1: like InstallD1NullRdiSkip but tests `reg`. The span may also end in a relative unconditional
/// jmp (not relocated): the non-null path then runs the earlier span instructions and continues at
/// that jmp's target.
bool InstallD1NullRegSkip(u64 site_vaddr, std::span<const u8> span, u64 skip_to_vaddr,
                          D1NullGuardReg reg, D1DetourCallback on_null = nullptr);

/// D1: installs a fast null-rdi guard at `site_vaddr`. When `rdi == 0`, invokes `on_null` (if
/// provided) with the guest registers and jumps to `skip_to_vaddr` instead of executing the guarded
/// dereference/body; otherwise runs the relocated instructions at `site_vaddr` and continues.
bool InstallD1NullRdiSkip(u64 site_vaddr, std::span<const u8> span, u64 skip_to_vaddr,
                          D1DetourCallback on_null = nullptr);

// Windows static guest red-zone protection
/// Keeps Windows exception dispatch outside live guest red zones at faultable memory accesses.
RedZonePatchResult PatchRedZoneMemoryInstructions(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts);

/// Applies CPU patches ahead of time to the functions listed in the EH frame search table. A patch
/// site too short for a jump is relocated together with its neighboring instructions. Between
/// those functions, only the SSE4a instructions long enough for a jump are patched.
RedZonePatchResult PatchCpuInstructionsStatically(u64 segment_addr, u64 segment_size,
                                                  std::span<const uintptr_t> function_starts);

} // namespace Core
