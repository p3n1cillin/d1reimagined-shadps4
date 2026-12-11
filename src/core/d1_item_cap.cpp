// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 (CUSA00219, executable 56578): Attack/Defense capped at 400. An item's value is
// curve(level (element +0x18) + quality curve(curve offset +0x20 + talent quality)), the curve
// giving 400 at 60 and the quality curve a line of slope 0.1 through 0 (0x26F400). The talent
// quality (0x286890, rdi = the item element + 0x38: grid u16 at +0x20, node states at +0x22) is
// the active nodes' share of the value; Year 1 "Upgrade Damage/Defense" and element nodes lift
// max-level gear to 412-440 (11 Dec).
//   D1_QUALITY_PROBE=1 diagnostic, off by default: an item's talent quality, 0x286890 (rdi = the
//                      item element + 0x38: grid u16 at +0x20, node states at +0x22), the active
//                      nodes' share of its value (level + quality curve + this, 0x26F400). Logged
//                      once per distinct grid, node states and result: a Year 1 item's upgrade
//                      nodes lift it past 400, and this says by how much.
//   D1_ITEM_LEVEL_CAP  default 60 (Attack/Defense 400), 0 = off; the responder's knob of the same
//                      name caps level + quality curve, this caps the talent quality on top: at
//                      0x286890's return it is lowered so level (element +0x18) + quality curve
//                      (curve offset +0x20 plus this, a line of slope 0.1 through 0) stays at or
//                      under the cap. Year 1 upgrade and element nodes showed 412 to 440 (11 Dec);
//                      every caller (0x26F400 infusion, 0x26F8E0 stats) passes element + 0x38, so
//                      every weapon and armour piece stops at 400. Items under the cap keep their
//                      bonus up to it. That left Song of Ir Yut 420, Necrochasm and Thorn 412 and
//                      Vex Mythoclast 415 on screen (11 Dec) with the talent quality 0 for all, so
//                      the item stat value 0x26F8E0 builds (its node stats, 0x2871D0, plus its
//                      investment stats, 0x281A20) is also capped at its return (0x26F9E2): no
//                      item stat passes the cap's value (60 -> 400; 10 a level above 40). Other
//                      stats (impact, range, armour stats) stay far below it. The screens use its
//                      twin 0x26FA00 (talent quality from 0x286770), capped at 0x26FB46 alike.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

#include <fmt/format.h>
#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "core/cpu_patches.h"
#include "core/d1_item_cap.h"

namespace Core::D1ItemCap {
namespace {

constexpr u64 QualityReturn = 0x286B06; // movsx eax,r14w ; add rsp,0x88 (r14w = the result)
constexpr std::array<u8, 11> QualityReturnSpan = {0x41, 0x0F, 0xBF, 0xC6, 0x48, 0x81,
                                                  0xC4, 0x88, 0x00, 0x00, 0x00};

constexpr u64 StatReturn = 0x26F9E2; // add ebx,[rbp-0x4C] ; mov eax,ebx (eax = the stat value)
constexpr std::array<u8, 5> StatReturnSpan = {0x03, 0x5D, 0xB4, 0x89, 0xD8};
// Its twin 0x26FA00 (the inventory and character screens, 0xA1C850, 0xA04BD0, 0xA85C70) takes the
// talent quality from 0x286770 instead, so the screens still showed 412 to 420.
constexpr u64 StatReturn2 = 0x26FB46; // mov eax,ebx ; add rsp,0x28 (eax = the stat value)
constexpr std::array<u8, 6> StatReturn2Span = {0x89, 0xD8, 0x48, 0x83, 0xC4, 0x28};

int g_item_level_cap = 0; // D1_ITEM_LEVEL_CAP; unset or 0 = off (opt-in)
bool g_quality_probe = false;

void PS4_SYSV_ABI OnStatReturn(D1DetourRegisters* regs, u64) {
    if (g_item_level_cap <= 0) {
        return;
    }
    const s32 cap = 200 + 10 * (std::max(g_item_level_cap, 40) - 40);
    const auto value = static_cast<s32>(regs->rax & 0xFFFFFFFF);
    if (value <= cap) {
        return;
    }
    regs->rax = static_cast<u32>(cap);
    regs->rbx = (regs->rbx & ~u64{0xFFFFFFFF}) | static_cast<u32>(cap);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 40) {
        LOG_INFO(Core, "D1 item cap: stat value {} lowered to {}", value, cap);
    }
}

std::mutex g_quality_mutex;
std::set<std::string> g_quality_seen;

void PS4_SYSV_ABI OnQualityReturn(D1DetourRegisters* regs, u64) {
    u64 item = 0;
    std::memcpy(&item, reinterpret_cast<const void*>(regs->rbp - 0x70), sizeof(item));
    if (item == 0) {
        return;
    }
    const auto* p = reinterpret_cast<const u8*>(item);
    u16 grid = 0;
    std::memcpy(&grid, p + 0x20, sizeof(grid));
    std::string states;
    for (int i = 0; i < 36; ++i) {
        states += static_cast<char>('0' + std::min<int>(p[0x22 + i], 9));
    }
    auto quality = static_cast<s16>(regs->r14 & 0xFFFF);
    if (g_item_level_cap > 0 && quality > 0) {
        s32 level = 0;
        s16 offset = 0;
        std::memcpy(&level, p - 0x38 + 0x18, sizeof(level));
        std::memcpy(&offset, p - 0x38 + 0x20, sizeof(offset));
        const int room = std::max(0, (g_item_level_cap - level) * 10 - int(offset));
        if (quality > room) {
            quality = static_cast<s16>(room);
            regs->r14 = (regs->r14 & ~u64{0xFFFF}) | static_cast<u16>(quality);
        }
    }
    if (!g_quality_probe) {
        return;
    }
    const std::string key = fmt::format("{} {} {}", grid, states, quality);
    std::scoped_lock lk{g_quality_mutex};
    if (g_quality_seen.size() < 2000 && g_quality_seen.insert(key).second) {
        LOG_INFO(Core, "D1 quality probe: grid {} nodes {} talent quality {}", grid, states,
                 quality);
    }
}

} // namespace

void Install() {
    if (!Core::IsSupportedD1Build()) {
        return;
    }
    if (const char* c = std::getenv("D1_ITEM_LEVEL_CAP"); c != nullptr && *c != '\0') {
        g_item_level_cap = std::max(0, std::atoi(c));
    }
    if (const char* q = std::getenv("D1_QUALITY_PROBE"); q != nullptr && std::strcmp(q, "1") == 0) {
        g_quality_probe = true;
    }
    if (g_item_level_cap > 0 || g_quality_probe) {
        const bool on = InstallD1Detour(QualityReturn, QualityReturnSpan, OnQualityReturn) &&
                        (g_item_level_cap <= 0 ||
                         (InstallD1Detour(StatReturn, StatReturnSpan, OnStatReturn, true) &&
                          InstallD1Detour(StatReturn2, StatReturn2Span, OnStatReturn, true)));
        LOG_INFO(Core, "D1 item cap: {}{}",
                 !on                    ? "not installed (bytes differ)"
                 : g_item_level_cap > 0 ? fmt::format("level {} with upgrades", g_item_level_cap)
                                        : std::string("off"),
                 g_quality_probe ? ", quality probe listening" : "");
    }
}

} // namespace Core::D1ItemCap
