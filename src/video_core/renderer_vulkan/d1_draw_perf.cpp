// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/d1_thread_cpu.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"

namespace Vulkan::D1DrawPerf {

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
    const std::int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    std::int64_t start = window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 1'000'000'000 || !window_start.compare_exchange_strong(start, now)) {
        return;
    }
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
    Reset(w);
    LogDecomposition(static_cast<double>(now - start));
    Core::D1ThreadCpu::MaybeLog();
}

} // namespace Vulkan::D1DrawPerf
