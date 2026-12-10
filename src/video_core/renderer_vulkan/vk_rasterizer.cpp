// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/d1_draw_perf.h"
#include "video_core/renderer_vulkan/d1_undo.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

namespace {
// D1 frame dump. Set D1_DUMP_DIR to a folder, then create "<D1_DUMP_DIR>.flag": for the next
// ~0.2 s every texture a shader reads (first time per address and shader) is copied out linear,
// in draw order, as raw files named SEQ_ADDR_SHADER_WxH_FORMAT_BPP.raw.
struct D1Dump {
    std::string dir;
    std::chrono::steady_clock::time_point next_poll{}, until{};
    bool enabled = false, active = false;
    u32 seq = 0;
    std::unordered_set<u64> seen;
    std::vector<std::string> events;
};
D1Dump& D1DumpState() {
    static D1Dump d = [] {
        D1Dump d{};
        if (const char* v = std::getenv("D1_DUMP_DIR")) {
            d.dir = v;
            d.enabled = !d.dir.empty();
        }
        return d;
    }();
    return d;
}
void D1DumpPoll() {
    auto& d = D1DumpState();
    if (!d.enabled) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (d.active && now > d.until) {
        d.active = false;
        VideoCore::g_d1_dump_live = false;
        if (std::FILE* f = std::fopen((d.dir + "/events.txt").c_str(), "w")) {
            for (const auto& e : d.events) {
                std::fputs(e.c_str(), f);
                std::fputc('\n', f);
            }
            std::fclose(f);
        }
        d.events.clear();
        LOG_WARNING(Render_Vulkan, "D1 dump: {} textures written to {}", d.seq, d.dir);
    }
    if (d.active || now < d.next_poll) {
        return;
    }
    d.next_poll = now + std::chrono::milliseconds(500);
    std::error_code ec;
    const std::filesystem::path flag{d.dir + ".flag"};
    if (std::filesystem::exists(flag, ec)) {
        std::filesystem::remove(flag, ec);
        std::filesystem::create_directories(d.dir, ec);
        d.active = true;
        VideoCore::g_d1_dump_live = true;
        d.until = now + std::chrono::milliseconds(200);
        d.seq = 0;
        d.seen.clear();
        LOG_WARNING(Render_Vulkan, "D1 dump: started");
    }
}
void D1DumpTexture(Runtime& runtime, Scheduler& scheduler, VideoCore::Image& image, u64 hash) {
    auto& d = D1DumpState();
    if (!d.active || image.info.props.is_block || image.info.num_samples > 1) {
        return;
    }
    if (!d.seen.insert(image.info.guest_address ^ (hash * 0x9E3779B97F4A7C15ull)).second ||
        d.seen.size() > 800) {
        return;
    }
    const bool depth = image.info.props.is_depth;
    const u32 bpp = depth ? 4 : image.info.num_bits / 8;
    const u32 w = image.info.size.width, h = image.info.size.height;
    // 3D images: every slice, stacked vertically in the file (named W x H*D).
    const u32 dz = image.info.type == AmdGpu::ImageType::Color3D ? image.info.size.depth : 1;
    const u64 size = u64(w) * h * dz * bpp;
    if (bpp == 0 || size == 0 || size > (64ull << 20)) {
        return;
    }
    const auto dl =
        runtime.GetStagingPool().Request(size, VideoCore::MemoryType::HostCached, 16, true);
    const vk::BufferImageCopy copy = {
        .bufferOffset = dl.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask =
                    depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {w, h, dz},
    };
    runtime.DownloadImage(&image, dl.buffer, std::span{&copy, 1});
    std::string name = fmt::format("{}/{:04}_{:x}_{:016x}_{}x{}_{}_{}.raw", d.dir, d.seq++,
                                   image.info.guest_address, hash, w, h * dz,
                                   vk::to_string(image.info.pixel_format), bpp);
    scheduler.DeferPriorityOperation([&runtime, dl, size, name = std::move(name)] {
        dl.Invalidate();
        if (std::FILE* f = std::fopen(name.c_str(), "wb")) {
            std::fwrite(dl.mapped, 1, size, f);
            std::fclose(f);
        }
        runtime.GetStagingPool().FreeDeferred(dl);
    });
}
void D1DumpEvent(std::string&& e) {
    auto& d = D1DumpState();
    // Events naming the traced image (D1_TRACE_IMAGE) also go to the log, interleaved with the
    // texture cache's trace of that address.
    static const std::string traced = [] {
        const char* v = std::getenv("D1_TRACE_IMAGE");
        return v ? std::string(v) : std::string();
    }();
    if (d.active && !traced.empty() && e.find(traced) != std::string::npos) {
        LOG_WARNING(Render_Vulkan, "D1 event {}", e);
    }
    if (d.active && d.events.size() < 200000) {
        d.events.push_back(std::move(e));
    }
}
bool D1DumpActive() {
    return D1DumpState().active;
}
} // namespace

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

// D1 (F51, d1reimagined-source notes): real occlusion queries. The PM4 ZPASS_DONE dump
// (PixelPipeStatDump) writes, per render backend, a running count of the samples that passed the
// depth test; the game reads the difference between two dumps (begin, end) around the draws it is
// testing. Upstream writes an ever-growing stand-in, so every query reads "visible": Destiny's lens
// flares and the tripmines' glare were drawn through walls. With D1_OCCLUSION=1 each draw between
// a begin dump and its end dump runs inside a Vulkan occlusion query, and the end dump is written
// once the GPU has done those draws: backend 0 the true running count, the other backends
// constant (a zero difference), each with the valid bit.
struct Rasterizer::Occlusion {
    static constexpr u32 PoolSize = 8192;
    vk::UniqueQueryPool pool;
    u32 next = 0;           // the next slot
    u32 interval_first = 0; // the first slot since the last dump
    u32 in_flight = 0;      // slots issued and not yet read back
    bool armed = false;     // between a begin dump and its end dump: draws are counted
    bool precise = false;   // occlusionQueryPrecise: exact sample counts (F51)
    u32 logged = 0;         // the first dumps' counts go to the log (warning level)
    u64 total = 0;          // samples counted, in dump order (deferred operations run in order)
    std::mutex mutex;
};

static bool D1Occlusion() {
    static const bool on = [] {
        const char* s = std::getenv("D1_OCCLUSION");
        return s != nullptr && s[0] != '\0' && std::strcmp(s, "0") != 0;
    }();
    return on;
}

// D1 FORK-LOCAL CHANGE (F53): D1_STENCIL_CLEAR_MASK / D1_STENCIL_CLEAR_LOG. Destiny's reticle draw
// discards unless stencil bit 0x04 (the sight window) survives, but a RenderDoc capture shows eight
// later stencil_clear_enable passes (clear values 16,16,16,16,16,0,16,0) that this emulator runs
// as full 8-bit clears. With the switch on, a clear whose guest stencil write mask is not 0xFF
// changes only the masked bits (the game's own masks are 0x10 here). Seen in game: with it the
// reticle and the sight-glass overlays draw. Off by default; with the switch off nothing changes.
static bool D1EnvOn(const char* name) {
    const char* s = std::getenv(name);
    return s != nullptr && s[0] != '\0' && std::strcmp(s, "0") != 0;
}

static bool D1StencilClearMask() {
    static const bool on = D1EnvOn("D1_STENCIL_CLEAR_MASK");
    return on;
}

static bool D1StencilClearLog() {
    static const bool on = D1StencilClearMask() || D1EnvOn("D1_STENCIL_CLEAR_LOG");
    return on;
}

// True when a guest stencil clear is to be done as a masked draw instead of an attachment clear.
static bool D1StencilClearMasked(const AmdGpu::Regs& regs) {
    return D1StencilClearMask() && regs.depth_render_control.stencil_clear_enable &&
           regs.depth_buffer.StencilValid() && regs.stencil_ref_front.stencil_write_mask != 0xFF;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()},
      submit_draw_interval{EmulatorSettings.GetSubmitDrawInterval()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    if (D1Occlusion() && instance.IsHostQueryResetSupported()) {
        const vk::QueryPoolCreateInfo pool_ci = {
            .queryType = vk::QueryType::eOcclusion,
            .queryCount = Occlusion::PoolSize,
        };
        auto [pool_result, pool] = instance.GetDevice().createQueryPoolUnique(pool_ci);
        if (pool_result == vk::Result::eSuccess) {
            occlusion = std::make_unique<Occlusion>();
            occlusion->pool = std::move(pool);
            occlusion->precise = instance.GetPhysicalDevice().getFeatures().occlusionQueryPrecise;
            instance.GetDevice().resetQueryPool(*occlusion->pool, 0, Occlusion::PoolSize);
            LOG_INFO(Render_Vulkan, "D1_OCCLUSION: real occlusion queries ({} slots)",
                     Occlusion::PoolSize);
        } else {
            LOG_ERROR(Render_Vulkan, "D1_OCCLUSION: no query pool ({}); the stand-in stays",
                      vk::to_string(pool_result));
        }
    } else if (D1Occlusion()) {
        LOG_ERROR(Render_Vulkan, "D1_OCCLUSION: host query reset unsupported; the stand-in stays");
    }
    memory->SetRasterizer(this);
    if (D1DrawPerf::TexMemoEnabled()) {
        d1_target_memo = std::make_unique<std::remove_reference_t<decltype(*d1_target_memo)>>();
    }

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
}

Rasterizer::~Rasterizer() = default;

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->RenderRegs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

// D1_TEX_MEMO: a T# or a colour/depth target that resolved to an exact match in the texture cache
// resolves to the same image while the cache registers and unregisters nothing, so the ImageDesc
// (format, tiling and mip layout) and the page-table search are done once per generation, not per
// draw. Lookups that resolved an overlap, expanded or created an image are never remembered.
template <typename Key, std::size_t N, typename Make>
VideoCore::ImageId Rasterizer::D1FindImage(D1DrawPerf::GenerationMemo<Key, D1Found, N>* memo,
                                           const Key& key, VideoCore::TextureCache::ImageDesc& desc,
                                           Make&& make, bool is_target) {
    using D1DrawPerf::Counter;
    if (!memo) {
        make(desc);
        return texture_cache.FindImage(desc);
    }
    D1DrawPerf::Count(is_target ? Counter::TargetMemoLookups : Counter::TexMemoLookups);
    const u64 gen = texture_cache.D1Generation();
    if (const D1Found* found = memo->Find(key, gen)) {
        D1DrawPerf::Count(is_target ? Counter::TargetMemoHits : Counter::TexMemoHits);
        desc = found->desc;
        texture_cache.D1MarkFound(found->id);
        return found->id;
    }
    make(desc);
    bool perfect = false;
    const VideoCore::ImageId id = texture_cache.FindImage(desc, false, &perfect);
    if (perfect && texture_cache.D1Generation() == gen) {
        memo->Store(key, gen, D1Found{id, desc});
    }
    return id;
}

// D1_STREAM_UNTRACKED: read-only data up to 16 KB is copied into the stream buffer for each draw.
// Only the CPU writes that buffer (the per-draw copies, the tile manager's parameters), and a range
// is not rewritten before the GPU is done with it (the stream buffer's own watches), so tracking
// the GPU's reads of it for barriers finds nothing: IsBufferAccessed checks its write ranges, which
// stay empty, and AccessBuffer only grows its read ranges, thousands per submit.
bool Rasterizer::D1StreamUntracked(const VideoCore::Buffer* buffer) {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_STREAM_UNTRACKED");
        return v && v[0] == '1';
    }();
    return enabled && buffer == &buffer_cache.GetStreamBuffer();
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = liverpool->RenderRegs();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = Scratch().cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask =
            regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            continue;
        }
        const auto& hint = liverpool->RenderCbExtent()[cb];
        image_id = Scratch().bound_images.emplace_back(D1FindImage(
            d1_target_memo.get(), D1DrawPerf::MakeKey<16>(0, col_buf, hint), desc,
            [&](auto& d) { std::construct_at(&d, col_buf, hint); }, true));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if ((regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = liverpool->RenderDbExtent();
        auto& [image_id, desc] = Scratch().db_desc;
        image_id = Scratch().bound_images.emplace_back(D1FindImage(
            d1_target_memo.get(),
            D1DrawPerf::MakeKey<16>(1, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                    htile_address, hint),
            desc,
            [&](auto& d) {
                std::construct_at(&d, regs.depth_buffer, regs.depth_view, regs.depth_control,
                                  htile_address, hint);
            },
            true));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        Scratch().db_desc.image_id = {};
    }
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

static vk::ClearValue AdjustFallbackSrgbClear(vk::ClearValue value, vk::Format guest_fmt,
                                              vk::Format host_fmt) {
    const auto encode = [](float c) {
        c = std::clamp(c, 0.0f, 1.0f);
        return c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    };
    if (guest_fmt == vk::Format::eR8Srgb && host_fmt == vk::Format::eR8Unorm) {
        value.color.float32[0] = encode(value.color.float32[0]);
    } else if (guest_fmt == vk::Format::eR8G8Srgb && host_fmt == vk::Format::eR8G8Unorm) {
        value.color.float32[0] = encode(value.color.float32[0]);
        value.color.float32[1] = encode(value.color.float32[1]);
    }
    return value;
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = liverpool->RenderRegs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, liverpool->RenderCbExtent()[0]);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value =
        AdjustFallbackSrgbClear(LiverpoolToVK::ColorBufferClearValue(col_buf),
                                image.info.pixel_format, image.backing->image.image_ci.format);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// D1_PIPELINE_AHEAD: the part of FilterDraw that decides, from the registers alone, whether a
// draw is drawn (the decoder looks pipelines up only for those).
static bool D1WouldDraw(const AmdGpu::Regs& regs) {
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || regs.primitive_type == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool cb_disabled = mode == Mode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(cb_disabled && (depth_copy || stencil_copy));
}

std::unique_ptr<D1AheadDraw> Rasterizer::D1PrepareAhead(const AmdGpu::Regs& regs) {
    auto ahead = std::make_unique<D1AheadDraw>();
    D1PrepareAheadInto(regs, *ahead);
    return ahead;
}

void Rasterizer::D1PrepareAheadInto(const AmdGpu::Regs& regs, D1AheadDraw& out) {
    // (a reused D1AheadDraw keeps its vectors' storage)
    D1AheadDraw* ahead = &out;
    ahead->pipeline = nullptr;
    ahead->stages = {};
    ahead->flat.clear();
    ahead->vs_sharps.clear();
    ahead->seq = D1Undo::Instance().WriteSeq();
    if (!D1WouldDraw(regs)) {
        return;
    }
    pipeline_cache.D1SetRegs(&regs);
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    pipeline_cache.D1SetRegs(nullptr);
    ahead->pipeline = pipeline;
    if (!pipeline) {
        return;
    }
    const auto stages = pipeline->GetStages();
    for (u32 i = 0; i < stages.size(); ++i) {
        const Shader::Info* info = stages[i];
        if (!info) {
            continue;
        }
        auto& st = ahead->stages[i];
        st.info = info;
        st.pgm_base = info->pgm_base;
        st.num_user_data = static_cast<u32>(std::min<size_t>(info->user_data.size(), 16));
        std::copy_n(info->user_data.data(), st.num_user_data, st.user_data.data());
        st.flat_at = static_cast<u32>(ahead->flat.size());
        st.flat_size = static_cast<u32>(info->flattened_ud_buf.size());
        ahead->flat.insert(ahead->flat.end(), info->flattened_ud_buf.begin(),
                           info->flattened_ud_buf.end());
    }
    const auto& fetch = pipeline->GetFetchShader();
    const Shader::Info* vs = stages[u32(Shader::SwStage::Vertex)];
    if (vs && !fetch.Empty()) {
        for (const auto& attrib : fetch.attributes) {
            ahead->vs_sharps.push_back(attrib.GetSharp(*vs));
        }
    }
    return;
}

void Rasterizer::D1InstallAhead(const D1AheadDraw& ahead) {
    Scratch().d1_stage_view.fill(nullptr);
    for (u32 i = 0; i < ahead.stages.size(); ++i) {
        const auto& st = ahead.stages[i];
        if (!st.info) {
            continue;
        }
        auto& clone = Scratch().d1_clones[st.info];
        if (!clone) {
            clone = std::make_unique<D1StageClone>(D1StageClone{*st.info, {}});
        }
        clone->info.pgm_base = st.pgm_base;
        clone->user_data = st.user_data;
        clone->info.user_data = std::span<const u32>{clone->user_data.data(), st.num_user_data};
        clone->info.flattened_ud_buf.assign(ahead.flat.begin() + st.flat_at,
                                            ahead.flat.begin() + st.flat_at + st.flat_size);
        Scratch().d1_stage_view[i] = &clone->info;
    }
    Scratch().d1_ahead = &ahead;
}

std::span<const Shader::Info* const> Rasterizer::D1DrawStages(const Pipeline* pipeline) const {
    if (Scratch().d1_ahead && !pipeline->IsCompute()) {
        return std::span{Scratch().d1_stage_view.cbegin(), Scratch().d1_stage_view.cend() - 1};
    }
    return pipeline->GetStages();
}

// D1_DEPTH_SHARED=1: Destiny samples its depth buffer while the same buffer is bound as a
// depth-read-only (stencil-writing) attachment, draw after draw. The two uses took different
// layouts, so every switch was a barrier and ended the render pass (~33,000 a second in the
// Tower). Both now use the general layout with the union of their access, which needs no barrier
// between them; a depth-writing pass (or anything else) still transitions with a barrier.
// Whole-image states only (no partial subresource tracking).
static bool D1DepthSharedEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_DEPTH_SHARED");
        return v && v[0] == '1';
    }();
    return enabled;
}

bool Rasterizer::D1DepthShared(const VideoCore::Image& image) const {
    return D1DepthSharedEnabled() && image.info.props.is_depth &&
           image.backing->subresource_states.empty();
}

bool Rasterizer::D1TransitDepthShared(VideoCore::Image& image,
                                      const VideoCore::SubresourceRange& range) {
    return runtime.Transit(
        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eDepthStencilAttachmentRead |
            vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
        range);
}

// D1_DRAW_STATS=2: which part of a draw first asked for a barrier (a barrier ends the render
// pass), counted per draw and logged every 5 s. phase -1 starts a draw, 6 ends it.
static void D1BarrierPhase(int phase) {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_DRAW_STATS");
        return v && std::string_view{v} == "2";
    }();
    if (!enabled) {
        return;
    }
    static std::array<u64, 8> counts{};
    static u64 draws = 0;
    static auto last = std::chrono::steady_clock::now();
    thread_local bool seen = false;
    if (phase < 0) {
        seen = false;
        ++draws;
        return;
    }
    if (!seen && Rasterizer::D1NeedsBarrier()) {
        seen = true;
        ++counts[phase];
    }
    if (phase == 6 && std::chrono::steady_clock::now() - last > std::chrono::seconds(5)) {
        last = std::chrono::steady_clock::now();
        LOG_INFO(Render_Vulkan,
                 "D1 barriers in 5 s by first asker: targets {}, buffers {}, textures {}, "
                 "begin rendering {}, vertex {}, index {} (of {} draws)",
                 counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], draws);
        counts.fill(0);
        draws = 0;
    }
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const D1AheadDraw* d1_ahead_draw) {
    RENDERER_TRACE;
    // D1_PIPELINE_AHEAD: the stage copies are this draw's only.
    struct D1AheadReset {
        const D1AheadDraw*& ahead;
        ~D1AheadReset() {
            ahead = nullptr;
        }
    } d1_ahead_reset{Scratch().d1_ahead};
    // D1_DRAW_STATS: time the draw's phases.
    D1DrawPerf::CallTimer d1_timer{D1DrawPerf::Kind::Draw};

    FlushPeriodically();
    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }
    // D1_GPU_THREADS: this draw's commands go to the recording thread (until something records
    // directly, which waits for it).
    scheduler.D1BeginDeferred();
    // D1_RING_BATCH: the draw's commands reach the recording thread together.
    const D1Rec::Recorder::Batch d1_batch{scheduler.D1RecorderOrNull()};

    const auto& regs = liverpool->RenderRegs();
    const GraphicsPipeline* pipeline =
        d1_ahead_draw ? d1_ahead_draw->pipeline : pipeline_cache.GetGraphicsPipeline();
    if (d1_ahead_draw && pipeline) {
        D1InstallAhead(*d1_ahead_draw);
    }
    d1_timer.Mark(D1DrawPerf::Phase::Pipeline);
    D1DrawPerf::Mark(D1DrawPerf::Step::Pipeline);
    if (!pipeline) {
        return;
    }

    D1BarrierPhase(-1);
    PrepareRenderState(pipeline);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::RenderState);
    D1BarrierPhase(0);
    D1DrawPerf::Mark(D1DrawPerf::Step::RenderTargets);
    if (!BindResources(pipeline)) {
        return;
    }
    d1_timer.Mark(D1DrawPerf::Phase::Resources);
    const auto state = BeginRendering(pipeline);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::BeginRendering);
    D1BarrierPhase(3);
    D1DrawPerf::Mark(D1DrawPerf::Step::BeginRendering);

    BindVertexBuffers(pipeline);
    D1BarrierPhase(4);
    D1DrawPerf::Mark(D1DrawPerf::Step::VertexBuffers);
    if (is_indexed) {
        BindIndexBuffer(index_offset);
        D1BarrierPhase(5);
        D1DrawPerf::Mark(D1DrawPerf::Step::IndexBuffer);
    }
    D1DrawPerf::SubMark(D1DrawPerf::Sub::VertexBuffers);
    D1BarrierPhase(6);

    if (Scratch().needs_barrier) {
        runtime.FlushBarriers();
    }
    D1DrawPerf::SubMark(D1DrawPerf::Sub::Barriers);
    D1DrawPerf::Mark(D1DrawPerf::Step::Barriers);

    pipeline->BindResources(Scratch().set_writes, Scratch().push_data);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::Push);
    D1DrawPerf::Mark(D1DrawPerf::Step::Descriptors);
    UpdateDynamicState(pipeline, is_indexed);
    D1DrawPerf::Mark(D1DrawPerf::Step::DynamicState);
    scheduler.BeginRendering(state);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::DynamicState);
    ++scheduler.d1_pass_draws; // D1_FRAME_TRACE
    D1DrawPerf::Mark(D1DrawPerf::Step::BeginPass);

    const auto& vs_info = Scratch().d1_ahead
                              ? *Scratch().d1_stage_view[u32(Shader::SwStage::Vertex)]
                              : pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    const D1Cmd cmdbuf{scheduler}; // D1_GPU_THREADS
    BindGraphicsPipeline(pipeline);

    const bool counted = OcclusionBegin(cmdbuf);
    if (is_indexed) {
        cmdbuf.drawIndexed(regs.num_indices, regs.num_instances.NumInstances(), 0,
                           s32(vertex_offset), instance_offset);
    } else {
        cmdbuf.draw(regs.num_indices, regs.num_instances.NumInstances(), vertex_offset,
                    instance_offset);
    }
    OcclusionEnd(cmdbuf, counted);
    DebugState.IncDrawCall();
    D1DrawPerf::Mark(D1DrawPerf::Step::DrawCommand);

    ResetBindings(false);
    D1DrawPerf::Mark(D1DrawPerf::Step::Reset);
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    D1DrawPerf::CallTimer d1_timer{D1DrawPerf::Kind::DrawIndirect};

    FlushPeriodically();
    scheduler.PopPendingOperations();

    if (!FilterDraw()) {
        return;
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
        .is_indirect = true,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    d1_timer.Mark(D1DrawPerf::Phase::Pipeline);
    if (!pipeline) {
        return;
    }

    PrepareRenderState(pipeline);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::RenderState);
    if (!BindResources(pipeline)) {
        return;
    }
    d1_timer.Mark(D1DrawPerf::Phase::Resources);
    const auto state = BeginRendering(pipeline);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::BeginRendering);

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        BindIndexBuffer(0, true);
    }
    D1DrawPerf::SubMark(D1DrawPerf::Sub::VertexBuffers);

    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size);
    Scratch().needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    Scratch().bound_buffers.emplace_back(buffer, base, size,
                                         vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4);
        Scratch().needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        Scratch().bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                             vk::AccessFlagBits2::eIndirectCommandRead);
    }

    if (Scratch().needs_barrier) {
        runtime.FlushBarriers();
    }
    D1DrawPerf::SubMark(D1DrawPerf::Sub::Barriers);

    pipeline->BindResources(Scratch().set_writes, Scratch().push_data);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::Push);
    UpdateDynamicState(pipeline, is_indexed);
    scheduler.BeginRendering(state);
    D1DrawPerf::SubMark(D1DrawPerf::Sub::DynamicState);

    const auto cmdbuf = scheduler.CommandBuffer();
    BindGraphicsPipeline(pipeline);

    const bool counted = OcclusionBegin(cmdbuf);
    if (is_indexed) {
        ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndexedIndirectCount(buffer->Handle(), base, count_buffer->Handle(),
                                            count_offset, max_count, stride);
        } else {
            cmdbuf.drawIndexedIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    } else {
        ASSERT(sizeof(VkDrawIndirectCommand) == stride);

        if (count_address != 0) {
            cmdbuf.drawIndirectCount(buffer->Handle(), base, count_buffer->Handle(), count_offset,
                                     max_count, stride);
        } else {
            cmdbuf.drawIndirect(buffer->Handle(), base, max_count, stride);
        }
        DebugState.IncDrawCall();
    }
    OcclusionEnd(cmdbuf, counted);

    ResetBindings(false);
}

// D1 diagnostics: D1_TRACE_COVER=<n> logs (error level, once per distinct value) every viewport or
// scissor whose right edge is n and every compute dispatch n threads wide: which pass stops at n
// when the game renders wider (the render-size work, d1reimagined-source
// notes/ps4-56578-resolution).
static u32 D1TraceCover() {
    static const u32 n = [] {
        const char* v = std::getenv("D1_TRACE_COVER");
        return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    return n;
}
static bool D1CoverFirst(u64 key) {
    static std::mutex m;
    static std::unordered_set<u64> seen;
    std::scoped_lock lk{m};
    return seen.insert(key).second;
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    D1DrawPerf::CallTimer d1_timer{D1DrawPerf::Kind::Dispatch};

    FlushPeriodically();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    d1_timer.Mark(D1DrawPerf::Phase::Pipeline);
    if (!pipeline) {
        return;
    }

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    if (ExecuteShaderHLE(cs, liverpool->RenderRegs(), cs_program, *this)) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }
    d1_timer.Mark(D1DrawPerf::Phase::Resources);

    if (Scratch().needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(Scratch().set_writes, Scratch().push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    if (const u32 n = D1TraceCover(); n != 0) {
        const u32 wide = cs_program.dim_x * cs_program.num_thread_x.full;
        const u64 shader = reinterpret_cast<u64>(cs_program.Address<u8*>());
        if (wide == n && D1CoverFirst(shader ^ (u64(wide) << 48))) {
            LOG_ERROR(
                Render_Vulkan, "D1 cover {}: dispatch {}x{}x{} groups of {}x{}x{} shader {:#x}", n,
                cs_program.dim_x, cs_program.dim_y, cs_program.dim_z, cs_program.num_thread_x.full,
                cs_program.num_thread_y.full, cs_program.num_thread_z.full, shader);
        }
    }
    cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    DebugState.IncDispatch();

    ResetBindings(true);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    D1DrawPerf::CallTimer d1_timer{D1DrawPerf::Kind::Dispatch};

    FlushPeriodically();
    scheduler.PopPendingOperations();

    const auto& cs_program = liverpool->GetCsRegs();
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    d1_timer.Mark(D1DrawPerf::Phase::Pipeline);
    if (!pipeline) {
        return;
    }

    if (!BindResources(pipeline)) {
        return;
    }
    d1_timer.Mark(D1DrawPerf::Phase::Resources);

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size);
    Scratch().needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    Scratch().bound_buffers.emplace_back(buffer, base, size,
                                         vk::AccessFlagBits2::eIndirectCommandRead);

    if (Scratch().needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    pipeline->BindResources(Scratch().set_writes, Scratch().push_data);

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
    cmdbuf.dispatchIndirect(buffer->Handle(), base);
    DebugState.IncDispatch();

    ResetBindings(true);
}

void Rasterizer::FlushPeriodically() {
    if (submit_draw_interval == 0) {
        return;
    }
    if (const u64 tick = scheduler.CurrentTick(); tick != last_submit_tick) {
        last_submit_tick = tick;
        draws_since_submit = 0;
    }
    if (++draws_since_submit >= submit_draw_interval) {
        scheduler.Flush();
    }
}

u64 Rasterizer::Flush() {
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    D1DrawPerf::SplitScope d1_split{D1DrawPerf::SplitCat::Finish};
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    D1DrawPerf::SplitScope d1_split{D1DrawPerf::SplitCat::OnSubmit};
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

void Rasterizer::OnFence() {
    D1DrawPerf::SplitScope d1_split{D1DrawPerf::SplitCat::Fence};
    texture_cache.ProcessDownloadImages();
}

template <typename Cmd>
bool Rasterizer::OcclusionBegin(const Cmd& cmdbuf) {
    if (!occlusion || !occlusion->armed) {
        return false;
    }
    std::scoped_lock lk{occlusion->mutex};
    if (occlusion->in_flight + 1 >= Occlusion::PoolSize) {
        return false; // every slot is waiting to be read: this draw goes uncounted
    }
    // D1 (F51): precise counts. Destiny reads the samples a flare's disc passed against the disc's
    // pixel area and draws the flare only above 35% (FUN_007fbd90: vis = (count/area - 0.35)/0.65);
    // the hardware's PERFECT_ZPASS_COUNTS are exact, and a non-precise query need not be. Checked
    // in run gh19 (8 November): the game's stored counts and reference areas agree (e.g. 279/289).
    cmdbuf.beginQuery(*occlusion->pool, occlusion->next,
                      occlusion->precise ? vk::QueryControlFlagBits::ePrecise
                                         : vk::QueryControlFlags{});
    return true;
}

template <typename Cmd>
void Rasterizer::OcclusionEnd(const Cmd& cmdbuf, bool began) {
    if (!began) {
        return;
    }
    std::scoped_lock lk{occlusion->mutex};
    cmdbuf.endQuery(*occlusion->pool, occlusion->next);
    occlusion->next = (occlusion->next + 1) % Occlusion::PoolSize;
    ++occlusion->in_flight;
}

bool Rasterizer::OcclusionDump(u64* results, u32 pairs) {
    if (!occlusion) {
        return false;
    }
    static constexpr u64 ValidBit = 0x8000000000000000ULL;
    // Destiny's dumps come in pairs (FUN_00f80ae0): the begin dump at the query's 16-byte-aligned
    // address, the end dump at address + 8, and it reads only end - begin. So only the draws
    // between a begin and its end are counted, and a begin dump (nothing counted since the last
    // end) is written at once without waiting for the GPU: one wait per query instead of two, and
    // no queries around the rest of the frame (about 3 ms a frame uncapped, runs gh22/gh23).
    const bool is_end = (reinterpret_cast<uintptr_t>(results) & 8) != 0;
    u32 first, count;
    {
        std::scoped_lock lk{occlusion->mutex};
        occlusion->armed = !is_end;
        first = occlusion->interval_first;
        count = (occlusion->next + Occlusion::PoolSize - first) % Occlusion::PoolSize;
        occlusion->interval_first = occlusion->next;
        if (count == 0) {
            results[0] = occlusion->total | ValidBit;
            for (u32 i = 1; i < pairs; ++i) {
                results[2 * i] = ValidBit;
            }
            return true;
        }
    }
    // The game reads the dump right after it (lens flares, the tripmines' glare): a dump written
    // later, by a deferred operation, read as "not yet valid" and every flare stayed hidden (run
    // gh10, 8 November). So the draws before it are finished now and the count written at once.
    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const vk::QueryPool pool = *occlusion->pool;
    u64 samples = 0;
    std::vector<u64> data(count);
    for (u32 done = 0; done < count;) {
        const u32 at = (first + done) % Occlusion::PoolSize;
        const u32 run = std::min(count - done, Occlusion::PoolSize - at);
        const vk::Result r = device.getQueryPoolResults(
            pool, at, run, run * sizeof(u64), data.data() + done, sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
        if (r == vk::Result::eSuccess) {
            for (u32 k = done; k < done + run; ++k) {
                samples += data[k];
            }
        }
        device.resetQueryPool(pool, at, run);
        done += run;
    }
    std::scoped_lock lk{occlusion->mutex};
    occlusion->in_flight -= std::min(occlusion->in_flight, count);
    occlusion->total += samples;
    if (occlusion->logged < 40) {
        ++occlusion->logged;
        LOG_WARNING(Render_Vulkan, "D1_OCCLUSION dump: {} draws, {} samples (precise {})", count,
                    samples, occlusion->precise);
    }
    results[0] = occlusion->total | ValidBit;
    for (u32 i = 1; i < pairs; ++i) {
        results[2 * i] = ValidBit;
    }
    return true;
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    Scratch().set_write_index = 0;
    Scratch().set_writes.clear();
    Scratch().buffer_infos.clear();
    Scratch().image_infos.clear();
    Scratch().stage_image_writes.clear();

    bool uses_dma = false;
    u32 num_images = 0;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    Scratch().push_data = MakeUserData(liverpool->RenderRegs());
    D1DrawPerf::Mark(D1DrawPerf::Step::UserData);
    for (const auto* stage : D1DrawStages(pipeline)) {
        if (!stage) {
            continue;
        }
        Scratch().set_writes.resize(Scratch().set_writes.size() + stage->buffers.size() +
                                    stage->images.size() + stage->samplers.size());
        BindBuffers(*stage, binding, Scratch().push_data);
        D1BarrierPhase(1);
        D1DrawPerf::SubMark(D1DrawPerf::Sub::Buffers);
        D1DrawPerf::Mark(D1DrawPerf::Step::Buffers);
        PrepareTextures(*stage, binding, num_images);
        D1BarrierPhase(2);
        D1DrawPerf::SubMark(D1DrawPerf::Sub::Textures);
        uses_dma |= stage->uses_dma;
    }
    BindTextures(num_images);

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }

    return true;
}

// D1_GEOMETRY_MEMO=1: about half of Destiny's draws bind the vertex and index buffers the draw
// before them bound (the same mesh again), and each still sorted and merged its ranges, looked
// each up in the buffer cache and compared the result with the last bind, to then skip the bind.
// A draw whose guest buffers equal the last draw's skips all of that when the last draw bound
// them all in place in the arena, on this command buffer, and since then no memory was marked
// CPU-modified, no arena was made and no buffer write was noted (so the data is unchanged where
// it lies and no barrier is due).
static bool D1GeometryMemoEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_GEOMETRY_MEMO");
        return v && v[0] == '1';
    }();
    return enabled;
}

void Rasterizer::BindGraphicsPipeline(const GraphicsPipeline* pipeline) {
    // D1_DRAW_FAST: Destiny draws runs of the same technique and re-binds its state at the start of
    // each command buffer; binding the pipeline the command buffer already has is skipped.
    auto& binds = scheduler.GetDynamicState().d1_binds;
    const vk::Pipeline handle = pipeline->Handle();
    if (D1DrawPerf::FastEnabled() &&
        !binds.graphics_pipeline.Changed(std::bit_cast<u64>(static_cast<VkPipeline>(handle)))) {
        D1DrawPerf::Count(D1DrawPerf::Counter::PipelineBindsSkipped);
        return;
    }
    D1DrawPerf::Count(D1DrawPerf::Counter::PipelineBinds);
    D1Cmd{scheduler}.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto& regs = liverpool->RenderRegs();
    VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
    VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    pipeline->GetVertexInputs(
        attributes, bindings, divisors, guest_buffers, regs.vgt_instance_step_rate_0,
        regs.vgt_instance_step_rate_1,
        Scratch().d1_ahead ? Scratch().d1_stage_view[u32(Shader::SwStage::Vertex)] : nullptr,
        Scratch().d1_ahead && !Scratch().d1_ahead->vs_sharps.empty()
            ? Scratch().d1_ahead->vs_sharps.data()
            : nullptr);

    auto& d1_binds = scheduler.GetDynamicState().d1_binds;
    static_assert(MaxVertexBufferCount == DynamicState::D1Binds::MaxVertexInputs);
    const bool d1_fast = D1DrawPerf::FastEnabled();
    if (instance.IsVertexInputDynamicState()) {
        // D1_DRAW_FAST: the same vertex layout as the last draw on this command buffer is not set
        // again (both lists are compared, so both are remembered).
        const bool new_bindings = !d1_fast || d1_binds.vertex_bindings.Changed(
                                                  std::span{bindings.data(), bindings.size()});
        const bool new_attributes =
            !d1_fast ||
            d1_binds.vertex_attributes.Changed(std::span{attributes.data(), attributes.size()});
        if (new_bindings || new_attributes) {
            // Update current vertex inputs.
            D1DrawPerf::Count(D1DrawPerf::Counter::VertexInputs);
            D1Cmd{scheduler}.setVertexInputEXT(bindings, attributes);
        } else {
            D1DrawPerf::Count(D1DrawPerf::Counter::VertexInputsSkipped);
        }
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    // D1_GEOMETRY_MEMO: the last draw's buffers, still bound and unchanged?
    const bool d1_memo_on = D1GeometryMemoEnabled() && d1_fast &&
                            instance.IsVertexInputDynamicState() &&
                            guest_buffers.size() <= d1_vertex_memo.buffers.size();
    const u64 d1_geometry_epoch = d1_memo_on ? buffer_cache.D1GeometryEpoch() : 0;
    const u64 d1_buffer_writes = runtime.D1BufferWrites();
    if (d1_memo_on && d1_vertex_memo.valid && d1_vertex_memo.binds_epoch == d1_binds.epoch &&
        d1_vertex_memo.geometry_epoch == d1_geometry_epoch &&
        d1_vertex_memo.buffer_writes == d1_buffer_writes &&
        d1_vertex_memo.count == guest_buffers.size() &&
        std::memcmp(d1_vertex_memo.buffers.data(), guest_buffers.data(),
                    guest_buffers.size() * sizeof(AmdGpu::Buffer)) == 0) {
        D1DrawPerf::Count(D1DrawPerf::Counter::VertexBuffersSkipped);
        return;
    }
    d1_vertex_memo.valid = false;
    bool d1_all_arena = true;
    const auto d1_remember = [&] {
        if (!d1_memo_on || !d1_all_arena) {
            return;
        }
        // (the counters as read before the lookups: a change during them only costs a miss)
        d1_vertex_memo.valid = true;
        d1_vertex_memo.binds_epoch = d1_binds.epoch;
        d1_vertex_memo.geometry_epoch = d1_geometry_epoch;
        d1_vertex_memo.buffer_writes = d1_buffer_writes;
        d1_vertex_memo.count = static_cast<u32>(guest_buffers.size());
        std::memcpy(d1_vertex_memo.buffers.data(), guest_buffers.data(),
                    guest_buffers.size() * sizeof(AmdGpu::Buffer));
    };

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        const u64 mapped_size =
            buffer.base_address != 0 ? MappedSize(buffer.base_address, buffer.GetSize()) : 0;
        if (mapped_size != 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + mapped_size);
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = range.GetSize();
        // D1_GEOMETRY_ARENA: unchanged vertex data is bound where it lies, not copied per draw.
        std::tie(range.buffer, range.offset) =
            buffer_cache.D1ObtainGeometry(range.base_address, static_cast<u32>(size));
        d1_all_arena &= range.buffer != &buffer_cache.GetStreamBuffer();
        if (!D1StreamUntracked(range.buffer)) {
            Scratch().needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
            Scratch().bound_buffers.emplace_back(range.buffer, range.offset, size,
                                                 vk::AccessFlagBits2::eVertexAttributeRead);
        }
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        const auto host_buffer_info =
            std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                return buffer.base_address >= range.base_address &&
                       buffer.base_address < range.end_address;
            });
        const u64 mapped_size =
            buffer.base_address != 0 ? MappedSize(buffer.base_address, buffer.GetSize()) : 0;
        if (mapped_size != 0 && host_buffer_info != ranges_merged.cend()) {
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(mapped_size);
        host_strides.push_back(buffer.GetStride());
    }

    const auto num_buffers = guest_buffers.size();
    if (d1_fast && instance.IsVertexInputDynamicState()) {
        // D1_DRAW_FAST: the same buffers at the same offsets as the last draw on this command
        // buffer are not bound again. Only with dynamic vertex input: otherwise the strides are
        // pipeline dynamic state, which a pipeline without vertex bindings leaves undefined.
        VertexInputs<D1DrawPerf::VertexBufferBind> d1_vbs;
        for (size_t i = 0; i < num_buffers; ++i) {
            d1_vbs.push_back({std::bit_cast<u64>(static_cast<VkBuffer>(host_buffers[i])),
                              host_offsets[i], host_sizes[i], host_strides[i]});
        }
        if (!d1_binds.vertex_buffers.Changed(std::span{d1_vbs.data(), d1_vbs.size()})) {
            D1DrawPerf::Count(D1DrawPerf::Counter::VertexBuffersSkipped);
            d1_remember();
            return;
        }
    }
    d1_remember();
    D1DrawPerf::Count(D1DrawPerf::Counter::VertexBuffers);
    const D1Cmd cmdbuf{scheduler}; // D1_GPU_THREADS
    if (instance.IsVertexInputDynamicState()) {
        cmdbuf.bindVertexBuffers(0, num_buffers, host_buffers.data(), host_offsets.data());
    } else {
        cmdbuf.bindVertexBuffers2(0, num_buffers, host_buffers.data(), host_offsets.data(),
                                  host_sizes.data(), host_strides.data());
    }
}

void Rasterizer::BindIndexBuffer(u32 index_offset, bool is_indirect) {
    const auto& regs = liverpool->RenderRegs();

    // Figure out index type and size.
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr base_address = regs.index_base_address.Address<VAddr>();
    const VAddr index_address = base_address + u64(index_offset) * index_size;

    // Bind index buffer.
    const u32 num_indices =
        is_indirect ? regs.max_index_size : std::min(regs.num_indices, regs.max_index_size);
    const u64 requested_size = u64(num_indices) * index_size;
    const u64 mapped_size = base_address != 0 ? MappedSize(index_address, requested_size) : 0;
    u32 index_buffer_size = static_cast<u32>(Common::AlignDown(mapped_size, index_size));
    // D1_GEOMETRY_MEMO: the last draw's index buffer, still bound and unchanged?
    auto& d1_binds = scheduler.GetDynamicState().d1_binds;
    const bool d1_memo_on = D1GeometryMemoEnabled() && D1DrawPerf::FastEnabled();
    const u64 d1_geometry_epoch = d1_memo_on ? buffer_cache.D1GeometryEpoch() : 0;
    const u64 d1_buffer_writes = runtime.D1BufferWrites();
    if (index_buffer_size != 0 && d1_memo_on && d1_index_memo.valid &&
        d1_index_memo.binds_epoch == d1_binds.epoch &&
        d1_index_memo.geometry_epoch == d1_geometry_epoch &&
        d1_index_memo.buffer_writes == d1_buffer_writes && d1_index_memo.address == index_address &&
        d1_index_memo.size == index_buffer_size &&
        d1_index_memo.type == static_cast<u32>(index_type)) {
        D1DrawPerf::Count(D1DrawPerf::Counter::IndexBuffersSkipped);
        return;
    }
    d1_index_memo.valid = false;
    vk::Buffer index_buffer{};
    u64 buffer_offset{};
    if (index_buffer_size != 0) {
        // D1_GEOMETRY_ARENA: unchanged index data is bound where it lies, not copied per draw.
        const auto [buffer, offset] =
            buffer_cache.D1ObtainGeometry(index_address, index_buffer_size);
        if (!D1StreamUntracked(buffer)) {
            Scratch().needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
            Scratch().bound_buffers.emplace_back(buffer, offset, index_buffer_size,
                                                 vk::AccessFlagBits2::eIndexRead);
        }
        if (d1_memo_on && buffer != &buffer_cache.GetStreamBuffer()) {
            // (the bind below leaves this buffer bound)
            d1_index_memo = {
                true,          d1_binds.epoch,    d1_geometry_epoch,           d1_buffer_writes,
                index_address, index_buffer_size, static_cast<u32>(index_type)};
        }
        index_buffer = buffer->Handle();
        buffer_offset = offset;
    } else if (!instance.IsMaintenance6Supported()) {
        const auto* null_buffer = buffer_cache.GetNullIndexBuffer();
        index_buffer_size = static_cast<u32>(null_buffer->SizeBytes());
        Scratch().needs_barrier |= runtime.IsBufferAccessed(null_buffer, 0, index_buffer_size);
        Scratch().bound_buffers.emplace_back(null_buffer, 0, index_buffer_size,
                                             vk::AccessFlagBits2::eIndexRead);
        index_buffer = null_buffer->Handle();
    }

    // D1_DRAW_FAST: the index buffer the command buffer already has is not bound again.
    if (D1DrawPerf::FastEnabled() &&
        !scheduler.GetDynamicState().d1_binds.index_buffer.Changed(
            {std::bit_cast<u64>(static_cast<VkBuffer>(index_buffer)), buffer_offset,
             static_cast<u32>(index_type), index_buffer_size})) {
        D1DrawPerf::Count(D1DrawPerf::Counter::IndexBuffersSkipped);
        return;
    }
    D1DrawPerf::Count(D1DrawPerf::Counter::IndexBuffers);
    // D1_GPU_THREADS: recorded on the recording thread while the scheduler defers.
    const bool d1_maintenance5 = instance.IsMaintenance5Supported();
    D1Cmd{scheduler}.Run([=](vk::CommandBuffer cmdbuf) {
        if (d1_maintenance5) {
            cmdbuf.bindIndexBuffer2KHR(index_buffer, buffer_offset, index_buffer_size, index_type);
        } else {
            cmdbuf.bindIndexBuffer(index_buffer, buffer_offset, index_type);
        }
    });
}

void Rasterizer::ResetBindings(bool is_compute) {
    for (auto& image_id : Scratch().bound_images) {
        auto& image = texture_cache.GetImage(image_id);
        if (image.binding.is_target || image.binding.is_storage) {
            image.InvalidateSubrects();
        }
        image.binding = {};
    }
    for (const auto [buffer, offset, size, src_access] : Scratch().bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    Scratch().bound_images.clear();
    Scratch().bound_buffers.clear();
    Scratch().needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                // D1: the game reuses depth memory, so an address once registered as HTILE can
                // hold ordinary compute output later; skipping that dispatch loses its data.
                // D1_META_RUN=1 records the clear but still runs the dispatch.
                static const bool d1_meta_run = [] {
                    const char* v = std::getenv("D1_META_RUN");
                    return v && v[0] == '1';
                }();
                static std::unordered_set<VAddr> d1_skip_seen;
                if (d1_skip_seen.insert(address).second && d1_skip_seen.size() < 64) {
                    LOG_WARNING(Render_Vulkan,
                                "Compute write to metadata @ {:#x} ({} bytes, cs {:#x}): {}",
                                address, desc.GetSharp(info).GetSize(), info.pgm_hash,
                                d1_meta_run ? "run anyway" : "dispatch skipped");
                }
                return !d1_meta_run;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid and number of component must match
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth ||
        AmdGpu::NumComponents(buf1.GetDataFmt()) != vk::componentCount(image1.info.pixel_format)) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const u64 alignment = instance.StorageMinAlignment();
    for (const auto& desc : stage.buffers) {
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                Scratch().buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                Scratch().needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                Scratch().bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.flattened_ud_buf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(stage.flattened_ud_buf.data(), ubo_size, alignment);
                Scratch().buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (liverpool->RenderRegs().clipper_control.user_clip_plane_enable == 0) {
                    Scratch().buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = liverpool->RenderRegs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    Scratch().buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                Scratch().buffer_infos.emplace_back(bda_buffer->Handle(), 0,
                                                    bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                Scratch().buffer_infos.emplace_back(fault_buffer->Handle(), 0,
                                                    fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = liverpool->GetCsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                Scratch().buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp = desc.GetSharp(stage);
            const u64 size =
                vsharp.base_address != 0 ? MappedSize(vsharp.base_address, vsharp.GetSize()) : 0;
            if (size == 0) {
                Scratch().buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                if (size != vsharp.GetSize()) {
                    LOG_DEBUG(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                VideoCore::ObtainBufferFlags flags = {};
                if (desc.is_written) {
                    flags |= VideoCore::ObtainBufferFlags::IsWritten;
                }
                if (desc.is_formatted) {
                    flags |= VideoCore::ObtainBufferFlags::IsTexelBuffer;
                }
                const auto [buffer, offset] =
                    buffer_cache.ObtainBuffer(vsharp.base_address, size, flags);
                const u64 offset_aligned = Common::AlignDown(offset, alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                push_data.AddOffset(binding.buffer, adjust);
                Scratch().buffer_infos.emplace_back(buffer->Handle(), offset_aligned,
                                                    size + adjust);
                // D1_STREAM_UNTRACKED: the stream buffer holds per-draw copies the GPU only reads.
                if (!D1StreamUntracked(buffer)) {
                    Scratch().bound_buffers.emplace_back(buffer, offset, size, src_access);
                }
                D1DrawPerf::Count(D1DrawPerf::Counter::BuffersBound);
                D1DrawPerf::Count(D1DrawPerf::Counter::BufferBytesBound, size);
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                if (!D1StreamUntracked(buffer)) {
                    Scratch().needs_barrier |=
                        runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                }
            }
        }

        auto& set_write = Scratch().set_writes[Scratch().set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &Scratch().buffer_infos.back();
        ++binding.buffer;
    }
}

void Rasterizer::PrepareTextures(const Shader::Info& stage, Shader::Backend::Bindings& binding,
                                 u32& num_images) {
    auto& stage_writes = Scratch().stage_image_writes.emplace_back(StageImageWrites{
        .first_image_binding = num_images,
        .first_set_write = Scratch().set_write_index,
        .num_set_writes = static_cast<u32>(stage.images.size()),
    });
    Scratch().set_write_index += stage_writes.num_set_writes;
    D1DumpPoll();

    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    const auto write_image_descriptor = [&](u32 image_idx, u32 array_size, bool is_storage) {
        auto& set_write = Scratch().set_writes[stage_writes.first_set_write + image_idx];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        binding.unified += array_size;
    };

    for (u32 image_idx = 0; image_idx < stage.images.size(); ++image_idx) {
        const auto& image_desc = stage.images[image_idx];
        const auto tsharp = image_desc.GetSharp(stage);
        if (const auto meta = texture_cache.GetMetaInfo(tsharp.Address())) {
            // D1: say WHICH metadata and how it is read, once per address.
            static std::unordered_set<VAddr> d1_meta_seen;
            if (d1_meta_seen.insert(tsharp.Address()).second && d1_meta_seen.size() < 64) {
                LOG_WARNING(Render_Vulkan,
                            "Unexpected metadata read by a shader (texture): meta {} @ {:#x} as "
                            "{}x{} type {} fmt {}/{}",
                            static_cast<u32>(meta->type), tsharp.Address(), tsharp.width + 1,
                            tsharp.height + 1, static_cast<u32>(tsharp.GetType()),
                            static_cast<u32>(tsharp.GetDataFmt()),
                            static_cast<u32>(tsharp.GetNumberFmt()));
            }
        }

        // D1_TEX_SURVEY=1: list each shader's distinct texture shapes once (format, tiling,
        // swizzle), to find the inputs of a misbehaving pass without a graphics debugger.
        static const bool d1_tex_survey = [] {
            const char* v = std::getenv("D1_TEX_SURVEY");
            return v && v[0] == '1';
        }();
        if (d1_tex_survey) {
            static std::unordered_set<u64> d1_tex_seen;
            const u64 key = stage.pgm_hash * 31 ^ (u64(tsharp.GetType()) << 60) ^
                            (u64(tsharp.width) << 46) ^ (u64(tsharp.height) << 32) ^
                            (u64(tsharp.depth) << 19) ^ (u64(tsharp.data_format) << 13) ^
                            (u64(tsharp.num_format) << 9) ^ (u64(tsharp.tiling_index) << 4) ^
                            u64(tsharp.last_level);
            if (d1_tex_seen.size() < 3000 && d1_tex_seen.insert(key).second) {
                LOG_WARNING(Render_Vulkan,
                            "D1TEX sh {:#018x} st {} @ {:#x} type {} {}x{}x{} fmt {}/{} tile {} "
                            "mips {}-{} arr {}-{} sel {}{}{}{} pitch {}",
                            stage.pgm_hash, static_cast<u32>(stage.sw_stage), tsharp.Address(),
                            static_cast<u32>(tsharp.GetType()), tsharp.width + 1, tsharp.height + 1,
                            tsharp.depth + 1, u32(tsharp.data_format), u32(tsharp.num_format),
                            u32(tsharp.tiling_index), u32(tsharp.base_level),
                            u32(tsharp.last_level), u32(tsharp.base_array), u32(tsharp.last_array),
                            u32(tsharp.dst_sel_x), u32(tsharp.dst_sel_y), u32(tsharp.dst_sel_z),
                            u32(tsharp.dst_sel_w), tsharp.pitch + 1);
            }
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            Scratch().image_bindings[num_images++].image_id = {};
            write_image_descriptor(image_idx, 1, image_desc.is_written);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !magic_enum::enum_contains(data_fmt) || !magic_enum::enum_contains(num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            Scratch().image_bindings[num_images++].image_id = {};
            write_image_descriptor(image_idx, 1, image_desc.is_written);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        const u32 num_bindings = image_desc.NumBindings(stage);

        for (auto i = 0; i < num_bindings; i++) {
            auto& [image_id, desc] = Scratch().image_bindings[num_images++];
            std::construct_at(&desc, tsharp, image_desc);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            image_id = texture_cache.FindImage(desc);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (desc.IsSubrectTexture(image->info)) {
                continue;
            }
            if (D1DumpActive()) {
                D1DumpEvent(fmt::format("T {:016x} {} {:x} {}x{}", stage.pgm_hash,
                                        u32(stage.sw_stage), image->info.guest_address,
                                        image->info.size.width, image->info.size.height));
            }
            D1DumpTexture(runtime, scheduler, *image, stage.pgm_hash);
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        write_image_descriptor(image_idx, num_bindings, image_desc.is_written);
    }

    for (const auto& sampler : stage.samplers) {
        auto ssharp = sampler.GetSharp(stage);
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                liverpool->RenderRegs().ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        liverpool->RenderRegs().ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            texture_cache.GetSampler(ssharp, liverpool->RenderRegs().ta_bc_base, sampler.is_depth);
        Scratch().image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = Scratch().set_writes[Scratch().set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &Scratch().image_infos.back();
    }
}

void Rasterizer::BindTextures(u32 num_images) {
    const u32 first_image_info = Scratch().image_infos.size();

    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = Scratch().image_bindings[i];
        if (!image_id) {
            continue;
        }
        auto& image = texture_cache.GetImage(image_id);
        if (!image.IsRegistered()) {
            image.binding = {};
            image_id = texture_cache.FindImage(desc);
        }
    }

    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = Scratch().image_bindings[i];
        if (!image_id) {
            continue;
        }
        auto& image = texture_cache.GetImage(image_id);
        if (desc.IsSubrectTexture(image.info)) {
            texture_cache.UpdateImage(image_id);
            runtime.RefreshSubrect(image, desc.info);
        }
    }

    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = Scratch().image_bindings[i];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            Scratch().image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE,
                                               vk::ImageLayout::eGeneral);
        } else {
            Scratch().bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            DEBUG_ASSERT(image.IsRegistered());

            if (desc.IsSubrectTexture(image.info)) {
                auto& backing = image.FindBacking({desc.info.size.width, desc.info.size.height, 1},
                                                  desc.info.num_samples);
                ASSERT(backing.subrect_valid);
                auto& view = image.FindView(desc.view_info, backing);
                Scratch().needs_barrier |= runtime.Transit(
                    &image, &backing, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead);
                Scratch().image_infos.emplace_back(VK_NULL_HANDLE, *view.image_view,
                                                   vk::ImageLayout::eShaderReadOnlyOptimal);
                continue;
            }
            auto& image_view = texture_cache.FindTexture(image_id, desc);
            image.binding.is_storage |= is_storage;
            const auto binding = image.binding;

            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    Scratch().needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    Scratch().needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                }
            } else {
                if (is_storage) {
                    Scratch().needs_barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    if (image.info.props.is_depth && D1DepthShared(image)) {
                        // D1_DEPTH_SHARED: the layout the read-only depth attachment uses too
                        Scratch().needs_barrier |=
                            D1TransitDepthShared(image, desc.view_info.range);
                    } else {
                        Scratch().needs_barrier |= runtime.Transit(
                            &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                            vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                    }
                }
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;

            Scratch().image_infos.emplace_back(VK_NULL_HANDLE, *image_view.image_view,
                                               image.backing->state.layout);
        }
    }

    for (const auto& stage_writes : Scratch().stage_image_writes) {
        u32 image_binding_idx = stage_writes.first_image_binding;
        for (u32 i = 0; i < stage_writes.num_set_writes; ++i) {
            auto& set_write = Scratch().set_writes[stage_writes.first_set_write + i];
            set_write.pImageInfo = &Scratch().image_infos[first_image_info + image_binding_idx];
            image_binding_idx += set_write.descriptorCount;
        }
    }
    D1DrawPerf::Mark(D1DrawPerf::Step::Samplers);
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    Scratch().attachment_feedback_loop = false;
    const auto& regs = liverpool->RenderRegs();
    const auto& key = pipeline->GetGraphicsKey();
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    bool has_attachment = false;
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = Scratch().cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        has_attachment = true;
        auto* image = &texture_cache.GetImage(image_id);
        if (!image->IsRegistered()) {
            image_id = Scratch().bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            Scratch().needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            Scratch().attachment_feedback_loop = true;
        } else {
            Scratch().needs_barrier |=
                runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead,
                                desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value =
            is_clear ? AdjustFallbackSrgbClear(LiverpoolToVK::ColorBufferClearValue(col_buf),
                                               image->info.pixel_format,
                                               image->backing->image.image_ci.format)
                     : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        image->usage.render_target = 1u;
        if (D1DumpActive()) {
            const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            D1DumpEvent(fmt::format(
                "RT {:016x} cb{} {:x} {}x{} slices {}-{} gsize {:#x} {} wm{} blend{} clear{}",
                fs ? fs->pgm_hash : 0, cb, image->info.guest_address, image->info.size.width,
                image->info.size.height, u32(col_buf.view.slice_start), u32(col_buf.view.slice_max),
                image->info.guest_size, vk::to_string(image->info.pixel_format),
                u32(static_cast<VkColorComponentFlags>(key.write_masks[cb])),
                u32(key.blend_controls[cb].enable), is_clear));
        }

        // D1_TEX_SURVEY=1 also lists which render targets each pixel shader writes.
        static const bool d1_rt_survey = [] {
            const char* v = std::getenv("D1_TEX_SURVEY");
            return v && v[0] == '1';
        }();
        if (d1_rt_survey) {
            static std::unordered_set<u64> d1_rt_seen;
            const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const u64 ps = fs ? fs->pgm_hash : 0;
            const u64 rk = ps * 31 ^ (image->info.guest_address << 3) ^ cb;
            if (d1_rt_seen.size() < 3000 && d1_rt_seen.insert(rk).second) {
                LOG_WARNING(Render_Vulkan,
                            "D1RT ps {:#018x} cb {} @ {:#x} {}x{} {} wm {} blend {} clear {} "
                            "mrt {:#x} cbmask {:#x} fmt {}/{}",
                            ps, cb, image->info.guest_address, image->info.size.width,
                            image->info.size.height, vk::to_string(image->info.pixel_format),
                            u32(static_cast<VkColorComponentFlags>(key.write_masks[cb])),
                            u32(key.blend_controls[cb].enable), is_clear, key.mrt_mask,
                            key.cb_shader_mask.raw, u32(col_buf.GetDataFmt()),
                            u32(col_buf.GetNumberFmt()));
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = Scratch().db_desc.image_id; image_id) {
        has_attachment = true;
        auto& desc = Scratch().db_desc.desc;
        if (D1DumpActive()) {
            const auto* fs = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            D1DumpEvent(fmt::format("DB {:016x} {:x} {}x{}", fs ? fs->pgm_hash : 0,
                                    texture_cache.GetImage(image_id).info.guest_address,
                                    texture_cache.GetImage(image_id).info.size.width,
                                    texture_cache.GetImage(image_id).info.size.height));
        }
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && regs.depth_control.depth_enable &&
             regs.depth_control.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        // D1 FORK-LOCAL CHANGE (F53): a masked clear is a draw, not an attachment clear.
        const bool d1_masked_stencil_clear = D1StencilClearMasked(regs);
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && image.IsRegistered());

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write = has_stencil &&
                                   (regs.depth_control.stencil_enable || d1_masked_stencil_clear) &&
                                   !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        if (!desc.view_info.is_storage && D1DepthShared(image)) {
            // D1_DEPTH_SHARED: depth read only here - the shared layout sampling uses too
            Scratch().needs_barrier |= D1TransitDepthShared(image, desc.view_info.range);
        } else {
            Scratch().needs_barrier |=
                runtime.Transit(&image, new_layout,
                                vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests,
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                    vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            const bool do_stencil_clear = is_stencil_clear && !d1_masked_stencil_clear;
            attachment.clear_value[1] = do_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = do_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    // Without attachments the area stays at the max framebuffer size. Draws cannot pass the
    // scissors, so bound it by them.
    if (!has_attachment) {
        state.num_layers = 1;
        const AmdGpu::Scissor scissor = regs.GetCombinedScissor();
        if (scissor.bottom_right_x > 0 && scissor.bottom_right_y > 0) {
            state.width = std::min<u32>(state.width, scissor.bottom_right_x);
            state.height = std::min<u32>(state.height, scissor.bottom_right_y);
        }
    }

    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = liverpool->RenderCbExtent()[0];
    const auto& mrt1_hint = liverpool->RenderCbExtent()[1];
    VideoCore::TextureCache::ImageDesc mrt0_desc{liverpool->RenderRegs().color_buffers[0],
                                                 mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{liverpool->RenderRegs().color_buffers[1],
                                                 mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 liverpool->RenderRegs().color_buffers[0].Address(),
                                 liverpool->RenderRegs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = liverpool->RenderRegs();

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->RenderDbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, regs.depth_control,
        regs.depth_htile_data_base.GetAddress(), liverpool->RenderDbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    const auto write_id = texture_cache.FindImage(write_desc);
    auto& write_image = texture_cache.GetImage(write_id);
    // The copy destination is never bound as a target, so its stencil plane is linked here.
    texture_cache.AssociateStencil(write_id, write_desc.info);

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = liverpool->RenderRegs().depth_view.slice_start;
    sub_range.extent.layers = liverpool->RenderRegs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes,
                                         VideoCore::ObtainBufferFlags::IsWritten |
                                             VideoCore::ObtainBufferFlags::IsTexelBuffer);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    D1DrawPerf::FaultTimer d1_fault;
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    d1_fault.BufferDone();
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

u64 Rasterizer::MappedSize(VAddr addr, u64 size) {
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    const auto it = mapped_ranges.find(addr);
    if (it == mapped_ranges.end()) {
        return 0;
    }
    return std::min<u64>(size, it->upper() - addr);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    liverpool->SendCommand<true>([this, addr, size] { texture_cache.UnmapMemory(addr, size); });
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

// D1_DEFER_DYNAMIC_STATE=1 (with D1_GPU_THREADS=2): viewport, scissor, depth, stencil,
// primitive, line and blend state are computed on the recording thread from a copy of the ~1 KB
// of registers they read, instead of on the draw thread (~0.17 us a draw in the Tower).
static bool D1DeferDynamicState() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_DEFER_DYNAMIC_STATE");
        return v && std::string_view{v} == "1";
    }();
    return enabled;
}

// The registers the dynamic state reads (UpdateViewportScissorState ... UpdateColorBlendingState,
// IsMaskedStencilClear, Regs::IsClipDisabled).
#define D1_DYN_REGS(X)                                                                             \
    X(blend_constants)                                                                             \
    X(clipper_control)                                                                             \
    X(depth_bounds_max)                                                                            \
    X(depth_bounds_min)                                                                            \
    X(depth_buffer)                                                                                \
    X(depth_control)                                                                               \
    X(depth_render_control)                                                                        \
    X(enable_primitive_restart)                                                                    \
    X(generic_scissor)                                                                             \
    X(line_control)                                                                                \
    X(mode_control)                                                                                \
    X(poly_offset)                                                                                 \
    X(polygon_control)                                                                             \
    X(primitive_restart_index)                                                                     \
    X(primitive_type)                                                                              \
    X(screen_scissor)                                                                              \
    X(stencil_clear)                                                                               \
    X(stencil_control)                                                                             \
    X(stencil_ref_back)                                                                            \
    X(stencil_ref_front)                                                                           \
    X(viewport_control)                                                                            \
    X(viewport_depths)                                                                             \
    X(viewport_scissors)                                                                           \
    X(viewports)                                                                                   \
    X(window_offset)                                                                               \
    X(window_scissor)

struct D1DynRegs {
#define D1_DYN_FIELD(name) decltype(AmdGpu::Regs::name) name;
    D1_DYN_REGS(D1_DYN_FIELD)
#undef D1_DYN_FIELD

    void CopyFrom(const AmdGpu::Regs& r) {
#define D1_DYN_FROM(name) std::memcpy(&name, &r.name, sizeof(name));
        D1_DYN_REGS(D1_DYN_FROM)
#undef D1_DYN_FROM
    }
    void CopyTo(AmdGpu::Regs& r) const {
#define D1_DYN_TO(name) std::memcpy(&r.name, &name, sizeof(name));
        D1_DYN_REGS(D1_DYN_TO)
#undef D1_DYN_TO
    }
};

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed) const {
    const auto& write_masks = pipeline->GetGraphicsKey().write_masks;
    if (D1DeferDynamicState() && scheduler.D1Deferring()) {
        D1DynRegs snapshot;
        snapshot.CopyFrom(liverpool->RenderRegs());
        // The draw thread's own copy no longer matches the command buffer: re-sent when used.
        scheduler.GetDynamicState().D1MarkAllDirty();
        D1Cmd{scheduler}.Push([this, snapshot, is_indexed, write_masks,
                               feedback = Scratch().attachment_feedback_loop](vk::CommandBuffer c) {
            // Only the recording thread uses these (or the draw thread while it is idle).
            static AmdGpu::Regs* regs = new AmdGpu::Regs{};
            snapshot.CopyTo(*regs);
            auto& state = scheduler.D1RecDynamicState();
            UpdateViewportScissorState(*regs, state);
            UpdateDepthStencilState(*regs, state);
            UpdatePrimitiveState(*regs, state, is_indexed);
            UpdateRasterizationState(*regs, state);
            UpdateColorBlendingState(*regs, state, write_masks, feedback);
            state.Commit(instance, c);
        });
        return;
    }
    const auto& regs = liverpool->RenderRegs();
    auto& dynamic_state = scheduler.GetDynamicState();
    UpdateViewportScissorState(regs, dynamic_state);
    UpdateDepthStencilState(regs, dynamic_state);
    UpdatePrimitiveState(regs, dynamic_state, is_indexed);
    UpdateRasterizationState(regs, dynamic_state);
    UpdateColorBlendingState(regs, dynamic_state, write_masks, Scratch().attachment_feedback_loop);
    if (D1DeferDynamicState()) {
        // (the recording thread is idle here) its copy no longer matches the command buffer
        scheduler.D1RecDynamicState().D1MarkAllDirty();
    }
    D1Cmd{scheduler}.commitDynamicState(instance, dynamic_state); // D1_GPU_THREADS
}

void Rasterizer::UpdateViewportScissorState(const AmdGpu::Regs& regs,
                                            DynamicState& dynamic_state) const {

    const AmdGpu::Scissor scsr = regs.GetCombinedScissor();

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x =
                std::min(vp_scsr.bottom_right_x, s16(regs.viewport_scissors[i].bottom_right_x));
            vp_scsr.bottom_right_y =
                std::min(vp_scsr.bottom_right_y, s16(regs.viewport_scissors[i].bottom_right_y));
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
        if (const u32 n = D1TraceCover(); n != 0) {
            const u32 vp_right = static_cast<u32>(viewport.x + viewport.width + 0.5f);
            const u32 sc_right = static_cast<u32>(vp_scsr.bottom_right_x);
            if ((vp_right == n || sc_right == n) &&
                D1CoverFirst((u64(vp_right) << 32) ^ (u64(sc_right) << 16) ^
                             u64(vp_scsr.bottom_right_y) ^ (u64(1) << 63))) {
                LOG_ERROR(Render_Vulkan,
                          "D1 cover {}: viewport x {} w {} y {} h {}, scissor {},{} - {},{} "
                          "(screen {}, window {}, generic {})",
                          n, viewport.x, viewport.width, viewport.y, viewport.height,
                          vp_scsr.top_left_x, vp_scsr.top_left_y, vp_scsr.bottom_right_x,
                          vp_scsr.bottom_right_y, regs.screen_scissor.bottom_right_x,
                          regs.window_scissor.bottom_right_x, regs.generic_scissor.bottom_right_x);
            }
        }
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState(const AmdGpu::Regs& regs,
                                         DynamicState& dynamic_state) const {

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    if (D1StencilClearLog() && regs.depth_render_control.stencil_clear_enable) {
        static std::atomic<u32> d1_stencil_clear_logged{0};
        if (d1_stencil_clear_logged.fetch_add(1) < 64) {
            const auto& f = regs.stencil_ref_front;
            const auto& b = regs.stencil_ref_back;
            const auto& sc = regs.stencil_control;
            const auto& ss = regs.screen_scissor;
            const auto& gs = regs.generic_scissor;
            const auto& vp = regs.viewports[0];
            LOG_ERROR(
                Render_Vulkan,
                "D1_STENCIL_CLEAR clear {:#x} front wm {:#x} mask {:#x} test {:#x} op {:#x} "
                "back wm {:#x} mask {:#x} test {:#x} op {:#x} stencil_enable {} backface {} "
                "front ops fail {} zpass {} zfail {} func {} depth_clear {} indices {} prim {} "
                "screen_scissor {},{}-{},{} generic_scissor {},{}-{},{} vp0 scale {} {} {} "
                "offset {} {} {} stencil_addr {:#x} stencil_write_addr {:#x} path {}",
                u32(regs.stencil_clear), f.stencil_write_mask, f.stencil_mask, f.stencil_test_val,
                f.stencil_op_val, b.stencil_write_mask, b.stencil_mask, b.stencil_test_val,
                b.stencil_op_val, u32(regs.depth_control.stencil_enable),
                u32(regs.depth_control.backface_enable), u32(sc.stencil_fail_front),
                u32(sc.stencil_zpass_front), u32(sc.stencil_zfail_front),
                u32(regs.depth_control.stencil_ref_func),
                u32(regs.depth_render_control.depth_clear_enable), regs.num_indices,
                u32(regs.primitive_type), ss.top_left_x, ss.top_left_y, ss.bottom_right_x,
                ss.bottom_right_y, u32(gs.top_left_x), u32(gs.top_left_y), u32(gs.bottom_right_x),
                u32(gs.bottom_right_y), vp.xscale, vp.yscale, vp.zscale, vp.xoffset, vp.yoffset,
                vp.zoffset, regs.depth_buffer.StencilAddress(),
                regs.depth_buffer.StencilWriteAddress(),
                D1StencilClearMasked(regs) ? "masked" : "full clear");
        }
    }

    if (D1StencilClearMasked(regs)) {
        // D1 FORK-LOCAL CHANGE (F53): let the guest's clear draw write the stencil through the
        // guest's write mask (see D1StencilClearMask). All of this state
        // is dynamic, so the pipeline key is untouched.
        constexpr StencilOps replace_ops{
            .fail_op = vk::StencilOp::eReplace,
            .pass_op = vk::StencilOp::eReplace,
            .depth_fail_op = vk::StencilOp::eReplace,
            .compare_op = vk::CompareOp::eAlways,
        };
        const u32 ref = u32(regs.stencil_clear) & 0xFF;
        dynamic_state.SetStencilTestEnabled(true);
        dynamic_state.SetStencilOps(replace_ops, replace_ops);
        dynamic_state.SetStencilReferences(ref, ref);
        dynamic_state.SetStencilWriteMasks(regs.stencil_ref_front.stencil_write_mask,
                                           regs.depth_control.backface_enable
                                               ? regs.stencil_ref_back.stencil_write_mask
                                               : regs.stencil_ref_front.stencil_write_mask);
        dynamic_state.SetStencilCompareMasks(0xFFU, 0xFFU);
        return;
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const AmdGpu::Regs& regs, DynamicState& dynamic_state,
                                      const bool is_indexed) const {

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState(const AmdGpu::Regs& regs,
                                          DynamicState& dynamic_state) const {
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const AmdGpu::Regs& regs, DynamicState& dynamic_state,
                                          const std::array<vk::ColorComponentFlags, 8>& write_masks,
                                          bool feedback_loop) const {
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

bool Rasterizer::IsGpuThread(std::thread::id id) {
    return liverpool->IsGpuThread(id);
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan
