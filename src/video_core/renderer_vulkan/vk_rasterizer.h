// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "common/recursive_lock.h"
#include "common/sx_lock.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#include "video_core/renderer_vulkan/d1_undo.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
union Regs;
} // namespace AmdGpu

namespace Core {
class MemoryManager;
}

namespace Vulkan {

/// D1_PIPELINE_AHEAD: a draw's pipeline and the per-draw state of its shader stages, looked up by
/// the GPU command decoder when it decoded the draw (with the registers and descriptor tables of
/// that moment) and carried to the execution thread with the draw.
struct D1AheadDraw {
    struct Stage {
        const Shader::Info* info{};
        VAddr pgm_base{};
        u32 num_user_data{};
        std::array<u32, 16> user_data{};
        u32 flat_at{};
        u32 flat_size{};
    };
    const class GraphicsPipeline* pipeline{};
    u64 seq{}; ///< D1Undo: guest memory writes decoded before the draw
    std::array<Stage, Shader::MaxStageTypes> stages{};
    std::vector<u32> flat;                 ///< the stages' flattened user data, back to back
    std::vector<AmdGpu::Buffer> vs_sharps; ///< the fetch shader's V#s
};

class GraphicsPipeline;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0, const D1AheadDraw* d1_ahead = nullptr);

    /// D1_PIPELINE_AHEAD: on the GPU command decoder, looks up the draw's pipeline on `regs`.
    std::unique_ptr<D1AheadDraw> D1PrepareAhead(const AmdGpu::Regs& regs);
    void D1PrepareAheadInto(const AmdGpu::Regs& regs, D1AheadDraw& out);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    bool IsMapped(VAddr addr, u64 size);
    u64 MappedSize(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();
    void OnFence();

    /// D1 (F51): a PixelPipeStatDump ZPASS_DONE event. Returns false when real occlusion queries
    /// are off (D1_OCCLUSION unset), and the caller writes its stand-in counter as before.
    bool OcclusionDump(u64* results, u32 pairs);

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
    /// D1_GPU_SPLIT: the decoder or the execution thread.
    bool IsGpuThread(std::thread::id id);
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    /// D1 (F51): a query around each draw while the game counts occlusion.
    /// (Cmd: D1Cmd on the draw path, vk::CommandBuffer where the draw records directly)
    template <typename Cmd>
    bool OcclusionBegin(const Cmd& cmdbuf);
    template <typename Cmd>
    void OcclusionEnd(const Cmd& cmdbuf, bool began);
    struct Occlusion;
    std::unique_ptr<Occlusion> occlusion;

    void PrepareRenderState(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed) const;
    // D1: the state is computed from `regs` into `dynamic_state`, so that with
    // D1_DEFER_DYNAMIC_STATE the recording thread can run them on a register snapshot.
    void UpdateViewportScissorState(const AmdGpu::Regs& regs, DynamicState& dynamic_state) const;
    void UpdateDepthStencilState(const AmdGpu::Regs& regs, DynamicState& dynamic_state) const;
    void UpdatePrimitiveState(const AmdGpu::Regs& regs, DynamicState& dynamic_state,
                              bool is_indexed) const;
    void UpdateRasterizationState(const AmdGpu::Regs& regs, DynamicState& dynamic_state) const;
    void UpdateColorBlendingState(const AmdGpu::Regs& regs, DynamicState& dynamic_state,
                                  const std::array<vk::ColorComponentFlags, 8>& write_masks,
                                  bool feedback_loop) const;

    bool FilterDraw();
    bool D1DepthShared(const VideoCore::Image& image) const;
    bool D1TransitDepthShared(VideoCore::Image& image, const VideoCore::SubresourceRange& range);

    // D1_PIPELINE_AHEAD: the execution thread's own copies of the stages a forwarded draw uses
    // (static parts copied once, per-draw parts set from the D1AheadDraw).
    struct D1StageClone {
        Shader::Info info;
        std::array<u32, 16> user_data{};
    };
    void D1InstallAhead(const D1AheadDraw& ahead);
    std::span<const Shader::Info* const> D1DrawStages(const Pipeline* pipeline) const;

    void BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data);
    void PrepareTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                         u32& num_images);
    void BindTextures(u32 num_images);
    bool BindResources(const Pipeline* pipeline);

    void BindGraphicsPipeline(const GraphicsPipeline* pipeline);
    void BindVertexBuffers(const GraphicsPipeline* pipeline);
    void BindIndexBuffer(u32 index_offset = 0, bool is_indirect = false);

    void ResetBindings(bool is_compute);

    void FlushPeriodically();

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SxLock mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;
    const u32 submit_draw_interval;
    u64 last_submit_tick{};
    u32 draws_since_submit{};

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };

    struct StageImageWrites {
        u32 first_image_binding;
        u32 first_set_write;
        u32 num_set_writes;
    };
    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        vk::AccessFlags2 src_access;
    };
    // D1: what a draw builds as it goes, per thread, so that a second thread (D1_PIPELINE_AHEAD's
    // lookup thread) can prepare draws while the execution thread runs others.
    struct DrawScratch {
        std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
        ImageBinding db_desc;
        std::array<ImageBinding, Shader::NUM_IMAGES> image_bindings;
        boost::container::static_vector<StageImageWrites, Shader::MaxStageTypes> stage_image_writes;
        boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
        boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;
        boost::container::static_vector<VideoCore::ImageId, Shader::NUM_IMAGES> bound_images;
        boost::container::static_vector<BoundBuffer, Shader::NUM_BUFFERS> bound_buffers;
        u32 set_write_index{};
        Pipeline::DescriptorWrites set_writes;
        Shader::PushData push_data;
        bool attachment_feedback_loop{};
        bool needs_barrier{};
        // D1_PIPELINE_AHEAD
        std::unordered_map<const Shader::Info*, std::unique_ptr<D1StageClone>> d1_clones;
        std::array<const Shader::Info*, Shader::MaxStageTypes> d1_stage_view{};
        const D1AheadDraw* d1_ahead{};
    };

public:
    static bool D1NeedsBarrier() {
        return Scratch().needs_barrier;
    }

private:
    // (forced inline: ~100 uses a draw; a call each cost ~2% of the execution thread)
#ifdef _MSC_VER
    __forceinline
#else
    [[gnu::always_inline]] inline
#endif
        static DrawScratch&
        Scratch() {
        // A plain pointer: constant-initialised, so no per-use guard check (a thread_local object
        // with a constructor is checked on every access).
        thread_local DrawScratch* scratch = nullptr;
        if (!scratch) [[unlikely]] {
            scratch = new DrawScratch{}; // kept for the thread's life
        }
        return *scratch;
    }

    // D1_TEX_MEMO: render target lookups remembered for one texture cache generation.
    struct D1Found {
        VideoCore::ImageId id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    using D1TargetKey = D1DrawPerf::MemoKey<16>;
    std::unique_ptr<D1DrawPerf::GenerationMemo<D1TargetKey, D1Found, 32>> d1_target_memo;
    /// FindImage through the memo: `make` builds the ImageDesc when the key is not remembered.
    template <typename Key, std::size_t N, typename Make>
    VideoCore::ImageId D1FindImage(D1DrawPerf::GenerationMemo<Key, D1Found, N>* memo,
                                   const Key& key, VideoCore::TextureCache::ImageDesc& desc,
                                   Make&& make, bool is_target);

    bool D1StreamUntracked(const VideoCore::Buffer* buffer);
    /// D1_GEOMETRY_MEMO: the vertex and index buffers the last draw left bound, when all of them
    /// lay in the arena (bound in place), and what that depended on.
    struct D1GeometryMemo {
        bool valid{};
        u64 binds_epoch{};
        u64 geometry_epoch{};
        u64 buffer_writes{};
        u32 count{};
        std::array<AmdGpu::Buffer, 32> buffers;
    } d1_vertex_memo;
    struct D1IndexMemo {
        bool valid{};
        u64 binds_epoch{};
        u64 geometry_epoch{};
        u64 buffer_writes{};
        VAddr address{};
        u32 size{};
        u32 type{};
    } d1_index_memo;

public:
    /// D1_RECORD_COPIES: waits until the recording thread has run everything queued.
    void D1SyncRecorder() {
        scheduler.D1Sync();
        if (D1Rec::AsyncUpload()) {
            D1Rec::UploadPool::Instance().Wait(); // D1_ASYNC_UPLOAD
        }
        D1Undo::Instance().RecorderCaughtUp(); // D1_PIPELINE_AHEAD
    }

    /// D1_LABEL_DEFER=1 (with D1_RECORD_COPIES): runs `fn` on the recording thread after
    /// everything queued there so far (its copies of guest memory included), instead of the
    /// caller waiting for the recording thread first. False (nothing queued) when off or before
    /// the recording thread exists.
    static bool D1LabelDefer() {
        static const bool enabled = [] {
            const char* v = std::getenv("D1_LABEL_DEFER");
            return v && v[0] == '1';
        }();
        return enabled;
    }
    template <typename F>
    bool D1AfterRecorded(F&& fn) {
        D1Rec::Recorder* rec = D1LabelDefer() ? scheduler.D1RecorderOrNull() : nullptr;
        if (!rec) {
            return false;
        }
        struct Command {
            std::decay_t<F> fn;
            void operator()() {
                if (D1Rec::AsyncUpload()) {
                    D1Rec::UploadPool::Instance().Wait(); // D1_ASYNC_UPLOAD copies done too
                }
                fn();
            }
        };
        rec->Emit<Command>(std::forward<F>(fn));
        rec->Publish();
        return true;
    }

    /// D1_CONST_SYNC_RANGE=1: before guest memory in [addr, addr + size) is written, waits for
    /// the recording thread only if a copy it has queued reads that memory.
    void D1SyncRecorderFor(VAddr addr, u64 size) {
        static const bool enabled = [] {
            const char* v = std::getenv("D1_CONST_SYNC_RANGE");
            return v && std::string_view{v} == "1";
        }();
        if (!enabled || buffer_cache.D1CopiesPending(addr, size)) {
            scheduler.D1Sync();
        }
        if (D1Rec::AsyncUpload()) {
            D1Rec::UploadPool::Instance().Wait(); // D1_ASYNC_UPLOAD
        }
    }

private:
};

} // namespace Vulkan
