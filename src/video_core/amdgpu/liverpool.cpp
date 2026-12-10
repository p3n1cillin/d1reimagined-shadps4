// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_set>

#include <boost/preprocessor/stringize.hpp>

#include "common/assert.h"
#include "common/d1_trace.h"
#include "common/debug.h"
#include "common/polyfill_thread.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/driver.h"
#include "core/memory/kernel.h"
#include "core/platform.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#include "video_core/renderer_vulkan/d1_undo.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace AmdGpu {

static const char* dcb_task_name{"DCB_TASK"};
static const char* ccb_task_name{"CCB_TASK"};

#define MAX_NAMES 56
static_assert(Liverpool::NumComputeRings <= MAX_NAMES);

#define NAME_NUM(z, n, name) BOOST_PP_STRINGIZE(name) BOOST_PP_STRINGIZE(n),
#define NAME_ARRAY(name, num) {BOOST_PP_REPEAT(num, NAME_NUM, name)}

static const char* acb_task_name[] = NAME_ARRAY(ACB_TASK, MAX_NAMES);

#define YIELD(name)                                                                                \
    FIBER_EXIT;                                                                                    \
    co_yield {};                                                                                   \
    FIBER_ENTER(name);

#define YIELD_CE() YIELD(ccb_task_name)
#define YIELD_GFX() YIELD(dcb_task_name)
#define YIELD_ASC(id) YIELD(acb_task_name[id])

#define RESUME(task, name)                                                                         \
    FIBER_EXIT;                                                                                    \
    task.handle.resume();                                                                          \
    FIBER_ENTER(name);

#define RESUME_CE(task) RESUME(task, ccb_task_name)
#define RESUME_GFX(task) RESUME(task, dcb_task_name)
#define RESUME_ASC(task, id) RESUME(task, acb_task_name[id])

std::array<u8, 48_KB> Liverpool::ConstantEngine::constants_heap;

// D1_DRAW_STATS: a guest wait (WAIT_REG_MEM, a memory semaphore, a rewind, the CE/DE counters)
// found unsatisfied. The task yields and the command processor resumes it straight away, so these
// are spins of the GPU thread, on a core the game's own threads could use. D1_GPU_WAIT_YIELD=1:
// past 256 spins of one wait, each further spin gives the rest of the time slice to another ready
// thread first (std::this_thread::yield; on Windows SwitchToThread, which returns at once when
// none is waiting).
static void D1WaitSpin(Vulkan::D1DrawPerf::WaitSpin& spin, Vulkan::D1DrawPerf::WaitKind kind) {
    using namespace Vulkan::D1DrawPerf;
    Count(Counter::WaitSpins);
    if (spin.Spin(WaitYieldEnabled())) {
        Count(Counter::WaitYields);
        std::this_thread::yield();
    }
    NoteWait(kind, spin.Spins());
}

static std::span<const u32> NextPacket(std::span<const u32> span, size_t offset) {
    if (offset > span.size()) {
        LOG_ERROR(
            Lib_GnmDriver,
            ": packet length exceeds remaining submission size. Packet dword count={}, remaining "
            "submission dwords={}",
            offset, span.size());
        // Return empty subspan so check for next packet bails out
        return {};
    }

    return span.subspan(offset);
}

Liverpool::Liverpool() : guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    num_counter_pairs = Libraries::Kernel::sceKernelIsNeoMode() ? 16 : 8;
    process_thread = std::jthread{std::bind_front(&Liverpool::Process, this)};
}

Liverpool::~Liverpool() {
    process_thread.request_stop();
    process_thread.join();
    while (!ce_submits.empty()) {
        ce_submits.front().destroy();
        ce_submits.pop();
    }
    for (auto& queue : mapped_queues) {
        while (!queue.submits.empty()) {
            queue.submits.front().destroy();
            queue.submits.pop();
        }
    }
}

void Liverpool::ProcessCeQueue() {
    auto& queue = mapped_queues[GfxQueueId];
    Task::Handle task{};
    {
        std::scoped_lock lock{queue.m_access};
        if (ce_submits.empty()) {
            return;
        }
        task = ce_submits.front();
    }
    {
        Vulkan::D1DrawPerf::ResumeTimer d1_resume;
        task.resume();
    }
    if (task.done()) {
        task.destroy();
        std::scoped_lock lock{queue.m_access};
        ce_submits.pop();
        --num_submits;
        std::scoped_lock lock2{submit_mutex};
        submit_cv.notify_all();
    }
}

void Liverpool::ProcessCommands() {
    // Process incoming commands with high priority
    while (num_commands) {
        Common::UniqueFunction<void> callback{};
        {
            std::scoped_lock lk{submit_mutex};
            callback = std::move(command_queue.front());
            command_queue.pop();
            --num_commands;
        }
        callback();
    }
}

void Liverpool::Process(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuCommandProcessor");
    gpu_id = std::this_thread::get_id();
    Vulkan::D1DrawPerf::MarkGpuThread();
    Vulkan::D1DrawPerf::t_gpu_thread = true;        // D1_DRAW_STATS=2
    Vulkan::D1DrawPerf::StartThreadProfiler("gpu"); // D1_GPU_PROFILE=1
    D1Trace::Start();                               // D1_FRAME_TRACE=1
    if (const char* v = std::getenv("D1_GPU_SPLIT"); v && v[0] == '1') {
        D1StartExec();
    }
    // D1_GPU_PRIORITY=1: in Destiny's heavy scenes this thread is the frame rate's limit (busy ~90%
    // translating draws) while the game runs a thread per core; at the highest priority the game's
    // threads don't preempt it.
    if (const char* d1_prio = std::getenv("D1_GPU_PRIORITY"); d1_prio && d1_prio[0] == '1') {
        Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
    }
#ifdef __linux__
    gpu_tid = gettid();
#endif

    while (!stoken.stop_requested()) {
        const auto d1_idle = Vulkan::D1DrawPerf::IdleBegin();
        {
            // D1_DRAW_STATS=2: how long the command processor waits for the game to submit.
            const auto d1_idle_start = std::chrono::steady_clock::now();
            D1Trace::Scope d1_trace{"cp_idle"};
            std::unique_lock lk{submit_mutex};
            Common::CondvarWait(submit_cv, lk, stoken,
                                [this] { return num_commands || num_submits || submit_done; });
            if (Vulkan::D1DrawPerf::StepStatsEnabled()) {
                Vulkan::D1DrawPerf::Count(Vulkan::D1DrawPerf::Counter::GpuIdleNs,
                                          std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - d1_idle_start)
                                              .count());
            }
        }
        Vulkan::D1DrawPerf::IdleEnd(d1_idle, num_submits + num_commands);
        if (stoken.stop_requested()) {
            break;
        }

        VideoCore::StartCapture();

        curr_qid = -1;

        while ((num_submits || num_commands) && !stoken.stop_requested()) {
            if (num_commands) {
                D1DrainExec(); // D1_GPU_SPLIT: commands (flips) use the rasterizer here
            }
            ProcessCommands();
            ProcessCeQueue();

            curr_qid = (curr_qid + 1) % num_mapped_queues;

            auto& queue = mapped_queues[curr_qid];

            Task::Handle task{};
            {
                std::scoped_lock lock{queue.m_access};
                if (queue.submits.empty()) {
                    continue;
                }
                task = queue.submits.front();
            }
            {
                Vulkan::D1DrawPerf::ResumeTimer d1_resume;
                task.resume();
            }

            if (task.done()) {
                task.destroy();

                std::scoped_lock lock{queue.m_access};
                queue.submits.pop();

                --num_submits;
                std::scoped_lock lock2{submit_mutex};
                submit_cv.notify_all();
            }
        }

        D1DrainExec(); // D1_GPU_SPLIT: everything submitted has run before idle or submit

        if (submit_done) {
            VideoCore::EndCapture();
            if (rasterizer) {
                rasterizer->OnSubmit();
                rasterizer->Flush();
            }
            submit_done = false;
        }

        Platform::IrqC::Instance()->Signal(Platform::InterruptId::GpuIdle);
    }
    D1StopExec();
}

// D1_RECORD_COPIES: packets after which the game may see GPU progress or find guest memory changed
// (labels, fences, events, memory writes and copies, semaphores, dispatches). The recording thread
// must have made every queued copy of guest data before one runs; the rest (register writes,
// draws, index and instance state, control flow, CE/DE counters, waits) need not wait.
static bool D1RecorderMustDrain(PM4ItOpcode opcode) {
    switch (opcode) {
    case PM4ItOpcode::Nop:
    case PM4ItOpcode::SetBase:
    case PM4ItOpcode::ClearState:
    case PM4ItOpcode::IndexBufferSize:
    case PM4ItOpcode::IndexType:
    case PM4ItOpcode::IndexBase:
    case PM4ItOpcode::NumInstances:
    case PM4ItOpcode::SetConfigReg:
    case PM4ItOpcode::SetContextReg:
    case PM4ItOpcode::SetShReg:
    case PM4ItOpcode::SetUconfigReg:
    case PM4ItOpcode::SetQueueReg:
    case PM4ItOpcode::ContextControl:
    case PM4ItOpcode::DrawIndex2:
    case PM4ItOpcode::DrawIndexOffset2:
    case PM4ItOpcode::DrawIndexAuto:
    case PM4ItOpcode::DrawIndirect:
    case PM4ItOpcode::DrawIndexIndirect:
    case PM4ItOpcode::DrawIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirectMulti:
    case PM4ItOpcode::DrawIndexIndirectCountMulti:
    case PM4ItOpcode::IndirectBuffer:
    case PM4ItOpcode::IndirectBufferConst:
    case PM4ItOpcode::WaitRegMem:
    case PM4ItOpcode::WaitOnCeCounter:
    case PM4ItOpcode::WaitOnDeCounterDiff:
    case PM4ItOpcode::IncrementCeCounter:
    case PM4ItOpcode::IncrementDeCounter:
    case PM4ItOpcode::WriteConstRam:
    case PM4ItOpcode::PfpSyncMe:
    case PM4ItOpcode::SetPredication:
    case PM4ItOpcode::CondExec:
    case PM4ItOpcode::AcquireMem: // cache control, a no-op here
    case PM4ItOpcode::Rewind:     // a wait
        return false;
    default:
        return true;
    }
}

void Liverpool::D1DrainRecorder(PM4ItOpcode opcode, const void* header) {
    // EventWrite writes guest memory only for occlusion results (ZPASS_DONE); the rest are cache
    // flushes and the stream-out flush, which change nothing the game can read.
    if (opcode == PM4ItOpcode::EventWrite &&
        reinterpret_cast<const PM4CmdEventWrite*>(header)->event_index.Value() !=
            EventIndex::ZpassDone) {
        return;
    }
    if (rasterizer && D1RecorderMustDrain(opcode)) {
        rasterizer->D1SyncRecorder();
    }
}

// D1_GPU_SPLIT: packets the decoder may run while the execution thread still has draws queued.
// They neither use the rasterizer nor let the game see GPU progress or changed guest memory:
// register writes (forwarded), the three direct draws (forwarded), index and instance state,
// control flow, cache flushes and the waits (the game's CPU satisfies them, or labels the decoder
// writes after a drain). Everything else drains the execution thread first.
bool Liverpool::D1ExecMustDrain(PM4ItOpcode opcode, const void* header, bool queue_forwards) {
    if (opcode == PM4ItOpcode::Nop) {
        const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
        if (nop->header.count.Value() == 0) {
            return false;
        }
        switch (nop->data_block[0]) {
        case PM4CmdNop::PayloadType::DebugMarkerPush:
        case PM4CmdNop::PayloadType::DebugColorMarkerPush:
        case PM4CmdNop::PayloadType::DebugMarkerPop:
        case PM4CmdNop::PayloadType::DebugSetMarker:
            return true; // the rasterizer's scope markers
        case PM4CmdNop::PayloadType::PatchedFlip:
            return !queue_forwards; // forwarded in order: its label comes from the EOP before it
        default:
            return false;
        }
    }
    switch (opcode) {
    case PM4ItOpcode::DumpConstRam:  // CE: run in order on the execution thread
    case PM4ItOpcode::DmaData:       // graphics: run in order on the execution thread
    case PM4ItOpcode::EventWriteEop: // graphics: the label after the draws before it
    case PM4ItOpcode::WriteData:     // graphics: the same
        return !queue_forwards;
    case PM4ItOpcode::Nop:
    case PM4ItOpcode::SetBase:
    case PM4ItOpcode::IndexBufferSize:
    case PM4ItOpcode::IndexType:
    case PM4ItOpcode::IndexBase:
    case PM4ItOpcode::NumInstances:
    case PM4ItOpcode::SetConfigReg:
    case PM4ItOpcode::SetContextReg:
    case PM4ItOpcode::SetShReg:
    case PM4ItOpcode::SetUconfigReg:
    case PM4ItOpcode::SetQueueReg:
    case PM4ItOpcode::ContextControl:
    case PM4ItOpcode::DrawIndex2:
    case PM4ItOpcode::DrawIndexOffset2:
    case PM4ItOpcode::DrawIndexAuto:
    case PM4ItOpcode::IndirectBuffer:
    case PM4ItOpcode::IndirectBufferConst:
    case PM4ItOpcode::WaitRegMem:
    case PM4ItOpcode::WaitOnCeCounter:
    case PM4ItOpcode::WaitOnDeCounterDiff:
    case PM4ItOpcode::IncrementCeCounter:
    case PM4ItOpcode::IncrementDeCounter:
    case PM4ItOpcode::WriteConstRam:
    case PM4ItOpcode::PfpSyncMe:
    case PM4ItOpcode::CondExec:
    case PM4ItOpcode::AcquireMem:
    case PM4ItOpcode::Rewind:
        return false;
    case PM4ItOpcode::EventWrite:
        return reinterpret_cast<const PM4CmdEventWrite*>(header)->event_index.Value() ==
               EventIndex::ZpassDone;
    default:
        return true;
    }
}

Vulkan::D1AheadDraw* Liverpool::D1LookAhead() {
    // D1_PIPELINE_AHEAD (lookup thread): the draw's pipeline on the lookup thread's registers.
    Vulkan::D1AheadDraw* ahead = nullptr;
    {
        std::scoped_lock lock{d1_ahead_pool_mutex};
        if (!d1_ahead_pool.empty()) {
            ahead = d1_ahead_pool.back();
            d1_ahead_pool.pop_back();
        }
    }
    if (!ahead) {
        ahead = new Vulkan::D1AheadDraw{};
    }
    rasterizer->D1PrepareAheadInto(*d1_look_regs, *ahead);
    return ahead;
}

void Liverpool::D1FreeAhead(Vulkan::D1AheadDraw* ahead) {
    if (!ahead) {
        return;
    }
    {
        std::scoped_lock lock{d1_ahead_pool_mutex};
        if (d1_ahead_pool.size() < 8192) {
            d1_ahead_pool.push_back(ahead);
            return;
        }
    }
    delete ahead;
}

bool Liverpool::D1LabelPredict() {
    // D1_LABEL_PREDICT=1 (with D1_GPU_SPLIT): a graphics WAIT_REG_MEM on a label that an
    // end-of-pipe event already sent to the execution thread will write (with a value that
    // passes the test) does not wait: everything after it runs on that thread after the event.
    // Destiny waits on its own end-of-pipe labels ~180 times a frame; each wait let the execution
    // thread run dry while the decoder waited for it (~70% of the decoder's time in the Tower).
    static const bool enabled = [] {
        const char* v = std::getenv("D1_LABEL_PREDICT");
        return v && std::string_view{v} == "1";
    }();
    return enabled;
}

bool Liverpool::D1WaitSatisfiedAhead(const PM4CmdWaitRegMem* wait) {
    if (!d1_exec || !D1LabelPredict() ||
        wait->mem_space.Value() != PM4CmdWaitRegMem::MemSpace::Memory) {
        return false;
    }
    const u64 done = d1_labels_done.load(std::memory_order_acquire);
    while (!d1_pending_labels.empty() && d1_pending_labels.front().seq <= done) {
        d1_pending_labels.pop_front();
    }
    const VAddr addr = VAddr(wait->Address<u32*>());
    for (auto it = d1_pending_labels.rbegin(); it != d1_pending_labels.rend(); ++it) {
        if (addr < it->addr || addr + 4 > it->addr + it->size) {
            continue;
        }
        // The latest pending write to it decides (later writes overwrite earlier ones).
        const u32 value = static_cast<u32>(it->value >> ((addr - it->addr) * 8));
        const u32 v = value & wait->mask;
        const u32 ref = wait->ref;
        using F = PM4CmdWaitRegMem::Function;
        switch (wait->function.Value()) {
        case F::Always:
            return true;
        case F::LessThan:
            return v < ref;
        case F::LessThanEqual:
            return v <= ref;
        case F::Equal:
            return v == ref;
        case F::NotEqual:
            return v != ref;
        case F::GreaterThanEqual:
            return v >= ref;
        case F::GreaterThan:
            return v > ref;
        default:
            return false;
        }
    }
    return false;
}

void Liverpool::D1ExecSeq(const Vulkan::D1AheadDraw* ahead) {
    if (ahead) {
        Vulkan::D1Undo::Instance().SetExecSeq(ahead->seq);
    }
}

void Liverpool::D1StartExec() {
    d1_exec_regs = std::make_unique<Regs>(regs);
    d1_fwd_regs = std::make_unique<Regs>(regs);
    d1_exec_cb_extent = last_cb_extent;
    d1_exec_db_extent = last_db_extent;
    d1_pending_regs.reserve(1024);
    auto exec = std::make_unique<Vulkan::D1Rec::Recorder>();
    std::atomic<bool> started{false};
    exec->Start([this, &started] {
        Common::SetCurrentThreadName("shadPS4:GpuExecutor");
        if (const char* prio = std::getenv("D1_GPU_PRIORITY"); prio && prio[0] == '1') {
            Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
        }
        Vulkan::D1DrawPerf::t_gpu_thread = true;
        d1_exec_id = std::this_thread::get_id();
        Vulkan::D1DrawPerf::StartThreadProfiler("exec");
        started = true;
    });
    while (!started) {
        std::this_thread::yield();
    }
    d1_exec = std::move(exec);
    LOG_INFO(Render, "D1_GPU_SPLIT: draws run on a second thread, the decoder runs ahead");
    if (Vulkan::D1Undo::Enabled()) {
        d1_look_regs = std::make_unique<Regs>(regs);
        auto look = std::make_unique<Vulkan::D1Rec::Recorder>();
        std::atomic<bool> look_started{false};
        look->Start([this, &look_started] {
            Common::SetCurrentThreadName("shadPS4:GpuLookup");
            Vulkan::D1DrawPerf::t_gpu_thread = true;
            d1_look_id = std::this_thread::get_id();
            Vulkan::D1DrawPerf::StartThreadProfiler("look");
            look_started = true;
        });
        while (!look_started) {
            std::this_thread::yield();
        }
        d1_look = std::move(look);
        LOG_INFO(Render, "D1_PIPELINE_AHEAD: pipelines are looked up on a third thread");
    }
}

void Liverpool::D1StopExec() {
    if (!d1_exec) {
        return;
    }
    D1DrainExec();
    d1_look.reset(); // D1_PIPELINE_AHEAD (it feeds the execution thread)
    d1_exec.reset(); // stops the thread
}

void Liverpool::D1FlushRegs() {
    if (d1_pending_regs.empty() && !d1_extents_dirty) {
        return;
    }
    u32 words = 0;
    for (const auto& r : d1_pending_regs) {
        words += r.count;
    }
    struct Head {
        Liverpool* self;
        u32 ranges;
        u32 words;
        bool extents;
        std::array<CbDbExtent, NUM_COLOR_BUFFERS> cb;
        CbDbExtent db;
    };
    const u32 ranges = static_cast<u32>(d1_pending_regs.size());
    const std::size_t bytes =
        sizeof(Head) + ranges * sizeof(D1RegRange) + std::size_t{words} * sizeof(u32);
    static constexpr auto apply_exec = [](void* raw) {
        auto* h = static_cast<Head*>(raw);
        const auto* rr = reinterpret_cast<const D1RegRange*>(h + 1);
        const auto* data = reinterpret_cast<const u32*>(rr + h->ranges);
        auto& exec = h->self->d1_exec_regs->reg_array;
        for (u32 i = 0; i < h->ranges; ++i) {
            std::memcpy(&exec[rr[i].offset], data, rr[i].count * sizeof(u32));
            data += rr[i].count;
        }
        if (h->extents) {
            h->self->d1_exec_cb_extent = h->cb;
            h->self->d1_exec_db_extent = h->db;
        }
    };
    // D1_PIPELINE_AHEAD: the lookup thread applies them to its registers and passes the same
    // block on to the execution thread.
    static constexpr auto apply_look = [](void* raw) {
        auto* h = static_cast<Head*>(raw);
        const auto* rr = reinterpret_cast<const D1RegRange*>(h + 1);
        const auto* data = reinterpret_cast<const u32*>(rr + h->ranges);
        auto& look = h->self->d1_look_regs->reg_array;
        for (u32 i = 0; i < h->ranges; ++i) {
            std::memcpy(&look[rr[i].offset], data, rr[i].count * sizeof(u32));
            data += rr[i].count;
        }
        const std::size_t size =
            reinterpret_cast<const std::byte*>(data) - static_cast<const std::byte*>(raw);
        void* copy = h->self->d1_exec->Alloc(size, apply_exec);
        std::memcpy(copy, raw, size);
        h->self->d1_exec->Publish();
    };
    void* p = d1_look ? d1_look->Alloc(bytes, apply_look) : d1_exec->Alloc(bytes, apply_exec);
    auto* h = new (p) Head{this, ranges, words, d1_extents_dirty, last_cb_extent, last_db_extent};
    auto* rr = reinterpret_cast<D1RegRange*>(h + 1);
    auto* data = reinterpret_cast<u32*>(rr + ranges);
    for (u32 i = 0; i < ranges; ++i) {
        const auto& r = d1_pending_regs[i];
        rr[i] = r;
        std::memcpy(data, &regs.reg_array[r.offset], r.count * sizeof(u32));
        std::memcpy(&d1_fwd_regs->reg_array[r.offset], &regs.reg_array[r.offset],
                    r.count * sizeof(u32));
        data += r.count;
    }
    d1_pending_regs.clear();
    d1_extents_dirty = false;
    if (d1_look) {
        d1_look->Publish();
    }
    if (++d1_forwards % 2048 == 0) {
        D1CheckForwarded();
    }
}

void Liverpool::D1CheckForwarded() {
    // A register the decoder wrote without D1RegsWritten would leave the execution thread's copy
    // stale. Compare what was forwarded with the registers now; send and log any difference.
    static u32 logged = 0;
    constexpr u32 Chunk = 64;
    for (u32 at = 0; at < Regs::NumRegs; at += Chunk) {
        if (std::memcmp(&regs.reg_array[at], &d1_fwd_regs->reg_array[at], Chunk * 4) == 0) {
            continue;
        }
        for (u32 i = at; i < at + Chunk; ++i) {
            if (regs.reg_array[i] != d1_fwd_regs->reg_array[i]) {
                if (logged < 64) {
                    ++logged;
                    LOG_WARNING(Render,
                                "D1_GPU_SPLIT: register {:#x} changed without being "
                                "forwarded ({:#x} -> {:#x})",
                                i, d1_fwd_regs->reg_array[i], regs.reg_array[i]);
                }
                d1_pending_regs.push_back({i, 1});
            }
        }
    }
}

void Liverpool::D1RunDmaData(const PM4DmaData* dma_data) {
    ASSERT(dma_data->command.das == 0);
    if (dma_data->src_sel == DmaDataSrc::Data && dma_data->dst_sel == DmaDataDst::Gds) {
        rasterizer->FillBuffer(dma_data->dst_addr_lo, dma_data->NumBytes(), dma_data->data, true);
    } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
               dma_data->dst_sel == DmaDataDst::Gds) {
        rasterizer->CopyBuffer(dma_data->dst_addr_lo, dma_data->SrcAddress<VAddr>(),
                               dma_data->NumBytes(), true, false);
    } else if (dma_data->src_sel == DmaDataSrc::Data &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer->FillBuffer(dma_data->DstAddress<VAddr>(), dma_data->NumBytes(), dma_data->data,
                               false);
    } else if (dma_data->src_sel == DmaDataSrc::Gds &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->src_addr_lo,
                               dma_data->NumBytes(), false, true);
    } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
               (dma_data->dst_sel == DmaDataDst::Memory ||
                dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
        rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->SrcAddress<VAddr>(),
                               dma_data->NumBytes(), false, false);
    } else {
        UNREACHABLE_MSG("WriteData src_sel = {}, dst_sel = {}", u32(dma_data->src_sel),
                        u32(dma_data->dst_sel));
    }
}

void Liverpool::D1CountDrain(PM4ItOpcode opcode) {
    // D1_DRAW_STATS: which packets make the decoder wait, logged every 5 s.
    if (!Vulkan::D1DrawPerf::StatsEnabled()) {
        return;
    }
    ++d1_drain_counts[static_cast<u32>(opcode) & 0xFF];
    const auto now = std::chrono::steady_clock::now();
    if (now - d1_drain_logged < std::chrono::seconds(5)) {
        return;
    }
    d1_drain_logged = now;
    std::string top;
    for (int n = 0; n < 6; ++n) {
        u32 best = 0;
        for (u32 i = 1; i < 256; ++i) {
            if (d1_drain_counts[i] > d1_drain_counts[best]) {
                best = i;
            }
        }
        if (d1_drain_counts[best] == 0) {
            break;
        }
        top += fmt::format("{}{:#x} x{}", top.empty() ? "" : ", ", best, d1_drain_counts[best]);
        d1_drain_counts[best] = 0;
    }
    d1_drain_counts.fill(0);
    LOG_INFO(Render, "D1_GPU_SPLIT: drains in 5 s by opcode: {}", top);
}

void Liverpool::D1DrainExec() {
    if (!d1_exec) {
        return;
    }
    D1Trace::Scope d1_trace{"drain"};
    D1FlushRegs();
    if (d1_look) {
        d1_look->Sync(); // D1_PIPELINE_AHEAD: everything is on the execution thread's ring
    }
    d1_exec->Sync();
    if (rasterizer && Vulkan::D1Rec::DeferCopies()) {
        rasterizer->D1SyncRecorder();
    }
}

Liverpool::Task Liverpool::ProcessCeUpdate(std::span<const u32> ccb) {
    FIBER_ENTER(ccb_task_name);

    while (!ccb.empty()) {
        ProcessCommands();

        const auto* header = reinterpret_cast<const PM4Header*>(ccb.data());
        const u32 type = header->type;
        if (type == 2) {
            ccb = NextPacket(ccb, 1);
            continue;
        }
        if (type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", type);
        }

        const PM4ItOpcode opcode = header->type3.opcode;
        if (d1_exec) {
            if (D1ExecMustDrain(opcode, header, true)) {
                D1CountDrain(opcode);
                D1DrainExec(); // D1_GPU_SPLIT: DumpConstRam writes guest memory
            }
        } else if (Vulkan::D1Rec::DeferCopies()) {
            D1DrainRecorder(opcode, header); // D1_RECORD_COPIES: DumpConstRam writes guest memory
        }
        // Read the size before running the packet: once it signals the guest, the guest may
        // already reuse the buffer.
        const u32 packet_words = header->type3.NumWords() + 1;
        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            // const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::WriteConstRam: {
            const auto* write_const = reinterpret_cast<const PM4WriteConstRam*>(header);
            memcpy(cblock.constants_heap.data() + write_const->Offset(), &write_const->data,
                   write_const->Size());
            break;
        }
        case PM4ItOpcode::DumpConstRam: {
            const auto* dump_const = reinterpret_cast<const PM4DumpConstRam*>(header);
            if (d1_look) {
                // D1_PIPELINE_AHEAD: the lookup thread writes it, so the pipeline lookups for the
                // draws after it read these tables; the bytes it replaces are kept for the
                // execution thread's reads for earlier draws, and the caches learn of the write
                // in order. (The CE RAM may change before then, so the bytes go with it.)
                const auto* src = cblock.constants_heap.data() + dump_const->Offset();
                D1FlushRegs();
                D1EmitLook([this, dst = dump_const->Address<u8*>(),
                            bytes = std::vector<u8>(src, src + dump_const->Size())]() mutable {
                    auto& undo = Vulkan::D1Undo::Instance();
                    undo.Append(VAddr(dst), bytes.size());
                    // A plain write: on a page the caches track it faults and invalidates them,
                    // as the game's own writes do (thread-safe); elsewhere it costs nothing.
                    std::memcpy(dst, bytes.data(), bytes.size());
                });
                break;
            }
            if (d1_exec) {
                // D1_GPU_SPLIT: the draws that read it run in order on the execution thread;
                // the CE RAM may change before then, so the bytes go with the command.
                const auto* src = cblock.constants_heap.data() + dump_const->Offset();
                std::vector<u8> bytes(src, src + dump_const->Size());
                D1Exec([this, dst = dump_const->Address<void*>(), bytes = std::move(bytes)] {
                    if (rasterizer && Vulkan::D1Rec::DeferCopies()) {
                        // queued copies may read this memory
                        rasterizer->D1SyncRecorderFor(VAddr(dst), bytes.size());
                    }
                    std::memcpy(dst, bytes.data(), bytes.size());
                });
                break;
            }
            memcpy(dump_const->Address<void*>(),
                   cblock.constants_heap.data() + dump_const->Offset(), dump_const->Size());
            break;
        }
        case PM4ItOpcode::IncrementCeCounter: {
            ++cblock.ce_count;
            break;
        }
        case PM4ItOpcode::WaitOnDeCounterDiff: {
            const auto diff = it_body[0];
            Vulkan::D1DrawPerf::WaitSpin d1_spin;
            while (cblock.ce_count >= cblock.de_count &&
                   (cblock.ce_count - cblock.de_count) >= diff) {
                D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::CeDe);
                YIELD_CE();
            }
            break;
        }
        case PM4ItOpcode::IndirectBufferConst: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            auto task =
                ProcessCeUpdate({indirect_buffer->Address<const u32>(), indirect_buffer->ib_size});
            SCOPE_EXIT {
                task.handle.destroy();
            };
            RESUME_CE(task);

            while (!task.handle.done()) {
                YIELD_CE();
                RESUME_CE(task);
            }
            break;
        }
        case PM4ItOpcode::Rewind: {
            if (!rasterizer) {
                break;
            }
            const auto* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
            while (!rewind->Valid()) {
                YIELD_CE();
            }
            break;
        }
        default:
            const u32 count = header->type3.NumWords();
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), count);
        }
        ccb = NextPacket(ccb, packet_words);
    }

    FIBER_EXIT;
}

// D1 diagnostics: with D1_TRACE_COVER=<n>, log (once per guest address) the command-buffer word
// that sets the screen scissor's right edge (PA_SC_SCREEN_SCISSOR_BR, 0xA00D) to n or viewport 0's
// x scale (PA_CL_VPORT_XSCALE, 0xA10F) to n/2: a CPU write watch on that address then names the
// game code that computed it (d1reimagined-source notes/ps4-56578-resolution-2026-11-03.md).
static void D1TraceCoverPacket(u32 reg_addr, const u32* payload, u32 words) {
    static const u32 n = [] {
        const char* v = std::getenv("D1_TRACE_COVER");
        return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    if (n == 0) {
        return;
    }
    static std::mutex m;
    static std::unordered_set<u64> seen;
    for (u32 i = 0; i < words; ++i) {
        const u32 reg = reg_addr + i;
        const u32 v = payload[i];
        const bool scissor = reg == 0xA00D && (v & 0xFFFF) == n;
        const bool xscale =
            reg == 0xA10F && std::bit_cast<float>(v) == static_cast<float>(n) / 2.0f;
        if (!scissor && !xscale) {
            continue;
        }
        const u64 at = reinterpret_cast<u64>(&payload[i]);
        std::scoped_lock lk{m};
        if (seen.insert(at).second && seen.size() < 200) {
            LOG_ERROR(Render_Vulkan, "D1 cover packet: {} {:#010x} at guest {:#x}",
                      scissor ? "screen scissor br" : "viewport xscale", v, at);
        }
    }
}

Liverpool::Task Liverpool::ProcessGraphics(std::span<const u32> dcb) {
    FIBER_ENTER(dcb_task_name);

    auto base_addr = reinterpret_cast<uintptr_t>(dcb.data());
    while (!dcb.empty()) {
        ProcessCommands();

        const auto* header = reinterpret_cast<const PM4Header*>(dcb.data());
        const u32 type = header->type;

        switch (type) {
        default:
            UNREACHABLE_MSG("Wrong PM4 type {}", type);
            break;
        case 0:
            UNREACHABLE_MSG("Unimplemented PM4 type 0, base reg: {}, size: {}",
                            header->type0.base.Value(), header->type0.NumWords());
            break;
        case 2:
            // Type-2 packet are used for padding purposes
            dcb = NextPacket(dcb, 1);
            continue;
        case 3:
            const u32 count = header->type3.NumWords();
            const PM4ItOpcode opcode = header->type3.opcode;
            if (d1_exec) {
                if (D1ExecMustDrain(opcode, header, true)) {
                    D1CountDrain(opcode);
                    D1DrainExec(); // D1_GPU_SPLIT
                }
            } else if (Vulkan::D1Rec::DeferCopies()) {
                D1DrainRecorder(opcode, header);
            }
            switch (opcode) {
            case PM4ItOpcode::Nop: {
                const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
                if (nop->header.count.Value() == 0) {
                    break;
                }

                switch (nop->data_block[0]) {
                case PM4CmdNop::PayloadType::PatchedFlip: {
                    // There is no evidence that GPU CP drives flip events by parsing
                    // special NOP packets. For convenience lets assume that it does.
                    if (d1_exec) {
                        // D1_GPU_SPLIT: after the end-of-pipe label before it, which the
                        // execution thread writes; the flip handler checks it.
                        D1Exec([this] {
                            const auto flip = [] {
                                Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxFlip);
                            };
                            // D1_LABEL_DEFER: the label it checks may be the recording thread's
                            // to write (its handler presents, so it runs here, not there)
                            if (rasterizer && Vulkan::Rasterizer::D1LabelDefer()) {
                                rasterizer->D1SyncRecorder();
                            }
                            {
                                flip();
                            }
                        });
                        break;
                    }
                    Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxFlip);
                    break;
                }
                case PM4CmdNop::PayloadType::DebugMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        rasterizer->ScopeMarkerBegin(label, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugColorMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        const u32 color = *reinterpret_cast<const u32*>(
                            reinterpret_cast<const u8*>(&nop->data_block[1]) + marker_sz);
                        rasterizer->ScopedMarkerInsertColor(label, color, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugMarkerPop: {
                    if (guest_markers_enabled) {
                        rasterizer->ScopeMarkerEnd(true);
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
            case PM4ItOpcode::ContextControl: {
                break;
            }
            case PM4ItOpcode::ClearState: {
                regs.SetDefaults();
                if (d1_exec) {
                    // D1_GPU_SPLIT: drained before this packet, so both copies reset here.
                    d1_exec_regs->SetDefaults();
                    d1_fwd_regs->SetDefaults();
                    if (d1_look_regs) {
                        d1_look_regs->SetDefaults();
                    }
                }
                break;
            }
            case PM4ItOpcode::SetConfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto reg_addr = Regs::ConfigRegWordOffset + set_data->reg_offset;
                const auto* payload = reinterpret_cast<const u32*>(header + 2);
                std::memcpy(&regs.reg_array[reg_addr], payload, (count - 1) * sizeof(u32));
                D1RegsWritten(reg_addr, count - 1);
                break;
            }
            case PM4ItOpcode::SetContextReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto reg_addr = Regs::ContextRegWordOffset + set_data->reg_offset;
                const auto* payload = reinterpret_cast<const u32*>(header + 2);

                std::memcpy(&regs.reg_array[reg_addr], payload, (count - 1) * sizeof(u32));
                D1RegsWritten(reg_addr, count - 1);
                d1_extents_dirty = true; // the CB/DB extent hints below
                D1TraceCoverPacket(reg_addr, payload, count - 1);

                // In the case of HW, render target memory has alignment as color block operates on
                // tiles. There is no information of actual resource extents stored in CB context
                // regs, so any deduction of it from slices/pitch will lead to a larger surface
                // created. The same applies to the depth targets. Fortunately, the guest always
                // sends a trailing NOP packet right after the context regs setup, so we can use the
                // heuristic below and extract the hint to determine actual resource dims.

                switch (reg_addr) {
                case ContextRegs::CbColor0Base:
                case ContextRegs::CbColor1Base:
                case ContextRegs::CbColor2Base:
                case ContextRegs::CbColor3Base:
                case ContextRegs::CbColor4Base:
                case ContextRegs::CbColor5Base:
                case ContextRegs::CbColor6Base:
                case ContextRegs::CbColor7Base: {
                    const auto col_buf_id = (reg_addr - ContextRegs::CbColor0Base) /
                                            (ContextRegs::CbColor1Base - ContextRegs::CbColor0Base);
                    ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

                    const auto nop_offset = header->type3.count;
                    if (nop_offset == 0x0e || nop_offset == 0x0d || nop_offset == 0x0b) {
                        ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                                   "NOP hint is missing in CB setup sequence");
                        last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
                    } else {
                        last_cb_extent[col_buf_id].raw = 0;
                    }
                    break;
                }
                case ContextRegs::CbColor0Cmask:
                case ContextRegs::CbColor1Cmask:
                case ContextRegs::CbColor2Cmask:
                case ContextRegs::CbColor3Cmask:
                case ContextRegs::CbColor4Cmask:
                case ContextRegs::CbColor5Cmask:
                case ContextRegs::CbColor6Cmask:
                case ContextRegs::CbColor7Cmask: {
                    const auto col_buf_id =
                        (reg_addr - ContextRegs::CbColor0Cmask) /
                        (ContextRegs::CbColor1Cmask - ContextRegs::CbColor0Cmask);
                    ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

                    const auto nop_offset = header->type3.count;
                    if (nop_offset == 0x04) {
                        ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                                   "NOP hint is missing in CB setup sequence");
                        last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
                    }
                    break;
                }
                case ContextRegs::DbZInfo: {
                    if (header->type3.count == 8) {
                        ASSERT_MSG(payload[20] == 0xc0001000,
                                   "NOP hint is missing in DB setup sequence");
                        last_db_extent.raw = payload[21];
                    } else {
                        last_db_extent.raw = 0;
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
            case PM4ItOpcode::SetShReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto set_size = (count - 1) * sizeof(u32);

                if (set_data->reg_offset >= 0x200 &&
                    set_data->reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
                    ASSERT(set_size <= sizeof(ComputeProgram));
                    auto* addr = reinterpret_cast<u32*>(&mapped_queues[GfxQueueId].cs_state) +
                                 (set_data->reg_offset - 0x200);
                    std::memcpy(addr, header + 2, set_size);
                } else {
                    std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset],
                                header + 2, set_size);
                    D1RegsWritten(Regs::ShRegWordOffset + set_data->reg_offset, set_size / 4);
                }
                break;
            }
            case PM4ItOpcode::SetUconfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                std::memcpy(&regs.reg_array[Regs::UconfigRegWordOffset + set_data->reg_offset],
                            header + 2, (count - 1) * sizeof(u32));
                D1RegsWritten(Regs::UconfigRegWordOffset + set_data->reg_offset, count - 1);
                break;
            }
            case PM4ItOpcode::SetPredication: {
                LOG_WARNING(Render, "Unimplemented IT_SET_PREDICATION");
                break;
            }
            case PM4ItOpcode::IndexType: {
                const auto* index_type = reinterpret_cast<const PM4CmdDrawIndexType*>(header);
                regs.index_buffer_type.raw = index_type->raw;
                D1RegsWritten(regs.index_buffer_type);
                break;
            }
            case PM4ItOpcode::DrawIndex2: {
                const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndex2*>(header);
                regs.max_index_size = draw_index->max_size;
                regs.index_base_address.base_addr_lo = draw_index->index_base_lo;
                regs.index_base_address.base_addr_hi = draw_index->index_base_hi;
                regs.num_indices = draw_index->index_count;
                regs.draw_initiator = draw_index->draw_initiator;
                D1RegsWritten(regs.max_index_size);
                D1RegsWritten(regs.index_base_address);
                D1RegsWritten(regs.num_indices);
                D1RegsWritten(regs.draw_initiator);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                if (d1_exec) {
                    D1ExecDraw([this, cmd_address](const Vulkan::D1AheadDraw* ahead) {
                        rasterizer->ScopeMarker("gfx:{}:DrawIndex2",
                                                fmt::make_format_args(cmd_address),
                                                [&] { rasterizer->Draw(true, 0, ahead); });
                    });
                    break;
                }
                rasterizer->ScopeMarker("gfx:{}:DrawIndex2", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->Draw(true); });
                break;
            }
            case PM4ItOpcode::DrawIndexOffset2: {
                const auto* draw_index_off =
                    reinterpret_cast<const PM4CmdDrawIndexOffset2*>(header);
                regs.max_index_size = draw_index_off->max_size;
                regs.num_indices = draw_index_off->index_count;
                regs.draw_initiator = draw_index_off->draw_initiator;
                D1RegsWritten(regs.max_index_size);
                D1RegsWritten(regs.num_indices);
                D1RegsWritten(regs.draw_initiator);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                if (d1_exec) {
                    const u32 index_offset = draw_index_off->index_offset;
                    D1ExecDraw([this, cmd_address, index_offset](const Vulkan::D1AheadDraw* ahead) {
                        rasterizer->ScopeMarker(
                            "gfx:{}:DrawIndexOffset2", fmt::make_format_args(cmd_address),
                            [&] { rasterizer->Draw(true, index_offset, ahead); });
                    });
                    break;
                }
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexOffset2", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->Draw(true, draw_index_off->index_offset); });
                break;
            }
            case PM4ItOpcode::DrawIndexAuto: {
                const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndexAuto*>(header);
                regs.num_indices = draw_index->index_count;
                regs.draw_initiator = draw_index->draw_initiator;
                D1RegsWritten(regs.num_indices);
                D1RegsWritten(regs.draw_initiator);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                if (d1_exec) {
                    D1ExecDraw([this, cmd_address](const Vulkan::D1AheadDraw* ahead) {
                        rasterizer->ScopeMarker("gfx:{}:DrawIndexAuto",
                                                fmt::make_format_args(cmd_address),
                                                [&] { rasterizer->Draw(false, 0, ahead); });
                    });
                    break;
                }
                rasterizer->ScopeMarker("gfx:{}:DrawIndexAuto", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->Draw(false); });
                break;
            }
            case PM4ItOpcode::DrawIndirect: {
                const auto* draw_indirect = reinterpret_cast<const PM4CmdDrawIndirect*>(header);
                const auto offset = draw_indirect->data_offset;
                const auto stride = sizeof(DrawIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndirectCountMulti: {
                const auto* draw_indirect =
                    reinterpret_cast<const PM4CmdDrawIndirectCountMulti*>(header);
                const auto offset = draw_indirect->data_offset;
                const auto stride = sizeof(DrawIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirectCountMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            false, indirect_args_addr, offset, draw_indirect->stride,
                            draw_indirect->count, draw_indirect->count_addr,
                            draw_indirect->base_vtx_loc, draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndirectMulti: {
                const auto* draw_indirect =
                    reinterpret_cast<const PM4CmdDrawIndirectMulti*>(header);
                const auto offset = draw_indirect->data_offset;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset,
                                                 draw_indirect->stride, draw_indirect->count, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirect: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirect*>(header);
                const auto offset = draw_index_indirect->data_offset;
                const auto stride = sizeof(DrawIndexedIndirectArgs);
                regs.max_index_size = index_buffer_num_indices;
                D1RegsWritten(regs.max_index_size);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(true, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_index_indirect->base_vtx_loc,
                                                 draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                regs.max_index_size = index_buffer_num_indices;
                D1RegsWritten(regs.max_index_size);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count, 0, draw_index_indirect->base_vtx_loc,
                            draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectCountMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectCountMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                regs.max_index_size = index_buffer_num_indices;
                D1RegsWritten(regs.max_index_size);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectCountMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count,
                            draw_index_indirect->count_indirect_enable.Value()
                                ? draw_index_indirect->count_addr
                                : 0,
                            draw_index_indirect->base_vtx_loc, draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DispatchDirect: {
                const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
                auto& cs_program = GetCsRegs();
                cs_program.dim_x = dispatch_direct->dim_x;
                cs_program.dim_y = dispatch_direct->dim_y;
                cs_program.dim_z = dispatch_direct->dim_z;
                cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DispatchDirect", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->DispatchDirect(); });
                break;
            }
            case PM4ItOpcode::DispatchIndirect: {
                const auto* dispatch_indirect =
                    reinterpret_cast<const PM4CmdDispatchIndirect*>(header);
                auto& cs_program = GetCsRegs();
                const auto offset = dispatch_indirect->data_offset;
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DispatchIndirect", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->DispatchIndirect(indirect_args_addr, offset, size); });
                break;
            }
            case PM4ItOpcode::NumInstances: {
                const auto* num_instances = reinterpret_cast<const PM4CmdDrawNumInstances*>(header);
                regs.num_instances.num_instances = num_instances->num_instances;
                D1RegsWritten(regs.num_instances);
                break;
            }
            case PM4ItOpcode::IndexBase: {
                const auto* index_base = reinterpret_cast<const PM4CmdDrawIndexBase*>(header);
                regs.index_base_address.base_addr_lo = index_base->addr_lo;
                regs.index_base_address.base_addr_hi = index_base->addr_hi;
                D1RegsWritten(regs.index_base_address);
                break;
            }
            case PM4ItOpcode::IndexBufferSize: {
                const auto* index_size = reinterpret_cast<const PM4CmdDrawIndexBufferSize*>(header);
                index_buffer_num_indices = index_size->num_indices;
                break;
            }
            case PM4ItOpcode::SetBase: {
                const auto* set_base = reinterpret_cast<const PM4CmdSetBase*>(header);
                ASSERT(set_base->base_index == PM4CmdSetBase::BaseIndex::DrawIndexIndirPatchTable);
                indirect_args_addr = set_base->Address<u64>();
                break;
            }
            case PM4ItOpcode::EventWrite: {
                const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
                LOG_DEBUG(Render, "Encountered EventWrite: event_type = {}, event_index = {}",
                          magic_enum::enum_name(event->event_type.Value()),
                          magic_enum::enum_name(event->event_index.Value()));
                if (event->event_type.Value() == EventType::SoVgtStreamoutFlush) {
                    // TODO: handle proper synchronization, for now signal that update is done
                    // immediately
                    regs.cp_strmout_cntl.offset_update_done = 1;
                    D1RegsWritten(regs.cp_strmout_cntl);
                } else if (event->event_index.Value() == EventIndex::ZpassDone) {
                    if (event->event_type.Value() == EventType::PixelPipeStatDump && rasterizer &&
                        rasterizer->OcclusionDump(event->Address<u64*>(), num_counter_pairs)) {
                        // D1 (F51): real occlusion queries (D1_OCCLUSION=1).
                    } else if (event->event_type.Value() == EventType::PixelPipeStatDump) {
                        static constexpr u64 OcclusionCounterValidMask = 0x8000000000000000ULL;
                        static constexpr u64 OcclusionCounterStep = 0x2FFFFFFULL;
                        u64* results = event->Address<u64*>();
                        for (s32 i = 0; i < num_counter_pairs; ++i, results += 2) {
                            *results = pixel_counter | OcclusionCounterValidMask;
                        }
                        pixel_counter += OcclusionCounterStep;
                    }
                }
                break;
            }
            case PM4ItOpcode::EventWriteEos: {
                const auto* event_eos = reinterpret_cast<const PM4CmdEventWriteEos*>(header);
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                event_eos->SignalFence([](void* address, u64 data, u32 num_bytes) {
                    auto* memory = Core::Memory::Instance();
                    ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                });
                if (event_eos->command == PM4CmdEventWriteEos::Command::GdsStore) {
                    ASSERT(event_eos->size == 1);
                    if (rasterizer) {
                        rasterizer->Finish();
                        const u32 value = rasterizer->ReadDataFromGds(event_eos->gds_index);
                        *event_eos->Address() = value;
                    }
                }
                break;
            }
            case PM4ItOpcode::EventWriteEop: {
                const auto* event_eop = reinterpret_cast<const PM4CmdEventWriteEop*>(header);
                if (d1_exec) {
                    // D1_GPU_SPLIT: the label and the interrupt go out once the execution thread
                    // has run the draws before them, as they did after the decoder drained it.
                    // D1_LABEL_PREDICT: the value it will write, for WAIT_REG_MEMs decoded before
                    // the execution thread gets to it.
                    u64 d1_label_seq = 0;
                    const auto data_sel = event_eop->data_sel.Value();
                    if (D1LabelPredict() &&
                        (data_sel == DataSelect::Data32Low || data_sel == DataSelect::Data64)) {
                        const u64 done = d1_labels_done.load(std::memory_order_acquire);
                        while (!d1_pending_labels.empty() &&
                               d1_pending_labels.front().seq <= done) {
                            d1_pending_labels.pop_front();
                        }
                        d1_label_seq = ++d1_labels_seq;
                        d1_pending_labels.push_back({d1_label_seq, VAddr(event_eop->Address<u32>()),
                                                     data_sel == DataSelect::Data64
                                                         ? event_eop->DataQWord()
                                                         : event_eop->DataDWord(),
                                                     data_sel == DataSelect::Data64 ? 8u : 4u});
                    }
                    D1Exec([this, packet = *event_eop, d1_label_seq] {
                        D1Trace::Mark("eop");
                        const auto signal = [this, packet, d1_label_seq] {
                            packet.SignalFence(
                                [](void* address, u64 data, u32 num_bytes) {
                                    auto* memory = Core::Memory::Instance();
                                    ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                                },
                                [] {
                                    Platform::IrqC::Instance()->Signal(
                                        Platform::InterruptId::GfxEop);
                                });
                            if (d1_label_seq) {
                                d1_labels_done.store(d1_label_seq, std::memory_order_release);
                            }
                        };
                        if (rasterizer) {
                            rasterizer->OnFence();
                            // D1_LABEL_DEFER: the recording thread writes the label after the
                            // copies queued before it, instead of this thread waiting for them.
                            // (only a label without an interrupt: interrupt handlers may present,
                            // which waits for the recording thread)
                            if (packet.int_sel.Value() == InterruptSelect::None &&
                                rasterizer->D1AfterRecorded(signal)) {
                                return;
                            }
                            if (Vulkan::D1Rec::DeferCopies()) {
                                rasterizer->D1SyncRecorder(); // their copies are made
                            }
                        }
                        packet.SignalFence(
                            [](void* address, u64 data, u32 num_bytes) {
                                auto* memory = Core::Memory::Instance();
                                ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                            },
                            [] {
                                Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop);
                            });
                        if (d1_label_seq) {
                            d1_labels_done.store(d1_label_seq, std::memory_order_release);
                        }
                    });
                    break;
                }
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                event_eop->SignalFence(
                    [](void* address, u64 data, u32 num_bytes) {
                        auto* memory = Core::Memory::Instance();
                        ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                    },
                    [] { Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop); });
                break;
            }
            case PM4ItOpcode::DmaData: {
                const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
                if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                    break;
                }
                if (d1_exec) {
                    // D1_GPU_SPLIT: copies and fills run in order on the execution thread.
                    D1Exec([this, packet = *dma_data] {
                        if (Vulkan::D1Rec::DeferCopies()) {
                            // queued copies may read the memory it writes (D1_CONST_SYNC_RANGE:
                            // only those that do are waited for)
                            if (packet.dst_sel == DmaDataDst::Memory ||
                                packet.dst_sel == DmaDataDst::MemoryUsingL2) {
                                rasterizer->D1SyncRecorderFor(packet.DstAddress<VAddr>(),
                                                              packet.NumBytes());
                            } else {
                                rasterizer->D1SyncRecorder();
                            }
                        }
                        D1RunDmaData(&packet);
                    });
                    if (Vulkan::D1Undo::Enabled()) {
                        // D1_PIPELINE_AHEAD: the lookups after it must see what it wrote
                        D1DrainExec();
                    }
                    break;
                }
                D1RunDmaData(dma_data);
                break;
            }
            case PM4ItOpcode::WriteData: {
                const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
                ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
                const u32 data_size = (header->type3.count.Value() - 2) * 4;
                u64* address = write_data->Address<u64*>();
                if (d1_exec && !write_data->wr_one_addr.Value()) {
                    // D1_GPU_SPLIT: written once the execution thread has run what came before.
                    const auto* src = reinterpret_cast<const u8*>(write_data->data);
                    D1Exec([this, address,
                            bytes = std::vector<u8>(src, src + data_size)]() mutable {
                        if (rasterizer) {
                            rasterizer->OnFence();
                            // D1_LABEL_DEFER: written by the recording thread after its copies
                            if (rasterizer->D1AfterRecorded([address, bytes = std::move(bytes)] {
                                    std::memcpy(address, bytes.data(), bytes.size());
                                })) {
                                return;
                            }
                            if (Vulkan::D1Rec::DeferCopies()) {
                                rasterizer->D1SyncRecorder();
                            }
                        }
                        std::memcpy(address, bytes.data(), bytes.size());
                    });
                    break;
                }
                if (!write_data->wr_one_addr.Value()) {
                    if (rasterizer) {
                        rasterizer->OnFence();
                    }
                    std::memcpy(address, write_data->data, data_size);
                } else {
                    UNREACHABLE();
                }
                break;
            }
            case PM4ItOpcode::CopyData: {
                const auto* copy_data = reinterpret_cast<const PM4CmdCopyData*>(header);
                LOG_WARNING(Render,
                            "unhandled IT_COPY_DATA src_sel = {}, dst_sel = {}, "
                            "count_sel = {}, wr_confirm = {}, engine_sel = {}",
                            u32(copy_data->src_sel.Value()), u32(copy_data->dst_sel.Value()),
                            copy_data->count_sel.Value(), copy_data->wr_confirm.Value(),
                            u32(copy_data->engine_sel.Value()));
                break;
            }
            case PM4ItOpcode::MemSemaphore: {
                const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
                if (mem_semaphore->IsSignaling()) {
                    mem_semaphore->Signal();
                } else {
                    Vulkan::D1DrawPerf::WaitSpin d1_spin;
                    while (!mem_semaphore->Signaled()) {
                        D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::Sema);
                        YIELD_GFX();
                    }
                    mem_semaphore->Decrement();
                }
                break;
            }
            case PM4ItOpcode::AcquireMem: {
                // const auto* acquire_mem = reinterpret_cast<PM4CmdAcquireMem*>(header);
                break;
            }
            case PM4ItOpcode::Rewind: {
                if (!rasterizer) {
                    break;
                }
                const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
                Vulkan::D1DrawPerf::WaitSpin d1_spin;
                while (!rewind->Valid()) {
                    D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::Rewind);
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::WaitRegMem: {
                const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
                // ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
                // Optimization: VO label waits are special because the emulator
                // will write to the label when presentation is finished. So if
                // there are no other submits to yield to we can sleep the thread
                // instead and allow other tasks to run.
                const u64* wait_addr = wait_reg_mem->Address<u64*>();
                if (vo_port->IsVoLabel(wait_addr) &&
                    num_submits == mapped_queues[GfxQueueId].submits.size()) {
                    Vulkan::D1DrawPerf::SplitScope d1_volabel{
                        Vulkan::D1DrawPerf::SplitCat::VoLabel};
                    vo_port->WaitVoLabel([&] { return wait_reg_mem->Test(regs.reg_array); });
                    break;
                }
                if (D1WaitSatisfiedAhead(wait_reg_mem)) {
                    break; // D1_LABEL_PREDICT
                }
                Vulkan::D1DrawPerf::WaitSpin d1_spin;
                D1Trace::Scope d1_trace{"wait_reg_mem", u64(uintptr_t(wait_addr))};
                while (!wait_reg_mem->Test(regs.reg_array)) {
                    D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::RegMem);
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::IndirectBuffer: {
                const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
                if (indirect_buffer->chain) {
                    // A chained buffer replaces the current one: the CP never comes back to the
                    // rest of this buffer, which in reused segments still holds old commands.
                    dcb = {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size};
                    base_addr = reinterpret_cast<uintptr_t>(dcb.data());
                    continue;
                }
                Vulkan::D1DrawPerf::Count(Vulkan::D1DrawPerf::Counter::GuestCommandBuffers);
                auto task = ProcessGraphics(
                    {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size});
                SCOPE_EXIT {
                    task.handle.destroy();
                };
                RESUME_GFX(task);

                while (!task.handle.done()) {
                    YIELD_GFX();
                    RESUME_GFX(task);
                }
                break;
            }
            case PM4ItOpcode::IncrementDeCounter: {
                ++cblock.de_count;
                break;
            }
            case PM4ItOpcode::WaitOnCeCounter: {
                Vulkan::D1DrawPerf::WaitSpin d1_spin;
                while (cblock.ce_count <= cblock.de_count) {
                    d1_spin.Spin(false);
                    Vulkan::D1DrawPerf::NoteWait(Vulkan::D1DrawPerf::WaitKind::CeOnce,
                                                 d1_spin.Spins());
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::PfpSyncMe: {
                break;
            }
            case PM4ItOpcode::StrmoutBufferUpdate: {
                const auto* strmout = reinterpret_cast<const PM4CmdStrmoutBufferUpdate*>(header);
                const u32 buf_idx = strmout->buffer_select.Value();
                LOG_DEBUG(Render,
                          "IT_STRMOUT_BUFFER_UPDATE buffer_select = {}, source_select = {}, "
                          "update_memory = {}",
                          buf_idx, magic_enum::enum_name(strmout->source_select.Value()),
                          strmout->update_memory.Value());
                u32 offset = vgt_strmout_buffer_filled_size[buf_idx];
                switch (strmout->source_select.Value()) {
                case SourceSelect::BufferOffset:
                    offset = strmout->buffer_offset;
                    break;
                case SourceSelect::VgtStrmoutBufferFilledSize:
                    offset = vgt_strmout_buffer_filled_size[buf_idx];
                    break;
                case SourceSelect::SrcAddress: {
                    const VAddr src_addr = strmout->SrcAddress<VAddr>();
                    auto* memory = Core::Memory::Instance();
                    if (src_addr && memory && memory->IsValidMapping(src_addr, sizeof(offset))) {
                        std::memcpy(&offset, reinterpret_cast<const void*>(src_addr),
                                    sizeof(offset));
                    }
                    break;
                }
                case SourceSelect::None:
                    break;
                }
                if (strmout->source_select.Value() != SourceSelect::None) {
                    vgt_strmout_buffer_filled_size[buf_idx] = offset;
                }
                if (strmout->update_memory.Value()) {
                    const VAddr dst_addr = strmout->DstAddress<VAddr>();
                    auto* memory = Core::Memory::Instance();
                    if (dst_addr && memory && memory->IsValidMapping(dst_addr, sizeof(offset))) {
                        std::memcpy(reinterpret_cast<void*>(dst_addr),
                                    &vgt_strmout_buffer_filled_size[buf_idx], sizeof(offset));
                    }
                }
                regs.cp_strmout_cntl.offset_update_done = 1;
                D1RegsWritten(regs.cp_strmout_cntl);
                break;
            }
            case PM4ItOpcode::GetLodStats: {
                const auto* get_lod = reinterpret_cast<const PM4CmdGetLodStats*>(header);
                HandleGetLodStats(get_lod);
                break;
            }
            case PM4ItOpcode::CondExec: {
                const auto* cond_exec = reinterpret_cast<const PM4CmdCondExec*>(header);
                if (cond_exec->command.Value() != 0) {
                    LOG_WARNING(Render, "IT_COND_EXEC used a reserved command");
                }
                const auto skip = *cond_exec->Address() == false;
                if (skip) {
                    dcb = NextPacket(dcb,
                                     header->type3.NumWords() + 1 + cond_exec->exec_count.Value());
                    continue;
                }
                break;
            }
            default:
                UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                                static_cast<u32>(opcode), count);
            }
            // The size read before running the packet: a flip or an EOP interrupt lets the guest
            // reuse this buffer while we are still on it, so the header may be gone by now.
            dcb = NextPacket(dcb, count + 1);
            break;
        }
    }

    FIBER_EXIT;
}

template <bool is_indirect>
Liverpool::Task Liverpool::ProcessCompute(std::span<const u32> acb, u32 vqid) {
    FIBER_ENTER(acb_task_name[vqid]);
    auto& queue = asc_queues[{vqid}];

    struct IndirectPatch {
        const PM4Header* header;
        VAddr indirect_addr;
    };
    boost::container::small_vector<IndirectPatch, 4> indirect_patches;

    auto base_addr = reinterpret_cast<VAddr>(acb.data());
    size_t acb_size = acb.size_bytes();
    while (!acb.empty()) {
        ProcessCommands();

        auto* header = reinterpret_cast<const PM4Header*>(acb.data());
        u32 next_dw_off = header->type3.NumWords() + 1;

        // If we have a buffered packet, use it.
        if (queue.tmp_dwords > 0) [[unlikely]] {
            header = reinterpret_cast<const PM4Header*>(queue.tmp_packet.data());
            next_dw_off = header->type3.NumWords() + 1 - queue.tmp_dwords;
            std::memcpy(queue.tmp_packet.data() + queue.tmp_dwords, acb.data(),
                        next_dw_off * sizeof(u32));
            queue.tmp_dwords = 0;
        }

        // If the packet is split across ring boundary, buffer until next submission
        if (next_dw_off > acb.size()) [[unlikely]] {
            std::memcpy(queue.tmp_packet.data(), acb.data(), acb.size_bytes());
            queue.tmp_dwords = acb.size();
            if constexpr (!is_indirect) {
                *queue.read_addr += acb.size();
                *queue.read_addr %= queue.ring_size_dw;
            }
            break;
        }

        if (header->type == 2) {
            // Type-2 packet are used for padding purposes
            next_dw_off = 1;
            acb = NextPacket(acb, next_dw_off);
            if constexpr (!is_indirect) {
                *queue.read_addr += next_dw_off;
                *queue.read_addr %= queue.ring_size_dw;
            }
            continue;
        }

        if (header->type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", header->type.Value());
        }

        const PM4ItOpcode opcode = header->type3.opcode;
        if (d1_exec) {
            if (D1ExecMustDrain(opcode, header, false)) {
                D1CountDrain(opcode);
                D1DrainExec(); // D1_GPU_SPLIT
            }
        } else if (Vulkan::D1Rec::DeferCopies()) {
            D1DrainRecorder(opcode, header);
        }

        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::IndirectBuffer: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            if constexpr (is_indirect) {
                if (indirect_buffer->chain) {
                    // As for graphics, a chained buffer replaces the current one.
                    acb = {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size};
                    base_addr = reinterpret_cast<VAddr>(acb.data());
                    acb_size = acb.size_bytes();
                    continue;
                }
            }
            auto task = ProcessCompute<true>(
                {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size}, vqid);
            SCOPE_EXIT {
                task.handle.destroy();
            };
            RESUME_ASC(task, vqid);

            while (!task.handle.done()) {
                YIELD_ASC(vqid);
                RESUME_ASC(task, vqid);
            }
            break;
        }
        case PM4ItOpcode::DmaData: {
            const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
            if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                break;
            }
            ASSERT(dma_data->command.das == 0);
            if (dma_data->src_sel == DmaDataSrc::Data && dma_data->dst_sel == DmaDataDst::Gds) {
                rasterizer->FillBuffer(dma_data->dst_addr_lo, dma_data->NumBytes(), dma_data->data,
                                       true);
            } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                        dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                       dma_data->dst_sel == DmaDataDst::Gds) {
                rasterizer->CopyBuffer(dma_data->dst_addr_lo, dma_data->SrcAddress<VAddr>(),
                                       dma_data->NumBytes(), true, false);
            } else if (dma_data->src_sel == DmaDataSrc::Data &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                rasterizer->FillBuffer(dma_data->DstAddress<VAddr>(), dma_data->NumBytes(),
                                       dma_data->data, false);
            } else if (dma_data->src_sel == DmaDataSrc::Gds &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->src_addr_lo,
                                       dma_data->NumBytes(), false, true);
            } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                        dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                const u32 num_bytes = dma_data->NumBytes();
                const VAddr src_addr = dma_data->SrcAddress<VAddr>();
                const VAddr dst_addr = dma_data->DstAddress<VAddr>();
                const PM4Header* header =
                    reinterpret_cast<const PM4Header*>(dst_addr - sizeof(PM4Header));
                if (dst_addr >= base_addr && dst_addr < base_addr + acb_size &&
                    num_bytes == sizeof(PM4CmdDispatchIndirect::GroupDimensions) &&
                    header->type == 3 && header->type3.opcode == PM4ItOpcode::DispatchDirect) {
                    indirect_patches.emplace_back(header, src_addr);
                } else {
                    rasterizer->CopyBuffer(dst_addr, src_addr, num_bytes, false, false);
                }
            } else {
                UNREACHABLE_MSG("WriteData src_sel = {}, dst_sel = {}", u32(dma_data->src_sel),
                                u32(dma_data->dst_sel));
            }
            break;
        }
        case PM4ItOpcode::AcquireMem: {
            break;
        }
        case PM4ItOpcode::Rewind: {
            if (!rasterizer) {
                break;
            }
            const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
            Vulkan::D1DrawPerf::WaitSpin d1_spin;
            while (!rewind->Valid()) {
                D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::Rewind);
                YIELD_ASC(vqid);
            }
            break;
        }
        case PM4ItOpcode::SetShReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
            const auto set_size = (header->type3.NumWords() - 1) * sizeof(u32);

            if (set_data->reg_offset >= 0x200 &&
                set_data->reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
                ASSERT(set_size <= sizeof(ComputeProgram));
                auto* addr = reinterpret_cast<u32*>(&mapped_queues[vqid + 1].cs_state) +
                             (set_data->reg_offset - 0x200);
                std::memcpy(addr, header + 2, set_size);
            } else {
                std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset],
                            header + 2, set_size);
                D1RegsWritten(Regs::ShRegWordOffset + set_data->reg_offset, set_size / 4);
            }
            break;
        }
        case PM4ItOpcode::SetQueueReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetQueueReg*>(header);
            LOG_WARNING(Render, "Encountered compute SetQueueReg: vqid = {}, reg_offset = {:#x}",
                        set_data->vqid.Value(), set_data->reg_offset.Value());
            break;
        }
        case PM4ItOpcode::DispatchDirect: {
            const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
            if (auto it = std::ranges::find(indirect_patches, header, &IndirectPatch::header);
                it != indirect_patches.end()) {
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                rasterizer->DispatchIndirect(it->indirect_addr, 0, size);
                break;
            }
            auto& cs_program = GetCsRegs();
            cs_program.dim_x = dispatch_direct->dim_x;
            cs_program.dim_y = dispatch_direct->dim_y;
            cs_program.dim_z = dispatch_direct->dim_z;
            cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchDirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchDirect(); });
            break;
        }
        case PM4ItOpcode::DispatchIndirect: {
            const auto* dispatch_indirect =
                reinterpret_cast<const PM4CmdDispatchIndirectMec*>(header);
            auto& cs_program = GetCsRegs();
            const auto ib_address = dispatch_indirect->Address<VAddr>();
            const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchIndirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchIndirect(ib_address, 0, size); });
            break;
        }
        case PM4ItOpcode::WriteData: {
            const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
            ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
            const u32 data_size = (header->type3.count.Value() - 2) * 4;
            if (!write_data->wr_one_addr.Value()) {
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                std::memcpy(write_data->Address<void*>(), write_data->data, data_size);
            } else {
                UNREACHABLE();
            }
            break;
        }
        case PM4ItOpcode::MemSemaphore: {
            const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
            if (mem_semaphore->IsSignaling()) {
                mem_semaphore->Signal();
            } else {
                Vulkan::D1DrawPerf::WaitSpin d1_spin;
                while (!mem_semaphore->Signaled()) {
                    D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::Sema);
                    YIELD_ASC(vqid);
                }
                mem_semaphore->Decrement();
            }
            break;
        }
        case PM4ItOpcode::WaitRegMem: {
            const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
            ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
            Vulkan::D1DrawPerf::WaitSpin d1_spin;
            while (!wait_reg_mem->Test(regs.reg_array)) {
                D1WaitSpin(d1_spin, Vulkan::D1DrawPerf::WaitKind::RegMem);
                YIELD_ASC(vqid);
            }
            break;
        }
        case PM4ItOpcode::ReleaseMem: {
            const auto* release_mem = reinterpret_cast<const PM4CmdReleaseMem*>(header);
            if (rasterizer) {
                rasterizer->OnFence();
            }
            release_mem->SignalFence(
                [pipe_id = queue.pipe_id] {
                    Platform::IrqC::Instance()->Signal(static_cast<Platform::InterruptId>(pipe_id));
                },
                [this](VAddr dst, u16 gds_index, u16 num_dwords) {
                    rasterizer->CopyBuffer(dst, gds_index, num_dwords * sizeof(u32), false, true);
                });
            break;
        }
        case PM4ItOpcode::EventWrite: {
            // const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
            break;
        }
        case PM4ItOpcode::GetLodStats: {
            const auto* get_lod = reinterpret_cast<const PM4CmdGetLodStats*>(header);
            HandleGetLodStats(get_lod);
            break;
        }
        default:
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), header->type3.NumWords());
        }

        acb = NextPacket(acb, next_dw_off);

        if constexpr (!is_indirect) {
            *queue.read_addr += next_dw_off;
            *queue.read_addr %= queue.ring_size_dw;
        }
    }

    FIBER_EXIT;
}

void Liverpool::HandleGetLodStats(const PM4CmdGetLodStats* get_lod) {
    LOG_DEBUG(Render, "IT_GET_LOD_STATS: buffer = {:#x}, offset = {:#x}", get_lod->Address(),
              get_lod->DataOffset());
}

Liverpool::CmdBuffer Liverpool::CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];
    ASSERT_MSG(queue.dcb_buffer.capacity() >= queue.dcb_buffer_offset + dcb.size(),
               "dcb copy buffer out of reserved space");
    ASSERT_MSG(queue.ccb_buffer.capacity() >= queue.ccb_buffer_offset + ccb.size(),
               "ccb copy buffer out of reserved space");

    queue.dcb_buffer.resize(
        std::max(queue.dcb_buffer.size(), queue.dcb_buffer_offset + dcb.size()));
    queue.ccb_buffer.resize(
        std::max(queue.ccb_buffer.size(), queue.ccb_buffer_offset + ccb.size()));

    const u32 prev_dcb_buffer_offset = queue.dcb_buffer_offset;
    const u32 prev_ccb_buffer_offset = queue.ccb_buffer_offset;
    if (!dcb.empty()) {
        std::memcpy(queue.dcb_buffer.data() + queue.dcb_buffer_offset, dcb.data(),
                    dcb.size_bytes());
        queue.dcb_buffer_offset += dcb.size();
        dcb = std::span<const u32>{queue.dcb_buffer.begin() + prev_dcb_buffer_offset,
                                   queue.dcb_buffer.begin() + queue.dcb_buffer_offset};
    }

    if (!ccb.empty()) {
        std::memcpy(queue.ccb_buffer.data() + queue.ccb_buffer_offset, ccb.data(),
                    ccb.size_bytes());
        queue.ccb_buffer_offset += ccb.size();
        ccb = std::span<const u32>{queue.ccb_buffer.begin() + prev_ccb_buffer_offset,
                                   queue.ccb_buffer.begin() + queue.ccb_buffer_offset};
    }

    return std::make_pair(dcb, ccb);
}

void Liverpool::SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];

    if (EmulatorSettings.IsCopyGpuBuffers()) {
        std::tie(dcb, ccb) = CopyCmdBuffers(dcb, ccb);
    }

    auto task = ProcessGraphics(dcb);
    Vulkan::D1DrawPerf::Count(Vulkan::D1DrawPerf::Counter::GuestSubmits);
    {
        std::scoped_lock lock{submit_mutex, queue.m_access};
        if (!ccb.empty()) {
            ce_submits.emplace(ProcessCeUpdate(ccb).handle);
            ++num_submits;
        }
        queue.submits.emplace(task.handle);
        ++num_submits;
        submit_cv.notify_one();
    }
}

void Liverpool::SubmitAsc(u32 gnm_vqid, std::span<const u32> acb) {
    ASSERT_MSG(gnm_vqid > 0 && gnm_vqid < NumTotalQueues, "Invalid virtual ASC queue index");
    auto& queue = mapped_queues[gnm_vqid];

    const auto vqid = gnm_vqid - 1;
    const auto& task = ProcessCompute(acb, vqid);
    {
        std::scoped_lock lock{queue.m_access};
        queue.submits.emplace(task.handle);
    }

    std::scoped_lock lk{submit_mutex};
    num_mapped_queues = std::max(num_mapped_queues, gnm_vqid + 1);
    ++num_submits;
    submit_cv.notify_one();
}

} // namespace AmdGpu
