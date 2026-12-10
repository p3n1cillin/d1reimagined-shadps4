// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <string>
#include <thread>
#include <vector>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/d1_thread_cpu.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#ifdef _WIN32
#include <cstdio>
#include <unordered_map>
#include <windows.h>
#endif

namespace Vulkan::D1DrawPerf {

#ifdef _WIN32
// D1_GPU_PROFILE=1: samples the calling thread's call stack ~1000 times a second and writes the
// functions it was in, leaf and inclusive, as offsets into the executable (match them against the
// linker map) to %APPDATA%/shadPS4/log/d1_gpu_profile.txt every 10 s, cumulative.
void StartThreadProfiler(const char* name) {
    static const bool on = Detail::EnvIs("D1_GPU_PROFILE", '1', false);
    if (!on) {
        return;
    }
    HANDLE target =
        OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                   GetCurrentThreadId());
    if (!target) {
        return;
    }
    std::string label = name;
    std::thread([target, label] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        const auto image = reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr));
        std::unordered_map<std::uint64_t, std::uint64_t> leaf, inclusive, external;
        // Samples in other modules (driver, system, C runtime) go to their first caller in ours.
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
        const std::uint64_t image_end = image + nt->OptionalHeader.SizeOfImage;
        std::uint64_t samples = 0;
        auto last_dump = std::chrono::steady_clock::now();
        constexpr int MaxFrames = 24;
        while (true) {
            Sleep(1);
            std::uint64_t frames[MaxFrames];
            int n = 0;
            if (SuspendThread(target) == static_cast<DWORD>(-1)) {
                return;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(target, &ctx)) {
                // Walk with the unwind tables while the thread is stopped (its stack may change).
                while (n < MaxFrames && ctx.Rip) {
                    DWORD64 base = 0;
                    auto* fn = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
                    frames[n++] = fn ? base + fn->BeginAddress : ctx.Rip;
                    if (!fn) {
                        break; // leaf without unwind data (or foreign code): stop here
                    }
                    void* handler_data = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &handler_data,
                                     &establisher, nullptr);
                }
            }
            ResumeThread(target);
            if (n == 0) {
                continue;
            }
            ++samples;
            ++leaf[frames[0] - image];
            if (frames[0] < image || frames[0] >= image_end) {
                for (int i = 1; i < n; ++i) {
                    if (frames[i] >= image && frames[i] < image_end) {
                        ++external[frames[i] - image];
                        break;
                    }
                }
            }
            for (int i = 0; i < n; ++i) {
                bool seen = false;
                for (int j = 0; j < i; ++j) {
                    seen |= frames[j] == frames[i];
                }
                if (!seen) {
                    ++inclusive[frames[i] - image];
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_dump < std::chrono::seconds(10)) {
                continue;
            }
            last_dump = now;
            const char* appdata = std::getenv("APPDATA");
            if (!appdata) {
                continue;
            }
            const std::string path =
                std::string{appdata} + "/shadPS4/log/d1_profile_" + label + ".txt";
            if (FILE* f = std::fopen(path.c_str(), "w")) {
                std::fprintf(f, "samples %llu\n", static_cast<unsigned long long>(samples));
                for (const auto* table : {&leaf, &inclusive, &external}) {
                    std::fprintf(f, table == &leaf        ? "leaf\n"
                                    : table == &inclusive ? "inclusive\n"
                                                          : "external\n");
                    std::vector<std::pair<std::uint64_t, std::uint64_t>> rows(table->begin(),
                                                                              table->end());
                    std::sort(rows.begin(), rows.end(),
                              [](const auto& a, const auto& b) { return a.second > b.second; });
                    for (std::size_t i = 0; i < rows.size() && i < 120; ++i) {
                        std::fprintf(f, "%llu %llx\n",
                                     static_cast<unsigned long long>(rows[i].second),
                                     static_cast<unsigned long long>(rows[i].first));
                    }
                }
                std::fclose(f);
            }
        }
    }).detach();
}
#else
void StartThreadProfiler(const char*) {}
#endif

Window& Stats() {
    static Window window;
    return window;
}

static void Reset(Window& w) {
    for (auto& c : w.calls) {
        c.store(0, std::memory_order_relaxed);
    }
    for (auto& p : w.phase_ns) {
        p.store(0, std::memory_order_relaxed);
    }
    w.total_ns.store(0, std::memory_order_relaxed);
    w.max_ns.store(0, std::memory_order_relaxed);
    for (auto& c : w.counters) {
        c.store(0, std::memory_order_relaxed);
    }
    for (auto& t : w.step_ticks) {
        t.store(0, std::memory_order_relaxed);
    }
}

/// D1_DRAW_STATS=2: the time per call of each step, and what a draw binds.
void LogSlowCall(std::uint64_t total_ns, const std::uint64_t* step_ticks, std::size_t count) {
    Stats().Add(Counter::SlowCalls);
    static std::atomic<std::int64_t> window{0};
    static std::atomic<std::uint32_t> logged{0};
    const std::int64_t second = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
    if (window.exchange(second) != second) {
        logged = 0;
    }
    if (logged++ >= 4) {
        return;
    }
    // Steps in ticks; their share of the call's ticks gives each one's time.
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < count; ++i) {
        sum += step_ticks[i];
    }
    std::string steps;
    for (std::size_t i = 0; i < count && sum; ++i) {
        const double us = static_cast<double>(total_ns) / 1000.0 *
                          static_cast<double>(step_ticks[i]) / static_cast<double>(sum);
        if (us >= 100.0) {
            steps += fmt::format("{}{} {:.0f}", steps.empty() ? "" : ", ", StepNames[i], us);
        }
    }
    LOG_INFO(Lib_VideoOut, "D1 slow draw: {:.1f} ms ({})", static_cast<double>(total_ns) / 1e6,
             steps);
}

static void LogSteps(const Window& w, std::uint64_t ticks, double seconds, std::uint64_t calls) {
    if (calls == 0 || ticks == 0) {
        return;
    }
    const double ns_per_tick = seconds * 1e9 / static_cast<double>(ticks);
    std::string steps;
    for (std::size_t i = 0; i < StepNames.size(); ++i) {
        const double us = static_cast<double>(w.step_ticks[i].load(std::memory_order_relaxed)) *
                          ns_per_tick / 1000.0 / static_cast<double>(calls);
        steps += fmt::format("{}{} {:.2f}", i ? ", " : "", StepNames[i], us);
    }
    const double per_call = 1.0 / static_cast<double>(calls);
    LOG_INFO(Lib_VideoOut,
             "D1 draw steps (us a call): {}; a call binds {:.1f} buffers ({:.0f} bytes), {:.1f} "
             "textures, {:.1f} samplers; texture memo {:.0f}% of {:.1f}, target memo {:.0f}% of "
             "{:.1f}; recorder waits {:.0f}/s; GPU thread idle {:.0f}%, submitting {:.0f}%; "
             "{:.0f} calls over 2 ms",
             steps, w.Get(Counter::BuffersBound) * per_call,
             w.Get(Counter::BufferBytesBound) * per_call, w.Get(Counter::TexturesBound) * per_call,
             w.Get(Counter::SamplersBound) * per_call,
             Share(w.Get(Counter::TexMemoHits), w.Get(Counter::TexMemoLookups)) * 100,
             w.Get(Counter::TexMemoLookups) * per_call,
             Share(w.Get(Counter::TargetMemoHits), w.Get(Counter::TargetMemoLookups)) * 100,
             w.Get(Counter::TargetMemoLookups) * per_call,
             static_cast<double>(w.Get(Counter::RecorderWaits)) / seconds,
             static_cast<double>(w.Get(Counter::GpuIdleNs)) / (seconds * 1e7),
             static_cast<double>(w.Get(Counter::SubmitNs)) / (seconds * 1e7),
             static_cast<double>(w.Get(Counter::SlowCalls)));
}

static std::uint64_t Take(std::atomic<std::uint64_t>& counter) {
    return counter.exchange(0, std::memory_order_relaxed);
}

template <std::size_t N>
static std::array<std::uint64_t, N> TakeAll(Atomics<N>& counters) {
    std::array<std::uint64_t, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        out[i] = Take(counters[i]);
    }
    return out;
}

static std::uint64_t Sum(const auto& values) {
    std::uint64_t total = 0;
    for (const auto v : values) {
        total += v;
    }
    return total;
}

// Logs and restarts the decomposition counters: the "D1 frame split", "D1 draw phases" and
// "D1 guest faults" lines.
static void LogDecomposition(double wall_ns) {
    auto& d = Split();
    const double wall = wall_ns > 0 ? wall_ns : 1.0;
    const double per_s = 1e9 / wall;
    const auto pct = [wall](std::uint64_t ns) { return static_cast<double>(ns) * 100.0 / wall; };
    const auto mean_us = [](std::uint64_t ns, std::uint64_t n) {
        return n ? static_cast<double>(ns) / 1000.0 / static_cast<double>(n) : 0.0;
    };

    const std::uint64_t idle = Take(d.idle_ns);
    const std::uint64_t wakes = Take(d.wakes);
    const std::uint64_t depth_sum = Take(d.depth_sum);
    const std::uint64_t resumed = Take(d.resumed_ns);
    Take(d.resumes);
    const std::uint64_t cat_in_resume = Take(d.cat_in_resume_ns);
    const auto cat = TakeAll(d.cat_ns);
    const auto cat_n = TakeAll(d.cat_n);
    const auto wait = TakeAll(d.wait_ns);
    TakeAll(d.wait_n);
    const auto lock_wait = TakeAll(d.lock_wait_ns);
    const auto lock_hold = TakeAll(d.lock_hold_ns);
    const auto lock_n = TakeAll(d.lock_n);
    const auto sub = TakeAll(d.sub_ns);
    const std::uint64_t sub_draws = Take(d.sub_draws);
    const std::uint64_t fault_n = Take(d.fault_n);
    const std::uint64_t fault_ns = Take(d.fault_ns);
    const std::uint64_t fault_buffer = Take(d.fault_buffer_ns);
    const std::uint64_t fault_texture = Take(d.fault_texture_ns);

    const auto c = [&](SplitCat k) { return cat[static_cast<std::size_t>(k)]; };
    const auto w = [&](WaitKind k) { return wait[static_cast<std::size_t>(k)]; };
    const std::uint64_t cat_total = Sum(cat);
    const std::uint64_t cat_outside = cat_total > cat_in_resume ? cat_total - cat_in_resume : 0;
    const std::uint64_t volabel = c(SplitCat::VoLabel);
    const std::uint64_t guest_wait = Sum(wait) + volabel;
    const std::uint64_t other = resumed > cat_in_resume ? resumed - cat_in_resume : 0;
    const std::uint64_t accounted = idle + Sum(wait) + resumed + cat_outside;
    const std::uint64_t loop = wall_ns > static_cast<double>(accounted)
                                   ? static_cast<std::uint64_t>(wall_ns) - accounted
                                   : 0;
    constexpr auto S = static_cast<std::size_t>(LockSite::Submit);
    constexpr auto P = static_cast<std::size_t>(LockSite::Present);

    LOG_INFO(Lib_VideoOut,
             "D1 frame split: idle {:.1f}% (wakes {:.0f}/s, depth avg {:.1f}), guest-wait {:.1f}% "
             "[regmem {:.1f}, sema {:.1f}, rewind {:.1f}, cede {:.1f}, ceonce {:.1f}, volabel "
             "{:.1f}], draw {:.1f}%, submit {:.1f}% (lock wait {:.1f} us, hold {:.1f} us, "
             "{:.0f}/s), fence/onsubmit {:.1f}%, finish {:.1f}% ({:.0f}/s), other {:.1f}%, loop "
             "{:.1f}%; present lock: wait {:.1f} us, hold {:.1f} us, {:.0f}/s",
             pct(idle), wakes * per_s, wakes ? static_cast<double>(depth_sum) / wakes : 0.0,
             pct(guest_wait), pct(w(WaitKind::RegMem)), pct(w(WaitKind::Sema)),
             pct(w(WaitKind::Rewind)), pct(w(WaitKind::CeDe)), pct(w(WaitKind::CeOnce)),
             pct(volabel), pct(c(SplitCat::Draw)), pct(c(SplitCat::Submit)),
             mean_us(lock_wait[S], lock_n[S]), mean_us(lock_hold[S], lock_n[S]), lock_n[S] * per_s,
             pct(c(SplitCat::Fence) + c(SplitCat::OnSubmit)), pct(c(SplitCat::Finish)),
             cat_n[static_cast<std::size_t>(SplitCat::Finish)] * per_s, pct(other), pct(loop),
             mean_us(lock_wait[P], lock_n[P]), mean_us(lock_hold[P], lock_n[P]), lock_n[P] * per_s);

    const auto us = [&](Sub k) { return mean_us(sub[static_cast<std::size_t>(k)], sub_draws); };
    LOG_INFO(Lib_VideoOut,
             "D1 draw phases (us a draw, {:.0f} draws/s): resources {:.2f} [renderstate {:.2f}, "
             "buffers {:.2f}, textures {:.2f}, bindtextures {:.2f}], record {:.2f} "
             "[beginrendering {:.2f}, vertexbuffers {:.2f}, barriers {:.2f}, push {:.2f}, "
             "dynamicstate {:.2f}, draw {:.2f}]",
             sub_draws * per_s,
             us(Sub::RenderState) + us(Sub::Buffers) + us(Sub::Textures) + us(Sub::BindTextures),
             us(Sub::RenderState), us(Sub::Buffers), us(Sub::Textures), us(Sub::BindTextures),
             us(Sub::BeginRendering) + us(Sub::VertexBuffers) + us(Sub::Barriers) + us(Sub::Push) +
                 us(Sub::DynamicState) + us(Sub::Draw),
             us(Sub::BeginRendering), us(Sub::VertexBuffers), us(Sub::Barriers), us(Sub::Push),
             us(Sub::DynamicState), us(Sub::Draw));

    LOG_INFO(Lib_VideoOut,
             "D1 guest faults: {:.0f} InvalidateMemory calls/s, {:.0f} us/s total (buffer cache "
             "{:.0f}, texture cache incl. its lock wait {:.0f})",
             fault_n * per_s, fault_ns / 1000.0 * per_s, fault_buffer / 1000.0 * per_s,
             fault_texture / 1000.0 * per_s);
}

void MaybeLog() {
    static std::atomic<std::int64_t> window_start{0};
    static std::atomic<std::uint64_t> window_ticks{0};
    const std::int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    std::int64_t start = window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        if (window_start.compare_exchange_strong(start, now)) {
            window_ticks.store(Ticks(), std::memory_order_relaxed);
        }
        return;
    }
    if (now - start < 1'000'000'000 || !window_start.compare_exchange_strong(start, now)) {
        return;
    }
    const std::uint64_t ticks_now = Ticks();
    const std::uint64_t ticks = ticks_now - window_ticks.exchange(ticks_now);
    auto& w = Stats();
    const Summary s = Summarize(w, static_cast<double>(now - start) / 1e9);
    const double per_s = 1.0 / s.seconds;
    LOG_INFO(Lib_VideoOut,
             "D1 draw stats: {:.0f} draws/s ({:.0f} indirect), {:.0f} dispatches/s, {:.0f} "
             "submits/s, {:.0f} guest submits/s with {:.0f} command buffers/s; {:.2f} us a call "
             "(pipeline {:.2f}, resources {:.2f}, record {:.2f}), slowest {:.0f} us; GPU thread "
             "{:.0f}% in calls; skipped binds: pipeline {:.0f}%, vertex input {:.0f}%, vertex "
             "buffers {:.0f}%, index buffer {:.0f}%; pipeline memo {:.0f}%; guest wait spins "
             "{:.0f}/s ({:.0f} yields)",
             s.draws * per_s, s.indirect * per_s, s.dispatches * per_s,
             w.Get(Counter::Submits) * per_s, w.Get(Counter::GuestSubmits) * per_s,
             w.Get(Counter::GuestCommandBuffers) * per_s, s.us_per_call, s.us_phase[0],
             s.us_phase[1], s.us_phase[2], s.us_max, s.busy * 100, s.skipped_pipeline * 100,
             s.skipped_vertex_input * 100, s.skipped_vertex_buffers * 100,
             s.skipped_index_buffer * 100, s.memo_hits * 100, w.Get(Counter::WaitSpins) * per_s,
             w.Get(Counter::WaitYields) * per_s);
    if (StepStatsEnabled()) {
        LogSteps(w, ticks, s.seconds, s.draws + s.dispatches);
    }
    Reset(w);
    LogDecomposition(static_cast<double>(now - start));
    Core::D1ThreadCpu::MaybeLog();
}

} // namespace Vulkan::D1DrawPerf
