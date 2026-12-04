// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <nlohmann/json.hpp>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/logging/log.h"
#include "discord_rpc_handler.h"

namespace DiscordRPCHandler {

namespace {

constexpr const char* kDefaultAppId = "1564403399628423330";
constexpr std::uintmax_t kMaxStatusFileBytes = 64 * 1024;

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

std::string JsonString(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) {
        return {};
    }
    return TruncateUtf8(it->get<std::string>(), 127);
}

} // namespace

bool ParseD1StatusFile(std::string_view text, D1StatusFile& out) {
    const auto j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (!j.is_object()) {
        return false;
    }
    out = {};
    out.details = JsonString(j, "details");
    out.state = JsonString(j, "state");
    out.large_image = JsonString(j, "large_image");
    out.large_text = JsonString(j, "large_text");
    out.small_image = JsonString(j, "small_image");
    out.small_text = JsonString(j, "small_text");
    if (const auto it = j.find("start"); it != j.end() && it->is_number()) {
        const double v = it->get<double>();
        constexpr double kMaxStart = 4102444800.0; // 2100-01-01 in Unix seconds
        out.start =
            (std::isfinite(v) && v > 0 && v <= kMaxStart) ? static_cast<std::int64_t>(v) : 0;
    }
    return true;
}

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
                usingDefaultApp = (env_id == kDefaultAppId);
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

void RPC::applyD1Presence() {
    std::lock_guard lock(presenceMutex);
    DiscordRichPresence rpc{};
    const D1StatusFile& st = d1Status;

    rpc.details = !haveD1Status || st.details.empty() ? "Destiny 1 Reimagined" : st.details.c_str();
    if (haveD1Status && !st.state.empty()) {
        rpc.state = st.state.c_str();
    } else if (!d1State.empty()) {
        rpc.state = d1State.c_str();
    }
    // The asset key "logo" exists only in the project's own application.
    rpc.largeImageKey =
        usingDefaultApp
            ? "logo"
            : "https://cdn.jsdelivr.net/gh/p3n1cillin/d1reimagined-source@main/branding/"
              "mark-512.png";
    rpc.largeImageText = "Destiny 1 Reimagined";
    if (haveD1Status) {
        if (!st.large_image.empty()) {
            rpc.largeImageKey = st.large_image.c_str();
        }
        if (!st.large_text.empty()) {
            rpc.largeImageText = st.large_text.c_str();
        }
        if (!st.small_image.empty()) {
            rpc.smallImageKey = st.small_image.c_str();
        }
        if (!st.small_text.empty()) {
            rpc.smallImageText = st.small_text.c_str();
        }
    }
    rpc.startTimestamp =
        haveD1Status && st.start > 0 ? st.start : static_cast<std::int64_t>(startTimestamp);

    status = RPCStatus::Playing;
    Discord_UpdatePresence(&rpc);
}

void RPC::pollStatusFile() {
    namespace fs = std::filesystem;
    std::error_code ec;
    bool have_stat = false;
    fs::file_time_type last_mtime{};
    std::uintmax_t last_size = 0;
    auto last_log = std::chrono::steady_clock::time_point{};
    bool logged = false;
    const auto log_limited = [&](const char* what) {
        const auto now = std::chrono::steady_clock::now();
        if (!logged || now - last_log >= std::chrono::minutes(5)) {
            LOG_WARNING(Common, "D1_DISCORD_STATUS_FILE: {}", what);
            last_log = now;
            logged = true;
        }
    };

    std::unique_lock lock(stopMutex);
    while (!stopPoll) {
        lock.unlock();
        const fs::path path = fs::path(std::u8string(statusFilePath.begin(), statusFilePath.end()));
        const auto mtime = fs::last_write_time(path, ec);
        const auto size = ec ? 0 : fs::file_size(path, ec);
        if (ec) {
            log_limited("cannot read the file; keeping the last presence");
        } else if (!have_stat || mtime != last_mtime || size != last_size) {
            if (size > kMaxStatusFileBytes) {
                log_limited("file is larger than 64 KiB; keeping the last presence");
                lock.lock();
                stopCv.wait_for(lock, std::chrono::seconds(5), [this] { return stopPoll; });
                continue;
            }
            std::ifstream in(path, std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            D1StatusFile parsed;
            if (in && ParseD1StatusFile(ss.str(), parsed)) {
                have_stat = true;
                last_mtime = mtime;
                last_size = size;
                logged = false;
                {
                    std::lock_guard plock(presenceMutex);
                    d1Status = std::move(parsed);
                    haveD1Status = true;
                }
                applyD1Presence();
            } else {
                // Leave have_stat as is so a half-written file is read again next time.
                log_limited("not a JSON object; keeping the last presence");
            }
        }
        lock.lock();
        stopCv.wait_for(lock, std::chrono::seconds(5), [this] { return stopPoll; });
    }
}

void RPC::setStatusD1() {
    d1State = TruncateUtf8(GetEnv("D1_DISCORD_STATE"), 127);
    statusFilePath = GetEnv("D1_DISCORD_STATUS_FILE");

    LOG_INFO(Common, "D1 Discord presence set (D1_DISCORD=1, state line {}, status file {})",
             d1State.empty() ? "none" : "set", statusFilePath.empty() ? "none" : "set");
    applyD1Presence();

    if (!statusFilePath.empty() && !pollThread.joinable()) {
        stopPoll = false;
        pollThread = std::thread([this] { pollStatusFile(); });
    }
}

void RPC::stopPollThread() {
    if (pollThread.joinable()) {
        {
            std::lock_guard lock(stopMutex);
            stopPoll = true;
        }
        stopCv.notify_all();
        pollThread.join();
    }
}

RPC::~RPC() {
    stopPollThread();
}

void RPC::shutdown() {
    stopPollThread();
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
