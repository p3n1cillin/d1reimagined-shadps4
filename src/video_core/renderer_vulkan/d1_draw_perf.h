// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: the draw path's CPU cost. Destiny records many small command buffers per view and render
// stage, with thousands of shader techniques a frame and each gear piece drawn about five times,
// and re-binds the same state at the start of each command buffer (Tatarchuk, GDC 2015). The GPU
// command processor turns every one of those draws into Vulkan commands on one thread, so a
// command that only repeats the current state is pure cost there.
//
// - D1_DRAW_FAST (default on, =0 restores upstream's path): a pipeline, vertex input, vertex
//   buffer or index buffer bind that repeats what the current command buffer already has is not
//   recorded again; the graphics pipeline lookup remembers the last key; the scheduler doesn't
//   query the GPU's timeline when nothing is waiting on it.
// - D1_DRAW_STATS=1: once a second, logs draws, dispatches, submits, guest command buffers, the
//   CPU time per draw in each phase, the share of the GPU thread spent in draws and how many binds
//   the filters skipped. D1_DRAW_STATS=2 also logs the time per draw of each step (render targets,
//   user data, buffers, texture lookup and binding, samplers, the render pass, vertex and index
//   buffers, barriers, descriptors, dynamic state, the draw, the reset) and how many buffers,
//   textures and samplers a draw binds.
//   It also logs "D1 frame split" (where the GPU command thread's wall time goes), "D1 draw
//   phases" (the resources and record phases split further), "D1 guest faults" (InvalidateMemory)
//   and, every 5 s, "D1 threads" (CPU use of each process thread).
// - D1_TEX_MEMO=1: the colour and depth target lookups remember what each guest descriptor
//   resolved to, until the texture cache adds or removes an image (GenerationMemo below).
// - D1_GPU_WAIT_YIELD=1 (default off): a guest wait that has spun 256 times without being
//   satisfied gives the rest of its time slice to other threads on each further spin.
//
// This header has no emulator dependencies, so tests/test_d1_draw_perf.cpp builds it alone.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <type_traits>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace Vulkan::D1DrawPerf {

namespace Detail {
inline bool EnvIs(const char* name, char value, bool fallback) {
    const char* v = std::getenv(name);
    return (v && v[0] != '\0') ? v[0] == value : fallback;
}
} // namespace Detail

/// D1_DRAW_FAST=0 turns the redundant-bind filters and the pipeline memo off.
inline bool FastEnabled() {
    static const bool on = !Detail::EnvIs("D1_DRAW_FAST", '0', false);
    return on;
}

/// D1_DRAW_STATS=1 (or 2) logs the draw path's cost once a second.
inline bool StatsEnabled() {
    static const bool on =
        Detail::EnvIs("D1_DRAW_STATS", '1', false) || Detail::EnvIs("D1_DRAW_STATS", '2', false);
    return on;
}

/// D1_DRAW_STATS=2 also times each step of a draw.
inline bool StepStatsEnabled() {
    static const bool on = Detail::EnvIs("D1_DRAW_STATS", '2', false);
    return on;
}

/// D1_TEX_MEMO=1 remembers render target lookups.
inline bool TexMemoEnabled() {
    static const bool on = Detail::EnvIs("D1_TEX_MEMO", '1', false);
    return on;
}

/// D1_GPU_WAIT_YIELD=1 yields the GPU thread's time slice in long guest waits.
inline bool WaitYieldEnabled() {
    static const bool on = Detail::EnvIs("D1_GPU_WAIT_YIELD", '1', false);
    return on;
}

/// The last value a command set on the current command buffer. Changed() says whether the command
/// has to be recorded, and remembers the new value when it does.
template <typename T>
class LastValue {
public:
    bool Changed(const T& value) {
        if (valid && last == value) {
            return false;
        }
        last = value;
        valid = true;
        return true;
    }

    void Invalidate() {
        valid = false;
    }

private:
    T last{};
    bool valid = false;
};

/// The same for a list of up to N elements (vertex bindings, attributes, buffers). A longer list is
/// always recorded and forgets the previous one.
template <typename T, std::size_t N>
class LastList {
public:
    bool Changed(std::span<const T> values) {
        if (valid && values.size() == count &&
            std::equal(values.begin(), values.end(), items.begin())) {
            return false;
        }
        if (values.size() > N) {
            valid = false;
            return true;
        }
        std::copy(values.begin(), values.end(), items.begin());
        count = values.size();
        valid = true;
        return true;
    }

    void Invalidate() {
        valid = false;
    }

private:
    std::array<T, N> items{};
    std::size_t count = 0;
    bool valid = false;
};

/// One vertex buffer binding as the rasterizer records it.
struct VertexBufferBind {
    std::uint64_t buffer;
    std::uint64_t offset;
    std::uint64_t size;
    std::uint64_t stride;
    bool operator==(const VertexBufferBind&) const = default;
};

/// The index buffer binding.
struct IndexBufferBind {
    std::uint64_t buffer;
    std::uint64_t offset;
    std::uint32_t type;
    std::uint32_t size = 0; // the bound range: bindIndexBuffer2 carries it
    bool operator==(const IndexBufferBind&) const = default;
};

/// Counters of one stats window. Written by the GPU thread (and submits from other threads),
/// read when the window is logged; relaxed atomics are enough for a log.
enum class Phase : std::uint32_t { Pipeline, Resources, Record, Count };
enum class Kind : std::uint32_t { Draw, DrawIndirect, Dispatch, Count };
enum class Counter : std::uint32_t {
    PipelineBinds,
    PipelineBindsSkipped,
    VertexInputs,
    VertexInputsSkipped,
    VertexBuffers,
    VertexBuffersSkipped,
    IndexBuffers,
    IndexBuffersSkipped,
    PipelineMemoHits,
    PipelineLookups,
    PendingRefreshSkipped,
    Submits,
    GuestSubmits,
    GuestCommandBuffers,
    WaitSpins,
    WaitYields,
    BuffersBound,
    BufferBytesBound,
    TexturesBound,
    SamplersBound,
    TexMemoLookups,
    TexMemoHits,
    TargetMemoLookups,
    TargetMemoHits,
    RecorderWaits, ///< D1_GPU_THREADS: direct recording had to wait for the recording thread
    GpuIdleNs,     ///< D1_DRAW_STATS=2: the command processor waiting for work (no submits)
    SubmitNs,  ///< D1_DRAW_STATS=2: queue submits on the command processor, recorder sync included
    SlowCalls, ///< D1_DRAW_STATS=2: calls over 2 ms
    Count,
};

/// The steps of a draw, timed with D1_DRAW_STATS=2. Each Mark() charges the time since the last
/// mark to its step.
enum class Step : std::uint32_t {
    Pipeline,       ///< pending ops, the draw filter, the pipeline lookup
    RenderTargets,  ///< PrepareRenderState: the colour and depth target lookups
    UserData,       ///< the compute shortcuts and MakeUserData
    Buffers,        ///< BindBuffers
    TextureLookup,  ///< BindTextures, first pass: T# to image (ImageDesc, FindImage)
    TextureBind,    ///< BindTextures, second pass: view lookup, upload check, layout transition
    Samplers,       ///< samplers
    BeginRendering, ///< attachments: views, metadata, transitions
    VertexBuffers,  ///< BindVertexBuffers
    IndexBuffer,    ///< BindIndexBuffer
    Barriers,       ///< FlushBarriers
    Descriptors,    ///< push constants and the descriptor set
    DynamicState,   ///< UpdateDynamicState
    BeginPass,      ///< scheduler.BeginRendering
    DrawCommand,    ///< pipeline bind and the draw itself
    Reset,          ///< ResetBindings
    Count,
};

inline constexpr std::array<const char*, static_cast<std::size_t>(Step::Count)> StepNames{
    "pipeline", "targets",         "user data", "buffers", "tex lookup", "tex bind",
    "samplers", "begin rendering", "vertex",    "index",   "barriers",   "descriptors",
    "dynamic",  "begin pass",      "draw",      "reset",
};

struct Window {
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Kind::Count)> calls{};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Phase::Count)> phase_ns{};
    std::atomic<std::uint64_t> total_ns{};
    std::atomic<std::uint64_t> max_ns{};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Counter::Count)> counters{};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Step::Count)> step_ticks{};

    void Add(Counter c, std::uint64_t n = 1) {
        counters[static_cast<std::size_t>(c)].fetch_add(n, std::memory_order_relaxed);
    }

    void AddCall(Kind kind, const std::array<std::uint64_t, 3>& phases, std::uint64_t total) {
        calls[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
        for (std::size_t i = 0; i < phases.size(); ++i) {
            phase_ns[i].fetch_add(phases[i], std::memory_order_relaxed);
        }
        total_ns.fetch_add(total, std::memory_order_relaxed);
        std::uint64_t prev = max_ns.load(std::memory_order_relaxed);
        while (total > prev && !max_ns.compare_exchange_weak(prev, total)) {
        }
    }

    std::uint64_t Get(Counter c) const {
        return counters[static_cast<std::size_t>(c)].load(std::memory_order_relaxed);
    }
};

/// What a window says, per second and per draw.
struct Summary {
    double seconds = 0;
    std::uint64_t draws = 0;    ///< direct and indirect draws
    std::uint64_t indirect = 0; ///< of which indirect
    std::uint64_t dispatches = 0;
    double us_per_call = 0;           ///< CPU time of a draw or dispatch, all phases
    std::array<double, 3> us_phase{}; ///< per call, in pipeline lookup, resources, recording
    double us_max = 0;                ///< the slowest call
    double busy = 0;                  ///< share of the window's wall time spent in calls
    double skipped_pipeline = 0;      ///< share of pipeline binds the filter skipped
    double skipped_vertex_input = 0;
    double skipped_vertex_buffers = 0;
    double skipped_index_buffer = 0;
    double memo_hits = 0; ///< share of pipeline lookups the one-entry memo answered
};

inline double Share(std::uint64_t part, std::uint64_t whole) {
    return whole ? static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

inline Summary Summarize(const Window& w, double seconds) {
    Summary s{};
    s.seconds = seconds;
    s.draws = w.calls[0].load() + w.calls[1].load();
    s.indirect = w.calls[1].load();
    s.dispatches = w.calls[2].load();
    const std::uint64_t calls = s.draws + s.dispatches;
    const double total = static_cast<double>(w.total_ns.load());
    s.us_per_call = calls ? total / 1000.0 / static_cast<double>(calls) : 0.0;
    for (std::size_t i = 0; i < s.us_phase.size(); ++i) {
        s.us_phase[i] =
            calls ? static_cast<double>(w.phase_ns[i].load()) / 1000.0 / static_cast<double>(calls)
                  : 0.0;
    }
    s.us_max = static_cast<double>(w.max_ns.load()) / 1000.0;
    s.busy = seconds > 0 ? total / (seconds * 1e9) : 0.0;
    s.skipped_pipeline =
        Share(w.Get(Counter::PipelineBindsSkipped),
              w.Get(Counter::PipelineBinds) + w.Get(Counter::PipelineBindsSkipped));
    s.skipped_vertex_input =
        Share(w.Get(Counter::VertexInputsSkipped),
              w.Get(Counter::VertexInputs) + w.Get(Counter::VertexInputsSkipped));
    s.skipped_vertex_buffers =
        Share(w.Get(Counter::VertexBuffersSkipped),
              w.Get(Counter::VertexBuffers) + w.Get(Counter::VertexBuffersSkipped));
    s.skipped_index_buffer =
        Share(w.Get(Counter::IndexBuffersSkipped),
              w.Get(Counter::IndexBuffers) + w.Get(Counter::IndexBuffersSkipped));
    s.memo_hits = Share(w.Get(Counter::PipelineMemoHits), w.Get(Counter::PipelineLookups));
    return s;
}

/// Spins of one guest wait (WAIT_REG_MEM, a memory semaphore, a rewind, the CE/DE counters).
/// Spin() is called each time the wait is found unsatisfied, before the task yields.
class WaitSpin {
public:
    static constexpr std::uint32_t YieldAfter = 256;

    /// Returns true when the caller should give up its time slice now.
    bool Spin(bool yield_enabled) {
        ++spins;
        return yield_enabled && spins > YieldAfter;
    }

    std::uint32_t Spins() const {
        return spins;
    }

private:
    std::uint32_t spins = 0;
};

/// The process-wide window (d1_draw_perf.cpp).
Window& Stats();

/// D1_GPU_PROFILE=1: samples the calling thread's stacks into d1_profile_<name>.txt.
void StartThreadProfiler(const char* name);

/// D1_DRAW_STATS=2: logs the steps of a call that took over 2 ms (a visible hitch), at most a few
/// a second (d1_draw_perf.cpp).
void LogSlowCall(std::uint64_t total_ns, const std::uint64_t* step_ticks, std::size_t count);

/// Time stamp counter reads for the step timers (a few ns each, against ~20 ns for the steady
/// clock on Windows); MaybeLog converts ticks to time against the steady clock.
inline std::uint64_t Ticks() {
#if defined(_MSC_VER) || defined(__x86_64__)
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// The step timer of the draw in progress (draws run on the GPU command processor thread).
struct StepState {
    std::array<std::uint64_t, static_cast<std::size_t>(Step::Count)> ticks{};
    std::uint64_t last = 0;
};
inline thread_local StepState t_steps;
/// True on the GPU command processor thread (set by Liverpool::Process).
inline thread_local bool t_gpu_thread = false;

/// D1_DRAW_STATS=2: charges the time since the last mark to `step`.
inline void Mark(Step step) {
    if (StepStatsEnabled()) {
        const std::uint64_t now = Ticks();
        t_steps.ticks[static_cast<std::size_t>(step)] += now - t_steps.last;
        t_steps.last = now;
    }
}

/// The key of one texture or render target lookup: the guest descriptor's words and the
/// properties that shape the ImageDesc built from it. Equal keys build equal ImageDescs, so with
/// an unchanged texture cache they find the same image.
template <std::size_t Words>
struct MemoKey {
    std::array<std::uint64_t, Words> words{};
    std::uint32_t extra = 0;
    bool operator==(const MemoKey&) const = default;

    std::size_t Hash() const {
        std::uint64_t h = (extra + 1) * 0x9E3779B97F4A7C15ull;
        for (const std::uint64_t w : words) {
            h = (h ^ w) * 0xFF51AFD7ED558CCDull;
            h ^= h >> 32;
        }
        return static_cast<std::size_t>(h);
    }
};

/// Packs trivially copyable values (register copies, descriptors) into a key, in order.
template <std::size_t Words, typename... Ts>
MemoKey<Words> MakeKey(std::uint32_t extra, const Ts&... values) {
    static_assert((sizeof(Ts) + ... + 0) <= Words * 8, "the key is too small for its values");
    static_assert((std::is_trivially_copyable_v<Ts> && ...));
    MemoKey<Words> key{};
    key.extra = extra;
    auto* out = reinterpret_cast<unsigned char*>(key.words.data());
    ((std::memcpy(out, &values, sizeof(Ts)), out += sizeof(Ts)), ...);
    return key;
}

/// A direct-mapped memo of lookups, valid for one generation of the texture cache. The cache
/// bumps its generation whenever it registers or unregisters an image, so a remembered image id
/// names a live image, among the same candidates as when it was found.
template <typename Key, typename Value, std::size_t N>
class GenerationMemo {
    static_assert((N & (N - 1)) == 0, "N must be a power of two");

public:
    /// The remembered value for `key` in generation `gen`, or null.
    const Value* Find(const Key& key, std::uint64_t gen) const {
        const Entry& e = entries[key.Hash() & (N - 1)];
        return (e.valid && e.gen == gen && e.key == key) ? &e.value : nullptr;
    }

    void Store(const Key& key, std::uint64_t gen, const Value& value) {
        Entry& e = entries[key.Hash() & (N - 1)];
        e.key = key;
        e.gen = gen;
        e.value = value;
        e.valid = true;
    }

private:
    struct Entry {
        Key key{};
        std::uint64_t gen = 0;
        Value value{};
        bool valid = false;
    };
    std::array<Entry, N> entries{};
};

/// Logs and restarts the window once a second has passed. Cheap to call after every draw.
void MaybeLog();

inline void Count(Counter c, std::uint64_t n = 1) {
    if (StatsEnabled()) {
        Stats().Add(c, n);
    }
}

/// Where the GPU command thread's time goes. SplitScope regions are exclusive: a nested scope (a
/// submit inside a draw) pauses its parent. Resumes that only re-test a spinning guest wait are
/// timed apart from the rest.
enum class SplitCat : std::uint32_t { Draw, Submit, Fence, OnSubmit, Finish, VoLabel, Count };
enum class WaitKind : std::uint32_t { RegMem, Sema, Rewind, CeDe, CeOnce, Count };
enum class Sub : std::uint32_t {
    RenderState,
    Buffers,
    Textures,
    BindTextures,
    BeginRendering,
    VertexBuffers,
    Barriers,
    Push,
    DynamicState,
    Draw,
    Count,
};
enum class LockSite : std::uint32_t { Submit, Present, Count };

template <std::size_t N>
using Atomics = std::array<std::atomic<std::uint64_t>, N>;

struct Decompose {
    std::atomic<std::uint64_t> idle_ns{}, wakes{}, depth_sum{};
    std::atomic<std::uint64_t> resumed_ns{}, resumes{};
    std::atomic<std::uint64_t> cat_in_resume_ns{};
    Atomics<static_cast<std::size_t>(SplitCat::Count)> cat_ns{}, cat_n{};
    Atomics<static_cast<std::size_t>(WaitKind::Count)> wait_ns{}, wait_n{};
    Atomics<static_cast<std::size_t>(LockSite::Count)> lock_wait_ns{}, lock_hold_ns{}, lock_n{};
    Atomics<static_cast<std::size_t>(Sub::Count)> sub_ns{};
    std::atomic<std::uint64_t> sub_draws{};
    std::atomic<std::uint64_t> fault_n{}, fault_ns{}, fault_buffer_ns{}, fault_texture_ns{};
};

inline Decompose& Split() {
    static Decompose d;
    return d;
}

namespace Detail {
using Clock = std::chrono::steady_clock;

inline std::uint64_t Ns(Clock::duration d) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

constexpr int NoCat = -1;

struct SplitThread {
    bool gpu = false;
    bool in_resume = false;
    int pure_wait = -1;
    int cur = NoCat;
    Clock::time_point since{};
};
inline thread_local SplitThread tl_split;

struct SubThread {
    bool active = false;
    Clock::time_point last{};
    std::array<std::uint64_t, static_cast<std::size_t>(Sub::Count)> ns{};
};
inline thread_local SubThread tl_sub;

inline void Charge(int cat, std::uint64_t ns) {
    auto& d = Split();
    d.cat_ns[cat].fetch_add(ns, std::memory_order_relaxed);
    if (tl_split.in_resume) {
        d.cat_in_resume_ns.fetch_add(ns, std::memory_order_relaxed);
    }
}
} // namespace Detail

/// Marks the calling thread as the GPU command thread; scopes and resumes only count there.
inline void MarkGpuThread() {
    if (StatsEnabled()) {
        Detail::tl_split.gpu = true;
    }
}

/// Times a region of the GPU thread, exclusive of the scopes nested in it.
class SplitScope {
public:
    explicit SplitScope(SplitCat category_)
        : category{static_cast<int>(category_)}, active{StatsEnabled() && Detail::tl_split.gpu} {
        if (active) {
            auto& t = Detail::tl_split;
            const auto now = Detail::Clock::now();
            parent = t.cur;
            if (parent != Detail::NoCat) {
                Detail::Charge(parent, Detail::Ns(now - t.since));
            }
            t.cur = category;
            t.since = now;
        }
    }

    void End() {
        if (active) {
            active = false;
            auto& t = Detail::tl_split;
            const auto now = Detail::Clock::now();
            Detail::Charge(category, Detail::Ns(now - t.since));
            Split().cat_n[category].fetch_add(1, std::memory_order_relaxed);
            t.cur = parent;
            t.since = now;
        }
    }

    ~SplitScope() {
        End();
    }

    SplitScope(const SplitScope&) = delete;
    SplitScope& operator=(const SplitScope&) = delete;

private:
    int category;
    int parent = Detail::NoCat;
    bool active;
};

/// One resume of a queue's task by the command processor. A resume that only re-tested a guest
/// wait that was already spinning is charged to that wait; any other resume is "resumed" time.
class ResumeTimer {
public:
    ResumeTimer() : on{StatsEnabled() && Detail::tl_split.gpu} {
        if (on) {
            Detail::tl_split.in_resume = true;
            Detail::tl_split.pure_wait = -1;
            start = Detail::Clock::now();
        }
    }

    ~ResumeTimer() {
        if (on) {
            auto& t = Detail::tl_split;
            auto& d = Split();
            const std::uint64_t ns = Detail::Ns(Detail::Clock::now() - start);
            t.in_resume = false;
            if (t.pure_wait >= 0) {
                d.wait_ns[t.pure_wait].fetch_add(ns, std::memory_order_relaxed);
                d.wait_n[t.pure_wait].fetch_add(1, std::memory_order_relaxed);
            } else {
                d.resumed_ns.fetch_add(ns, std::memory_order_relaxed);
                d.resumes.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    ResumeTimer(const ResumeTimer&) = delete;
    ResumeTimer& operator=(const ResumeTimer&) = delete;

private:
    bool on;
    Detail::Clock::time_point start{};
};

/// A guest wait found its condition unsatisfied; spins is WaitSpin::Spins() after this spin. Past
/// the first, the resume that got here only re-tested the wait.
inline void NoteWait(WaitKind kind, std::uint32_t spins) {
    if (spins > 1 && StatsEnabled()) {
        Detail::tl_split.pure_wait = static_cast<int>(kind);
    }
}

/// The start of an idle wait on the GPU thread (a zero time_point when stats are off).
inline Detail::Clock::time_point IdleBegin() {
    return StatsEnabled() ? Detail::Clock::now() : Detail::Clock::time_point{};
}

/// The idle wait ended with depth submits and commands queued.
inline void IdleEnd(Detail::Clock::time_point begin, std::uint64_t depth) {
    if (StatsEnabled()) {
        auto& d = Split();
        d.idle_ns.fetch_add(Detail::Ns(Detail::Clock::now() - begin), std::memory_order_relaxed);
        d.wakes.fetch_add(1, std::memory_order_relaxed);
        d.depth_sum.fetch_add(depth, std::memory_order_relaxed);
        MaybeLog();
    }
}

/// Wait and hold time of a lock any thread takes. Construct before locking, call Locked() once
/// the lock is held; the destructor charges the hold time.
class LockTimer {
public:
    explicit LockTimer(LockSite site_) : site{static_cast<std::size_t>(site_)}, on{StatsEnabled()} {
        if (on) {
            start = acquired = Detail::Clock::now();
        }
    }

    void Locked() {
        if (on) {
            acquired = Detail::Clock::now();
            Split().lock_wait_ns[site].fetch_add(Detail::Ns(acquired - start),
                                                 std::memory_order_relaxed);
        }
    }

    ~LockTimer() {
        if (on) {
            auto& d = Split();
            d.lock_hold_ns[site].fetch_add(Detail::Ns(Detail::Clock::now() - acquired),
                                           std::memory_order_relaxed);
            d.lock_n[site].fetch_add(1, std::memory_order_relaxed);
        }
    }

    LockTimer(const LockTimer&) = delete;
    LockTimer& operator=(const LockTimer&) = delete;

private:
    std::size_t site;
    bool on;
    Detail::Clock::time_point start{}, acquired{};
};

/// Ends a sub-phase of the draw in progress on this thread: the time since the previous mark.
inline void SubMark(Sub sub) {
    auto& t = Detail::tl_sub;
    if (t.active) {
        const auto now = Detail::Clock::now();
        t.ns[static_cast<std::size_t>(sub)] += Detail::Ns(now - t.last);
        t.last = now;
    }
}

/// One InvalidateMemory call (a guest write fault or an unmap), on whichever thread makes it.
class FaultTimer {
public:
    FaultTimer() : on{StatsEnabled()} {
        if (on) {
            start = last = Detail::Clock::now();
        }
    }

    /// The buffer cache's part ends here; the rest is the texture cache's.
    void BufferDone() {
        if (on) {
            const auto now = Detail::Clock::now();
            buffer_ns = Detail::Ns(now - last);
            last = now;
            split = true;
        }
    }

    ~FaultTimer() {
        if (on) {
            auto& d = Split();
            const auto now = Detail::Clock::now();
            d.fault_n.fetch_add(1, std::memory_order_relaxed);
            d.fault_ns.fetch_add(Detail::Ns(now - start), std::memory_order_relaxed);
            if (split) {
                d.fault_buffer_ns.fetch_add(buffer_ns, std::memory_order_relaxed);
                d.fault_texture_ns.fetch_add(Detail::Ns(now - last), std::memory_order_relaxed);
            }
        }
    }

    FaultTimer(const FaultTimer&) = delete;
    FaultTimer& operator=(const FaultTimer&) = delete;

private:
    bool on;
    bool split = false;
    Detail::Clock::time_point start{}, last{};
    std::uint64_t buffer_ns = 0;
};

/// Times one draw or dispatch in phases, when D1_DRAW_STATS is on; otherwise does nothing.
class CallTimer {
public:
    explicit CallTimer(Kind kind_) : kind{kind_}, on{StatsEnabled()}, scope{SplitCat::Draw} {
        if (on) {
            start = last = Clock::now();
            //   the filters skipped.
            //   It also logs "D1 frame split" (where the GPU command thread's wall time goes), "D1
            //   draw phases" (the resources and record phases split further), "D1 guest faults"
            //   (InvalidateMemory) and, every 5 s, "D1 threads" (CPU use of each process thread).
            if (StepStatsEnabled()) {
                t_steps.last = Ticks();
            }
        }
    }

    /// Ends the given phase here; the next one starts.
    void Mark(Phase phase) {
        if (on) {
            const auto now = Clock::now();
            phases[static_cast<std::size_t>(phase)] += Nanoseconds(now - last);
            last = now;
            if (phase == Phase::Pipeline) {
                Detail::tl_sub.last = now;
            } else if (phase == Phase::Resources) {
                SubMark(Sub::BindTextures);
            }
        }
    }

    ~CallTimer() {
        if (on) {
            const auto now = Clock::now();
            phases[static_cast<std::size_t>(Phase::Record)] += Nanoseconds(now - last);
            auto& w = Stats();
            if (StepStatsEnabled()) {
                LogIfSlow(Nanoseconds(now - start));
                for (std::size_t i = 0; i < t_steps.ticks.size(); ++i) {
                    if (t_steps.ticks[i]) {
                        w.step_ticks[i].fetch_add(t_steps.ticks[i], std::memory_order_relaxed);
                        t_steps.ticks[i] = 0;
                    }
                }
            }
            w.AddCall(kind, phases, Nanoseconds(now - start));
            SubMark(Sub::Draw);
            auto& t = Detail::tl_sub;
            t.active = false;
            if (kind != Kind::Dispatch) {
                auto& d = Split();
                for (std::size_t i = 0; i < t.ns.size(); ++i) {
                    d.sub_ns[i].fetch_add(t.ns[i], std::memory_order_relaxed);
                }
                d.sub_draws.fetch_add(1, std::memory_order_relaxed);
            }
            scope.End();
            MaybeLog();
        }
    }

    static void LogIfSlow(std::uint64_t total_ns);

    CallTimer(const CallTimer&) = delete;
    CallTimer& operator=(const CallTimer&) = delete;

private:
    using Clock = std::chrono::steady_clock;
    static std::uint64_t Nanoseconds(Clock::duration d) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
    }

    Kind kind;
    bool on;
    SplitScope scope;
    Clock::time_point start{}, last{};
    std::array<std::uint64_t, 3> phases{};
};

inline void CallTimer::LogIfSlow(std::uint64_t total_ns) {
    if (total_ns > 2'000'000) {
        LogSlowCall(total_ns, t_steps.ticks.data(), t_steps.ticks.size());
    }
}

} // namespace Vulkan::D1DrawPerf
