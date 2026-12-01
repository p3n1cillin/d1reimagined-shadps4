// SPDX-FileCopyrightText: Copyright 2026 Platinum Banner contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 (Platinum Banner; CUSA00219, executable 56578): keyboard labels in place of the controller
// button icons in the game's own prompts.
//
// A language string table is {u64 size; array field at +8 of 0x20-byte parts {i64 format_rel,
// i64 text_rel (from +8), u32, u16 bytes at +0x14, u16 chars, u16 shift}; ...} (layout from
// tools/ps4_setup/d1-scenarios.py in d1reimagined-source). A button icon is a part with a format
// descriptor whose single stored byte plus its 16-bit shift is a private-use code point
// (U+E000 cross, U+E001 circle, U+E002 square, U+E003 triangle, ...; measured on the 56578
// interface packages). The string lookup entry 0x8D5170 receives the current language's table in
// rsi (the site d1_native_video.cpp uses), and 0x8D534C has it in r11.
//
//   D1_KBM_PROMPTS=1        the first time a table is looked up, each mapped icon part is
//                           re-pointed, in place, at a plain text label held by the emulator
//                           (format descriptor cleared, shift 0). Unmapped icons are left alone.
//   D1_KBM_PROMPTS_DEBUG=1  every icon U+E000..U+E03F is labelled with its code, e.g. [E005], to
//                           identify which button each one is.
// Labels: built-in defaults, overridden by user/input_config/d1-kbm-prompts.ini lines such as
// `E000=Enter` (the label is shown in square brackets; an empty value leaves that icon alone).

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/cpu_patches.h"
#include "core/d1_kbm_prompts.h"

namespace Core::D1KbmPrompts {

namespace {

constexpr u64 LookupSite = 0x8d5170;
constexpr std::array<u8, 5> LookupSpan = {0x53, 0x48, 0x8b, 0x47, 0x10};
constexpr u64 PayloadSite = 0x8d534c;
constexpr std::array<u8, 8> PayloadSpan = {0x49, 0x8d, 0x4b, 0x50, 0x49, 0x03, 0x4b, 0x50};
constexpr u32 ArrayMarker = 0x80800184;
constexpr u16 FirstIcon = 0xE000;
constexpr u64 MaxTableSize = 64ull * 1024 * 1024;

// Indexed by code - U+E000. A relabelled part carries shift = index + 1 and points at g_stored
// (the label's bytes minus that shift), which must outlive the game. The shift doubles as the
// part's identity: the game moves tables in memory, a moved part's self-relative text pointer
// then no longer reaches the emulator's storage, and the shift says which label to point it
// back at. Shifts stay below 0x20 so no printable byte wraps.
constexpr size_t MaxLabels = 0x1F;
std::array<std::string, MaxLabels> g_labels;
std::array<std::string, MaxLabels> g_stored;
// A button that is a string by itself (the L1 and R1 marks beside the menu tabs) is given one
// glyph's width by the screen, and "[Q]" wrapped onto two lines there. Such a part gets the bare
// label ("Q"). The bare forms are stored at indexes no label uses: g_bare[i] is the index of
// label i's bare form (0 = none), g_is_bare marks those indexes so an icon whose own code happens
// to be one of them is left alone.
std::array<u8, MaxLabels> g_bare{};
std::array<bool, MaxLabels> g_is_bare{};
bool g_debug = false;

struct Done {
    u64 signature{};
    u64 witness{};     // a part this table had rewritten, or 0 when it had none
    s64 witness_rel{}; // that part's text pointer as written
};
std::mutex g_mutex;
std::unordered_map<u64, Done> g_done;
int g_reports = 0;

template <typename T>
T Read(const void* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

bool Writable(const void* p) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(p, &info, sizeof info) == 0 || info.State != MEM_COMMIT) {
        return false;
    }
    const DWORD protect = info.Protect & 0xff;
    return protect == PAGE_READWRITE || protect == PAGE_EXECUTE_READWRITE;
#else
    return false;
#endif
}

/// Turns an icon part into the plain text of label `index`, held by the emulator. Returns the
/// text pointer written.
s64 Relabel(u8* part, size_t index) {
    const std::string& text = g_stored[index];
    const s64 zero = 0;
    const s64 rel = static_cast<s64>(reinterpret_cast<uintptr_t>(text.data())) -
                    static_cast<s64>(reinterpret_cast<uintptr_t>(part + 8));
    const u16 length = static_cast<u16>(text.size());
    const u16 shift = static_cast<u16>(index + 1);
    std::memcpy(part, &zero, sizeof zero);
    std::memcpy(part + 8, &rel, sizeof rel);
    std::memcpy(part + 0x14, &length, sizeof length);
    std::memcpy(part + 0x16, &length, sizeof length);
    std::memcpy(part + 0x18, &shift, sizeof shift);
    return rel;
}

/// Empties an icon part (a backing disc). Its text pointer stays inside the table.
void Blank(u8* part) {
    const s64 zero = 0;
    const u16 none = 0;
    std::memcpy(part, &zero, sizeof zero);
    std::memcpy(part + 0x14, &none, sizeof none);
    std::memcpy(part + 0x16, &none, sizeof none);
    std::memcpy(part + 0x18, &none, sizeof none);
}

/// Marks the parts of every string that consists only of one-character parts (an icon, with or
/// without its backing disc): the strings array is the table's field at +0x48, records of 0x10
/// bytes {pointer to the first part, part count}.
std::vector<bool> PartsOfIconOnlyStrings(const u8* d, u64 size, u64 first, u64 count) {
    std::vector<bool> alone(count, false);
    if (size < 0x60) {
        return alone;
    }
    const u64 strings = Read<u64>(d + 0x48);
    const s64 head = 0x50 + Read<s64>(d + 0x50);
    if (strings == 0 || head < 4 || static_cast<u64>(head) + 16 > size) {
        return alone;
    }
    if (Read<u32>(d + head - 4) != ArrayMarker || Read<u64>(d + head) != strings) {
        return alone;
    }
    const u64 base = static_cast<u64>(head) + 16;
    if (strings > (size - base) / 0x10) {
        return alone;
    }
    for (u64 i = 0; i < strings; ++i) {
        const u64 at = base + i * 0x10;
        const u64 parts = Read<u64>(d + at + 8);
        if (parts != 1) { // a face button has its backing disc as a second part: left bracketed
            continue;
        }
        const s64 offset = static_cast<s64>(at) + Read<s64>(d + at) - static_cast<s64>(first);
        if (offset < 0 || offset % 0x20 != 0) {
            continue;
        }
        const u64 index = static_cast<u64>(offset) / 0x20;
        if (index + parts > count) {
            continue;
        }
        bool single = true;
        for (u64 k = 0; k < parts; ++k) {
            single = single && Read<u16>(d + first + (index + k) * 0x20 + 0x14) == 1;
        }
        for (u64 k = 0; single && k < parts; ++k) {
            alone[index + k] = true;
        }
    }
    return alone;
}

void PatchTable(u64 root) {
    if (root < 0x10000 || (root & 7) != 0) {
        return;
    }
    const auto* d = reinterpret_cast<const u8*>(root);
    const u64 size = Read<u64>(d);
    if (size < 0x58 || size > MaxTableSize) {
        return;
    }
    const u64 count = Read<u64>(d + 8);
    const s64 head = 0x10 + Read<s64>(d + 0x10);
    if (head < 4 || static_cast<u64>(head) + 16 > size || count == 0) {
        return;
    }
    if (Read<u32>(d + head - 4) != ArrayMarker || Read<u64>(d + head) != count) {
        return;
    }
    const u64 first = static_cast<u64>(head) + 16;
    if (count > (size - first) / 0x20) {
        return;
    }
    const u64 signature = size ^ (count << 40);

    std::lock_guard lock{g_mutex};
    if (const auto it = g_done.find(root);
        it != g_done.end() && it->second.signature == signature) {
        // Same table as before unless its witness part changed: the address was reused for a
        // freshly loaded table (format descriptor back) or for a moved copy (other pointer).
        if (it->second.witness == 0) {
            return;
        }
        const auto* witness = reinterpret_cast<const u8*>(it->second.witness);
        if (Read<s64>(witness) == 0 && Read<s64>(witness + 8) == it->second.witness_rel) {
            return;
        }
    }
    Done done{signature, 0, 0};
    const std::vector<bool> alone = PartsOfIconOnlyStrings(d, size, first, count);
    int replaced = 0, icons = 0, repaired = 0;
    bool writable = true;
    for (u64 i = 0; i < count && writable; ++i) {
        auto* part = reinterpret_cast<u8*>(root + first + i * 0x20);
        if (Read<s64>(part) == 0) {
            // A part relabelled before the game moved this table: its shift names the label.
            const u16 shift = Read<u16>(part + 0x18);
            const u16 bytes = Read<u16>(part + 0x14);
            if (shift == 0 || shift > MaxLabels || bytes == 0) {
                continue;
            }
            const std::string& stored = g_stored[shift - 1];
            if (stored.empty() || bytes != stored.size()) {
                continue;
            }
            const u64 at = reinterpret_cast<u64>(part + 8) + static_cast<u64>(Read<s64>(part + 8));
            if (at >= root && at < root + size) {
                continue; // ordinary text of this table
            }
            if (at != reinterpret_cast<u64>(stored.data())) {
                if (!Writable(part)) {
                    writable = false;
                    break;
                }
                Relabel(part, shift - 1);
                ++repaired;
            }
            done.witness = reinterpret_cast<u64>(part);
            done.witness_rel = Read<s64>(part + 8);
            continue;
        }
        if (Read<u16>(part + 0x14) != 1) {
            continue;
        }
        const s64 text_at = static_cast<s64>(first + i * 0x20 + 8) + Read<s64>(part + 8);
        if (text_at < 0 || static_cast<u64>(text_at) >= size) {
            continue; // already points outside the table, or not text of this table
        }
        const u16 code = static_cast<u16>(Read<u16>(part + 0x18) + d[text_at]);
        if (code < FirstIcon || code >= FirstIcon + 0x40) {
            continue;
        }
        ++icons;
        const size_t index = code - FirstIcon;
        if (index >= MaxLabels || g_stored[index].empty() || g_is_bare[index]) {
            continue;
        }
        if (!Writable(part)) {
            writable = false;
            break;
        }
        // Only L1 and R1 (U+E008, U+E009): the marks beside the menu tabs.
        const bool bare = alone[i] && (index == 8 || index == 9) && g_bare[index] != 0;
        done.witness_rel = Relabel(part, bare ? g_bare[index] : index);
        done.witness = reinterpret_cast<u64>(part);
        ++replaced;
        // A face button is drawn as a coloured backing disc (U+E020, or U+E021) in the part
        // before it. Without the icon the disc would sit behind the label's first letters.
        if (!g_debug && i > 0) {
            auto* before = part - 0x20;
            if (Read<s64>(before) != 0 && Read<u16>(before + 0x14) == 1) {
                const s64 at = static_cast<s64>(first + (i - 1) * 0x20 + 8) + Read<s64>(before + 8);
                if (at >= 0 && static_cast<u64>(at) < size) {
                    const u16 backing = static_cast<u16>(Read<u16>(before + 0x18) + d[at]);
                    if (backing == 0xE020 || backing == 0xE021) {
                        Blank(before);
                    }
                }
            }
        }
    }
    g_done[root] = done;
    if (g_reports < 40 && (replaced != 0 || repaired != 0 || !writable)) {
        ++g_reports;
        LOG_INFO(Input,
                 "D1 KBM prompts: table {:#x} ({} parts): {} icon parts, {} relabelled, {} "
                 "re-pointed after a move{}",
                 root, count, icons, replaced, repaired,
                 writable ? "" : " (memory not writable; skipped)");
    }
}

void PS4_SYSV_ABI OnLookup(D1DetourRegisters* regs, u64) {
    PatchTable(regs->rsi);
}

void PS4_SYSV_ABI OnPayload(D1DetourRegisters* regs, u64) {
    PatchTable(regs->r11);
}

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && *v != '0';
}

void SetLabel(unsigned code, const std::string& text) {
    if (code < FirstIcon || code >= FirstIcon + g_labels.size()) {
        return;
    }
    const size_t index = code - FirstIcon;
    std::string label = text.empty() ? std::string{} : "[" + text + "]";
    for (const char c : label) {
        if (c < 0x20 || c > 0x7E) {
            label.clear(); // printable ASCII only: the stored bytes are the text minus the shift
            break;
        }
    }
    g_labels[index] = label;
    g_stored[index] = label;
    for (char& c : g_stored[index]) {
        c = static_cast<char>(c - static_cast<char>(index + 1));
    }
}

/// Gives every label a bare form at an index no label uses (see g_bare).
void AssignBareForms() {
    std::array<bool, MaxLabels> used{};
    for (size_t i = 0; i < MaxLabels; ++i) {
        used[i] = !g_labels[i].empty();
    }
    size_t free = 1; // index 0 means "none" in g_bare
    for (size_t i = 0; i < MaxLabels; ++i) {
        if (g_labels[i].size() < 3) {
            continue;
        }
        while (free < MaxLabels && used[free]) {
            ++free;
        }
        if (free >= MaxLabels) {
            break;
        }
        used[free] = true;
        g_is_bare[free] = true;
        g_bare[i] = static_cast<u8>(free);
        g_stored[free] = g_labels[i].substr(1, g_labels[i].size() - 2);
        for (char& c : g_stored[free]) {
            c = static_cast<char>(c - static_cast<char>(free + 1));
        }
    }
}

void LoadLabels() {
    // The PC layout's keys for the pad buttons (d1/PC-CONTROLS.md). Only the icons whose button
    // is established are mapped by default.
    SetLabel(0xE000, "Enter"); // cross
    SetLabel(0xE001, "Esc");   // circle
    SetLabel(0xE002, "R");     // square
    SetLabel(0xE003, "1");     // triangle
    // Settings > Button Layout names them: Shoot E006, Aim Down Sights E007, Grenade E008, Melee
    // E009.
    SetLabel(0xE006, "LMB"); // R2
    SetLabel(0xE007, "RMB"); // L2
    SetLabel(0xE008, "Q");   // L1
    SetLabel(0xE009, "C");   // R1
    // "<E018> Menu" is the orbit screen's OPTIONS prompt.
    SetLabel(0xE018, "I"); // Options
    // "<E010> Rotate" on the character screen and "Use <E012> to move the arrows" in Screen
    // Bounds: the right and the left stick.
    SetLabel(0xE010, "Mouse");
    SetLabel(0xE012, "WASD");
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "input_config" /
                      "d1-kbm-prompts.ini";
    std::ifstream file(path);
    std::string line;
    int read = 0;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || line[0] == ';' || eq == std::string::npos) {
            continue;
        }
        char* end = nullptr;
        const unsigned long code = std::strtoul(line.substr(0, eq).c_str(), &end, 16);
        if (end == nullptr || *end != '\0' || line.size() - eq - 1 > 24) {
            continue;
        }
        SetLabel(static_cast<unsigned>(code), line.substr(eq + 1));
        ++read;
    }
    if (read != 0) {
        LOG_INFO(Input, "D1 KBM prompts: {} labels from {}", read, path.string());
    }
}

} // namespace

void Install() {
    const bool debug = EnvOn("D1_KBM_PROMPTS_DEBUG");
    if (!debug && !EnvOn("D1_KBM_PROMPTS")) {
        return;
    }
    g_debug = debug;
    if (debug) {
        for (unsigned i = 0; i < g_labels.size(); ++i) {
            char text[8];
            std::snprintf(text, sizeof text, "%04X", FirstIcon + i);
            SetLabel(FirstIcon + i, text);
        }
    } else {
        LoadLabels();
        AssignBareForms();
    }
    const bool lookup = InstallD1Detour(LookupSite, LookupSpan, OnLookup);
    const bool payload = InstallD1Detour(PayloadSite, PayloadSpan, OnPayload);
    LOG_INFO(Input, "D1 KBM prompts: {} (lookup hook {}, payload hook {})",
             debug ? "icon codes shown" : "keyboard labels for button icons",
             lookup ? "installed" : "refused", payload ? "installed" : "refused");
}

} // namespace Core::D1KbmPrompts
