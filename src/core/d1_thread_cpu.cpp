// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/d1_thread_cpu.h"

#ifdef _WIN32

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <windows.h>
// tlhelp32.h needs windows.h first; the blank line stops clang-format from re-sorting them.

#include <tlhelp32.h>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"

namespace Core::D1ThreadCpu {

namespace {

constexpr std::chrono::seconds Interval{5};
constexpr std::size_t TopThreads = 12;

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);

struct Sample {
    std::uint64_t cpu_100ns;
    std::string name;
};

std::uint64_t Ticks(const FILETIME& ft) {
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::string ThreadName(HANDLE thread, DWORD tid) {
    static const auto get_description =
        reinterpret_cast<GetThreadDescriptionFn>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    if (get_description) {
        PWSTR wide = nullptr;
        if (SUCCEEDED(get_description(thread, &wide)) && wide) {
            std::string name;
            const int size =
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
            if (size > 1) {
                name.resize(static_cast<std::size_t>(size - 1));
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, name.data(), size, nullptr, nullptr);
            }
            LocalFree(wide);
            if (!name.empty()) {
                return name;
            }
        }
    }
    return "tid" + std::to_string(tid);
}

std::unordered_map<DWORD, Sample> Snapshot() {
    std::unordered_map<DWORD, Sample> samples;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return samples;
    }
    const DWORD pid = GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid) {
            continue;
        }
        const HANDLE thread =
            OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        FILETIME created, exited, kernel, user;
        if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
            samples[entry.th32ThreadID] = {Ticks(kernel) + Ticks(user),
                                           ThreadName(thread, entry.th32ThreadID)};
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    return samples;
}

} // namespace

void MaybeLog() {
    if (!Vulkan::D1DrawPerf::StatsEnabled()) {
        return;
    }
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last_time{};
    static std::unordered_map<DWORD, Sample> last;
    const auto now = Clock::now();
    if (last_time != Clock::time_point{} && now - last_time < Interval) {
        return;
    }
    auto current = Snapshot();
    if (last_time != Clock::time_point{}) {
        const double window_100ns = std::chrono::duration<double>(now - last_time).count() * 1e7;
        std::vector<std::pair<double, std::string>> busy;
        double total = 0.0;
        for (const auto& [tid, sample] : current) {
            const auto it = last.find(tid);
            const std::uint64_t before = it != last.end() ? it->second.cpu_100ns : 0;
            const double pct =
                static_cast<double>(sample.cpu_100ns - std::min(before, sample.cpu_100ns)) * 100.0 /
                window_100ns;
            total += pct;
            busy.emplace_back(pct, sample.name + "/" + std::to_string(tid));
        }
        std::sort(busy.begin(), busy.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string line;
        for (std::size_t i = 0; i < busy.size() && i < TopThreads; ++i) {
            line += fmt::format(" {} {:.0f}%", busy[i].second, busy[i].first);
        }
        LOG_INFO(Lib_VideoOut, "D1 threads (100% = one core, {} threads, {:.0f}% in all):{}",
                 current.size(), total, line);
    }
    last = std::move(current);
    last_time = now;
}

} // namespace Core::D1ThreadCpu

#else

namespace Core::D1ThreadCpu {

void MaybeLog() {}

} // namespace Core::D1ThreadCpu

#endif
