// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: test-only "Teleport forward" for the settings panel (D1_TELEPORT=1). Moves the local
// Guardian along its facing by writing the physics body position and the transform together, as the
// 56578 game does; either alone is reverted within milliseconds.

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <fmt/format.h>
#include <imgui.h>

#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/types.h"
#include "core/d1_playtrace.h"
#include "core/d1_teleport.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <cstdio>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace Core::D1Teleport {
namespace {

// Build 56578 only. Read 10 Dec 2026 from Ghidra decompiles: the debug HUD's player_position
// (FUN_0052cb30) for the player pool, unit link and transform table; FUN_00334490/00334770
// (transform job: +0xC0 local, +0xE0 world); FUN_00229de0 (transform handle -> physics entity);
// FUN_0021f8a0 / 0x223c10 (physics entity body entries, velocity +0x230). Lab-confirmed on
// 10 Dec: the body position at +0x1C0 plus the transform moves the Guardian, and the move holds;
// writing only the unit or the transform is undone within milliseconds.
constexpr u64 PlayerPool = 0x273EA80, ObjectTable = 0x26897F0, TransformBase = 0x2692228,
              TransformStride = 0x2692230, BodyHandles = 0x2647B88;

std::atomic<float> distance{8.0f};
std::mutex status_mutex;
std::string status;

bool Accessible(u64 address, size_t size, bool write) {
    if (address < 0x10000 || address + size < address) {
        return false;
    }
#ifdef _WIN32
    u64 cursor = address;
    const u64 end = address + size;
    const DWORD ok =
        write ? (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)
              : (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                 PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY);
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
            (info.Protect & ok) == 0) {
            return false;
        }
        cursor = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    }
    return true;
#elif defined(__linux__)
    // The guest runs inside this process, so its addresses are ours. Look the range up in the
    // process's own mappings: every page of it must be mapped with the permission needed.
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (maps == nullptr) {
        return false;
    }
    u64 cursor = address;
    const u64 end = address + size;
    char line[512];
    while (cursor < end && std::fgets(line, sizeof(line), maps) != nullptr) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3 || hi <= cursor) {
            continue;
        }
        if (lo > cursor || perms[0] != 'r' || (write && perms[1] != 'w')) {
            std::fclose(maps);
            return false;
        }
        cursor = hi;
    }
    std::fclose(maps);
    return cursor >= end;
#else
    return false;
#endif
}

template <typename T>
bool Read(u64 address, T& out) {
#ifdef _WIN32
    SIZE_T done = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), &out,
                             sizeof(T), &done) &&
           done == sizeof(T);
#elif defined(__linux__)
    // process_vm_readv on ourselves fails with EFAULT on an unmapped address instead of crashing.
    iovec local{&out, sizeof(T)};
    iovec remote{reinterpret_cast<void*>(address), sizeof(T)};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(sizeof(T));
#else
    return false;
#endif
}

template <typename T>
bool Write(u64 address, const T& value) {
#ifdef _WIN32
    SIZE_T done = 0;
    return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<LPVOID>(address), &value,
                              sizeof(T), &done) &&
           done == sizeof(T);
#elif defined(__linux__)
    iovec local{const_cast<T*>(&value), sizeof(T)};
    iovec remote{reinterpret_cast<void*>(address), sizeof(T)};
    return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(sizeof(T));
#else
    return false;
#endif
}

struct Vec3 {
    float x, y, z;
};

bool ReadVec3(u64 address, Vec3& out) {
    return Read(address, out);
}

bool AddVec3(u64 address, const Vec3& d) {
    Vec3 v;
    if (!ReadVec3(address, v)) {
        return false;
    }
    v.x += d.x;
    v.y += d.y;
    v.z += d.z;
    return Write(address, v);
}

bool Object(u64 base, u32 handle, u64& out) {
    const u64 table = base + ObjectTable;
    u64 entries;
    u32 stride;
    s32 mask32;
    if (!Read(table + 8, entries) || !Read(table + 0x10, stride) || stride != 32 ||
        !Read(table + 0x28, mask32)) {
        return false;
    }
    const u64 mask = static_cast<u64>(static_cast<s64>(mask32));
    const u64 entry = entries + static_cast<u64>(handle & 0x1FFF) * stride;
    u64 link;
    if (!Read(entry + 8, link)) {
        return false;
    }
    const u64 o = entry - (mask & link);
    u32 check;
    if (o == 0 || !Read(o + 0x24, check) || check != handle) {
        return false;
    }
    out = o;
    return true;
}

bool Facing(u64 unit, float& yaw) {
    Vec3 f1, f2;
    if (!ReadVec3(unit + 0x230, f1) || !ReadVec3(unit + 0x3A0, f2)) {
        return false;
    }
    const auto unit_ok = [](const Vec3& v) {
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) {
            return false;
        }
        const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        return std::fabs(len - 1.0f) < 0.02f && std::hypot(v.x, v.y) > 0.01f;
    };
    if (!unit_ok(f1) || !unit_ok(f2)) {
        return false;
    }
    yaw = std::atan2(f1.y, f1.x);
    float delta = std::fabs(yaw - std::atan2(f2.y, f2.x));
    if (delta > 3.14159265f) {
        delta = 6.2831853f - delta;
    }
    return delta <= 0.1f;
}

std::string Perform(float metres) {
    const u64 base = MemoryPatcher::g_eboot_address;
    if (base == 0) {
        return "no eboot base";
    }
    u64 pool, data;
    if (!Read(base + PlayerPool, pool) || !Read(pool + 8, data) || data == 0) {
        return "no player data (loading?)";
    }
    const u64 player = data; // local player index 0
    u32 uh;
    if (!Read(player + 0x644, uh) || uh == 0 || uh == 0xFFFFFFFF) {
        return "no unit (loading?)";
    }
    u64 unit;
    if (!Object(base, uh, unit)) {
        return "unit handle invalid";
    }
    float yaw;
    if (!Facing(unit, yaw)) {
        return "facing unreadable or inconsistent";
    }
    u32 th;
    if (!Read(unit + 0x2C, th)) {
        return "transform handle unreadable";
    }
    u64 tbase;
    u32 tstride;
    if (!Read(base + TransformBase, tbase) || !Read(base + TransformStride, tstride) ||
        tbase == 0 || tstride == 0 || tstride > 0x1000) {
        return "transform table unreadable";
    }
    const u64 T = tbase + static_cast<u64>(th & 0x1FFF) * tstride;
    u64 handles;
    u32 peh;
    if (!Read(base + BodyHandles, handles) || handles == 0 ||
        !Read(handles + static_cast<u64>(th & 0x1FFF) * 4, peh) || peh == 0xFFFFFFFF) {
        return "no physics body";
    }
    u64 PE;
    u32 pe_owner;
    u8 pe_flag;
    if (!Object(base, peh, PE) || !Read(PE + 0x2C, pe_owner) || pe_owner != th ||
        !Read(PE + 0x220, pe_flag) || pe_flag != 0) {
        return "physics entry invalid";
    }
    u64 ents, RB;
    s32 idx, count;
    if (!Read(PE + 0x180, ents) || !Read(PE + 0x1F0, idx) || !Read(PE + 0x188, count) ||
        ents == 0 || idx < 0 || idx >= count ||
        !Read(ents + 0x20 + static_cast<u64>(idx) * 0x40, RB) || RB == 0) {
        return "rigid body invalid";
    }
    Vec3 from;
    if (!ReadVec3(RB + 0x1C0, from)) {
        return "body position unreadable";
    }
    const Vec3 d{metres * std::cos(yaw), metres * std::sin(yaw), 0.3f};
    if (!Accessible(T + 0xC0, 12, true) || !Accessible(T + 0xE0, 12, true) ||
        !Accessible(RB + 0x1C0, 12, true) || !Accessible(RB + 0x230, 12, true)) {
        return "target not writable";
    }
    if (!AddVec3(RB + 0x1C0, d)) {
        return "body position write failed";
    }
    const char* failed = nullptr;
    if (!AddVec3(T + 0xC0, d)) {
        failed = "transform +0xC0";
    } else if (!AddVec3(T + 0xE0, d)) {
        failed = "transform +0xE0";
    } else if (!Write(RB + 0x230, Vec3{0.0f, 0.0f, 0.0f})) {
        failed = "velocity";
    }
    if (failed) {
        return fmt::format("partial move ({} write failed)", failed);
    }
    return fmt::format("moved {:.0f} m, from ({:.2f},{:.2f},{:.2f}) to ({:.2f},{:.2f},{:.2f})",
                       metres, from.x, from.y, from.z, from.x + d.x, from.y + d.y, from.z + d.z);
}

} // namespace

bool ReadPlayer(float pos[3], float* yaw) {
    if (yaw != nullptr) {
        *yaw = std::nanf("");
    }
    const u64 base = MemoryPatcher::g_eboot_address;
    u64 pool, player;
    if (base == 0 || !Read(base + PlayerPool, pool) || !Read(pool + 8, player) || player == 0) {
        return false;
    }
    u32 uh;
    u64 unit;
    if (!Read(player + 0x644, uh) || uh == 0 || uh == 0xFFFFFFFF || !Object(base, uh, unit)) {
        return false;
    }
    float facing;
    if (yaw != nullptr && Facing(unit, facing)) {
        *yaw = facing;
    }
    u32 th;
    u64 tbase, handles, PE, ents, RB;
    u32 tstride, peh, pe_owner;
    u8 pe_flag;
    s32 idx, count;
    if (!Read(unit + 0x2C, th) || !Read(base + TransformBase, tbase) ||
        !Read(base + TransformStride, tstride) || tbase == 0 || tstride == 0 || tstride > 0x1000 ||
        !Read(base + BodyHandles, handles) || handles == 0 ||
        !Read(handles + static_cast<u64>(th & 0x1FFF) * 4, peh) || peh == 0xFFFFFFFF ||
        !Object(base, peh, PE) || !Read(PE + 0x2C, pe_owner) || pe_owner != th ||
        !Read(PE + 0x220, pe_flag) || pe_flag != 0 || !Read(PE + 0x180, ents) ||
        !Read(PE + 0x1F0, idx) || !Read(PE + 0x188, count) || ents == 0 || idx < 0 ||
        idx >= count || !Read(ents + 0x20 + static_cast<u64>(idx) * 0x40, RB) || RB == 0) {
        return false;
    }
    Vec3 v;
    if (!ReadVec3(RB + 0x1C0, v)) {
        return false;
    }
    pos[0] = v.x;
    pos[1] = v.y;
    pos[2] = v.z;
    return true;
}

void Press() {
    const std::string result = Perform(distance.load());
    {
        std::lock_guard lock{status_mutex};
        status = result;
    }
    if (result.rfind("moved", 0) == 0 || result.rfind("partial move", 0) == 0) {
        float to[3];
        if (ReadPlayer(to, nullptr)) {
            D1PlayTrace::NoteTeleport(to[0], to[1], to[2]);
        }
    }
    if (result.rfind("moved", 0) == 0) {
        LOG_INFO(Lib_VideoOut, "D1 teleport: {}", result.substr(6));
    } else if (result.rfind("partial move", 0) == 0) {
        LOG_INFO(Lib_VideoOut, "D1 teleport: {}", result);
    } else {
        LOG_INFO(Lib_VideoOut, "D1 teleport: refused: {}", result);
    }
}

bool Enabled() {
    static const bool on = [] {
        const char* v = std::getenv("D1_TELEPORT");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

void DrawTab() {
    ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Testing only");
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Distance");
    ImGui::SameLine(190.0f);
    ImGui::SetNextItemWidth(-1.0f);
    float shown = distance.load();
    if (ImGui::SliderFloat("##teleport_distance", &shown, 1.0f, 30.0f, "%.0f m")) {
        distance.store(shown);
    }
    ImGui::Spacing();
    ImGui::Indent(190.0f);
    if (ImGui::Button("Teleport forward")) {
        Press();
    }
    ImGui::Unindent(190.0f);
    ImGui::TextDisabled("Hotkey: F1 (F7 stays the emulator's mouse toggle)");
    std::string shown_status;
    {
        std::lock_guard lock{status_mutex};
        shown_status = status;
    }
    if (!shown_status.empty()) {
        ImGui::Spacing();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", shown_status.c_str());
        ImGui::PopTextWrapPos();
    }
}

} // namespace Core::D1Teleport
