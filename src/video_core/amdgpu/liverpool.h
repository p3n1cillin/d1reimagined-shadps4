// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>
#include <queue>

#include "common/assert.h"
#include "common/slot_vector.h"
#include "common/types.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/d1_recorder.h"

namespace Vulkan {
class Rasterizer;
struct D1AheadDraw;
} // namespace Vulkan

namespace Libraries::VideoOut {
struct VideoOutPort;
}

namespace AmdGpu {

enum class PM4ItOpcode : u32;
struct PM4DmaData;
struct PM4CmdWaitRegMem;

struct Liverpool {
    static constexpr u32 GfxQueueId = 0u;
    static constexpr u32 NumGfxRings = 1u;     // actually 2, but HP is reserved by system software
    static constexpr u32 NumComputePipes = 7u; // actually 8, but #7 is reserved by system software
    static constexpr u32 NumQueuesPerPipe = 8u;
    static constexpr u32 NumComputeRings = NumComputePipes * NumQueuesPerPipe;
    static constexpr u32 NumTotalQueues = NumGfxRings + NumComputeRings;
    static_assert(NumTotalQueues < 64u); // need to fit into u64 bitmap for ffs

    enum ContextRegs : u32 {
        DbZInfo = 0xA010,
        CbColor0Base = 0xA318,
        CbColor1Base = 0xA327,
        CbColor2Base = 0xA336,
        CbColor3Base = 0xA345,
        CbColor4Base = 0xA354,
        CbColor5Base = 0xA363,
        CbColor6Base = 0xA372,
        CbColor7Base = 0xA381,
        CbColor0Cmask = 0xA31F,
        CbColor1Cmask = 0xA32E,
        CbColor2Cmask = 0xA33D,
        CbColor3Cmask = 0xA34C,
        CbColor4Cmask = 0xA35B,
        CbColor5Cmask = 0xA36A,
        CbColor6Cmask = 0xA379,
        CbColor7Cmask = 0xA388,
    };

    Regs regs{};
    u32 index_buffer_num_indices{};
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> last_cb_extent{};
    CbDbExtent last_db_extent{};

    /// D1_GPU_SPLIT=1: the register state the rasterizer draws with. With the split, draws run on
    /// an execution thread with their own copy, updated in packet order with the registers the
    /// decoder wrote; otherwise these are the decoder's registers.
    Regs& RenderRegs() {
        return d1_exec ? *d1_exec_regs : regs;
    }
    std::array<CbDbExtent, NUM_COLOR_BUFFERS>& RenderCbExtent() {
        return d1_exec ? d1_exec_cb_extent : last_cb_extent;
    }
    CbDbExtent& RenderDbExtent() {
        return d1_exec ? d1_exec_db_extent : last_db_extent;
    }
    /// The decoder or (D1_GPU_SPLIT) the execution thread: the threads that run the rasterizer.
    bool IsGpuThread(std::thread::id id) const {
        // (not the D1_PIPELINE_AHEAD lookup thread: it holds no cache locks, and its writes
        // fault like the game's own)
        return id == gpu_id || (d1_exec && id == d1_exec_id.load());
    }

public:
    explicit Liverpool();
    ~Liverpool();

    void SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb);
    void SubmitAsc(u32 gnm_vqid, std::span<const u32> acb);

    void SubmitDone() noexcept {
        std::scoped_lock lk{submit_mutex};
        mapped_queues[GfxQueueId].ccb_buffer_offset = 0;
        mapped_queues[GfxQueueId].dcb_buffer_offset = 0;
        submit_done = true;
        submit_cv.notify_one();
    }

    void WaitGpuIdle() noexcept {
        std::unique_lock lk{submit_mutex};
        submit_cv.wait(lk, [this] { return num_submits == 0; });
    }

    bool IsGpuIdle() const {
        return num_submits == 0;
    }

    void SetVoPort(Libraries::VideoOut::VideoOutPort* port) {
        vo_port = port;
    }

    void BindRasterizer(Vulkan::Rasterizer* rasterizer_) {
        rasterizer = rasterizer_;
    }

    template <bool wait_done = false>
    void SendCommand(auto&& func) {
        if constexpr (wait_done) {
            std::binary_semaphore sem{0};
            {
                std::scoped_lock lk{submit_mutex};
                command_queue.emplace([&sem, &func] {
                    func();
                    sem.release();
                });
                ++num_commands;
                submit_cv.notify_one();
            }
            sem.acquire();
        } else {
            std::scoped_lock lk{submit_mutex};
            command_queue.emplace(std::move(func));
            ++num_commands;
            submit_cv.notify_one();
        }
    }

    void ReserveCopyBufferSpace() {
        GpuQueue& gfx_queue = mapped_queues[GfxQueueId];
        std::scoped_lock lk(gfx_queue.m_access);
        constexpr size_t GfxReservedSize = 2_MB >> 2;
        gfx_queue.ccb_buffer.reserve(GfxReservedSize);
        gfx_queue.dcb_buffer.reserve(GfxReservedSize);
    }

    inline ComputeProgram& GetCsRegs() {
        return mapped_queues[curr_qid].cs_state;
    }

    struct AscQueueInfo {
        static constexpr size_t Pm4BufferSize = 1024;
        VAddr map_addr;
        u32* read_addr;
        u32 ring_size_dw;
        u32 pipe_id;
        std::array<u32, Pm4BufferSize> tmp_packet;
        u32 tmp_dwords;
    };
    Common::SlotVector<AscQueueInfo> asc_queues{64};

    std::thread::id GetGpuCommandProcessorThread() {
        return gpu_id;
    }

#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId() {
        return gpu_tid;
    }
#endif

private:
    struct Task {
        struct promise_type {
            auto get_return_object() {
                Task task{};
                task.handle = std::coroutine_handle<promise_type>::from_promise(*this);
                return task;
            }
            static constexpr std::suspend_always initial_suspend() noexcept {
                // We want the task to be suspended at start
                return {};
            }
            static constexpr std::suspend_always final_suspend() noexcept {
                return {};
            }
            void unhandled_exception() {
                try {
                    std::rethrow_exception(std::current_exception());
                } catch (const std::exception& e) {
                    UNREACHABLE_MSG("Unhandled exception: {}", e.what());
                }
            }
            void return_void() {}
            struct empty {};
            std::suspend_always yield_value(empty&&) {
                return {};
            }
        };

        using Handle = std::coroutine_handle<promise_type>;
        Handle handle;
    };

    using CmdBuffer = std::pair<std::span<const u32>, std::span<const u32>>;
    CmdBuffer CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb);
    Task ProcessGraphics(std::span<const u32> dcb);
    Task ProcessCeUpdate(std::span<const u32> ccb);
    template <bool is_indirect = false>
    Task ProcessCompute(std::span<const u32> acb, u32 vqid);

    void ProcessCommands();
    void ProcessCeQueue();
    void Process(std::stop_token stoken);
    void HandleGetLodStats(const PM4CmdGetLodStats* get_lod);

    struct GpuQueue {
        std::mutex m_access{};
        std::atomic<u32> dcb_buffer_offset;
        std::atomic<u32> ccb_buffer_offset;
        std::vector<u32> dcb_buffer;
        std::vector<u32> ccb_buffer;
        std::queue<Task::Handle> submits{};
        ComputeProgram cs_state{};
    };
    std::array<GpuQueue, NumTotalQueues> mapped_queues{};
    std::queue<Task::Handle> ce_submits;
    u32 num_mapped_queues{1u}; // GFX is always available

    VAddr indirect_args_addr{};
    u32 num_counter_pairs{};
    u64 pixel_counter{};
    u32 vgt_strmout_buffer_filled_size[4]{};

    struct ConstantEngine {
        [[nodiscard]] u32 Diff() const {
            ASSERT_MSG(ce_count >= de_count, "DE counter is ahead of CE");
            return ce_count - de_count;
        }

        u32 ce_count{};
        u32 de_count{};
        static std::array<u8, 48_KB> constants_heap;
    } cblock{};

    Vulkan::Rasterizer* rasterizer{};

    /// D1_RECORD_COPIES: waits for the recording thread before a packet the game can observe.
    void D1DrainRecorder(PM4ItOpcode opcode, const void* header);

    // D1_GPU_SPLIT: the decoder (this thread) forwards register writes and draws to an execution
    // thread through a command ring; any other packet first waits until the ring is empty.
    void D1StartExec();
    void D1StopExec();
    /// Records that the decoder wrote `count` registers from word `offset`.
    void D1RegsWritten(u32 offset, u32 count) {
        if (d1_exec) {
            d1_pending_regs.push_back({offset, count});
        }
    }
    template <typename T>
    void D1RegsWritten(const T& field) {
        D1RegsWritten(
            static_cast<u32>(reinterpret_cast<const u32*>(&field) - regs.reg_array.data()),
            static_cast<u32>((sizeof(T) + 3) / 4));
    }
    /// Sends the registers written since the last call to the execution thread.
    void D1FlushRegs();
    /// Waits until the execution thread (and the recording thread) have run everything sent.
    void D1DrainExec();
    static void D1ExecSeq(const Vulkan::D1AheadDraw* ahead);
    static bool D1LabelPredict();
    bool D1WaitSatisfiedAhead(const PM4CmdWaitRegMem* wait);
    Vulkan::D1AheadDraw* D1LookAhead();
    void D1FreeAhead(Vulkan::D1AheadDraw* ahead);
    /// D1_PIPELINE_AHEAD: finished D1AheadDraws, reused (allocated on the lookup thread and
    /// freed on the execution thread, each draw's took ~2% of the latter in the allocator)
    std::mutex d1_ahead_pool_mutex;
    std::vector<Vulkan::D1AheadDraw*> d1_ahead_pool;
    /// Whether a packet must wait for the execution thread before the decoder runs it.
    static bool D1ExecMustDrain(PM4ItOpcode opcode, const void* header, bool queue_forwards);
    /// The graphics queue's DMA_DATA body (on the decoder, or forwarded to the execution thread).
    void D1RunDmaData(const PM4DmaData* dma_data);
    /// D1_DRAW_STATS: counts the packets that drain the execution thread, logged every 5 s.
    void D1CountDrain(PM4ItOpcode opcode);
    /// Runs `fn` on the execution thread after the registers written so far.
    template <typename F>
    void D1Exec(F&& fn) {
        D1FlushRegs();
        if (d1_look) {
            // D1_PIPELINE_AHEAD: through the lookup thread, which passes it on in order.
            D1EmitLook([this, fn = std::forward<F>(fn)]() mutable { D1EmitExec(std::move(fn)); });
            return;
        }
        D1EmitExec(std::forward<F>(fn));
    }
    /// Queues `fn` on the execution thread's ring as is (the producer: the decoder, or with
    /// D1_PIPELINE_AHEAD the lookup thread).
    template <typename F>
    void D1EmitExec(F&& fn) {
        struct Command {
            std::decay_t<F> fn;
            void operator()() {
                fn();
            }
        };
        d1_exec->Emit<Command>(std::forward<F>(fn));
        d1_exec->Publish();
    }
    /// D1_PIPELINE_AHEAD: queues `fn` on the lookup thread.
    template <typename F>
    void D1EmitLook(F&& fn) {
        struct Command {
            std::decay_t<F> fn;
            void operator()() {
                fn();
            }
        };
        d1_look->Emit<Command>(std::forward<F>(fn));
        d1_look->Publish();
    }
    /// A draw: `fn(ahead)` runs on the execution thread; with D1_PIPELINE_AHEAD the lookup thread
    /// looks its pipeline up first, on its registers.
    template <typename F>
    void D1ExecDraw(F&& fn) {
        D1FlushRegs();
        if (d1_look) {
            D1EmitLook([this, fn = std::forward<F>(fn)]() mutable {
                Vulkan::D1AheadDraw* ahead = D1LookAhead(); // freed after the draw
                D1EmitExec([this, fn = std::move(fn), ahead]() mutable {
                    D1ExecSeq(ahead);
                    fn(ahead);
                    D1FreeAhead(ahead);
                });
            });
            return;
        }
        D1EmitExec([fn = std::forward<F>(fn)]() mutable { fn(nullptr); });
    }
    void D1CheckForwarded();

    struct D1RegRange {
        u32 offset;
        u32 count;
    };
    std::unique_ptr<Vulkan::D1Rec::Recorder> d1_exec;
    std::unique_ptr<Regs> d1_exec_regs; ///< the execution thread's registers
    /// D1_LABEL_PREDICT: label writes of end-of-pipe events sent to the execution thread and not
    /// yet run there (decoder only), and the last one it has run.
    struct D1PendingLabel {
        u64 seq;
        VAddr addr;
        u64 value;
        u32 size;
    };
    std::deque<D1PendingLabel> d1_pending_labels;
    u64 d1_labels_seq = 0;
    std::atomic<u64> d1_labels_done{0};
    /// D1_PIPELINE_AHEAD: the lookup thread between the decoder and the execution thread, and
    /// its registers (it applies register writes, looks pipelines up and writes CE RAM dumps)
    std::unique_ptr<Vulkan::D1Rec::Recorder> d1_look;
    std::unique_ptr<Regs> d1_look_regs;
    std::atomic<std::thread::id> d1_look_id{};
    std::unique_ptr<Regs> d1_fwd_regs; ///< the decoder's copy of what it has forwarded (checks)
    std::array<CbDbExtent, NUM_COLOR_BUFFERS> d1_exec_cb_extent{};
    CbDbExtent d1_exec_db_extent{};
    std::vector<D1RegRange> d1_pending_regs;
    bool d1_extents_dirty = false;
    u32 d1_forwards = 0;
    std::atomic<std::thread::id> d1_exec_id{};
    std::array<u32, 256> d1_drain_counts{};
    std::chrono::steady_clock::time_point d1_drain_logged{};
    Libraries::VideoOut::VideoOutPort* vo_port{};
    const bool guest_markers_enabled;
    std::jthread process_thread{};
    std::atomic<u32> num_submits{};
    std::atomic<u32> num_commands{};
    std::atomic<bool> submit_done{};
    std::mutex submit_mutex;
    std::condition_variable_any submit_cv;
    std::queue<Common::UniqueFunction<void>> command_queue{};
    std::thread::id gpu_id;
#ifdef __linux__
    u32 gpu_tid;
#endif
    s32 curr_qid{-1};
};

} // namespace AmdGpu
