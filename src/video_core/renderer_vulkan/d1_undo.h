// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// D1_PIPELINE_AHEAD: the GPU command decoder writes CE RAM dumps to guest memory when it decodes
// them, so that the pipeline lookups it runs for the draws after them read the descriptor tables
// those draws will see. The execution thread is still drawing earlier draws, and what it (and
// the recording and upload threads) copies straight from guest memory for them must not show the
// newer bytes: each write keeps the bytes it replaced here, numbered in decode order, and a read
// for a draw decoded after write N puts back the old bytes of every write after N, newest first.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>
#include "common/types.h"

namespace Vulkan::D1Undo {

struct Record {
    u64 seq;
    VAddr addr;
    std::vector<u8> old;
};

class Log {
public:
    /// Decoder: the number of writes made so far (a draw decoded now sees writes <= this).
    u64 WriteSeq() const {
        return write_seq;
    }

    /// Decoder: about to write `size` bytes at `addr`; keeps their current contents.
    void Append(VAddr addr, std::size_t size) {
        Record r{++write_seq, addr, std::vector<u8>(size)};
        std::memcpy(r.old.data(), reinterpret_cast<const void*>(addr), size);
        const u64 done = std::min(exec_seq.load(std::memory_order_acquire),
                                  rec_seq.load(std::memory_order_acquire));
        std::scoped_lock lock{mutex};
        while (!records.empty() && records.front().seq <= done) {
            const auto& old = records.front();
            ForPages(old.addr, old.old.size(),
                     [this](std::size_t i) { pages[i].fetch_sub(1, std::memory_order_relaxed); });
            records.pop_front();
        }
        ForPages(r.addr, r.old.size(),
                 [this](std::size_t i) { pages[i].fetch_add(1, std::memory_order_relaxed); });
        records.push_back(std::move(r));
        newest.store(write_seq, std::memory_order_release);
    }

    /// Any thread: `dst` holds a copy of guest memory [addr, addr + size) taken just now; puts
    /// back what writes after `seq` replaced.
    void Patch(VAddr addr, void* dst, std::size_t size, u64 seq) {
        if (newest.load(std::memory_order_acquire) <= seq) {
            return; // nothing newer than the reader
        }
        // Fast path, no lock: none of the read's pages holds a live record (pages hash into a
        // table of counters; a collision only costs the slow path).
        if (size <= 64 * PageSize) {
            bool any = false;
            ForPages(addr, size,
                     [&](std::size_t i) { any |= pages[i].load(std::memory_order_acquire) != 0; });
            if (!any) {
                return;
            }
        }
        std::scoped_lock lock{mutex};
        for (auto it = records.rbegin(); it != records.rend() && it->seq > seq; ++it) {
            const VAddr lo = std::max<VAddr>(addr, it->addr);
            const VAddr hi = std::min<VAddr>(addr + size, it->addr + it->old.size());
            if (lo < hi) {
                std::memcpy(static_cast<u8*>(dst) + (lo - addr), it->old.data() + (lo - it->addr),
                            hi - lo);
            }
        }
    }

    /// Execution thread: the draw it runs was decoded after write `seq`.
    void SetExecSeq(u64 seq) {
        exec_seq.store(seq, std::memory_order_release);
    }
    u64 ExecSeq() const {
        return exec_seq.load(std::memory_order_acquire);
    }
    /// The recording thread has run everything queued so far (after a sync).
    void RecorderCaughtUp() {
        rec_seq.store(exec_seq.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    static constexpr std::size_t PageSize = 4096;
    static constexpr std::size_t NumPageSlots = 1 << 16;

    template <typename F>
    static void ForPages(VAddr addr, std::size_t size, F&& f) {
        if (size == 0) {
            return;
        }
        for (VAddr p = addr / PageSize; p <= (addr + size - 1) / PageSize; ++p) {
            f(static_cast<std::size_t>(p % NumPageSlots));
        }
    }

    std::array<std::atomic<u32>, NumPageSlots> pages{};
    u64 write_seq = 0; ///< decoder only
    std::atomic<u64> newest{0};
    std::atomic<u64> exec_seq{0};
    std::atomic<u64> rec_seq{0};
    std::mutex mutex;
    std::deque<Record> records;
};

inline Log& Instance() {
    static Log log;
    return log;
}

/// D1_PIPELINE_AHEAD=1 (with D1_GPU_SPLIT=1).
inline bool Enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("D1_PIPELINE_AHEAD");
        const char* s = std::getenv("D1_GPU_SPLIT");
        return v && v[0] == '1' && s && s[0] == '1';
    }();
    return enabled;
}

} // namespace Vulkan::D1Undo
