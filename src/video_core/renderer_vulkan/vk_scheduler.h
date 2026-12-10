// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <queue>

#include "common/interval_set.h"
#include "common/unique_function.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#include "video_core/renderer_vulkan/d1_recorder.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "vulkan/vulkan.hpp"

namespace tracy {
class VkCtxScope;
}

namespace Vulkan {

class Instance;

struct RenderAttachment {
    vk::ImageView image_view;
    vk::ImageLayout image_layout;
    std::array<u32, 4> clear_value;
    union {
        u32 is_clear;
        struct {
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
    };
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u16 num_color_attachments;

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

struct SubmitInfo {
    std::array<vk::Semaphore, 4> wait_semas;
    std::array<u64, 4> wait_ticks;
    std::array<vk::Semaphore, 4> signal_semas;
    std::array<u64, 4> signal_ticks;
    vk::Fence fence;
    u32 num_wait_semas;
    u32 num_signal_semas;

    void AddWait(vk::Semaphore semaphore, u64 tick = 1) {
        wait_semas[num_wait_semas] = semaphore;
        wait_ticks[num_wait_semas++] = tick;
    }

    void AddSignal(vk::Semaphore semaphore, u64 tick = 1) {
        signal_semas[num_signal_semas] = semaphore;
        signal_ticks[num_signal_semas++] = tick;
    }

    void AddSignal(vk::Fence fence) {
        this->fence = fence;
    }
};

using Viewports = boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS>;
using Scissors = boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS>;
using ColorWriteMasks = std::array<vk::ColorComponentFlags, AmdGpu::NUM_COLOR_BUFFERS>;
struct StencilOps {
    vk::StencilOp fail_op{};
    vk::StencilOp pass_op{};
    vk::StencilOp depth_fail_op{};
    vk::CompareOp compare_op{};

    bool operator==(const StencilOps& other) const {
        return fail_op == other.fail_op && pass_op == other.pass_op &&
               depth_fail_op == other.depth_fail_op && compare_op == other.compare_op;
    }
};
/// D1 (D1_GPU_THREADS): the dynamic state's values and dirty flags, without the bind filters, so
/// a draw can hand a copy to the recording thread.
struct DynamicValues {
    struct {
        bool viewports : 1;
        bool scissors : 1;

        bool depth_test_enabled : 1;
        bool depth_write_enabled : 1;
        bool depth_compare_op : 1;

        bool depth_bounds_test_enabled : 1;
        bool depth_bounds : 1;

        bool depth_bias_enabled : 1;
        bool depth_bias : 1;

        bool stencil_test_enabled : 1;
        bool stencil_front_ops : 1;
        bool stencil_front_reference : 1;
        bool stencil_front_write_mask : 1;
        bool stencil_front_compare_mask : 1;
        bool stencil_back_ops : 1;
        bool stencil_back_reference : 1;
        bool stencil_back_write_mask : 1;
        bool stencil_back_compare_mask : 1;

        bool primitive_restart_enable : 1;
        bool rasterizer_discard_enable : 1;
        bool cull_mode : 1;
        bool front_face : 1;

        bool blend_constants : 1;
        bool color_write_masks : 1;
        bool line_width : 1;
        bool feedback_loop_enabled : 1;
    } dirty_state{};

    Viewports viewports{};
    Scissors scissors{};

    bool depth_test_enabled{};
    bool depth_write_enabled{};
    vk::CompareOp depth_compare_op{};

    bool depth_bounds_test_enabled{};
    float depth_bounds_min{};
    float depth_bounds_max{};

    bool depth_bias_enabled{};
    float depth_bias_constant{};
    float depth_bias_clamp{};
    float depth_bias_slope{};

    bool stencil_test_enabled{};
    StencilOps stencil_front_ops{};
    u32 stencil_front_reference{};
    u32 stencil_front_write_mask{};
    u32 stencil_front_compare_mask{};
    StencilOps stencil_back_ops{};
    u32 stencil_back_reference{};
    u32 stencil_back_write_mask{};
    u32 stencil_back_compare_mask{};

    bool primitive_restart_enable{};
    bool rasterizer_discard_enable{};
    vk::CullModeFlags cull_mode{};
    vk::FrontFace front_face{};

    std::array<float, 4> blend_constants{};
    ColorWriteMasks color_write_masks{};
    float line_width{};
    bool feedback_loop_enabled{};

    /// Records the dirty state into `cmdbuf` (a vk::CommandBuffer, or D1NullCmd to only clear the
    /// flags the same way) and clears the flags it recorded.
    template <typename Cmd>
    void CommitTo(const Instance& instance, const Cmd& cmdbuf);

    bool AnyDirty() const {
        std::array<std::byte, sizeof(dirty_state)> bytes;
        std::memcpy(bytes.data(), &dirty_state, sizeof(dirty_state));
        return std::ranges::any_of(bytes, [](std::byte b) { return b != std::byte{0}; });
    }
};

/// D1 (D1_GPU_THREADS): takes every command DynamicValues::CommitTo can record and records none.
struct D1NullCmd {
    template <typename... Args>
    void setViewportWithCount(Args&&...) const {}
    template <typename... Args>
    void setScissorWithCount(Args&&...) const {}
    template <typename... Args>
    void setDepthTestEnable(Args&&...) const {}
    template <typename... Args>
    void setDepthWriteEnable(Args&&...) const {}
    template <typename... Args>
    void setDepthCompareOp(Args&&...) const {}
    template <typename... Args>
    void setDepthBoundsTestEnable(Args&&...) const {}
    template <typename... Args>
    void setDepthBounds(Args&&...) const {}
    template <typename... Args>
    void setDepthBiasEnable(Args&&...) const {}
    template <typename... Args>
    void setDepthBias(Args&&...) const {}
    template <typename... Args>
    void setStencilTestEnable(Args&&...) const {}
    template <typename... Args>
    void setStencilOp(Args&&...) const {}
    template <typename... Args>
    void setStencilReference(Args&&...) const {}
    template <typename... Args>
    void setStencilWriteMask(Args&&...) const {}
    template <typename... Args>
    void setStencilCompareMask(Args&&...) const {}
    template <typename... Args>
    void setPrimitiveRestartEnable(Args&&...) const {}
    template <typename... Args>
    void setRasterizerDiscardEnable(Args&&...) const {}
    template <typename... Args>
    void setCullMode(Args&&...) const {}
    template <typename... Args>
    void setFrontFace(Args&&...) const {}
    template <typename... Args>
    void setBlendConstants(Args&&...) const {}
    template <typename... Args>
    void setColorWriteMaskEXT(Args&&...) const {}
    template <typename... Args>
    void setLineWidth(Args&&...) const {}
    template <typename... Args>
    void setAttachmentFeedbackLoopEnableEXT(Args&&...) const {}
};

struct DynamicState : DynamicValues {
    /// D1 (D1_DRAW_FAST): what the current command buffer already has bound, so that a bind which
    /// repeats it is not recorded again. Forgotten with the dynamic state: on a new command buffer,
    /// and after host passes bind their own pipelines (blit helper).
    struct D1Binds {
        static constexpr std::size_t MaxVertexInputs = 32; // MaxVertexBufferCount
        D1DrawPerf::LastValue<u64> graphics_pipeline;
        D1DrawPerf::LastList<vk::VertexInputBindingDescription2EXT, MaxVertexInputs>
            vertex_bindings;
        D1DrawPerf::LastList<vk::VertexInputAttributeDescription2EXT, MaxVertexInputs>
            vertex_attributes;
        D1DrawPerf::LastList<D1DrawPerf::VertexBufferBind, MaxVertexInputs> vertex_buffers;
        D1DrawPerf::LastValue<D1DrawPerf::IndexBufferBind> index_buffer;
        u64 epoch = 0; ///< D1_GEOMETRY_MEMO: counts the invalidations

        void Invalidate() {
            ++epoch;
            graphics_pipeline.Invalidate();
            vertex_bindings.Invalidate();
            vertex_attributes.Invalidate();
            vertex_buffers.Invalidate();
            index_buffer.Invalidate();
        }
    } d1_binds;

    /// Commits the dynamic state to the provided command buffer.
    void Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
        CommitTo(instance, cmdbuf);
    }

    /// Invalidates all dynamic state to be flushed into the next command buffer.
    void Invalidate() {
        std::memset(&dirty_state, 0xFF, sizeof(dirty_state));
        d1_binds.Invalidate();
        if (d1_also) {
            d1_also->Invalidate(); // D1_DEFER_DYNAMIC_STATE: the recording thread's copy
        }
    }

    /// D1_DEFER_DYNAMIC_STATE: every value is sent again on the next commit.
    void D1MarkAllDirty() {
        std::memset(&dirty_state, 0xFF, sizeof(dirty_state));
    }

    DynamicState* d1_also{}; ///< invalidated with this one

    void SetViewports(const Viewports& viewports_) {
        if (!std::ranges::equal(viewports, viewports_)) {
            viewports = viewports_;
            dirty_state.viewports = true;
        }
    }

    void SetScissors(const Scissors& scissors_) {
        if (!std::ranges::equal(scissors, scissors_)) {
            scissors = scissors_;
            dirty_state.scissors = true;
        }
    }

    void SetDepthTestEnabled(const bool enabled) {
        if (depth_test_enabled != enabled) {
            depth_test_enabled = enabled;
            dirty_state.depth_test_enabled = true;
        }
    }

    void SetDepthWriteEnabled(const bool enabled) {
        if (depth_write_enabled != enabled) {
            depth_write_enabled = enabled;
            dirty_state.depth_write_enabled = true;
        }
    }

    void SetDepthCompareOp(const vk::CompareOp compare_op) {
        if (depth_compare_op != compare_op) {
            depth_compare_op = compare_op;
            dirty_state.depth_compare_op = true;
        }
    }

    void SetDepthBoundsTestEnabled(const bool enabled) {
        if (depth_bounds_test_enabled != enabled) {
            depth_bounds_test_enabled = enabled;
            dirty_state.depth_bounds_test_enabled = true;
        }
    }

    void SetDepthBounds(const float min, const float max) {
        if (depth_bounds_min != min || depth_bounds_max != max) {
            depth_bounds_min = min;
            depth_bounds_max = max;
            dirty_state.depth_bounds = true;
        }
    }

    void SetDepthBiasEnabled(const bool enabled) {
        if (depth_bias_enabled != enabled) {
            depth_bias_enabled = enabled;
            dirty_state.depth_bias_enabled = true;
        }
    }

    void SetDepthBias(const float constant, const float clamp, const float slope) {
        if (depth_bias_constant != constant || depth_bias_clamp != clamp ||
            depth_bias_slope != slope) {
            depth_bias_constant = constant;
            depth_bias_clamp = clamp;
            depth_bias_slope = slope;
            dirty_state.depth_bias = true;
        }
    }

    void SetStencilTestEnabled(const bool enabled) {
        if (stencil_test_enabled != enabled) {
            stencil_test_enabled = enabled;
            dirty_state.stencil_test_enabled = true;
        }
    }

    void SetStencilOps(const StencilOps& front_ops, const StencilOps& back_ops) {
        if (stencil_front_ops != front_ops) {
            stencil_front_ops = front_ops;
            dirty_state.stencil_front_ops = true;
        }
        if (stencil_back_ops != back_ops) {
            stencil_back_ops = back_ops;
            dirty_state.stencil_back_ops = true;
        }
    }

    void SetStencilReferences(const u32 front_reference, const u32 back_reference) {
        if (stencil_front_reference != front_reference) {
            stencil_front_reference = front_reference;
            dirty_state.stencil_front_reference = true;
        }
        if (stencil_back_reference != back_reference) {
            stencil_back_reference = back_reference;
            dirty_state.stencil_back_reference = true;
        }
    }

    void SetStencilWriteMasks(const u32 front_write_mask, const u32 back_write_mask) {
        if (stencil_front_write_mask != front_write_mask) {
            stencil_front_write_mask = front_write_mask;
            dirty_state.stencil_front_write_mask = true;
        }
        if (stencil_back_write_mask != back_write_mask) {
            stencil_back_write_mask = back_write_mask;
            dirty_state.stencil_back_write_mask = true;
        }
    }

    void SetStencilCompareMasks(const u32 front_compare_mask, const u32 back_compare_mask) {
        if (stencil_front_compare_mask != front_compare_mask) {
            stencil_front_compare_mask = front_compare_mask;
            dirty_state.stencil_front_compare_mask = true;
        }
        if (stencil_back_compare_mask != back_compare_mask) {
            stencil_back_compare_mask = back_compare_mask;
            dirty_state.stencil_back_compare_mask = true;
        }
    }

    void SetPrimitiveRestartEnabled(const bool enabled) {
        if (primitive_restart_enable != enabled) {
            primitive_restart_enable = enabled;
            dirty_state.primitive_restart_enable = true;
        }
    }

    void SetCullMode(const vk::CullModeFlags cull_mode_) {
        if (cull_mode != cull_mode_) {
            cull_mode = cull_mode_;
            dirty_state.cull_mode = true;
        }
    }

    void SetFrontFace(const vk::FrontFace front_face_) {
        if (front_face != front_face_) {
            front_face = front_face_;
            dirty_state.front_face = true;
        }
    }

    void SetBlendConstants(const std::array<float, 4> blend_constants_) {
        if (blend_constants != blend_constants_) {
            blend_constants = blend_constants_;
            dirty_state.blend_constants = true;
        }
    }

    void SetRasterizerDiscardEnabled(const bool enabled) {
        if (rasterizer_discard_enable != enabled) {
            rasterizer_discard_enable = enabled;
            dirty_state.rasterizer_discard_enable = true;
        }
    }

    void SetColorWriteMasks(const ColorWriteMasks& color_write_masks_) {
        if (!std::ranges::equal(color_write_masks, color_write_masks_)) {
            color_write_masks = color_write_masks_;
            dirty_state.color_write_masks = true;
        }
    }

    void SetLineWidth(const float width) {
        if (line_width != width) {
            line_width = width;
            dirty_state.line_width = true;
        }
    }

    void SetAttachmentFeedbackLoopEnabled(const bool enabled) {
        if (feedback_loop_enabled != enabled) {
            feedback_loop_enabled = enabled;
            dirty_state.feedback_loop_enabled = true;
        }
    }
};

using SessionFunc = Common::UniqueFunction<void>;
using SubmitFunc = Common::UniqueFunction<void, SubmitInfo&>;

class Scheduler {
public:
    explicit Scheduler(const Instance& instance);
    ~Scheduler();

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush(SubmitInfo& info);

    /// Sends the current execution context to the GPU
    /// and increments the scheduler timeline semaphore.
    void Flush();

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish();

    /// Waits for the given tick to trigger on the GPU.
    void Wait(u64 tick);

    /// Attempts to execute operations whose tick the GPU has caught up with.
    void PopPendingOperations();

    /// Starts a new rendering scope with provided state.
    void BeginRendering(const RenderState& new_state);

    /// Ends current rendering scope.
    void EndRendering();

    /// Starts a new session.
    void BeginSession();

    /// Returns the current command buffer used for uploads.
    vk::CommandBuffer UploadCommandBuffer();

    /// Sets a function to be called on every session finalization.
    void SetSessionCallback(SessionFunc&& on_session) {
        this->on_session = std::move(on_session);
    }

    /// Sets a function to be called on every scheduler submission.
    void SetSubmitCallback(SubmitFunc&& on_submit) {
        this->on_submit = std::move(on_submit);
    }

    /// Returns the current render state.
    const RenderState& GetRenderState() const {
        return render_state;
    }

    /// Returns the current pipeline dynamic state tracking.
    DynamicState& GetDynamicState() {
        return dynamic_state;
    }

    /// D1_DEFER_DYNAMIC_STATE: the dynamic state the recording thread computes and records.
    DynamicState& D1RecDynamicState() {
        return d1_rec_dynamic_state;
    }

    /// Returns the current command buffer. D1_GPU_THREADS: first waits until the recording thread
    /// has recorded everything queued, and records directly until the next draw starts.
    vk::CommandBuffer CommandBuffer() const {
        D1Sync();
        return sessions.back().primary;
    }

    /// D1_GPU_THREADS: from here until something takes CommandBuffer(), the draw path's commands
    /// (D1Cmd) go to the recording thread. Only the rasterizer's draws call this.
    void D1BeginDeferred();

    /// D1_DRAW_STATS=2: counts the callers that made the recording thread be waited for and
    /// logs the most frequent every 5 s (image offsets, as D1_GPU_PROFILE).
    static void D1NoteWait();

    /// D1_GPU_THREADS: the recorder while commands are being deferred, else null.
    /// D1_GPU_THREADS: the recording thread's queue, null before the first draw.
    D1Rec::Recorder* D1RecorderOrNull() const {
        return d1_recorder.get();
    }

    D1Rec::Recorder* D1Deferring() const {
        return d1_deferring ? d1_recorder.get() : nullptr;
    }

    /// D1_GPU_THREADS: the command buffer queued commands are recorded into (no sync).
    vk::CommandBuffer D1Primary() const {
        return sessions.back().primary;
    }

    /// D1_GPU_THREADS: waits for the recording thread and stops deferring.
    void D1Sync() const {
        if (d1_recorder) {
            d1_deferring = false;
            if (d1_recorder->Sync()) {
                D1DrawPerf::Count(D1DrawPerf::Counter::RecorderWaits);
                D1NoteWait();
            }
        }
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return work_semaphore.CurrentTick();
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) noexcept {
        if (work_semaphore.IsFree(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsFree(tick);
    }

    /// Returns the scheduler timeline semaphore.
    [[nodiscard]] Semaphore* GetWorkSemaphore() noexcept {
        return &work_semaphore;
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Will be run when submitting or calling PopPendingOperations.
    void DeferOperation(Common::UniqueFunction<void>&& func) {
        std::unique_lock lk(pending_ops_mutex);
        pending_ops_empty.store(false, std::memory_order_relaxed);
        pending_ops.emplace(std::move(func), CurrentTick());
    }

    /// Defers an operation until the gpu has reached the current cpu tick.
    /// Runs as soon as possible in another thread.
    void DeferPriorityOperation(Common::UniqueFunction<void>&& func) {
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops.emplace(std::move(func), CurrentTick());
        }
        priority_pending_ops_cv.notify_one();
    }

    static std::mutex submit_mutex;

private:
    void EndSession();

    void SubmitExecution(SubmitInfo& info);

    void PriorityPendingOpsThread(std::stop_token stoken);

    const Instance& instance;
    Semaphore work_semaphore;
    CommandPool command_pool;
    DynamicState dynamic_state;
    DynamicState d1_rec_dynamic_state; ///< D1_DEFER_DYNAMIC_STATE

public:
    u64 d1_pass_draws = 0; ///< D1_FRAME_TRACE: draws in the current render pass
    SessionFunc on_session{};
    SubmitFunc on_submit{};
    struct Session {
        vk::CommandBuffer upload{};
        vk::CommandBuffer primary{};
    };
    std::vector<Session> sessions;
    std::condition_variable_any event_cv;
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
    };
    std::queue<PendingOp> pending_ops;
    std::atomic<bool> pending_ops_empty{true};
    std::recursive_mutex pending_ops_mutex;
    std::queue<PendingOp> priority_pending_ops;
    std::mutex priority_pending_ops_mutex;
    std::condition_variable_any priority_pending_ops_cv;
    std::jthread priority_pending_ops_thread;
    RenderState render_state;
    bool is_rendering = false;
    tracy::VkCtxScope* profiler_scope{};
    std::unique_ptr<D1Rec::Recorder> d1_recorder; ///< D1_GPU_THREADS, made by the first draw
    mutable bool d1_deferring = false;
};

/// D1_GPU_THREADS: the draw path's Vulkan commands. While the scheduler defers, each one is copied
/// into the recording thread's queue (pointers included: the copy owns its arrays); otherwise it is
/// recorded directly. The methods mirror vk::CommandBuffer's.
class D1Cmd {
public:
    explicit D1Cmd(const Scheduler& scheduler_) : scheduler{scheduler_} {}

    void bindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline) const {
        if (!Push([=](vk::CommandBuffer c) { c.bindPipeline(bind_point, pipeline); })) {
            scheduler.CommandBuffer().bindPipeline(bind_point, pipeline);
        }
    }

    void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType type) const {
        if (!Push([=](vk::CommandBuffer c) { c.bindIndexBuffer(buffer, offset, type); })) {
            scheduler.CommandBuffer().bindIndexBuffer(buffer, offset, type);
        }
    }

    void draw(u32 vertices, u32 instances, u32 first_vertex, u32 first_instance) const {
        if (!Push([=](vk::CommandBuffer c) {
                c.draw(vertices, instances, first_vertex, first_instance);
            })) {
            scheduler.CommandBuffer().draw(vertices, instances, first_vertex, first_instance);
        }
    }

    void drawIndexed(u32 indices, u32 instances, u32 first_index, s32 vertex_offset,
                     u32 first_instance) const {
        if (!Push([=](vk::CommandBuffer c) {
                c.drawIndexed(indices, instances, first_index, vertex_offset, first_instance);
            })) {
            scheduler.CommandBuffer().drawIndexed(indices, instances, first_index, vertex_offset,
                                                  first_instance);
        }
    }

    void beginQuery(vk::QueryPool pool, u32 query, vk::QueryControlFlags flags) const {
        if (!Push([=](vk::CommandBuffer c) { c.beginQuery(pool, query, flags); })) {
            scheduler.CommandBuffer().beginQuery(pool, query, flags);
        }
    }

    void endQuery(vk::QueryPool pool, u32 query) const {
        if (!Push([=](vk::CommandBuffer c) { c.endQuery(pool, query); })) {
            scheduler.CommandBuffer().endQuery(pool, query);
        }
    }

    void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, u32 offset, u32 size,
                       const void* data) const;
    void pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout, u32 set,
                              std::span<const vk::WriteDescriptorSet> writes) const;
    void setVertexInputEXT(
        std::span<const vk::VertexInputBindingDescription2EXT> bindings,
        std::span<const vk::VertexInputAttributeDescription2EXT> attributes) const;
    void bindVertexBuffers(u32 first, u32 count, const vk::Buffer* buffers,
                           const vk::DeviceSize* offsets) const;
    void bindVertexBuffers2(u32 first, u32 count, const vk::Buffer* buffers,
                            const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
                            const vk::DeviceSize* strides) const;
    void pipelineBarrier2(const vk::DependencyInfo& info) const;
    /// DynamicState::Commit: the recording thread gets a copy of the dirty values.
    void commitDynamicState(const Instance& instance, DynamicState& state) const;

    /// D1_DEFER_TRANSFERS: `fn(command buffer)` is queued when deferring, else run now on the
    /// command buffer (which waits for the recording thread first).
    template <typename F>
    void Run(F&& fn) const {
        if (scheduler.D1Deferring()) {
            Push(std::forward<F>(fn));
            return;
        }
        fn(scheduler.CommandBuffer());
    }

    /// Queues `fn(command buffer)` when deferring; returns false (nothing queued) otherwise.
    template <typename F>
    bool Push(F&& fn) const {
        D1Rec::Recorder* rec = scheduler.D1Deferring();
        if (!rec) {
            return false;
        }
        struct Command {
            vk::CommandBuffer cmdbuf;
            std::decay_t<F> fn;
            void operator()() {
                fn(cmdbuf);
            }
        };
        rec->Emit<Command>(scheduler.D1Primary(), std::forward<F>(fn));
        rec->Publish();
        return true;
    }

private:
    const Scheduler& scheduler;
};

} // namespace Vulkan
