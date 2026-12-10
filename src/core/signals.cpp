// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <fmt/format.h>
#include "common/arch.h"
#include "common/assert.h"
#include "common/d1_serials.h"
#include "common/decoder.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/signal_context.h"
#include "common/singleton.h"
#include "core/cpu_patches.h" // Windows static guest red-zone protection
#include "core/d1_playtrace.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/linker.h"
#include "core/signals.h"
#include "emulator.h"

#ifdef _WIN32
#include <windows.h>
static constexpr DWORD MS_VC_EXCEPTION = 0x406D1388;
#else
#include <csignal>
#include <pthread.h>
#ifdef ARCH_X86_64
#include <Zydis/Formatter.h>
#endif
#endif

namespace Core {

#if defined(_WIN32)

// D1: D1_CLEAN_EXIT (default on for CUSA00219, 0 = upstream) ends the process cleanly on an
// unhandled guest exception instead of passing it on to Windows' crash reporting.
static bool D1CleanExit() {
    const char* v = std::getenv("D1_CLEAN_EXIT");
    if (v != nullptr && *v != '\0') {
        return std::strcmp(v, "0") != 0;
    }
    return Core::IsSupportedD1Build();
}

static bool D1CrashFile() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_CRASH_FILE");
        return v == nullptr || *v == '\0' || std::strcmp(v, "0") != 0;
    }();
    return enabled;
}

/// D1: the first unhandled fault is written straight to d1_crash.txt in the log folder (the
/// asynchronous log may never reach disk). Uses a stack buffer and noexcept/try-catch so it cannot
/// terminate inside SignalHandler, and captures registers + the faulting thread's stack.
static void D1WriteCrashFile(DWORD code, PVOID address, const EXCEPTION_POINTERS* pExp,
                             const Libraries::Kernel::Ucontext& ctx) noexcept {
    if (!D1CrashFile()) {
        return;
    }
    static std::atomic_flag written = ATOMIC_FLAG_INIT;
    if (written.test_and_set(std::memory_order_relaxed)) {
        return;
    }
    try {
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "d1_crash.txt";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            return;
        }
        char buf[8192];
        size_t pos = 0;
        const auto append = [&]<typename... Args>(fmt::format_string<Args...> fmt_str,
                                                  Args&&... args) {
            if (pos >= sizeof(buf)) {
                return;
            }
            const auto res = fmt::format_to_n(buf + pos, sizeof(buf) - pos, fmt_str,
                                              std::forward<Args>(args)...);
            pos = std::min(sizeof(buf), pos + static_cast<size_t>(res.out - (buf + pos)));
        };
        const auto where = [](const void* pc, char* out, size_t cap) -> const char* {
            HMODULE mod{};
            char name[MAX_PATH]{"?"};
            if (pc != nullptr &&
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCSTR>(pc), &mod)) {
                GetModuleFileNameA(mod, name, MAX_PATH);
                const char* base = std::strrchr(name, '\\');
                const auto res = fmt::format_to_n(out, cap - 1, "{}+{:#x}", base ? base + 1 : name,
                                                  reinterpret_cast<uintptr_t>(pc) -
                                                      reinterpret_cast<uintptr_t>(mod));
                *res.out = '\0';
            } else {
                const auto res = fmt::format_to_n(out, cap - 1, "{}", pc);
                *res.out = '\0';
            }
            return out;
        };
        char where_buf[MAX_PATH + 32];
        append("code {:#x} at {} thread {}\n", code, where(address, where_buf, sizeof(where_buf)),
               GetCurrentThreadId());
        if (pExp != nullptr && pExp->ExceptionRecord != nullptr &&
            pExp->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
            pExp->ExceptionRecord->NumberParameters >= 2) {
            const u64 kind = pExp->ExceptionRecord->ExceptionInformation[0];
            const char* access = kind == 0   ? "read"
                                 : kind == 1 ? "write"
                                 : kind == 8 ? "exec"
                                             : "unknown";
            append("access={} addr={:#x}\n", access,
                   pExp->ExceptionRecord->ExceptionInformation[1]);
        }
        if (pExp != nullptr && pExp->ContextRecord != nullptr) {
            const auto& mc = ctx.uc_mcontext;
            append("rip={:#x} rsp={:#x} rax={:#x} rbx={:#x} rcx={:#x} rdx={:#x} rsi={:#x} "
                   "rdi={:#x} rbp={:#x} r12={:#x} r13={:#x} r15={:#x}\n",
                   mc.mc_rip, mc.mc_rsp, mc.mc_rax, mc.mc_rbx, mc.mc_rcx, mc.mc_rdx, mc.mc_rsi,
                   mc.mc_rdi, mc.mc_rbp, mc.mc_r12, mc.mc_r13, mc.mc_r15);
        }
        void* frames[62]{};
        const USHORT count = RtlCaptureStackBackTrace(0, 62, frames, nullptr);
        for (USHORT i = 0; i < count; ++i) {
            append("  {}\n", where(frames[i], where_buf, sizeof(where_buf)));
        }
        DWORD written_bytes = 0;
        WriteFile(f, buf, static_cast<DWORD>(pos), &written_bytes, nullptr);
        CloseHandle(f);
    } catch (...) {
    }
}

static bool D1GuestFaultDump() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_GUEST_FAULT_DUMP");
        return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
    }();
    return enabled;
}

static bool ReadGuestBytes(u64 address, u8* out, size_t size) {
    if (address == 0 || address + size < address) {
        return false;
    }
    u64 cursor = address;
    const u64 end = address + size;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
            (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) {
            return false;
        }
        cursor = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    }
    std::memcpy(out, reinterpret_cast<const void*>(address), size);
    return true;
}

static void DumpGuestMemory(const std::string& label, u64 address, size_t size) {
    u8 bytes[0x80];
    if (size > sizeof(bytes) || !ReadGuestBytes(address, bytes, size)) {
        LOG_WARNING(Debug, "D1 guest fault dump: {} @{:#x}: unreadable", label, address);
        return;
    }
    std::string hex;
    for (size_t i = 0; i < size; i++) {
        hex += fmt::format("{:02x}", bytes[i]);
    }
    LOG_WARNING(Debug, "D1 guest fault dump: {} @{:#x}: {}", label, address, hex);
}

// rdx/rcx/r15/rsi/r13 as at eboot+0x4cd7ea in build 56578: rdx+rcx = the handle manager's block
// descriptor (64 bytes), r15 = the deferred-command queue (0x600-byte entries, pending count at
// +0x18000; both read from that build's disassembly of 0x4cd6a0), rsi = the faulting entry, r13 =
// the flush's index array. Meaningful only at that rip; other faults dump whatever these registers
// point at.
static void DumpGuestFaultMemoryOldSite(const Libraries::Kernel::Mcontext& mc) {
    const u64 block = mc.mc_rdx + mc.mc_rcx;
    DumpGuestMemory("block n-1", block - 0x40, 0x40);
    DumpGuestMemory("block n", block, 0x40);
    DumpGuestMemory("block n+1", block + 0x40, 0x40);
    u32 pending = 0;
    if (!ReadGuestBytes(mc.mc_r15 + 0x18000, reinterpret_cast<u8*>(&pending), sizeof(pending))) {
        LOG_WARNING(Debug, "D1 guest fault dump: pending @{:#x}: unreadable", mc.mc_r15 + 0x18000);
    } else {
        LOG_WARNING(Debug, "D1 guest fault dump: pending @{:#x}: {}", mc.mc_r15 + 0x18000, pending);
        std::string foreign;
        for (u32 i = 0; i < pending && i < 64; i++) {
            const u64 slot = mc.mc_r15 + u64{i} * 0x600;
            DumpGuestMemory(fmt::format("slot {}", i), slot, 0x20);
            u8 head[0x20];
            if (!ReadGuestBytes(slot, head, sizeof(head)) || head[4] == 1) {
                continue;
            }
            foreign += fmt::format("{}{}", foreign.empty() ? "" : ",", i);
            DumpGuestMemory(fmt::format("slot {} full", i), slot, 0x80);
            u64 q0 = 0;
            u64 q10 = 0;
            std::memcpy(&q0, head, sizeof(q0));
            std::memcpy(&q10, head + 0x10, sizeof(q10));
            DumpGuestMemory(fmt::format("slot {} -> q0", i), q0, 0x80);
            DumpGuestMemory(fmt::format("slot {} -> q10", i), q10, 0x80);
        }
        LOG_WARNING(Debug, "D1 guest fault dump: pending {}, foreign slots [{}]", pending, foreign);
    }
    DumpGuestMemory("rsi", mc.mc_rsi, 0x40);
    DumpGuestMemory("r13", mc.mc_r13, 0x40);
}

static u64 GuestEbootBase() {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    const Core::Module* eboot = linker ? linker->GetModule(0) : nullptr;
    return eboot ? eboot->GetBaseAddress() : 0;
}

static std::string GuestAddressLabel(u64 address, u64 base) {
    const auto* eboot = Common::Singleton<Core::Linker>::Instance()->GetModule(0);
    if (base != 0 && eboot != nullptr && address >= base &&
        address < base + eboot->aligned_base_size) {
        return fmt::format("eboot+{:#x}", address - base);
    }
    return fmt::format("{:#x}", address);
}

// Walks the rbp chain of the faulting thread: [rbp+8] = return address, [rbp] = next rbp. Stops on
// unreadable memory, a non-increasing rbp, or (when the initial rbp lies inside the host thread's
// stack) an rbp outside it.
static void DumpGuestRbpChain(const Libraries::Kernel::Mcontext& mc, u64 base) {
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const u64 stack_lo = reinterpret_cast<u64>(tib->StackLimit);
    const u64 stack_hi = reinterpret_cast<u64>(tib->StackBase);
    const bool bounded = mc.mc_rbp >= stack_lo && mc.mc_rbp < stack_hi;
    u64 rbp = mc.mc_rbp;
    for (int frame = 0; frame < 12; frame++) {
        if (bounded && (rbp < stack_lo || rbp + 16 > stack_hi)) {
            LOG_WARNING(Debug, "D1 guest fault dump: frame {} stop: rbp={:#x} outside stack", frame,
                        rbp);
            return;
        }
        u64 pair[2]{};
        if (!ReadGuestBytes(rbp, reinterpret_cast<u8*>(pair), sizeof(pair))) {
            LOG_WARNING(Debug, "D1 guest fault dump: frame {} stop: rbp={:#x} unreadable", frame,
                        rbp);
            return;
        }
        LOG_WARNING(Debug, "D1 guest fault dump: frame {} ret={} rbp={:#x}", frame,
                    GuestAddressLabel(pair[1], base), rbp);
        if (pair[0] <= rbp) {
            return;
        }
        rbp = pair[0];
    }
}

// Site-aware fault dump, keyed on the eboot-relative rip (build 56578).
static void DumpGuestFaultMemory(const Libraries::Kernel::Mcontext& mc) {
    const u64 base = GuestEbootBase();
    const u64 rel = base != 0 ? mc.mc_rip - base : ~0ull;
    if (rel == 0x4cd7ea) {
        DumpGuestFaultMemoryOldSite(mc);
    } else if (rel == 0x20f30c) {
        // physics:linearcast job at 0x20f2d0: rdi = job arg, rbx = [rdi] = the input block.
        DumpGuestMemory("job arg", mc.mc_rdi, 0x40);
        DumpGuestMemory("input block", mc.mc_rbx, 0x80);
        DumpGuestMemory("input block-0x80", mc.mc_rbx - 0x80, 0x80);
        DumpGuestMemory("input block+0x80", mc.mc_rbx + 0x80, 0x80);
        u64 extra = 0;
        if (ReadGuestBytes(mc.mc_rdi + 0x40, reinterpret_cast<u8*>(&extra), sizeof(extra))) {
            LOG_WARNING(Debug, "D1 guest fault dump: job arg+0x40 @{:#x}: {:#x}", mc.mc_rdi + 0x40,
                        extra);
        } else {
            LOG_WARNING(Debug, "D1 guest fault dump: job arg+0x40 @{:#x}: unreadable",
                        mc.mc_rdi + 0x40);
        }
    } else {
        DumpGuestMemory("rdi", mc.mc_rdi, 0x40);
        DumpGuestMemory("rsi", mc.mc_rsi, 0x40);
        DumpGuestMemory("rbx", mc.mc_rbx, 0x40);
        DumpGuestMemory("rdx", mc.mc_rdx, 0x40);
    }
    DumpGuestRbpChain(mc, base);
}

// Producer of the deferred-command queue in build 56578 (eboot-relative): 0x4d12b0 up to the
// function after it.
static constexpr u64 ProducerBegin = 0x4d12b0;
static constexpr u64 ProducerEnd = 0x4d15d0;

struct FaultThreadSnapshot {
    char name[32];
    u64 rip, rsp, rdi, r12;
};

// Where every other guest thread is, taken once per process at the first fault. Handles are
// duplicated under the thread-list locks (try_lock, never blocking), then each thread is suspended
// just long enough to read its context; nothing allocates or logs while a thread is suspended.
static void LogOtherGuestThreads() {
    using namespace Libraries::Kernel;
    constexpr size_t MaxThreads = 64;
    struct Target {
        HANDLE handle;
        char name[32];
    };
    static Target targets[MaxThreads];
    static FaultThreadSnapshot snaps[MaxThreads];
    size_t count = 0;
    auto* state = Common::Singleton<ThreadState>::Instance();
    {
        std::unique_lock list_lock{state->thread_list_lock, std::try_to_lock};
        std::unique_lock host_lock{state->host_ctx_lock, std::try_to_lock};
        if (!list_lock.owns_lock() || !host_lock.owns_lock()) {
            LOG_WARNING(Debug, "D1 guest fault thread: thread list busy, skipped");
            return;
        }
        const DWORD self = GetCurrentThreadId();
        for (Pthread* thread : state->threads) {
            if (count >= MaxThreads) {
                break;
            }
            auto it = state->host_contexts.find(thread);
            if (it == state->host_contexts.end() || !it->second->native_thr) {
                continue;
            }
            auto* native = it->second->native_thr.get();
            HANDLE src = reinterpret_cast<HANDLE>(native->GetHandle());
            if (src == nullptr || GetThreadId(src) == self) {
                continue;
            }
            HANDLE dup = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &dup,
                                 THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                     THREAD_QUERY_LIMITED_INFORMATION,
                                 FALSE, 0)) {
                continue;
            }
            targets[count].handle = dup;
            std::strncpy(targets[count].name, it->second->name.c_str(),
                         sizeof(targets[count].name) - 1);
            targets[count].name[sizeof(targets[count].name) - 1] = '\0';
            count++;
        }
    }
    size_t got = 0;
    for (size_t i = 0; i < count; i++) {
        FaultThreadSnapshot& snap = snaps[i];
        snap = {};
        std::memcpy(snap.name, targets[i].name, sizeof(snap.name));
        if (SuspendThread(targets[i].handle) == static_cast<DWORD>(-1)) {
            snap.rip = ~0ull;
            continue;
        }
        CONTEXT win_ctx{};
        win_ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(targets[i].handle, &win_ctx)) {
            snap.rip = win_ctx.Rip;
            snap.rsp = win_ctx.Rsp;
            snap.rdi = win_ctx.Rdi;
            snap.r12 = win_ctx.R12;
            got++;
        } else {
            snap.rip = ~0ull;
        }
        ResumeThread(targets[i].handle);
    }
    for (size_t i = 0; i < count; i++) {
        CloseHandle(targets[i].handle);
    }
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    const Core::Module* eboot = linker ? linker->GetModule(0) : nullptr;
    const u64 base = eboot ? eboot->GetBaseAddress() : 0;
    LOG_WARNING(Debug, "D1 guest fault thread: {} of {} threads read, eboot base={:#x}", got, count,
                base);
    for (size_t i = 0; i < count; i++) {
        const FaultThreadSnapshot& snap = snaps[i];
        if (snap.rip == ~0ull) {
            LOG_WARNING(Debug, "D1 guest fault thread: {} unreadable", snap.name);
            continue;
        }
        const bool in_producer =
            base != 0 && snap.rip >= base + ProducerBegin && snap.rip < base + ProducerEnd;
        LOG_WARNING(Debug, "D1 guest fault thread: {} rip={:#x} rsp={:#x} rdi={:#x} r12={:#x}{}",
                    snap.name, snap.rip, snap.rsp, snap.rdi, snap.r12,
                    in_producer ? " in producer 0x4d12b0..0x4d15d0" : "");
    }
}

static void LogGuestFault(const EXCEPTION_RECORD& record, const Libraries::Kernel::Ucontext& ctx) {
    static std::mutex mutex;
    static std::set<u64> seen;
    static int lines = 0;
    static std::atomic<bool> capped{false};
    if (capped.load(std::memory_order_relaxed)) {
        return;
    }
    const auto& mc = ctx.uc_mcontext;
    std::scoped_lock lk{mutex};
    if (lines >= 20 || !seen.emplace(mc.mc_rip).second) {
        return;
    }
    if (++lines >= 20) {
        capped.store(true, std::memory_order_relaxed);
    }
    const u64 kind = record.NumberParameters > 0 ? record.ExceptionInformation[0] : ~0ull;
    const char* access = kind == 0 ? "read" : kind == 1 ? "write" : kind == 8 ? "exec" : "unknown";
    const u64 data_address = record.NumberParameters > 1 ? record.ExceptionInformation[1] : 0;
    LOG_WARNING(Debug,
                "D1 guest fault: rip={:#x} access={} addr={:#x} rax={:#x} rbx={:#x} rcx={:#x} "
                "rdx={:#x} rsi={:#x} rdi={:#x} rbp={:#x} rsp={:#x} r12={:#x} r13={:#x} r15={:#x}",
                mc.mc_rip, access, data_address, mc.mc_rax, mc.mc_rbx, mc.mc_rcx, mc.mc_rdx,
                mc.mc_rsi, mc.mc_rdi, mc.mc_rbp, mc.mc_rsp, mc.mc_r12, mc.mc_r13, mc.mc_r15);
    if (D1GuestFaultDump()) {
        DumpGuestFaultMemory(mc);
        static bool threads_done = false; // under the mutex held above
        if (!threads_done) {
            threads_done = true;
            LogOtherGuestThreads();
            Sleep(50);
            DumpGuestMemory("rsi after 50ms", mc.mc_rsi, 0x40);
            u32 pending = 0;
            if (ReadGuestBytes(mc.mc_r15 + 0x18000, reinterpret_cast<u8*>(&pending),
                               sizeof(pending))) {
                LOG_WARNING(Debug, "D1 guest fault dump: pending after 50ms @{:#x}: {}",
                            mc.mc_r15 + 0x18000, pending);
            } else {
                LOG_WARNING(Debug, "D1 guest fault dump: pending after 50ms @{:#x}: unreadable",
                            mc.mc_r15 + 0x18000);
            }
        }
    }
}

static LONG WINAPI SignalHandler(EXCEPTION_POINTERS* pExp) noexcept {
    using namespace Libraries::Kernel;
    const auto* signals = Signals::Instance();

    const bool use_static_windows_guest_red_zone_protection =
        WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
    DWORD code = 0;
    PVOID address = nullptr;

    if (pExp != nullptr && pExp->ExceptionRecord != nullptr) {
        code = pExp->ExceptionRecord->ExceptionCode;
        address = pExp->ExceptionRecord->ExceptionAddress;
    }

    Ucontext guest_context{pExp->ContextRecord};
    Siginfo guest_info{
        ._si_signo = 0,
        ._si_errno = 0,
        ._si_code = POSIX_SI_NOINFO,
        ._si_addr = (void*)guest_context.uc_mcontext.mc_rip,
    };

    bool handled = false;
    bool static_protection_exception = false; // Windows static guest red-zone protection
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
        guest_info._si_signo = POSIX_SIGSEGV;
        guest_info._si_code = POSIX_SEGV_MAPERR;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchAccessViolation(
            pExp, reinterpret_cast<void*>(pExp->ExceptionRecord->ExceptionInformation[1]));
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_ILLOPC;
        static_protection_exception = true; // Windows static guest red-zone protection
        handled = signals->DispatchIllegalInstruction(pExp);
        break;
    case EXCEPTION_PRIV_INSTRUCTION: // Windows static guest red-zone protection
        if (use_static_windows_guest_red_zone_protection) {
            static_protection_exception = true;
            handled = signals->DispatchIllegalInstruction(pExp);
        }
        break;
    case EXCEPTION_IN_PAGE_ERROR:
        guest_info._si_signo = POSIX_SIGBUS;
        guest_info._si_code = POSIX_BUS_ADRALN;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTDIV;
        break;
    case EXCEPTION_INT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_INTOVF;
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTDIV;
        break;
    case EXCEPTION_FLT_INVALID_OPERATION:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTINV;
        break;
    case EXCEPTION_FLT_OVERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTOVF;
        break;
    case EXCEPTION_FLT_UNDERFLOW:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTUND;
        break;
    case EXCEPTION_FLT_DENORMAL_OPERAND:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTSUB; // i am not sure about this one
        break;
    case EXCEPTION_FLT_INEXACT_RESULT:
        guest_info._si_signo = POSIX_SIGFPE;
        guest_info._si_code = POSIX_FPE_FLTRES;
        break;
    case EXCEPTION_FLT_STACK_CHECK:
        guest_info._si_signo = POSIX_SIGILL;
        guest_info._si_code = POSIX_ILL_BADSTK; // i am not sure about this one either
        break;
    case EXCEPTION_BREAKPOINT:
    case EXCEPTION_SINGLE_STEP:
        guest_info._si_signo = POSIX_SIGTRAP;
        guest_info._si_code = POSIX_TRAP_BRKPT;
        break;
    case DBG_PRINTEXCEPTION_C:
    case DBG_PRINTEXCEPTION_WIDE_C:
        // Used by OutputDebugString functions.
        return EXCEPTION_CONTINUE_EXECUTION;
    case MS_VC_EXCEPTION:
        LOG_DEBUG(Debug, "Pass MS_VC_EXCEPTION at {} to handler", address);
        return EXCEPTION_EXECUTE_HANDLER;
    default:
        break;
    }

    if (handled) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (guest_info._si_signo != 0) {
        if (code == EXCEPTION_ACCESS_VIOLATION && g_curthread) {
            // D1: the real data address and registers, before the guest handler runs
            LogGuestFault(*pExp->ExceptionRecord, guest_context);
        }
        if (g_curthread &&
            g_curthread->DispatchSignal(guest_info._si_signo, &guest_info, &guest_context)) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    const bool report_unhandled =
        use_static_windows_guest_red_zone_protection ? static_protection_exception : true;
    if (report_unhandled) {
        // D1: a ud2 that no guest handler takes is a title ending itself (Destiny's fatal-error
        // path removes its SIGILL handler, then executes ud2); on the console the process ends.
        const bool guest_ud2 = g_curthread != nullptr && code == EXCEPTION_ILLEGAL_INSTRUCTION &&
                               address != nullptr && std::memcmp(address, "\x0F\x0B", 2) == 0;
        D1PlayTrace::NoteCrash(static_cast<std::uint32_t>(code), address); // D1
        D1WriteCrashFile(code, address, pExp, guest_context);
        if (g_curthread == nullptr && (code == 0xC0000374 /* STATUS_HEAP_CORRUPTION */ ||
                                       code == EXCEPTION_ACCESS_VIOLATION)) {
            // D1: a host-thread fault may hold the heap lock; Shutdown() would deadlock on it.
            TerminateProcess(GetCurrentProcess(), code);
        }
        LOG_CRITICAL(Debug, "Unhandled Exception code {:#x} at {}{}", code, address,
                     guest_ud2 ? " (the guest's own fatal-error ud2: it ended itself)" : "");
        Common::Singleton<Core::Emulator>::Instance()->Shutdown();
        if (g_curthread != nullptr && D1CleanExit()) {
            // D1: end the process here with the exception code, as Windows would, without handing
            // the exception on to Windows error reporting (its dialog and dump).
            TerminateProcess(GetCurrentProcess(), code);
        }
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

#else

static std::string DisassembleInstruction(void* code_address) {
    char buffer[256] = "<unable to decode>";

#ifdef ARCH_X86_64
    ZydisDecodedInstruction instruction;
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
    const auto status =
        Common::Decoder::Instance()->decodeInstruction(instruction, operands, code_address);
    if (ZYAN_SUCCESS(status)) {
        ZydisFormatter formatter;
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        ZydisFormatterFormatInstruction(&formatter, &instruction, operands,
                                        instruction.operand_count_visible, buffer, sizeof(buffer),
                                        reinterpret_cast<u64>(code_address), ZYAN_NULL);
    }
#endif

    return buffer;
}

static s32 NativeSiCodeToGuest(s32 sig, s32 code) {
    using namespace Libraries::Kernel;
    switch (sig) {
    case SIGUSR1:
        return POSIX_SI_LWP;
    case SIGSEGV:
        switch (code) {
        case SEGV_MAPERR:
            return POSIX_SEGV_MAPERR;
        case SEGV_ACCERR:
            return POSIX_SEGV_ACCERR;
        }
    case SIGBUS:
        switch (code) {
        case BUS_ADRALN:
            return POSIX_BUS_ADRALN;
        case BUS_ADRERR:
            return POSIX_BUS_ADRERR;
        case BUS_OBJERR:
            return POSIX_BUS_OBJERR;
        }
    case SIGILL:
        switch (code) {
        case ILL_ILLOPC:
            return POSIX_ILL_ILLOPC;
        case ILL_ILLOPN:
            return POSIX_ILL_ILLOPN;
        case ILL_ILLADR:
            return POSIX_ILL_ILLADR;
        case ILL_ILLTRP:
            return POSIX_ILL_ILLTRP;
        case ILL_PRVOPC:
            return POSIX_ILL_PRVOPC;
        case ILL_PRVREG:
            return POSIX_ILL_PRVREG;
        case ILL_COPROC:
            return POSIX_ILL_COPROC;
        case ILL_BADSTK:
            return POSIX_ILL_BADSTK;
        }
    case SIGFPE:
        switch (code) {
        case FPE_INTOVF:
            return POSIX_FPE_INTOVF;
        case FPE_INTDIV:
            return POSIX_FPE_INTDIV;
        case FPE_FLTDIV:
            return POSIX_FPE_FLTDIV;
        case FPE_FLTOVF:
            return POSIX_FPE_FLTOVF;
        case FPE_FLTUND:
            return POSIX_FPE_FLTUND;
        case FPE_FLTRES:
            return POSIX_FPE_FLTRES;
        case FPE_FLTINV:
            return POSIX_FPE_FLTINV;
        case FPE_FLTSUB:
            return POSIX_FPE_FLTSUB;
        }
    case SIGTRAP:
        switch (code) {
        case TRAP_BRKPT:
            return POSIX_TRAP_BRKPT;
        case TRAP_TRACE:
            return POSIX_TRAP_TRACE;
#ifdef __FreeBSD__
        case TRAP_DTRACE:
            return POSIX_TRAP_DTRACE;
#endif
        }

    default:
        return POSIX_SI_NOINFO;
    }
}

void SignalHandler(int sig, siginfo_t* info, void* raw_context) {
    using namespace Libraries::Kernel;
    auto* thread = g_curthread;
    const auto* signals = Signals::Instance();

    auto* code_address = Common::GetRip(raw_context);

    Ucontext context{info, reinterpret_cast<ucontext_t*>(raw_context)};
    Siginfo guest_info{};
    if (info) {
        guest_info = *reinterpret_cast<Siginfo*>(info);
        guest_info._si_signo = sig == SIGUSR1 ? 0 : NativeToOrbisSignal(info->si_signo);
        guest_info._si_errno = NativeToPosixErrno(info->si_errno);
        guest_info._si_code = NativeSiCodeToGuest(sig, info->si_code);
        guest_info._si_addr = (void*)context.uc_mcontext.mc_rip;
    }
    Siginfo* info_p = info ? &guest_info : nullptr;
    Ucontext* context_p = raw_context ? &context : nullptr;

    switch (sig) {
    case SIGSEGV:
    case SIGBUS: {
        const bool is_write = Common::IsWriteError(raw_context);
        const bool is_exec = Common::IsExecuteError(raw_context);
        if (!signals->DispatchAccessViolation(raw_context, info->si_addr)) {
            if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
                return;
            }
            UNREACHABLE_MSG("Unhandled access violation at code address {}: {} address {}",
                            fmt::ptr(code_address),
                            is_write  ? "Write to"
                            : is_exec ? "Executed from"
                                      : "Read from",
                            fmt::ptr(info->si_addr));
        }
        break;
    }
    case SIGILL:
        if (signals->DispatchIllegalInstruction(raw_context)) {
            return;
        }
    case SIGFPE:
    case SIGTRAP:
    case SIGABRT:
    case SIGSYS: {
        if (thread && thread->DispatchSignal(NativeToOrbisSignal(sig), info_p, context_p)) {
            return;
        }

        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
    case SIGSLEEP: {
        if (thread) {
            thread->SuspendedContext() = context.uc_mcontext;
            thread->IsSuspendedInSignal() = true;
        }
        // Sleep thread until signal is received again
        sigset_t sigset;
        sigemptyset(&sigset);
        sigaddset(&sigset, SIGSLEEP);
        sigwait(&sigset, &sig);
        if (thread) {
            thread->IsSuspendedInSignal() = false;
        }
        break;
    }
    case SIGUSR1:
        if (thread) {
            thread->DispatchPendingSignals(info_p, context_p);
        }
        break;
    default:
        UNREACHABLE_MSG("Unhandled signal {} at code address {}", sig, fmt::ptr(code_address));
    }
}

#endif

SignalDispatch::SignalDispatch() {
#if defined(_WIN32)
    ASSERT_MSG(handle = AddVectoredExceptionHandler(0, SignalHandler),
               "Failed to register exception handler.");
#else
    struct sigaction action{};
    action.sa_sigaction = SignalHandler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);

    ASSERT_MSG(
        sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
            sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGABRT, &action, nullptr) == 0 &&
            sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
            sigaction(SIGUSR1, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
            sigaction(SIGSLEEP, &action, nullptr) == 0,
        "Failed to register signal handlers.");
#endif
}

void SignalDispatch::RemoveHandlers() {
    // asserting here would get into an infinite loop until too
    // many nested exceptions makes the OS kill the process
#if defined(_WIN32)
    if (!(RemoveVectoredExceptionHandler(handle))) {
        LOG_CRITICAL(Core, "Failed to remove exception handler.");
        std::quick_exit(1);
    }
#else
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    action.sa_flags = 0;
    sigemptyset(&action.sa_mask);

    if (!(sigaction(SIGSEGV, &action, nullptr) == 0 && sigaction(SIGBUS, &action, nullptr) == 0 &&
          sigaction(SIGILL, &action, nullptr) == 0 && sigaction(SIGFPE, &action, nullptr) == 0 &&
          sigaction(SIGTRAP, &action, nullptr) == 0 && sigaction(SIGSYS, &action, nullptr) == 0 &&
          sigaction(SIGUSR1, &action, nullptr) == 0 && sigaction(SIGABRT, &action, nullptr) == 0 &&
          sigaction(SIGSLEEP, &action, nullptr) == 0)) {
        LOG_CRITICAL(Core, "Failed to remove signal handlers.");
        std::quick_exit(1);
    }
#endif
}

SignalDispatch::~SignalDispatch() {
    RemoveHandlers();
}

bool SignalDispatch::DispatchAccessViolation(void* context, void* fault_address) const {
    for (const auto& [handler, _] : access_violation_handlers) {
        if (handler(context, fault_address)) {
            return true;
        }
    }
    return false;
}

bool SignalDispatch::DispatchIllegalInstruction(void* context) const {
    for (const auto& [handler, _] : illegal_instruction_handlers) {
        if (handler(context)) {
            return true;
        }
    }
    return false;
}

} // namespace Core
