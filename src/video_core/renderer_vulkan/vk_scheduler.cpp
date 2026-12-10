// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "common/assert.h"
#include "common/d1_trace.h"
#include "common/debug.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#include "video_core/renderer_vulkan/d1_proc_profile.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(
    unsigned long frames_to_skip, unsigned long frames_to_capture, void** back_trace,
    unsigned long* back_trace_hash);
extern "C" __declspec(dllimport) void* __stdcall GetModuleHandleW(const wchar_t* name);
#endif

namespace Vulkan {

// D1_DRAW_STATS=2: counts the call stacks that reach here (image offsets), logged every 5 s.
template <int Id>
static void D1NoteCaller(const char* label) {
#ifdef _WIN32
    static const bool enabled = [] {
        const char* v = std::getenv("D1_DRAW_STATS");
        return v && std::string_view{v} == "2";
    }();
    if (!enabled) {
        return;
    }
    // Three frames above this one: the function D1Sync was inlined into and its callers.
    std::array<void*, 4> frames{};
    const u32 n = RtlCaptureStackBackTrace(1, 4, frames.data(), nullptr);
    const u64 image = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    std::array<u64, 4> key{};
    for (u32 i = 0; i < n && i < 4; ++i) {
        key[i] = reinterpret_cast<u64>(frames[i]) - image;
    }
    static std::mutex mutex;
    static std::map<std::array<u64, 4>, u64> counts;
    static auto last = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    ++counts[key];
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5)) {
        return;
    }
    last = now;
    std::vector<std::pair<u64, std::array<u64, 4>>> top;
    for (const auto& [k, c] : counts) {
        top.emplace_back(c, k);
    }
    std::sort(top.begin(), top.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string line;
    for (size_t i = 0; i < top.size() && i < 8; ++i) {
        const auto& k = top[i].second;
        line += fmt::format(" {}x[{:x} {:x} {:x} {:x}]", top[i].first, k[0], k[1], k[2], k[3]);
    }
    LOG_INFO(Render_Vulkan, "D1 {} in 5 s by caller:{}", label, line);
    counts.clear();
#endif
}

void Scheduler::D1NoteWait() {
    D1NoteCaller<0>("recorder waits");
}

/// Records vkCmdBeginRendering for `state` (BeginRendering, here or on the recording thread).
static void RecordBeginRendering(vk::CommandBuffer cmdbuf, const RenderState& render_state);

std::mutex Scheduler::submit_mutex;

Scheduler::Scheduler(const Instance& instance)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    dynamic_state.d1_also = &d1_rec_dynamic_state; // D1_DEFER_DYNAMIC_STATE
    BeginSession();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    D1Sync();
    d1_recorder.reset(); // stops the recording thread
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

// D1_DRAW_STATS=2: why a render pass ended for a new one (what differs), logged every 5 s.
static void D1NotePassChange(const RenderState& a, const RenderState& b) {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_DRAW_STATS");
        return v && std::string_view{v} == "2";
    }();
    if (!enabled) {
        return;
    }
    static std::array<u64, 6> counts{};
    static auto last = std::chrono::steady_clock::now();
    bool views = a.num_color_attachments != b.num_color_attachments ||
                 a.depth_stencil_attachment.image_view != b.depth_stencil_attachment.image_view;
    bool layouts =
        a.depth_stencil_attachment.image_layout != b.depth_stencil_attachment.image_layout;
    bool clears = a.depth_stencil_attachment.is_clear != b.depth_stencil_attachment.is_clear ||
                  a.depth_stencil_attachment.clear_value != b.depth_stencil_attachment.clear_value;
    for (u32 i = 0; i < 8; ++i) {
        const auto& x = a.color_attachments[i];
        const auto& y = b.color_attachments[i];
        views |= x.image_view != y.image_view;
        layouts |= x.image_layout != y.image_layout;
        clears |= x.is_clear != y.is_clear || x.clear_value != y.clear_value;
    }
    const bool dims = a.width != b.width || a.height != b.height || a.num_layers != b.num_layers;
    ++counts[views ? 0 : layouts ? 1 : clears ? 2 : dims ? 3 : 4];
    if (std::chrono::steady_clock::now() - last > std::chrono::seconds(5)) {
        last = std::chrono::steady_clock::now();
        LOG_INFO(Render_Vulkan,
                 "D1 render pass changes in 5 s: targets {}, layouts only {}, clears only {}, size "
                 "only {}, other {}",
                 counts[0], counts[1], counts[2], counts[3], counts[4]);
        counts.fill(0);
    }
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    if (is_rendering) {
        D1NotePassChange(render_state, new_state);
    }
    EndRendering();
    is_rendering = true;
    render_state = new_state;

    // D1_GPU_THREADS: inside a draw the recording thread records it, from a copy of the state.
    if (D1Cmd{*this}.Push(
            [state = render_state](vk::CommandBuffer c) { RecordBeginRendering(c, state); })) {
        return;
    }
    RecordBeginRendering(CommandBuffer(), render_state);
}

static void RecordBeginRendering(vk::CommandBuffer cmdbuf, const RenderState& render_state) {
    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    cmdbuf.beginRendering(rendering_info);
}

void Scheduler::EndRendering() {
    if (!is_rendering) {
        return;
    }
    // D1_FRAME_TRACE: a render pass ends, with the draws recorded in it.
    const u64 d1_draws = std::exchange(d1_pass_draws, 0);
    D1Trace::Mark("pass_end", d1_draws);
    if (d1_draws <= 1) {
        D1NoteCaller<1>("render passes of 0-1 draws ended"); // D1_DRAW_STATS=2
    }
    is_rendering = false;
    if (D1Cmd{*this}.Push([](vk::CommandBuffer c) { c.endRendering(); })) {
        return;
    }
    CommandBuffer().endRendering();
}

vk::CommandBuffer Scheduler::UploadCommandBuffer() {
    D1Sync(); // D1_GPU_THREADS: one command pool, so one thread records at a time
    auto& upload_cmdbuf = sessions.back().upload;
    if (upload_cmdbuf) {
        return upload_cmdbuf;
    }
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    upload_cmdbuf = command_pool.Commit();
    Check(upload_cmdbuf.begin(begin_info));
    return upload_cmdbuf;
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick);
}

void Scheduler::Wait(u64 tick) {
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    if (pending_ops_empty.load(std::memory_order_relaxed)) {
        return;
    }
    std::unique_lock lk(pending_ops_mutex);
    // D1_DRAW_FAST: this runs before every draw and dispatch. Ask the driver for the timeline's
    // value only when an operation could be due: none is waiting, or the first one belongs to the
    // command buffer still being recorded (operations are queued in tick order).
    if (D1DrawPerf::FastEnabled() &&
        (pending_ops.empty() || pending_ops.front().gpu_tick >= work_semaphore.CurrentTick())) {
        D1DrawPerf::Count(D1DrawPerf::Counter::PendingRefreshSkipped);
    } else {
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
    }
    pending_ops_empty.store(pending_ops.empty(), std::memory_order_relaxed);
}

void Scheduler::BeginSession() {
    EndSession();

    auto& session = sessions.emplace_back();

    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    session.primary = command_pool.Commit();
    Check(session.primary.begin(begin_info));

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

void Scheduler::EndSession() {
    if (sessions.empty()) {
        return;
    }

    if (on_session) {
        on_session();
    }

    EndRendering();
    D1Sync(); // D1_GPU_THREADS: everything queued is in the command buffer before it ends
    const auto& session = sessions.back();
    if (session.upload) {
        Check(session.upload.end());
    }
    Check(session.primary.end());
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    D1DrawPerf::SplitScope d1_split{D1DrawPerf::SplitCat::Submit};
    D1DrawPerf::LockTimer d1_lock{D1DrawPerf::LockSite::Submit};
    // D1_DRAW_STATS=2: time spent submitting (the recording thread's drain included).
    struct D1SubmitTimer {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~D1SubmitTimer() {
            if (D1DrawPerf::StepStatsEnabled() && D1DrawPerf::t_gpu_thread) {
                D1DrawPerf::Count(D1DrawPerf::Counter::SubmitNs,
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - start)
                                      .count());
            }
        }
    } d1_submit_timer;
    if (D1Rec::AsyncUpload()) {
        D1Rec::UploadPool::Instance().Wait(); // D1_ASYNC_UPLOAD: staging data before submit
    }
    std::scoped_lock lk{submit_mutex};
    d1_lock.Locked();
    const u64 signal_value = work_semaphore.NextTick();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndSession();

    std::vector<vk::CommandBuffer> cmd_buffers;
    cmd_buffers.reserve(sessions.size() * 2);

    for (const auto& session : sessions) {
        if (session.upload) {
            cmd_buffers.push_back(session.upload);
        }
        cmd_buffers.push_back(session.primary);
    }
    sessions.clear();

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    std::array<vk::PipelineStageFlags, std::tuple_size_v<decltype(info.wait_semas)>>
        wait_stage_masks;
    wait_stage_masks.fill(vk::PipelineStageFlagBits::eAllCommands);

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = static_cast<u32>(cmd_buffers.size()),
        .pCommandBuffers = cmd_buffers.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    ImGui::Core::TextureManager::Submit();
    D1DrawPerf::Count(D1DrawPerf::Counter::Submits);
    auto submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    work_semaphore.Refresh();
    BeginSession();

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        work_semaphore.Wait(op.gpu_tick);
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

template <typename Cmd>
void DynamicValues::CommitTo(const Instance& instance, const Cmd& cmdbuf) {
    if (dirty_state.viewports) {
        dirty_state.viewports = false;
        cmdbuf.setViewportWithCount(viewports);
    }
    if (dirty_state.scissors) {
        dirty_state.scissors = false;
        cmdbuf.setScissorWithCount(scissors);
    }
    if (dirty_state.depth_test_enabled) {
        dirty_state.depth_test_enabled = false;
        cmdbuf.setDepthTestEnable(depth_test_enabled);
    }
    if (dirty_state.depth_write_enabled) {
        dirty_state.depth_write_enabled = false;
        // Note that this must be set in a command buffer even if depth test is disabled.
        cmdbuf.setDepthWriteEnable(depth_write_enabled);
    }
    if (depth_test_enabled && dirty_state.depth_compare_op) {
        dirty_state.depth_compare_op = false;
        cmdbuf.setDepthCompareOp(depth_compare_op);
    }
    if (dirty_state.depth_bounds_test_enabled) {
        dirty_state.depth_bounds_test_enabled = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBoundsTestEnable(depth_bounds_test_enabled);
        }
    }
    if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
        dirty_state.depth_bounds = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBounds(depth_bounds_min, depth_bounds_max);
        }
    }
    if (dirty_state.depth_bias_enabled) {
        dirty_state.depth_bias_enabled = false;
        cmdbuf.setDepthBiasEnable(depth_bias_enabled);
    }
    if (depth_bias_enabled && dirty_state.depth_bias) {
        dirty_state.depth_bias = false;
        cmdbuf.setDepthBias(depth_bias_constant, depth_bias_clamp, depth_bias_slope);
    }
    if (dirty_state.stencil_test_enabled) {
        dirty_state.stencil_test_enabled = false;
        cmdbuf.setStencilTestEnable(stencil_test_enabled);
    }
    if (stencil_test_enabled) {
        if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
            stencil_front_ops == stencil_back_ops) {
            dirty_state.stencil_front_ops = false;
            dirty_state.stencil_back_ops = false;
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, stencil_front_ops.fail_op,
                                stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                stencil_front_ops.compare_op);
        } else {
            if (dirty_state.stencil_front_ops) {
                dirty_state.stencil_front_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, stencil_front_ops.fail_op,
                                    stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                    stencil_front_ops.compare_op);
            }
            if (dirty_state.stencil_back_ops) {
                dirty_state.stencil_back_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, stencil_back_ops.fail_op,
                                    stencil_back_ops.pass_op, stencil_back_ops.depth_fail_op,
                                    stencil_back_ops.compare_op);
            }
        }
        if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
            stencil_front_reference == stencil_back_reference) {
            dirty_state.stencil_front_reference = false;
            dirty_state.stencil_back_reference = false;
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_reference);
        } else {
            if (dirty_state.stencil_front_reference) {
                dirty_state.stencil_front_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_reference);
            }
            if (dirty_state.stencil_back_reference) {
                dirty_state.stencil_back_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, stencil_back_reference);
            }
        }
        if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
            stencil_front_write_mask == stencil_back_write_mask) {
            dirty_state.stencil_front_write_mask = false;
            dirty_state.stencil_back_write_mask = false;
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_write_mask);
        } else {
            if (dirty_state.stencil_front_write_mask) {
                dirty_state.stencil_front_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_write_mask);
            }
            if (dirty_state.stencil_back_write_mask) {
                dirty_state.stencil_back_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, stencil_back_write_mask);
            }
        }
        if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
            stencil_front_compare_mask == stencil_back_compare_mask) {
            dirty_state.stencil_front_compare_mask = false;
            dirty_state.stencil_back_compare_mask = false;
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         stencil_front_compare_mask);
        } else {
            if (dirty_state.stencil_front_compare_mask) {
                dirty_state.stencil_front_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             stencil_front_compare_mask);
            }
            if (dirty_state.stencil_back_compare_mask) {
                dirty_state.stencil_back_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack,
                                             stencil_back_compare_mask);
            }
        }
    }
    if (dirty_state.primitive_restart_enable) {
        dirty_state.primitive_restart_enable = false;
        cmdbuf.setPrimitiveRestartEnable(primitive_restart_enable);
    }
    if (dirty_state.rasterizer_discard_enable) {
        dirty_state.rasterizer_discard_enable = false;
        cmdbuf.setRasterizerDiscardEnable(rasterizer_discard_enable);
    }
    if (dirty_state.cull_mode) {
        dirty_state.cull_mode = false;
        cmdbuf.setCullMode(cull_mode);
    }
    if (dirty_state.front_face) {
        dirty_state.front_face = false;
        cmdbuf.setFrontFace(front_face);
    }
    if (dirty_state.blend_constants) {
        dirty_state.blend_constants = false;
        cmdbuf.setBlendConstants(blend_constants.data());
    }
    if (dirty_state.color_write_masks) {
        dirty_state.color_write_masks = false;
        if (instance.IsDynamicColorWriteMaskSupported()) {
            cmdbuf.setColorWriteMaskEXT(0, color_write_masks);
        }
    }
    if (dirty_state.line_width) {
        dirty_state.line_width = false;
        cmdbuf.setLineWidth(line_width);
    }
    if (dirty_state.feedback_loop_enabled && instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        dirty_state.feedback_loop_enabled = false;
        cmdbuf.setAttachmentFeedbackLoopEnableEXT(feedback_loop_enabled
                                                      ? vk::ImageAspectFlagBits::eColor
                                                      : vk::ImageAspectFlagBits::eNone);
    }
}

template void DynamicValues::CommitTo<vk::CommandBuffer>(const Instance&, const vk::CommandBuffer&);
template void DynamicValues::CommitTo<D1NullCmd>(const Instance&, const D1NullCmd&);

void Scheduler::D1BeginDeferred() {
    if (!D1Rec::Enabled()) {
        return;
    }
    if (!d1_recorder) {
        d1_recorder = std::make_unique<D1Rec::Recorder>();
        d1_recorder->Start([] {
            Common::SetCurrentThreadName("shadPS4:GpuRecorder");
            D1DrawPerf::StartThreadProfiler("recorder"); // D1_GPU_PROFILE=1
            if (const char* prio = std::getenv("D1_GPU_PRIORITY"); prio && prio[0] == '1') {
                Common::SetCurrentThreadPriority(Common::ThreadPriority::VeryHigh);
            }
        });
        LOG_INFO(Render_Vulkan, "D1_GPU_THREADS: draw commands are recorded on a second thread");
        D1ProcProfile::Start(); // D1_PROC_PROFILE=1
    }
    d1_deferring = true;
}

namespace {

/// Bump layout of a variable-size command: a fixed head, then arrays, each 8-byte aligned.
struct D1Layout {
    std::size_t size = 0;
    template <typename T>
    std::size_t Add(std::size_t count) {
        size = (size + alignof(T) - 1) & ~(alignof(T) - 1);
        const std::size_t at = size;
        size += sizeof(T) * count;
        return at;
    }
};

template <typename T>
T* D1At(void* base, std::size_t offset) {
    return reinterpret_cast<T*>(static_cast<std::byte*>(base) + offset);
}

/// Queues a variable-size command: `fill(payload)` writes it here, `run(payload)` records it on
/// the recording thread. Returns false when not deferring.
template <typename Fill>
bool D1PushVar(const Scheduler& scheduler, std::size_t bytes, D1Rec::Recorder::Fn run,
               Fill&& fill) {
    D1Rec::Recorder* rec = scheduler.D1Deferring();
    if (!rec) {
        return false;
    }
    fill(rec->Alloc(bytes, run));
    rec->Publish();
    return true;
}

struct D1PushConstantsHead {
    vk::CommandBuffer cmdbuf;
    vk::PipelineLayout layout;
    vk::ShaderStageFlags stages;
    u32 offset;
    u32 size;
};

struct D1PushDescHead {
    vk::CommandBuffer cmdbuf;
    vk::PipelineLayout layout;
    vk::PipelineBindPoint bind_point;
    u32 set;
    u32 num_writes;
    std::size_t writes_at;
    std::size_t buffers_at;
    std::size_t images_at;
};

struct D1VertexInputHead {
    vk::CommandBuffer cmdbuf;
    u32 num_bindings;
    u32 num_attributes;
    std::size_t bindings_at;
    std::size_t attributes_at;
};

struct D1VertexBuffersHead {
    vk::CommandBuffer cmdbuf;
    u32 first;
    u32 count;
    bool with_sizes;
    std::size_t buffers_at;
    std::size_t offsets_at;
    std::size_t sizes_at;
    std::size_t strides_at;
};

struct D1BarrierHead {
    vk::CommandBuffer cmdbuf;
    vk::DependencyFlags flags;
    u32 num_memory;
    u32 num_buffer;
    u32 num_image;
    std::size_t memory_at;
    std::size_t buffer_at;
    std::size_t image_at;
};

} // namespace

void D1Cmd::pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stages, u32 offset,
                          u32 size, const void* data) const {
    D1Layout l;
    l.Add<D1PushConstantsHead>(1);
    const std::size_t data_at = l.Add<std::byte>(size);
    const bool queued = D1PushVar(
        scheduler, l.size,
        [](void* p) {
            const auto* h = static_cast<D1PushConstantsHead*>(p);
            const std::size_t at = (sizeof(D1PushConstantsHead));
            h->cmdbuf.pushConstants(h->layout, h->stages, h->offset, h->size,
                                    D1At<const std::byte>(p, at));
        },
        [&](void* p) {
            new (p) D1PushConstantsHead{scheduler.D1Primary(), layout, stages, offset, size};
            std::memcpy(D1At<std::byte>(p, data_at), data, size);
        });
    if (!queued) {
        scheduler.CommandBuffer().pushConstants(layout, stages, offset, size, data);
    }
}

void D1Cmd::pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
                                 u32 set, std::span<const vk::WriteDescriptorSet> writes) const {
    u32 num_buffers = 0;
    u32 num_images = 0;
    for (const auto& w : writes) {
        ASSERT(!w.pTexelBufferView && !w.pNext);
        if (w.pBufferInfo) {
            num_buffers += w.descriptorCount;
        } else if (w.pImageInfo) {
            num_images += w.descriptorCount;
        }
    }
    D1Layout l;
    l.Add<D1PushDescHead>(1);
    const std::size_t writes_at = l.Add<vk::WriteDescriptorSet>(writes.size());
    const std::size_t buffers_at = l.Add<vk::DescriptorBufferInfo>(num_buffers);
    const std::size_t images_at = l.Add<vk::DescriptorImageInfo>(num_images);
    const bool queued = D1PushVar(
        scheduler, l.size,
        [](void* p) {
            const auto* h = static_cast<D1PushDescHead*>(p);
            auto* w = D1At<vk::WriteDescriptorSet>(p, h->writes_at);
            // The copied writes hold array indices where the pointers were.
            for (u32 i = 0; i < h->num_writes; ++i) {
                if (w[i].pBufferInfo) {
                    const auto index = reinterpret_cast<std::uintptr_t>(w[i].pBufferInfo) - 1;
                    w[i].pBufferInfo = D1At<vk::DescriptorBufferInfo>(p, h->buffers_at) + index;
                } else if (w[i].pImageInfo) {
                    const auto index = reinterpret_cast<std::uintptr_t>(w[i].pImageInfo) - 1;
                    w[i].pImageInfo = D1At<vk::DescriptorImageInfo>(p, h->images_at) + index;
                }
            }
            h->cmdbuf.pushDescriptorSetKHR(h->bind_point, h->layout, h->set,
                                           std::span{w, h->num_writes});
        },
        [&](void* p) {
            new (p) D1PushDescHead{scheduler.D1Primary(), layout,    bind_point, set,
                                   u32(writes.size()),    writes_at, buffers_at, images_at};
            auto* w = D1At<vk::WriteDescriptorSet>(p, writes_at);
            auto* buffers = D1At<vk::DescriptorBufferInfo>(p, buffers_at);
            auto* images = D1At<vk::DescriptorImageInfo>(p, images_at);
            std::uintptr_t nb = 0;
            std::uintptr_t ni = 0;
            for (std::size_t i = 0; i < writes.size(); ++i) {
                new (&w[i]) vk::WriteDescriptorSet{writes[i]};
                if (writes[i].pBufferInfo) {
                    std::memcpy(buffers + nb, writes[i].pBufferInfo,
                                sizeof(vk::DescriptorBufferInfo) * writes[i].descriptorCount);
                    w[i].pBufferInfo = reinterpret_cast<const vk::DescriptorBufferInfo*>(nb + 1);
                    nb += writes[i].descriptorCount;
                } else if (writes[i].pImageInfo) {
                    std::memcpy(images + ni, writes[i].pImageInfo,
                                sizeof(vk::DescriptorImageInfo) * writes[i].descriptorCount);
                    w[i].pImageInfo = reinterpret_cast<const vk::DescriptorImageInfo*>(ni + 1);
                    ni += writes[i].descriptorCount;
                }
            }
        });
    if (!queued) {
        scheduler.CommandBuffer().pushDescriptorSetKHR(bind_point, layout, set, writes);
    }
}

void D1Cmd::setVertexInputEXT(
    std::span<const vk::VertexInputBindingDescription2EXT> bindings,
    std::span<const vk::VertexInputAttributeDescription2EXT> attributes) const {
    D1Layout l;
    l.Add<D1VertexInputHead>(1);
    const std::size_t bindings_at = l.Add<vk::VertexInputBindingDescription2EXT>(bindings.size());
    const std::size_t attributes_at =
        l.Add<vk::VertexInputAttributeDescription2EXT>(attributes.size());
    const bool queued = D1PushVar(
        scheduler, l.size,
        [](void* p) {
            const auto* h = static_cast<D1VertexInputHead*>(p);
            h->cmdbuf.setVertexInputEXT(
                std::span{D1At<const vk::VertexInputBindingDescription2EXT>(p, h->bindings_at),
                          h->num_bindings},
                std::span{D1At<const vk::VertexInputAttributeDescription2EXT>(p, h->attributes_at),
                          h->num_attributes});
        },
        [&](void* p) {
            new (p) D1VertexInputHead{scheduler.D1Primary(), u32(bindings.size()),
                                      u32(attributes.size()), bindings_at, attributes_at};
            std::memcpy(D1At<std::byte>(p, bindings_at), bindings.data(), bindings.size_bytes());
            std::memcpy(D1At<std::byte>(p, attributes_at), attributes.data(),
                        attributes.size_bytes());
        });
    if (!queued) {
        scheduler.CommandBuffer().setVertexInputEXT(bindings, attributes);
    }
}

static bool D1PushVertexBuffers(const Scheduler& scheduler, u32 first, u32 count,
                                const vk::Buffer* buffers, const vk::DeviceSize* offsets,
                                const vk::DeviceSize* sizes, const vk::DeviceSize* strides) {
    const bool with_sizes = sizes != nullptr;
    D1Layout l;
    l.Add<D1VertexBuffersHead>(1);
    const std::size_t buffers_at = l.Add<vk::Buffer>(count);
    const std::size_t offsets_at = l.Add<vk::DeviceSize>(count);
    const std::size_t sizes_at = l.Add<vk::DeviceSize>(with_sizes ? count : 0);
    const std::size_t strides_at = l.Add<vk::DeviceSize>(with_sizes ? count : 0);
    return D1PushVar(
        scheduler, l.size,
        [](void* p) {
            const auto* h = static_cast<D1VertexBuffersHead*>(p);
            const auto* b = D1At<const vk::Buffer>(p, h->buffers_at);
            const auto* o = D1At<const vk::DeviceSize>(p, h->offsets_at);
            if (h->with_sizes) {
                h->cmdbuf.bindVertexBuffers2(h->first, h->count, b, o,
                                             D1At<const vk::DeviceSize>(p, h->sizes_at),
                                             D1At<const vk::DeviceSize>(p, h->strides_at));
            } else {
                h->cmdbuf.bindVertexBuffers(h->first, h->count, b, o);
            }
        },
        [&](void* p) {
            new (p) D1VertexBuffersHead{scheduler.D1Primary(),
                                        first,
                                        count,
                                        with_sizes,
                                        buffers_at,
                                        offsets_at,
                                        sizes_at,
                                        strides_at};
            std::memcpy(D1At<std::byte>(p, buffers_at), buffers, sizeof(vk::Buffer) * count);
            std::memcpy(D1At<std::byte>(p, offsets_at), offsets, sizeof(vk::DeviceSize) * count);
            if (with_sizes) {
                std::memcpy(D1At<std::byte>(p, sizes_at), sizes, sizeof(vk::DeviceSize) * count);
                std::memcpy(D1At<std::byte>(p, strides_at), strides,
                            sizeof(vk::DeviceSize) * count);
            }
        });
}

void D1Cmd::bindVertexBuffers(u32 first, u32 count, const vk::Buffer* buffers,
                              const vk::DeviceSize* offsets) const {
    if (!D1PushVertexBuffers(scheduler, first, count, buffers, offsets, nullptr, nullptr)) {
        scheduler.CommandBuffer().bindVertexBuffers(first, count, buffers, offsets);
    }
}

void D1Cmd::bindVertexBuffers2(u32 first, u32 count, const vk::Buffer* buffers,
                               const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
                               const vk::DeviceSize* strides) const {
    if (!D1PushVertexBuffers(scheduler, first, count, buffers, offsets, sizes, strides)) {
        scheduler.CommandBuffer().bindVertexBuffers2(first, count, buffers, offsets, sizes,
                                                     strides);
    }
}

void D1Cmd::pipelineBarrier2(const vk::DependencyInfo& info) const {
    ASSERT(!info.pNext);
    D1Layout l;
    l.Add<D1BarrierHead>(1);
    const std::size_t memory_at = l.Add<vk::MemoryBarrier2>(info.memoryBarrierCount);
    const std::size_t buffer_at = l.Add<vk::BufferMemoryBarrier2>(info.bufferMemoryBarrierCount);
    const std::size_t image_at = l.Add<vk::ImageMemoryBarrier2>(info.imageMemoryBarrierCount);
    const bool queued = D1PushVar(
        scheduler, l.size,
        [](void* p) {
            const auto* h = static_cast<D1BarrierHead*>(p);
            h->cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .dependencyFlags = h->flags,
                .memoryBarrierCount = h->num_memory,
                .pMemoryBarriers = D1At<const vk::MemoryBarrier2>(p, h->memory_at),
                .bufferMemoryBarrierCount = h->num_buffer,
                .pBufferMemoryBarriers = D1At<const vk::BufferMemoryBarrier2>(p, h->buffer_at),
                .imageMemoryBarrierCount = h->num_image,
                .pImageMemoryBarriers = D1At<const vk::ImageMemoryBarrier2>(p, h->image_at),
            });
        },
        [&](void* p) {
            new (p) D1BarrierHead{scheduler.D1Primary(),
                                  info.dependencyFlags,
                                  info.memoryBarrierCount,
                                  info.bufferMemoryBarrierCount,
                                  info.imageMemoryBarrierCount,
                                  memory_at,
                                  buffer_at,
                                  image_at};
            std::memcpy(D1At<std::byte>(p, memory_at), info.pMemoryBarriers,
                        sizeof(vk::MemoryBarrier2) * info.memoryBarrierCount);
            std::memcpy(D1At<std::byte>(p, buffer_at), info.pBufferMemoryBarriers,
                        sizeof(vk::BufferMemoryBarrier2) * info.bufferMemoryBarrierCount);
            std::memcpy(D1At<std::byte>(p, image_at), info.pImageMemoryBarriers,
                        sizeof(vk::ImageMemoryBarrier2) * info.imageMemoryBarrierCount);
        });
    if (!queued) {
        scheduler.CommandBuffer().pipelineBarrier2(info);
    }
}

void D1Cmd::commitDynamicState(const Instance& instance, DynamicState& state) const {
    if (!scheduler.D1Deferring()) {
        state.Commit(instance, scheduler.CommandBuffer());
        return;
    }
    if (!state.AnyDirty()) {
        return;
    }
    // The recording thread records from a copy; here the flags are cleared exactly as it will.
    DynamicValues values = state;
    state.CommitTo(instance, D1NullCmd{});
    Push([values, &instance](vk::CommandBuffer c) mutable { values.CommitTo(instance, c); });
}

} // namespace Vulkan
