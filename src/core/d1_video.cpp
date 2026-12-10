// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: a usable settings panel while the native settings content is being extended. The renderer
// allocates its pools before gameplay, so resolution is deliberately a next-start setting.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_video.h>
#include <imgui.h>

#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "core/cpu_patches.h"
#include "core/d1_controls.h"
#include "core/d1_frame_rate.h"
#include "core/d1_native_mouse.h"
#include "core/d1_teleport.h"
#include "core/d1_video.h"
#include "core/d1_video_config.h"
#include "core/emulator_settings.h"
#include "core/libraries/audio/audioout.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

#ifdef _WIN32
#include <windows.h>
#endif

extern std::unique_ptr<Vulkan::Presenter> presenter; // the emulator's (devtools/layer.cpp)

namespace Core::D1Video {
namespace {
std::atomic<bool> enabled{false}, open{false};
std::mutex settings_mutex;
int selected_rate = 30;
int selected_resolution = 0;
int running_resolution = 0;
std::string error;
// D1: the panel's other settings, saved under D1Video next to fps and resolution.
float fov_degrees = 0.0f; // 0: the game's own field of view
float look_sensitivity = 1.0f, ads_sensitivity = 1.0f;
bool invert_y = false;
bool mouse_saved = false; // the config had mouse settings: applied on the first frame
bool mouse_applied = false;
int stats_mode = 0; // 0 off, 1 FPS, 2 full
constexpr std::array<const char*, 3> StatsNames = {"Off", "FPS only", "Full"};
bool fov_touched = false; // only write 0x18DCA70 override when custom FOV is enabled or unticked
// 0x526FE0 each time the camera director takes the view's field of view (0x8F030A, 0x8F3EF7).
// Build 56578 camera-director / FOV provenance (cross-referenced from 56578 eboot disassembly):
//   0x18DCA70 FovOverride: global degree float read by FUN_00526FE0 (-1 = use camera tag value)
//   0x8F0300  FovCheck / 0x8F0308 FovSkipJump: director test before applying FUN_00526FE0 result
//   0x26B0A28 CameraSettingsHandle, 0x26B0800 default object, 0x1A238A0 handle registry
//   (FUN_00526F80)
constexpr u64 FovOverride = 0x18DCA70;
constexpr float FovMin = 50.0f, FovMax = 120.0f;
// The game's own field-of-view override: degrees, -1 (shipped) = the camera tag's value. Read by
constexpr std::array<int, 6> Rates = {30, 60, 100, 144, 240, 0};
constexpr std::array<const char*, 6> RateNames = {"30", "60", "100", "144", "240", "Uncapped"};
struct Resolution {
    const char* label;
    u32 width, height, pool_mb, arena_mb;
};
constexpr std::array<Resolution, 3> Resolutions = {{
    {"1920 x 1080", 1920, 1080, 450, 2900},
    {"2560 x 1440", 2560, 1440, 512, 2900},
    {"3840 x 2160 (4K)", 3840, 2160, 1152, 3600},
}};

auto ConfigPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "config.json";
}

std::string ReadConfig() {
    std::ifstream in(ConfigPath(), std::ios::binary);
    if (!in) {
        throw std::runtime_error("Could not read config.json; settings were not saved.");
    }
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool Save() {
    try {
        const auto& res = Resolutions[selected_resolution];
        const std::string original = ReadConfig();
        const std::string changed =
            WithVideoConfig(original, {{"fps", selected_rate},
                                       {"width", res.width},
                                       {"height", res.height},
                                       {"fov", fov_degrees},
                                       {"look_sensitivity", look_sensitivity},
                                       {"ads_sensitivity", ads_sensitivity},
                                       {"invert_y", invert_y},
                                       {"stats", stats_mode}});
        auto tmp = ConfigPath();
        tmp += ".d1-video.tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(changed.data(), changed.size());
            out.close();
            if (!out) {
                throw std::runtime_error("Could not save video settings.");
            }
        }
        // Avoid replacing a config another settings writer changed while we were writing.
        if (ReadConfig() != original) {
            std::filesystem::remove(tmp);
            throw std::runtime_error("Config changed; please retry saving.");
        }
#ifdef _WIN32
        if (!MoveFileExW(tmp.c_str(), ConfigPath().c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::runtime_error("Could not replace config.json.");
        }
#else
        std::filesystem::rename(tmp, ConfigPath());
#endif
        error.clear();
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        LOG_ERROR(Config, "D1 Video: {}", error);
        return false;
    }
}

template <typename T>
void Write(u64 va, T value) {
    std::memcpy(reinterpret_cast<void*>(MemoryPatcher::g_eboot_address + va), &value, sizeof(T));
}

// The exact 56578 instructions also serve as a build guard (Core::D1Build56578Signature).
bool Matches56578() {
    return Core::IsDestiny1Serial(MemoryPatcher::g_game_serial) && Core::D1Build56578Signature();
}

void ApplyResolution(const Resolution& res) {
    Write<u16>(0x7ED1DC, res.width); // clamp immediates
    Write<u16>(0x7ED1E0, res.width);
    Write<u16>(0x7ED202, res.height);
    Write<u16>(0x7ED206, res.height);
    Write<u16>(0x18DCC58, res.width);
    Write<u16>(0x18DCC5C, res.height);
    Write<u32>(0x7E40D6, res.width); // display-buffer allocation
    Write<u32>(0x7E40E1, res.height);
    // The native surface table uses full, half, quarter, and narrow full-height targets.
    // Shadow slots 9 and 15..18 keep their own sizes.
    for (u32 slot = 0; slot < 20; ++slot) {
        if (slot == 9 || (slot >= 15 && slot <= 18)) {
            continue;
        }
        const bool narrow = slot == 3 || slot == 4;
        const bool quarter = slot == 5 || slot == 6 || slot == 14;
        const u32 width = res.width / (narrow || quarter ? 4 : slot == 7 ? 2 : 1);
        const u32 height = res.height / (quarter ? 4 : slot == 7 ? 2 : 1);
        Write<u32>(0x18DEA40 + slot * 0x1C + 0x14, width);
        Write<u32>(0x18DEA40 + slot * 0x1C + 0x18, height);
    }
    Write<u32>(0x81A8FA, (res.pool_mb << 20) + 0x10000);
    Write<u32>(0x81A921, res.pool_mb << 20);
    Write<u32>(0xB45A3, res.arena_mb << 20);
    LOG_INFO(Lib_VideoOut, "D1 Video: render {}x{}, pool {} MB, arena {} MB", res.width, res.height,
             res.pool_mb, res.arena_mb);
}

bool EnvSet(const char* name) {
    const char* v = std::getenv(name);
    return v && *v;
}

// ---- Custom field of view ----
// The camera director's update applies 0x526FE0's field of view to the view only when the view's
// flag byte +1 bit 7 is clear (0x8F0304 test, 0x8F0308 `jne 0x8F0335`, 75 2B); the first-person
// view takes the other branch, so the override changed the third-person camera alone. With a custom
// field of view the jump becomes two NOPs, so every view gets it; without one the shipped jump is
// back. Guarded by the surrounding 56578 bytes (the call to 0x526FE0 right after it).
constexpr u64 FovSkipJump = 0x8F0308;
void ApplyFovEverywhere(bool on) {
    constexpr std::array<u8, 7> shipped = {0x75, 0x2B, 0xE8, 0xD1, 0x6C, 0xC3, 0xFF};
    auto* at = reinterpret_cast<u8*>(MemoryPatcher::g_eboot_address + FovSkipJump);
    const bool is_shipped = std::memcmp(at, shipped.data(), shipped.size()) == 0;
    const bool is_patched =
        at[0] == 0x90 && at[1] == 0x90 && std::memcmp(at + 2, shipped.data() + 2, 5) == 0;
    if (on && is_shipped) {
        at[0] = 0x90;
        at[1] = 0x90;
    } else if (!on && is_patched) {
        at[0] = shipped[0];
        at[1] = shipped[1];
    }
}

// With the skip NOPed the director writes the override into its FOV (+0x794, +0x4AC) and the
// view's (+0x30) every frame. A first-person camera puts its own FOV there first, scope zoom
// included (0x8FA9DC: x 0x2FAED0's zoom), and flags it (view byte +1 bit 7); the NOP alone lost the
// zoom. So a detour at 0x8F0300, just before the director's test, reads the camera's FOV over the
// game's default (its zoom, or sprint widening) and sets the override to custom x that ratio: the
// director then writes the zoomed custom FOV everywhere.
constexpr u64 FovCheck = 0x8F0300;
constexpr std::array<u8, 8> FovCheckSpan = {0x49, 0x8B, 0x45, 0x08, 0xF6, 0x40, 0x01, 0x80};
// The camera settings object, resolved as 0x526F80 does: handle u32 at 0x26B0A28 (-1: the static
// default object at 0x26B0800), else through the handle registry [[0x1A238A0]]. Its +0x18 is the
// game's own FOV in radians (0x526FE0 returns it when there is no override).
constexpr u64 CameraSettingsHandle = 0x26B0A28, CameraSettingsDefault = 0x26B0800,
              HandleRegistry = 0x1A238A0;

bool IsReadablePtr(u64 address, size_t size) {
    if (address < 0x10000 || address + size < address) {
        return false;
    }
#ifdef _WIN32
    u64 cursor = address;
    const u64 end = address + size;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
            (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) {
            return false;
        }
        cursor = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    }
    return true;
#else
    return false;
#endif
}

template <typename T>
bool SafeRead(u64 address, T& out) {
    if (!IsReadablePtr(address, sizeof(T))) {
        return false;
    }
    std::memcpy(&out, reinterpret_cast<const void*>(address), sizeof(T));
    return true;
}

const u8* CameraSettings() {
    const u64 base = MemoryPatcher::g_eboot_address;
    if (base == 0) {
        return nullptr;
    }
    s32 h = -1;
    if (!SafeRead(base + CameraSettingsHandle, h)) {
        return nullptr;
    }
    if (h == -1) {
        return IsReadablePtr(base + CameraSettingsDefault, 0x20)
                   ? reinterpret_cast<const u8*>(base + CameraSettingsDefault)
                   : nullptr;
    }
    const s32 hi = h >> 13;
    const u32 bucket = ((static_cast<u32>(hi) >> 18) | 0x3FF) & static_cast<u32>(hi);
    const u64 idx = static_cast<u64>(bucket) << 6;
    u64 reg_ptr = 0;
    u64 reg = 0;
    u64 pool = 0;
    s32 mask32 = 0;
    u32 stride = 0;
    if (!SafeRead(base + HandleRegistry, reg_ptr) || !SafeRead(reg_ptr, reg) ||
        !SafeRead(reg + 0x10 + idx, pool) || !SafeRead(reg + 0x34 + idx, mask32) ||
        !SafeRead(reg + 0x30 + idx, stride)) {
        return nullptr;
    }
    const u32 at = static_cast<u32>(h & 0x1FFF) * stride;
    u64 raw_gen = 0;
    if (!SafeRead(pool + 8 + at, raw_gen)) {
        return nullptr;
    }
    const u64 gen = static_cast<u64>(static_cast<s64>(mask32)) & raw_gen;
    const u64 addr = pool + at - gen;
    return IsReadablePtr(addr, 0x20) ? reinterpret_cast<const u8*>(addr) : nullptr;
}

// A flagged view whose FOV equals the director's own last write (landing, emotes) is not a
// camera's value: the previous ratio is kept, so dividing it by the default cannot compound.
constexpr float DegToRad = 0.017453292f; // 0x1638474, what the getter multiplies the override by
float last_written = -1.0f, last_ratio = 1.0f;
// D1: the game's default FOV as last read. A frame whose camera settings fail the readability
// check used to skip the update, so the override kept the unzoomed value and the scope did not
// zoom; that frame now uses this value instead (the default changes only with the settings).
float last_default = 0.0f;
bool settings_miss_logged = false;
int jumps_logged = 0;
int unflagged = 0;
bool fov_detour = false;

void PS4_SYSV_ABI ScaleFirstPersonFov(D1DetourRegisters* regs, u64) {
    const float custom = fov_degrees;
    if (custom <= 0.0f) {
        return;
    }
    float ratio = last_ratio;
    bool flagged = false, own = false;
    float v = 0.0f, def = 0.0f;
    const u64 view = *reinterpret_cast<const u64*>(regs->r13 + 8);
    if (view != 0 && (reinterpret_cast<const u8*>(view)[1] & 0x80) != 0) {
        flagged = true;
        const u8* settings = CameraSettings();
        if (settings != nullptr) {
            def = *reinterpret_cast<const float*>(settings + 0x18);
            if (std::isfinite(def) && def > 0.0f) {
                last_default = def;
            }
        } else {
            if (!settings_miss_logged) {
                settings_miss_logged = true;
                LOG_INFO(Lib_VideoOut,
                         "D1 video: camera settings unreadable; FOV zoom uses the "
                         "last default ({} rad)",
                         last_default);
            }
            if (last_default <= 0.0f) {
                return;
            }
            def = last_default;
        }
        v = *reinterpret_cast<const float*>(view + 0x30);
        own = std::abs(v - last_written) <= std::max(1e-5f, last_written * 1e-4f);
        if (!own && std::isfinite(v) && v > 0.0f && std::isfinite(def) && def > 0.0f) {
            ratio = std::clamp(v / def, 0.05f, 2.0f);
        }
        unflagged = 0;
    } else if (++unflagged < 10) {
        // a lone frame without the flag keeps the custom FOV (no flicker); ten in a row mean no
        // first-person camera
    } else {
        // No first-person camera (character creation, loading scenes, cinematics, the sparrow's
        // third-person camera): the game's own FOV (-1 = no override). A custom FOV there zoomed
        // character creation out past its backdrop.
        last_ratio = 1.0f;
        last_written = -1.0f;
        *reinterpret_cast<float*>(MemoryPatcher::g_eboot_address + FovOverride) = -1.0f;
        return;
    }
    if (std::abs(ratio - last_ratio) > 0.05f && jumps_logged < 200) {
        ++jumps_logged;
        LOG_DEBUG(
            Lib_VideoOut,
            "D1 video: FOV ratio {} -> {} (flag {}, camera {} rad, own write {}, default {} rad)",
            last_ratio, ratio, flagged, v, own, def);
    }
    last_ratio = ratio;
    last_written = custom * ratio * DegToRad;
    *reinterpret_cast<float*>(MemoryPatcher::g_eboot_address + FovOverride) = custom * ratio;
}

void ApplyFov() {
    if (!fov_detour) {
        return;
    }
    if (!fov_touched && fov_degrees <= 0.0f) {
        return;
    }
    auto* slot = reinterpret_cast<float*>(MemoryPatcher::g_eboot_address + FovOverride);
    if (fov_degrees <= 0.0f) {
        if (*slot != -1.0f) {
            *slot = -1.0f; // restore once when unticked; do not overwrite when panel is unused
        }
        fov_touched = false;
    }
    ApplyFovEverywhere(fov_degrees > 0.0f);
}

// ---- The stats overlay, measured where ImGui builds each presented frame ----
constexpr size_t History = 240;
std::array<float, History> frame_ms{};
size_t frame_next = 0, frame_count = 0;
std::chrono::steady_clock::time_point last_frame{}, window_start{};
u32 window_frames = 0, window_ticks_start = 0;
float shown_fps = 0, shown_avg_ms = 0, shown_low1 = 0, shown_min_ms = 0, shown_max_ms = 0,
      shown_ticks = 0;
bool have_ticks = false;

bool TickCount(u32& out) {
    // The engine clock *0x26BC880: +0x0C the simulation's tick count.
    const u64 clock = *reinterpret_cast<const u64*>(MemoryPatcher::g_eboot_address + 0x26BC880);
    if (clock == 0) {
        return false;
    }
    out = *reinterpret_cast<const u32*>(clock + 0x0C);
    return true;
}

void SampleFrame() {
    const auto now = std::chrono::steady_clock::now();
    if (last_frame.time_since_epoch().count() != 0) {
        frame_ms[frame_next] = std::chrono::duration<float, std::milli>(now - last_frame).count();
        frame_next = (frame_next + 1) % History;
        frame_count = std::min(frame_count + 1, History);
    }
    last_frame = now;
    ++window_frames;
    if (window_start.time_since_epoch().count() == 0) {
        window_start = now;
        have_ticks = TickCount(window_ticks_start);
        return;
    }
    const float secs = std::chrono::duration<float>(now - window_start).count();
    if (secs < 0.5f) {
        return;
    }
    shown_fps = window_frames / secs;
    u32 ticks = 0;
    if (have_ticks && TickCount(ticks)) {
        shown_ticks = static_cast<float>(ticks - window_ticks_start) / secs;
    }
    have_ticks = TickCount(window_ticks_start);
    window_frames = 0;
    window_start = now;
    if (frame_count == 0) {
        return;
    }
    std::array<float, History> sorted{};
    std::copy_n(frame_ms.begin(), frame_count, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + frame_count);
    float sum = 0;
    for (size_t i = 0; i < frame_count; ++i) {
        sum += sorted[i];
    }
    shown_avg_ms = sum / frame_count;
    shown_min_ms = sorted[0];
    shown_max_ms = sorted[frame_count - 1];
    // 1% low: the frame rate over the slowest 1% of recent frames (at least one frame).
    const size_t worst = std::max<size_t>(1, frame_count / 100);
    float worst_sum = 0;
    for (size_t i = frame_count - worst; i < frame_count; ++i) {
        worst_sum += sorted[i];
    }
    shown_low1 = worst_sum > 0 ? 1000.0f * worst / worst_sum : 0;
}

ImVec4 FpsColour(float fps) {
    return fps >= 58   ? ImVec4(0.45f, 0.95f, 0.45f, 1.0f)
           : fps >= 40 ? ImVec4(1.0f, 0.85f, 0.3f, 1.0f)
                       : ImVec4(1.0f, 0.4f, 0.35f, 1.0f);
}

void DrawStats() {
    if (stats_mode == 0) {
        return;
    }
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    constexpr ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoDocking;
    if (ImGui::Begin("D1 Stats", nullptr, flags)) {
        ImGui::TextColored(FpsColour(shown_fps), "%.0f FPS", shown_fps);
        ImGui::SameLine();
        ImGui::TextDisabled("%.1f ms", shown_avg_ms);
        if (stats_mode == 2) {
            ImGui::TextColored(FpsColour(shown_low1), "1%% low %.0f FPS", shown_low1);
            ImGui::Text("Frame %.1f - %.1f ms", shown_min_ms, shown_max_ms);
            if (shown_ticks > 0) {
                ImGui::Text("Game ticks %.0f/s", shown_ticks);
            }
            ImGui::Text("Render %ux%u", Resolutions[running_resolution].width,
                        Resolutions[running_resolution].height);
            std::array<float, History> ordered{};
            for (size_t i = 0; i < frame_count; ++i) {
                ordered[i] = frame_ms[(frame_next + History - frame_count + i) % History];
            }
            ImGui::PlotLines("##frametimes", ordered.data(), static_cast<int>(frame_count), 0,
                             "frame time (0-50 ms)", 0.0f, 50.0f, ImVec2(240, 50));
        }
    }
    ImGui::End();
}

// ---- The panel ----
// A dark panel with Destiny-gold accents, roomier spacing.
struct PanelStyle {
    static constexpr ImVec4 Gold{0.93f, 0.74f, 0.33f, 1.0f};
    static constexpr int Vars = 9;
    static constexpr int Colours = 22;
    PanelStyle() {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 14));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10, 6));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10, 8));
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 14.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 6.0f);
        const auto c = [](ImGuiCol col, ImVec4 v) { ImGui::PushStyleColor(col, v); };
        c(ImGuiCol_WindowBg, ImVec4(0.06f, 0.07f, 0.10f, 0.96f));
        c(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        c(ImGuiCol_PopupBg, ImVec4(0.09f, 0.10f, 0.14f, 0.98f));
        c(ImGuiCol_Border, ImVec4(0.93f, 0.74f, 0.33f, 0.25f));
        c(ImGuiCol_TitleBg, ImVec4(0.09f, 0.10f, 0.14f, 1.0f));
        c(ImGuiCol_TitleBgActive, ImVec4(0.11f, 0.12f, 0.17f, 1.0f));
        c(ImGuiCol_FrameBg, ImVec4(0.13f, 0.15f, 0.20f, 1.0f));
        c(ImGuiCol_FrameBgHovered, ImVec4(0.18f, 0.20f, 0.27f, 1.0f));
        c(ImGuiCol_FrameBgActive, ImVec4(0.22f, 0.24f, 0.32f, 1.0f));
        c(ImGuiCol_Button, ImVec4(0.16f, 0.18f, 0.24f, 1.0f));
        c(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.27f, 0.35f, 1.0f));
        c(ImGuiCol_ButtonActive, ImVec4(0.93f, 0.74f, 0.33f, 0.55f));
        c(ImGuiCol_Header, ImVec4(0.93f, 0.74f, 0.33f, 0.22f));
        c(ImGuiCol_HeaderHovered, ImVec4(0.93f, 0.74f, 0.33f, 0.35f));
        c(ImGuiCol_HeaderActive, ImVec4(0.93f, 0.74f, 0.33f, 0.50f));
        c(ImGuiCol_Tab, ImVec4(0.12f, 0.13f, 0.18f, 1.0f));
        c(ImGuiCol_TabHovered, ImVec4(0.93f, 0.74f, 0.33f, 0.45f));
        c(ImGuiCol_TabSelected, ImVec4(0.93f, 0.74f, 0.33f, 0.30f));
        c(ImGuiCol_CheckMark, Gold);
        c(ImGuiCol_SliderGrab, Gold);
        c(ImGuiCol_SliderGrabActive, ImVec4(1.0f, 0.85f, 0.50f, 1.0f));
        c(ImGuiCol_Separator, ImVec4(0.93f, 0.74f, 0.33f, 0.20f));
    }
    ~PanelStyle() {
        ImGui::PopStyleColor(Colours);
        ImGui::PopStyleVar(Vars);
    }
};

/// A section heading in the accent colour.
void Heading(const char* text) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, PanelStyle::Gold);
    ImGui::SeparatorText(text);
    ImGui::PopStyleColor();
}

/// A label on the left, the next widget filling the right column.
void Label(const char* text) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
    ImGui::SameLine(190.0f);
    ImGui::SetNextItemWidth(-1.0f);
}

/// Grey help text under a setting, indented to the widget column.
void Help(const char* text) {
    ImGui::Indent(190.0f);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", text);
    ImGui::PopTextWrapPos();
    ImGui::Unindent(190.0f);
}

void DrawVideoTab() {
    Heading("Display");
    int index = 0;
    for (size_t i = 0; i < Rates.size(); ++i) {
        if (Rates[i] == selected_rate) {
            index = static_cast<int>(i);
        }
    }
    Label("Frame rate limit");
    if (ImGui::Combo("##rate", &index, RateNames.data(), RateNames.size())) {
        const int was = selected_rate;
        selected_rate = Rates[index];
        if (Save()) {
            D1FrameRate::SetRate(selected_rate);
        } else {
            selected_rate = was;
        }
    }
    Help("Applies now. The game runs as fast as this PC can hold, up to the limit.");
    Label("Resolution");
    if (ImGui::BeginCombo("##resolution", Resolutions[selected_resolution].label)) {
        for (size_t i = 0; i < Resolutions.size(); ++i) {
            if (ImGui::Selectable(Resolutions[i].label, selected_resolution == i)) {
                const int was = selected_resolution;
                selected_resolution = static_cast<int>(i);
                if (!Save()) {
                    selected_resolution = was;
                }
            }
            if (selected_resolution == i) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (selected_resolution == running_resolution) {
        Help("Changes apply the next time the game starts.");
    } else {
        ImGui::Indent(190.0f);
        ImGui::TextColored(PanelStyle::Gold, "Saved. Restart the game to apply.");
        ImGui::Unindent(190.0f);
    }

    Heading("View");
    if (!fov_detour) {
        Label("Field of view");
        ImGui::TextDisabled("Not available");
        Help("This executable's camera code differs from build 56578's.");
    } else {
        bool fov_custom = fov_degrees > 0.0f;
        Label("Custom field of view");
        if (ImGui::Checkbox("##fov_custom", &fov_custom)) {
            fov_degrees = fov_custom ? 90.0f : 0.0f;
            fov_touched = true;
            Save();
        }
        if (fov_custom) {
            Label("Field of view");
            ImGui::SliderFloat("##fov", &fov_degrees, FovMin, FovMax, "%.0f degrees");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                fov_degrees = std::round(fov_degrees);
                Save();
            }
            Help("Applies now. Scopes still zoom from it. Untick to use the game's own field "
                 "of view.");
        } else {
            Help("Off: the game's own field of view.");
        }
    }

    // The presenter's AMD FSR 1 pass (upstream shadPS4's, also under the developer menu's
    // Display > FSR), here with the emulator's own saved settings.
    Heading("Upscaling");
    if (presenter) {
        auto& fsr = presenter->GetFsrSettingsRef();
        Label("AMD FSR 1");
        const bool fsr_changed = ImGui::Checkbox("##fsr", &fsr.enable);
        Help("Upscales the game's image to the window with FSR 1. Most useful with a Resolution "
             "below your window's. Applies now.");
        ImGui::BeginDisabled(!fsr.enable);
        Label("FSR sharpening");
        const bool rcas_changed = ImGui::Checkbox("##rcas", &fsr.use_rcas);
        ImGui::BeginDisabled(!fsr.use_rcas);
        Label("Sharpening amount");
        // RCAS attenuation: 0 is the sharpest, higher is softer; shown the other way round.
        float sharpness = 3.0f - fsr.rcas_attenuation;
        if (ImGui::SliderFloat("##rcas_amount", &sharpness, 0.0f, 3.0f, "%.2f")) {
            fsr.rcas_attenuation = 3.0f - sharpness;
        }
        const bool att_changed = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        bool save_fsr = false;
        if (fsr_changed && !EnvSet("D1_FSR")) {
            EmulatorSettings.SetFsrEnabled(fsr.enable);
            save_fsr = true;
        }
        if (rcas_changed && !EnvSet("D1_RCAS")) {
            EmulatorSettings.SetRcasEnabled(fsr.use_rcas);
            save_fsr = true;
        }
        if (att_changed && !EnvSet("D1_RCAS_STRENGTH")) {
            EmulatorSettings.SetRcasAttenuation(static_cast<int>(fsr.rcas_attenuation * 1000));
            save_fsr = true;
        }
        if (save_fsr) {
            EmulatorSettings.Save();
        }
        if (EnvSet("D1_FSR") || EnvSet("D1_RCAS") || EnvSet("D1_RCAS_STRENGTH")) {
            Help("D1_FSR, D1_RCAS or D1_RCAS_STRENGTH is set: env-overridden fields are not "
                 "saved to config.json and apply again at next start.");
        }
    }
}

void DrawMouseTab() {
    Heading("Look");
    bool edited = false, done = false;
    Label("Look sensitivity");
    ImGui::SliderFloat("##look", &look_sensitivity, 0.1f, 5.0f, "%.2f");
    edited |= ImGui::IsItemEdited();
    done |= ImGui::IsItemDeactivatedAfterEdit();
    Label("Aiming multiplier");
    ImGui::SliderFloat("##ads", &ads_sensitivity, 0.1f, 2.0f, "x %.2f");
    edited |= ImGui::IsItemEdited();
    done |= ImGui::IsItemDeactivatedAfterEdit();
    Help("Scales the sensitivity while aim is held.");
    Label("Invert look up/down");
    if (ImGui::Checkbox("##invert", &invert_y)) {
        edited = done = true;
    }
    ImGui::Spacing();
    ImGui::Indent(190.0f);
    if (ImGui::Button("Reset to defaults")) {
        look_sensitivity = 1.0f;
        ads_sensitivity = 1.0f;
        invert_y = false;
        edited = done = true;
    }
    ImGui::Unindent(190.0f);
    if (edited || done) {
        D1NativeMouse::SetLookSettings({look_sensitivity, ads_sensitivity, invert_y});
    }
    if (done) {
        Save();
    }
    Heading("Tip");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Mouse look needs D1_MOUSE_LOOK=1. Hold Ctrl and click a slider to type an "
                        "exact value. Keys are on the Controls tab.");
    ImGui::PopTextWrapPos();
}

void DrawAudioTab() {
    Heading("Volume");
    Label("Master volume");
    int volume = std::clamp(EmulatorSettings.GetVolumeSlider(), 0, 100);
    ImGui::SliderInt("##volume", &volume, 0, 100, "%d %%", ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemEdited()) {
        EmulatorSettings.SetVolumeSlider(std::clamp(volume, 0, 100), false);
        Libraries::AudioOut::AdjustVol();
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        EmulatorSettings.Save();
    }
    Help("The emulator's output volume. The game's own volume settings still apply.");
}

void DrawOverlayTab() {
    Heading("Performance");
    Label("Stats overlay");
    if (ImGui::Combo("##stats", &stats_mode, StatsNames.data(),
                     static_cast<int>(StatsNames.size()))) {
        Save();
    }
    Help("FPS only: a small counter in the top-left corner. Full: also 1% lows, frame times, "
         "the game's tick rate and a frame-time graph.");
}

// The mouse layer keeps the window in relative mouse mode in play (hidden, locked cursor). While
// the panel is open the cursor is freed so the panel can be clicked; closing it puts the mode back
// as it was. Event thread (the main thread, where SDL changes the mode).
void FreeCursorWhileOpen() {
    static bool was_open = false;
    static bool was_relative = false;
    SDL_Window* window = SDL_GetKeyboardFocus();
    const bool now_open = open.load();
    if (now_open && !was_open) {
        was_relative = window != nullptr && SDL_GetWindowRelativeMouseMode(window);
    }
    if (now_open && window != nullptr && SDL_GetWindowRelativeMouseMode(window)) {
        SDL_SetWindowRelativeMouseMode(window, false); // also if the mouse layer asked again
        SDL_ShowCursor();
    }
    if (!now_open && was_open && was_relative && window != nullptr) {
        SDL_SetWindowRelativeMouseMode(window, true);
    }
    was_open = now_open;
}
} // namespace

void Install() {
    const char* opt = std::getenv("D1_VIDEO");
    if ((opt && std::strcmp(opt, "0") == 0) || !Matches56578()) {
        return;
    }
    fov_detour = InstallD1Detour(FovCheck, FovCheckSpan, ScaleFirstPersonFov);
    if (!fov_detour) {
        LOG_ERROR(Lib_VideoOut,
                  "D1 Video: custom field of view unavailable (bytes at {:#x} differ)", FovCheck);
    }
    bool saved = false;
    try {
        const auto root = nlohmann::json::parse(ReadConfig());
        if (root.contains("D1Video")) {
            const auto& video = root.at("D1Video");
            const int fps = video.value("fps", 30);
            if (std::find(Rates.begin(), Rates.end(), fps) != Rates.end()) {
                selected_rate = fps;
            }
            const u32 w = video.value("width", 1920u), h = video.value("height", 1080u);
            for (size_t i = 0; i < Resolutions.size(); ++i) {
                if (Resolutions[i].width == w && Resolutions[i].height == h) {
                    selected_resolution = static_cast<int>(i);
                    saved = true;
                }
            }
            const float fov = video.value("fov", 0.0f);
            fov_degrees = fov >= FovMin && fov <= FovMax ? fov : 0.0f;
            stats_mode = std::clamp(video.value("stats", 0), 0, 2);
            if (video.contains("look_sensitivity")) {
                look_sensitivity = std::clamp(video.value("look_sensitivity", 1.0f), 0.05f, 10.0f);
                ads_sensitivity = std::clamp(video.value("ads_sensitivity", 1.0f), 0.05f, 10.0f);
                invert_y = video.value("invert_y", false);
                mouse_saved = true;
            }
        }
    } catch (const std::exception& e) {
        error = e.what();
    }
    // Preserve explicit client resolution patches until the player saves an in-game choice.
    if (saved) {
        ApplyResolution(Resolutions[selected_resolution]);
    }
    running_resolution = selected_resolution;
    const char* env = std::getenv("D1_FPS");
    if (env && *env) {
        const int n = std::atoi(env);
        if (n == 0 || (n >= 10 && n <= 1000)) {
            selected_rate = n;
        }
    }
    D1FrameRate::SetRate(selected_rate);
    ApplyFov();
    enabled.store(true);
    LOG_INFO(Lib_VideoOut, "D1 Video: F10 opens the settings panel");
}

bool IsOpen() {
    return open.load(std::memory_order_relaxed);
}

bool IsEnabled() {
    return enabled.load(std::memory_order_relaxed);
}

int GetNativeOption(unsigned id) {
    std::lock_guard lock{settings_mutex};
    if (!IsEnabled()) {
        return -1;
    }
    if (id == 21) { // D1 56578's original option ids end at 20
        const auto it = std::find(Rates.begin(), Rates.end(), selected_rate);
        return it == Rates.end() ? -1 : static_cast<int>(it - Rates.begin());
    }
    return id == 22 ? selected_resolution : -1;
}

bool SetNativeOption(unsigned id, int value) {
    std::lock_guard lock{settings_mutex};
    if (!IsEnabled() || value < 0 || (id != 21 && id != 22) ||
        value >= static_cast<int>(id == 21 ? Rates.size() : Resolutions.size())) {
        return false;
    }
    const int old_rate = selected_rate, old_resolution = selected_resolution;
    if (id == 21) {
        selected_rate = Rates[value];
    } else {
        selected_resolution = value;
    }
    if (!Save()) {
        selected_rate = old_rate;
        selected_resolution = old_resolution;
        return false;
    }
    if (id == 21) {
        D1FrameRate::SetRate(selected_rate);
    }
    return true;
}

bool ProcessEvent(const SDL_Event& event) {
    if (!enabled.load()) {
        return false;
    }
    FreeCursorWhileOpen();
    if (D1Controls::ProcessEvent(event, IsOpen())) {
        return true; // D1: the key a Controls rebind waited for
    }
    // D1: F1, not F7: F7 is upstream's mouse-to-joystick toggle (global.ini), which players press
    // to free and re-lock the mouse; sharing it teleported them each time.
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F1 &&
        D1Teleport::Enabled()) {
        D1Teleport::Press();
    }
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F10) {
        open.store(!open.load());
        FreeCursorWhileOpen();
        return true;
    }
    if (event.type == SDL_EVENT_KEY_UP && event.key.key == SDLK_F10) {
        return true; // D1: this hotkey belongs to Video, including its release edge
    }
    if (IsOpen() && event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE) {
        open.store(false);
        FreeCursorWhileOpen();
        return true;
    }
    // Release events must reach the game's pad so opening the panel cannot leave a held key.
    return IsOpen() &&
           (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
            event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_WHEEL ||
            event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
            event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION);
}

void Draw() {
    if (!enabled.load()) {
        return;
    }
    std::lock_guard lock{settings_mutex};
    SampleFrame();
    if (!mouse_applied) {
        // The saved mouse settings, unless the environment set them for this run.
        auto look = D1NativeMouse::GetLookSettings();
        if (mouse_saved && !EnvSet("D1_MOUSE_LOOK_SENS") && !EnvSet("D1_MOUSE_SENS")) {
            look.sensitivity = look_sensitivity;
        }
        if (mouse_saved && !EnvSet("D1_MOUSE_ADS_SENS")) {
            look.ads_sensitivity = ads_sensitivity;
        }
        if (mouse_saved && !EnvSet("D1_MOUSE_INVERT_Y")) {
            look.invert_y = invert_y;
        }
        D1NativeMouse::SetLookSettings(look);
        look_sensitivity = look.sensitivity;
        ads_sensitivity = look.ads_sensitivity;
        invert_y = look.invert_y;
        mouse_applied = true;
    }
    ApplyFov(); // also puts it back if the game rewrites the override
    DrawStats();
    // The panel draws its own mouse pointer: the Windows one stays hidden while the game holds the
    // mouse for its cursor and mouse look.
    ImGui::GetIO().MouseDrawCursor = IsOpen();
    if (!IsOpen()) {
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(560, 540), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool visible = true;
    PanelStyle style;
    if (ImGui::Begin("Destiny Settings", &visible,
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar)) {
        const float footer = ImGui::GetFrameHeightWithSpacing() * 1.6f;
        if (ImGui::BeginTabBar("d1_tabs")) {
            if (ImGui::BeginTabItem("Video")) {
                ImGui::BeginChild("video", ImVec2(0, -footer));
                DrawVideoTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Mouse")) {
                ImGui::BeginChild("mouse", ImVec2(0, -footer));
                DrawMouseTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Audio")) {
                ImGui::BeginChild("audio", ImVec2(0, -footer));
                DrawAudioTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Controls")) {
                ImGui::BeginChild("controls", ImVec2(0, -footer), ImGuiChildFlags_None,
                                  ImGuiWindowFlags_NoScrollbar);
                D1Controls::Draw();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Overlay")) {
                ImGui::BeginChild("overlay", ImVec2(0, -footer));
                DrawOverlayTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (D1Teleport::Enabled() && ImGui::BeginTabItem("Testing")) {
                ImGui::BeginChild("testing", ImVec2(0, -footer));
                D1Teleport::DrawTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::Separator();
        if (!error.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", error.c_str());
        } else {
            ImGui::TextDisabled("Changes save as you make them.");
        }
        // D1: Exit game. A second click within 3 s confirms; it sends the same quit event as
        // closing the window, so the emulator shuts down the usual way.
        static double exit_armed_until = 0.0;
        const bool exit_armed = ImGui::GetTime() < exit_armed_until;
        ImGui::SameLine(ImGui::GetContentRegionMax().x - 110.0f - 8.0f - 130.0f);
        if (ImGui::Button(exit_armed ? "Click to confirm" : "Exit game", ImVec2(130, 0))) {
            if (exit_armed) {
                SDL_Event quit{};
                quit.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&quit);
                exit_armed_until = 0.0;
            } else {
                exit_armed_until = ImGui::GetTime() + 3.0;
            }
        }
        ImGui::SameLine(ImGui::GetContentRegionMax().x - 110.0f);
        if (ImGui::Button("Close  (F10)", ImVec2(110, 0))) {
            visible = false;
        }
    }
    ImGui::End();
    if (!visible) {
        open.store(false);
    }
}
} // namespace Core::D1Video
