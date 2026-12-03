// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <discord_rpc.h>

namespace DiscordRPCHandler {

enum class RPCStatus {
    Idling,
    Playing,
};

// D1_DISCORD=1 turns the Destiny 1 Reimagined presence on, even with enableDiscordRPC off.
bool IsD1Enabled();

class RPC {
    std::uint64_t startTimestamp;
    bool rpcEnabled = false;
    RPCStatus status;
    std::string d1State;

public:
    void init();
    void setStatusIdling();
    void setStatusPlaying(const std::string& game_name, const std::string& game_id);
    void setStatusD1();
    void shutdown();
    bool getRPCEnabled();
};

} // namespace DiscordRPCHandler
