// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

namespace Common {

// "NN.NN" (two digits, a dot, two digits) as major * 100 + minor, or -1 if it is anything else.
constexpr int ParseD1PsfVersion(std::string_view v) {
    if (v.size() != 5 || v[2] != '.') {
        return -1;
    }
    for (const size_t i : {0, 1, 3, 4}) {
        if (v[i] < '0' || v[i] > '9') {
            return -1;
        }
    }
    return ((v[0] - '0') * 10 + (v[1] - '0')) * 100 + (v[3] - '0') * 10 + (v[4] - '0');
}

// The version to show to the user: the larger of param.sfo's APP_VER and VERSION when both are
// NN.NN, else APP_VER. The dump's APP_VER is 01.00 while its VERSION is 01.33. Display only; logic
// (patch and compat matching) keeps using APP_VER.
inline std::string D1DisplayVersion(std::string_view app_ver, std::string_view version) {
    const int a = ParseD1PsfVersion(app_ver);
    const int b = ParseD1PsfVersion(version);
    if (a >= 0 && b > a) {
        return std::string(version);
    }
    return std::string(app_ver);
}

static_assert(ParseD1PsfVersion("01.33") == 133);
static_assert(ParseD1PsfVersion("1.33") == -1);
static_assert(ParseD1PsfVersion("0a.33") == -1);

} // namespace Common
