// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: D1_PROC_PROFILE=1 samples every thread of the process (the game's own threads included)
// about 1,000 times a second and writes, every 20 s, where each thread was: emulator code as
// image offsets (as D1_GPU_PROFILE, for the map file), guest code as absolute addresses (the
// eboot's load address is in the log), other modules by name and offset.

#include "video_core/renderer_vulkan/d1_proc_profile.h"

#ifdef _WIN32
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#include <windows.h>
// (after windows.h)
#include <tlhelp32.h>

namespace Vulkan::D1ProcProfile {
namespace {

struct ThreadData {
    HANDLE handle{};
    std::string name;
    std::uint64_t samples{};
    std::unordered_map<std::uint64_t, std::uint32_t> rips;
    /// Outside emulator code: {leaf, the first three emulator code addresses on the stack}
    std::map<std::array<std::uint64_t, 4>, std::uint32_t> stacks;
    bool alive{};
};

std::string ThreadName(HANDLE handle, DWORD tid) {
    PWSTR desc = nullptr;
    std::string name;
    if (SUCCEEDED(GetThreadDescription(handle, &desc)) && desc) {
        for (const wchar_t* p = desc; *p; ++p) {
            name.push_back(*p < 128 ? static_cast<char>(*p) : '?');
        }
        LocalFree(desc);
    }
    if (name.empty()) {
        name = "tid " + std::to_string(tid);
    }
    return name;
}

std::string Describe(std::uint64_t rip, std::uint64_t image, std::uint64_t image_end) {
    char buf[512];
    if (rip >= image && rip < image_end) {
        std::snprintf(buf, sizeof(buf), "emu+%llx", static_cast<unsigned long long>(rip - image));
        return buf;
    }
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(rip), &module) &&
        module) {
        char path[MAX_PATH]{};
        GetModuleFileNameA(module, path, MAX_PATH);
        const char* base = std::strrchr(path, '\\');
        std::snprintf(
            buf, sizeof(buf), "%s+%llx", base ? base + 1 : path,
            static_cast<unsigned long long>(rip - reinterpret_cast<std::uint64_t>(module)));
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "guest %llx", static_cast<unsigned long long>(rip));
    return buf;
}

void Run() {
    SetThreadDescription(GetCurrentThread(), L"shadPS4:D1ProcProfile");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    const auto image = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    const std::uint64_t image_end = image + nt->OptionalHeader.SizeOfImage;
    // Code addresses on a stack are taken to be return addresses (a scan, not an unwind: guest
    // code has no unwind data). Only .text, so constant tables do not count.
    std::uint64_t text = image, text_end = image_end;
    {
        const auto* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if (std::memcmp(sec->Name, ".text", 5) == 0) {
                text = image + sec->VirtualAddress;
                text_end = text + sec->Misc.VirtualSize;
            }
        }
    }
    static std::uint64_t stack_copy[2048]; // 16 KB, copied while the thread is suspended

    std::unordered_map<DWORD, ThreadData> threads;
    auto last_scan = std::chrono::steady_clock::time_point{};
    auto last_write = std::chrono::steady_clock::now();
    std::uint64_t ticks = 0;
    int file_index = 0;
    struct Sample {
        ThreadData* t;
        std::array<std::uint64_t, 4> key;
    };
    std::vector<Sample> batch;
    batch.reserve(512);

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_scan > std::chrono::seconds(1)) {
            last_scan = now;
            for (auto& [tid, t] : threads) {
                t.alive = false;
            }
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                THREADENTRY32 te{.dwSize = sizeof(te)};
                for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) {
                        continue;
                    }
                    auto& t = threads[te.th32ThreadID];
                    t.alive = true;
                    if (!t.handle) {
                        t.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                                  THREAD_QUERY_LIMITED_INFORMATION,
                                              FALSE, te.th32ThreadID);
                    }
                    if (t.handle) {
                        t.name = ThreadName(t.handle, te.th32ThreadID); // names change
                    }
                }
                CloseHandle(snap);
            }
        }

        // Sample: suspend, read RIP, resume - nothing that can take a lock in between.
        batch.clear();
        for (auto& [tid, t] : threads) {
            if (!t.alive || !t.handle) {
                continue;
            }
            if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            const BOOL got = GetThreadContext(t.handle, &ctx);
            std::size_t words = 0;
            if (got && !(ctx.Rip >= text && ctx.Rip < text_end)) {
                // VirtualQuery and memcpy take no user-mode locks the thread could hold.
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rsp), &mbi, sizeof(mbi)) &&
                    mbi.State == MEM_COMMIT) {
                    const std::uint64_t end =
                        reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
                    words = std::min<std::uint64_t>(sizeof(stack_copy), end - ctx.Rsp) / 8;
                    std::memcpy(stack_copy, reinterpret_cast<const void*>(ctx.Rsp), words * 8);
                }
            }
            ResumeThread(t.handle);
            if (!got) {
                continue;
            }
            std::array<std::uint64_t, 4> key{ctx.Rip, 0, 0, 0};
            for (std::size_t i = 0, n = 1; i < words && n < 4; ++i) {
                if (stack_copy[i] >= text && stack_copy[i] < text_end) {
                    key[n++] = stack_copy[i];
                }
            }
            batch.push_back({&t, key});
        }
        for (auto& [t, key] : batch) {
            ++t->samples;
            ++t->rips[key[0]];
            if (key[1]) {
                ++t->stacks[key];
            }
        }
        ++ticks;

        if (std::chrono::steady_clock::now() - last_write > std::chrono::seconds(20)) {
            last_write = std::chrono::steady_clock::now();
            char path[64];
            std::snprintf(path, sizeof(path), "d1_proc_profile_%d.txt", file_index++ % 4);
            if (FILE* out = std::fopen(path, "w")) {
                std::fprintf(out, "ticks %llu image %llx\n", static_cast<unsigned long long>(ticks),
                             static_cast<unsigned long long>(image));
                std::vector<ThreadData*> order;
                for (auto& [tid, t] : threads) {
                    if (t.samples) {
                        order.push_back(&t);
                    }
                }
                std::sort(order.begin(), order.end(),
                          [](auto* a, auto* b) { return a->samples > b->samples; });
                for (ThreadData* t : order) {
                    std::vector<std::pair<std::uint32_t, std::uint64_t>> top;
                    for (const auto& [rip, n] : t->rips) {
                        top.emplace_back(n, rip);
                    }
                    std::sort(top.begin(), top.end(), std::greater{});
                    std::fprintf(out, "== %s samples %llu\n", t->name.c_str(),
                                 static_cast<unsigned long long>(t->samples));
                    for (size_t i = 0; i < top.size() && i < 40; ++i) {
                        std::fprintf(out, "%u %s\n", top[i].first,
                                     Describe(top[i].second, image, image_end).c_str());
                    }
                    std::vector<std::pair<std::uint32_t, std::array<std::uint64_t, 4>>> stacks;
                    for (const auto& [key, n] : t->stacks) {
                        stacks.emplace_back(n, key);
                    }
                    std::sort(stacks.begin(), stacks.end(), std::greater{});
                    for (size_t i = 0; i < stacks.size() && i < 25; ++i) {
                        const auto& k = stacks[i].second;
                        std::fprintf(out, "stack %u %s", stacks[i].first,
                                     Describe(k[0], image, image_end).c_str());
                        for (int j = 1; j < 4 && k[j]; ++j) {
                            std::fprintf(out, " < emu+%llx",
                                         static_cast<unsigned long long>(k[j] - image));
                        }
                        std::fputc('\n', out);
                    }
                }
                std::fclose(out);
            }
            for (auto& [tid, t] : threads) {
                t.samples = 0;
                t.rips.clear();
                t.stacks.clear();
            }
            ticks = 0;
        }
        Sleep(1);
    }
}

} // namespace

void Start() {
    static const bool started = [] {
        const char* v = std::getenv("D1_PROC_PROFILE");
        if (!v || std::string_view{v} != "1") {
            return false;
        }
        std::thread(Run).detach();
        return true;
    }();
    (void)started;
}

} // namespace Vulkan::D1ProcProfile

#else

namespace Vulkan::D1ProcProfile {
void Start() {}
} // namespace Vulkan::D1ProcProfile

#endif
