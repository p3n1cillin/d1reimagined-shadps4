// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include <ctime>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/logging/log.h"
#include "discord_rpc_handler.h"

namespace DiscordRPCHandler {

namespace {

constexpr const char* kDefaultAppId = "1139939140494971051";

// The variable as UTF-8 (on Windows getenv returns the ANSI code page, so read it wide).
std::string GetEnv(const char* name) {
#ifdef _WIN32
    const std::wstring wname(name, name + std::strlen(name));
    const wchar_t* v = _wgetenv(wname.c_str());
    if (v == nullptr || *v == L'\0') {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, v, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, v, -1, out.data(), n, nullptr, nullptr);
    return out;
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

// Cut to at most max_bytes without splitting a UTF-8 sequence.
std::string TruncateUtf8(std::string s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return s;
    }
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) {
        --n;
    }
    s.resize(n);
    return s;
}

} // namespace

bool IsD1Enabled() {
    return GetEnv("D1_DISCORD") == "1";
}

void RPC::init() {
    DiscordEventHandlers handlers{};

    static std::string appId = kDefaultAppId;
    if (IsD1Enabled()) {
        const std::string env_id = GetEnv("D1_DISCORD_APP_ID");
        if (!env_id.empty()) {
            const bool ok = env_id.size() >= 17 && env_id.size() <= 20 &&
                            env_id.find_first_not_of("0123456789") == std::string::npos;
            if (ok) {
                appId = env_id;
            } else {
                LOG_WARNING(Common, "D1_DISCORD_APP_ID ignored: not 17 to 20 digits");
            }
        }
    }
    // The D1 presence has no join or spectate, so it registers no discord-<id> URL protocol.
    Discord_Initialize(appId.c_str(), &handlers, IsD1Enabled() ? 0 : 1, nullptr);
    startTimestamp = time(nullptr);
    rpcEnabled = true;
}

void RPC::setStatusIdling() {
    DiscordRichPresence rpc{};
    rpc.largeImageKey = "https://cdn.jsdelivr.net/gh/shadps4-emu/shadPS4@main/.github/shadps4.png";
    rpc.largeImageText = "shadPS4 is a PS4 emulator";
    rpc.startTimestamp = startTimestamp;
    rpc.details = "Idle";

    status = RPCStatus::Idling;
    Discord_UpdatePresence(&rpc);
}

void RPC::setStatusPlaying(const std::string& game_name, const std::string& game_id) {
    DiscordRichPresence rpc{};

    rpc.details = "Playing";
    rpc.state = game_name.c_str();
    std::string largeImageUrl =
        "https://store.playstation.com/store/api/chihiro/00_09_000/titlecontainer/US/en/999/" +
        game_id + "_00/image";
    rpc.largeImageKey = largeImageUrl.c_str();
    rpc.largeImageText = game_name.c_str();
    rpc.startTimestamp = startTimestamp;

    status = RPCStatus::Playing;
    Discord_UpdatePresence(&rpc);
}

void RPC::setStatusD1() {
    DiscordRichPresence rpc{};

    d1State = TruncateUtf8(GetEnv("D1_DISCORD_STATE"), 127);
    rpc.details = "Destiny 1 Reimagined";
    if (!d1State.empty()) {
        rpc.state = d1State.c_str();
    }
    rpc.largeImageKey =
        "https://cdn.jsdelivr.net/gh/p3n1cillin/d1reimagined-source@main/branding/mark-512.png";
    rpc.largeImageText = "Destiny 1 Reimagined";
    rpc.startTimestamp = startTimestamp;

    LOG_INFO(Common, "D1 Discord presence set (D1_DISCORD=1, state line {})",
             d1State.empty() ? "none" : "set");
    status = RPCStatus::Playing;
    Discord_UpdatePresence(&rpc);
}

void RPC::shutdown() {
    if (rpcEnabled) {
        rpcEnabled = false;
        Discord_ClearPresence();
        Discord_Shutdown();
    }
}

bool RPC::getRPCEnabled() {
    return rpcEnabled;
}

} // namespace DiscordRPCHandler
