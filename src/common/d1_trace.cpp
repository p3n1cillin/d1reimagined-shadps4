// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/d1_trace.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace D1Trace {
namespace {

struct Event {
    std::uint64_t ns;
    const char* name;
    std::uint64_t arg;
    char phase;
};

struct Buffer {
    std::uint32_t tid{};
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    std::vector<Event> events;
};

std::mutex g_buffers_mutex;
std::vector<Buffer*> g_buffers;

Buffer* ThisThread() {
    thread_local Buffer* buf = [] {
        auto* b = new Buffer{}; // kept for the process's life (threads come and go)
#ifdef _WIN32
        b->tid = GetCurrentThreadId();
#endif
        b->events.reserve(1 << 16);
        std::scoped_lock lock{g_buffers_mutex};
        g_buffers.push_back(b);
        return b;
    }();
    return buf;
}

std::uint64_t NowNs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

std::string ThreadName(std::uint32_t tid) {
    std::string name;
#ifdef _WIN32
    if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid)) {
        PWSTR desc = nullptr;
        if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) {
            for (const wchar_t* p = desc; *p; ++p) {
                const wchar_t c = *p;
                name.push_back(c < 128 && c != '"' && c != '\\' ? static_cast<char>(c) : '?');
            }
            LocalFree(desc);
        }
        CloseHandle(h);
    }
#endif
    if (name.empty()) {
        name = "tid " + std::to_string(tid);
    }
    return name;
}

void Dump(int index) {
    char path[64];
    std::snprintf(path, sizeof(path), "d1_frame_trace_%d.json", index % 6);
    FILE* out = std::fopen(path, "w");
    std::scoped_lock lock{g_buffers_mutex};
    if (out) {
        std::fputs("{\"traceEvents\":[\n", out);
    }
    bool first = true;
    for (Buffer* b : g_buffers) {
        while (b->lock.test_and_set(std::memory_order_acquire)) {
        }
        if (out && !b->events.empty()) {
            std::fprintf(out,
                         "%s{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":%u,"
                         "\"args\":{\"name\":\"%s\"}}",
                         first ? "" : ",\n", b->tid, ThreadName(b->tid).c_str());
            first = false;
            for (const Event& e : b->events) {
                std::fprintf(
                    out, ",\n{\"name\":\"%s\",\"ph\":\"%c\",\"ts\":%.3f,\"pid\":1,\"tid\":%u%s",
                    e.name, e.phase, e.ns / 1000.0, b->tid, e.phase == 'i' ? ",\"s\":\"t\"" : "");
                if (e.arg) {
                    std::fprintf(out, ",\"args\":{\"a\":%llu}",
                                 static_cast<unsigned long long>(e.arg));
                }
                std::fputc('}', out);
            }
        }
        b->events.clear();
        b->lock.clear(std::memory_order_release);
    }
    if (out) {
        std::fputs("\n]}\n", out);
        std::fclose(out);
    }
}

void Run() {
    int index = 0;
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(9));
        detail::g_active.store(true, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        detail::g_active.store(false, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Dump(index++);
    }
}

} // namespace

namespace detail {
void Record(const char* name, std::uint64_t arg, char phase) {
    Buffer* b = ThisThread();
    while (b->lock.test_and_set(std::memory_order_acquire)) {
    }
    b->events.push_back({NowNs(), name, arg, phase});
    b->lock.clear(std::memory_order_release);
}
} // namespace detail

void Start() {
    static const bool started = [] {
        const char* v = std::getenv("D1_FRAME_TRACE");
        if (!v || v[0] != '1') {
            return false;
        }
        std::thread(Run).detach();
        return true;
    }();
    (void)started;
}

} // namespace D1Trace
