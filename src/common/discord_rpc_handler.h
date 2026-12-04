// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <discord_rpc.h>

namespace DiscordRPCHandler {

enum class RPCStatus {
    Idling,
    Playing,
};

// D1_DISCORD=1 turns the Destiny 1 Reimagined presence on, even with enableDiscordRPC off.
bool IsD1Enabled();

// What D1_DISCORD_STATUS_FILE can set. Every field is optional; an empty string or 0 means unset.
struct D1StatusFile {
    std::string details;
    std::string state;
    std::string large_image;
    std::string large_text;
    std::string small_image;
    std::string small_text;
    std::int64_t start = 0;
};

// Parses the status file's JSON object. Returns false if it is not a JSON object. Strings are
// clamped to 127 bytes; fields of the wrong type are ignored.
bool ParseD1StatusFile(std::string_view text, D1StatusFile& out);

class RPC {
    std::uint64_t startTimestamp;
    bool rpcEnabled = false;
    RPCStatus status;
    std::string d1State;
    bool usingDefaultApp = true;

    std::string statusFilePath;
    D1StatusFile d1Status;
    bool haveD1Status = false;
    std::mutex presenceMutex;
    std::thread pollThread;
    std::mutex stopMutex;
    std::condition_variable stopCv;
    bool stopPoll = false;

    void applyD1Presence();
    void pollStatusFile();
    void stopPollThread();

public:
    ~RPC();
    void init();
    void setStatusIdling();
    void setStatusPlaying(const std::string& game_name, const std::string& game_id);
    void setStatusD1();
    void shutdown();
    bool getRPCEnabled();
};

} // namespace DiscordRPCHandler
