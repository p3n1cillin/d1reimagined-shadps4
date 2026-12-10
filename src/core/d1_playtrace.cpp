// SPDX-FileCopyrightText: Copyright 2026 D1 Reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1: the play trace, format d1-playtrace v1 (d1/PLAYTRACE.md).
//   D1_PLAYTRACE=<path>     record pad 0, the D1 PC layer's actions, the mouse motion and the
//                           local player's position to <path>.
//   D1_PLAYTRACE_HZ=N       samples a second (default 30, clamped 5-60).
//   D1_PLAYTRACE_MAX_MB=N   size cap (default 200); at the cap the trace ends with `E stop cap`.
//   D1_PADREPLAY=<trace>    feed a trace's S lines into pad 0 and the D1 PC layer by time, open
//                           loop, in place of live input.
//   D1_PLAYTRACE_SELFTEST=1 write and re-parse 10 synthetic lines at the first pad read and log
//                           the result.
// The guest only formats a line into a buffer under a mutex; a writer thread does the I/O.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string_view>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

#include <fmt/format.h>

#include "common/d1_serials.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/scm_rev.h"
#include "core/d1_frame_rate.h"
#include "core/d1_native_mouse.h"
#include "core/d1_playtrace.h"
#include "core/d1_teleport.h"
#include "core/debug_state.h"

namespace Core::D1PlayTrace {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::int64_t GapMs = 500;
constexpr auto FlushEvery = std::chrono::milliseconds(500);
constexpr size_t NoteMaxBytes = 200;

std::mutex g_mutex; // guards g_buffer and the byte count
std::string g_buffer;
size_t g_bytes = 0;
size_t g_cap_bytes = 200ull << 20;
std::mutex g_io_mutex; // guards g_file
std::ofstream g_file;
std::thread g_writer;
std::condition_variable g_wake;
std::mutex g_wake_mutex;
std::atomic<bool> g_stop_writer{false};
std::atomic<bool> g_recording{false};
std::atomic<Clock::rep> g_start_ticks{0};
std::atomic<std::int64_t> g_last_sample_ms{-1};
std::int64_t g_interval_ms = 33;

std::mutex g_motion_mutex;
double g_md_x = 0.0;
double g_md_y = 0.0;
std::atomic<std::uint32_t> g_live_act{0};

std::vector<Sample> g_replay;
std::vector<InputEvent> g_replay_input;
std::thread g_replay_thread;
std::atomic<bool> g_stop_replay{false};
std::atomic<InputInjector> g_injector{nullptr};
std::atomic<float> g_cursor_x{0.0f};
std::atomic<float> g_cursor_y{0.0f};
std::atomic<bool> g_cursor_dirty{false};
int g_cursor_sent_x = -1;
int g_cursor_sent_y = -1;
std::atomic<bool> g_replay_active{false};
std::atomic<std::uint32_t> g_replay_act{0};
size_t g_replay_index = 0;
Clock::time_point g_replay_start;
bool g_replay_started = false;
std::int64_t g_replay_base_ms = 0;

std::atomic<std::int64_t> g_last_flip_us{0};
std::atomic<std::int64_t> g_max_flip_us{0};
std::atomic<std::uint64_t> g_flip_intervals{0};
std::mutex g_res_mutex;
std::string g_res;

std::int64_t SteadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch())
        .count();
}

std::int64_t NowMs() {
    const auto start = Clock::time_point(Clock::duration(g_start_ticks.load()));
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
}

const char* EnvText(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? v : nullptr;
}

std::string UtcNow() {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    const std::time_t secs = static_cast<std::time_t>(ms.count() / 1000);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &secs);
#else
    gmtime_r(&secs, &utc);
#endif
    char buf[40];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &utc);
    return fmt::format("{}.{:03}Z", buf, ms.count() % 1000);
}

/// Appends a record to the buffer. Caller holds g_mutex. At the cap the trace ends.
void AppendLocked(const std::string& line) {
    if (!g_recording.load()) {
        return;
    }
    if (g_bytes + line.size() > g_cap_bytes) {
        const std::string stop = fmt::format("E {} stop cap\n", NowMs());
        g_buffer += stop;
        g_bytes += stop.size();
        g_recording.store(false);
        return;
    }
    g_buffer += line;
    g_bytes += line.size();
}

void Event(const char* kind, const std::string& text = {}) {
    if (!g_recording.load()) {
        return;
    }
    std::string line = fmt::format("E {} {}", NowMs(), kind);
    if (!text.empty()) {
        line += ' ';
        line += text;
    }
    line += '\n';
    std::lock_guard lock{g_mutex};
    AppendLocked(line);
}

void WriteOut(std::string& pending) {
    if (pending.empty()) {
        return;
    }
    std::lock_guard lock{g_io_mutex};
    if (g_file.is_open()) {
        g_file.write(pending.data(), static_cast<std::streamsize>(pending.size()));
        g_file.flush();
    }
    pending.clear();
}

void FlushNow() {
    std::string pending;
    {
        std::lock_guard lock{g_mutex};
        pending.swap(g_buffer);
    }
    WriteOut(pending);
}

void WriterLoop() {
    bool was_paused = false;
    while (!g_stop_writer.load()) {
        {
            std::unique_lock lock{g_wake_mutex};
            g_wake.wait_for(lock, FlushEvery, [] { return g_stop_writer.load(); });
        }
        const bool paused = DebugState.IsGuestThreadsPaused();
        if (paused != was_paused) {
            was_paused = paused;
            if (!paused) {
                g_last_sample_ms.store(NowMs()); // a pause is not a gap
            }
            Event("pause", paused ? "on" : "off");
        }
        FlushNow();
    }
    FlushNow();
}

void StopClean() {
    static std::atomic_flag done = ATOMIC_FLAG_INIT;
    if (done.test_and_set() || g_start_ticks.load() == 0) {
        return;
    }
    Event("stop", "clean");
    g_recording.store(false);
    g_stop_writer.store(true);
    g_wake.notify_all();
    if (g_writer.joinable()) {
        g_writer.join();
    }
}

bool SelfTest() {
    std::string text;
    std::vector<Sample> made;
    for (int i = 0; i < 10; ++i) {
        Sample s;
        s.t = 33 * i;
        s.frame = 100 + 2ull * i;
        if (i != 0) {
            s.ft = 16.7f + 0.1f * static_cast<float>(i);
        }
        s.btn = i == 3 ? 0x4000u : static_cast<std::uint32_t>(i) * 0x101u;
        s.lx = static_cast<std::uint8_t>(128 + i);
        s.ly = static_cast<std::uint8_t>(128 - i);
        s.rx = static_cast<std::uint8_t>(i * 25);
        s.ry = 255;
        s.l2 = static_cast<std::uint8_t>(i);
        s.r2 = 0;
        s.act = static_cast<std::uint32_t>(i) & 7u;
        s.mdx = i % 2 == 0 ? i * 3 : -i * 3;
        s.mdy = -i;
        if (i % 3 != 0) {
            s.x = -1234.5f + static_cast<float>(i);
            s.y = 0.001f * static_cast<float>(i);
            s.z = 42.25f;
        }
        if (i % 3 == 1) {
            s.yaw = -3.1415f + 0.1f * static_cast<float>(i);
        }
        text += FormatSample(s);
        made.push_back(s);
    }
    size_t start = 0;
    size_t matched = 0;
    for (const Sample& want : made) {
        const size_t end = text.find('\n', start);
        Sample got;
        if (end == std::string::npos || !ParseSample(text.substr(start, end - start), got)) {
            break;
        }
        start = end + 1;
        const auto same = [](const std::optional<float>& a, const std::optional<float>& b,
                             float tolerance) {
            return a.has_value() == b.has_value() && (!a || std::fabs(*a - *b) <= tolerance);
        };
        if (got.t == want.t && got.frame == want.frame && same(got.ft, want.ft, 0.06f) &&
            got.btn == want.btn && got.lx == want.lx && got.ly == want.ly && got.rx == want.rx &&
            got.ry == want.ry && got.l2 == want.l2 && got.r2 == want.r2 && got.act == want.act &&
            got.mdx == want.mdx && got.mdy == want.mdy && same(got.x, want.x, 0.0006f) &&
            same(got.y, want.y, 0.0006f) && same(got.z, want.z, 0.0006f) &&
            same(got.yaw, want.yaw, 0.00006f)) {
            ++matched;
        }
    }
    Sample scratch;
    const bool rejects = !ParseSample("S 1 2 3", scratch) && !ParseSample("E 1 start", scratch);
    InputEvent in_a, in_b, in_c, in_d, parsed;
    in_a.kind = InputEvent::Kind::Key;
    in_a.down = true;
    in_a.key = "Left Shift";
    in_b.kind = InputEvent::Kind::MouseButton;
    in_b.button = 3;
    in_c.kind = InputEvent::Kind::Wheel;
    in_c.dy = -1.0f;
    in_d.kind = InputEvent::Kind::Cursor;
    in_d.x = 640.0f;
    in_d.y = 360.0f;
    int input_ok = 0;
    for (const InputEvent* e : {&in_a, &in_b, &in_c, &in_d}) {
        const std::string line = fmt::format("E 7 {}", FormatInputEvent(*e));
        input_ok += ParseInputEvent(line, parsed) && parsed.t == 7 && parsed.kind == e->kind &&
                    parsed.down == e->down && parsed.key == e->key && parsed.button == e->button &&
                    parsed.dy == e->dy && parsed.x == e->x && parsed.y == e->y;
    }
    const bool input_rejects =
        !ParseInputEvent("E 7 stop clean", parsed) && !ParseInputEvent("E 7 mbtn down 9", parsed);
    LOG_INFO(Lib_Pad,
             "D1 playtrace selftest: {}/10 lines round-tripped, malformed lines {}, {}/4 input "
             "events round-tripped, other events {}",
             matched, rejects ? "rejected" : "ACCEPTED", input_ok,
             input_rejects ? "rejected" : "ACCEPTED");
    return matched == made.size() && rejects && input_ok == 4 && input_rejects;
}

void LoadReplay(const char* path) {
    std::ifstream in(path);
    if (!in) {
        LOG_ERROR(Lib_Pad, "D1 playtrace: cannot open replay '{}'", path);
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        Sample s;
        InputEvent input;
        if (line.rfind("E ", 0) == 0 && ParseInputEvent(line, input)) {
            g_replay_input.push_back(std::move(input));
        } else if (line.rfind("S ", 0) == 0 && ParseSample(line, s)) {
            g_replay.push_back(s);
        }
    }
    LOG_INFO(Lib_Pad, "D1 playtrace: replay '{}' has {} samples and {} input events", path,
             g_replay.size(), g_replay_input.size());
}

void StartRecording(const char* path) {
    g_cap_bytes = 200ull << 20;
    if (const char* mb = EnvText("D1_PLAYTRACE_MAX_MB")) {
        const long long v = std::atoll(mb);
        if (v > 0 && v < (1ll << 20)) {
            g_cap_bytes = static_cast<size_t>(v) << 20;
        }
    }
    int hz = 30;
    if (const char* h = EnvText("D1_PLAYTRACE_HZ")) {
        hz = std::clamp(std::atoi(h), 5, 60);
    }
    g_interval_ms = 1000 / hz;
    g_file.open(path, std::ios::binary | std::ios::trunc);
    if (!g_file) {
        LOG_ERROR(Lib_Pad, "D1 playtrace: cannot open '{}' for writing", path);
        return;
    }
    g_start_ticks.store(Clock::now().time_since_epoch().count());
    std::string rev = Common::g_scm_rev;
    rev = rev.empty() ? "unknown" : rev.substr(0, 8);
    // "build" names the one game build this recorder supports (the one IsSupportedD1Build checks);
    // it is not read from the running game, which may not be loaded yet here. Positions are only
    // read on it.
    g_buffer = fmt::format("# d1-playtrace 1\n# start_utc {}\n# build 56578.17.04.12.1251\n"
                           "# emulator {}\n# rate_hz {}\n"
                           "H t frame ft btn lx ly rx ry l2 r2 act mdx mdy x y z yaw\n",
                           UtcNow(), rev, hz);
    g_bytes = g_buffer.size();
    g_recording.store(true);
    Event("start");
    {
        std::lock_guard lock{g_res_mutex};
        if (!g_res.empty()) {
            Event("res", g_res);
        }
    }
    g_writer = std::thread(WriterLoop);
    std::atexit(StopClean);
    std::at_quick_exit(StopClean);
    LOG_INFO(Lib_Pad, "D1 playtrace: recording to '{}' at {} Hz, cap {} MB", path, hz,
             g_cap_bytes >> 20);
}

void Start() {
    if (EnvOn("D1_PLAYTRACE_SELFTEST")) {
        SelfTest();
    }
    if (const char* replay = EnvText("D1_PADREPLAY")) {
        LoadReplay(replay);
        g_replay_active.store(!g_replay.empty());
    }
    if (const char* path = EnvText("D1_PLAYTRACE")) {
        StartRecording(path);
    }
}

/// Sends the replay's key, button, wheel and cursor events at their time (own thread; SDL_PushEvent
/// and the main-thread cursor warp behind the injector are safe from here).
void ReplayInputLoop() {
    size_t next = 0;
    while (!g_stop_replay.load() && g_replay_active.load() && next < g_replay_input.size()) {
        const std::int64_t elapsed =
            g_replay_base_ms +
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_replay_start)
                .count();
        const InputInjector inject = g_injector.load();
        while (next < g_replay_input.size() && g_replay_input[next].t <= elapsed) {
            if (inject != nullptr) {
                inject(g_replay_input[next]);
            }
            ++next;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void StopReplayInput() {
    g_stop_replay.store(true);
    if (g_replay_thread.joinable()) {
        g_replay_thread.join();
    }
}

/// Advances the replay to now and fills the frame from the current line; ends it after the last.
void StepReplay(PadFrame& frame, bool intercepted) {
    const auto now = Clock::now();
    if (!g_replay_started) {
        g_replay_started = true;
        g_replay_start = now;
        g_replay_base_ms = g_replay.front().t;
        g_replay_index = 0;
        D1NativeMouse::AddReplayMotion(static_cast<float>(g_replay.front().mdx),
                                       static_cast<float>(g_replay.front().mdy));
        NoteMouseMotion(static_cast<float>(g_replay.front().mdx),
                        static_cast<float>(g_replay.front().mdy));
        Event("note", "replay start");
        if (!g_replay_input.empty()) {
            g_replay_thread = std::thread(ReplayInputLoop);
            std::atexit(StopReplayInput);
        }
    }
    const std::int64_t elapsed =
        g_replay_base_ms +
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_replay_start).count();
    while (g_replay_index + 1 < g_replay.size() && g_replay[g_replay_index + 1].t <= elapsed) {
        ++g_replay_index;
        const Sample& passed = g_replay[g_replay_index];
        D1NativeMouse::AddReplayMotion(static_cast<float>(passed.mdx),
                                       static_cast<float>(passed.mdy));
        NoteMouseMotion(static_cast<float>(passed.mdx), static_cast<float>(passed.mdy));
    }
    const Sample& line = g_replay[g_replay_index];
    if (g_replay_index + 1 == g_replay.size() && elapsed > line.t + 100) {
        g_replay_active.store(false);
        g_replay_act.store(0);
        Event("note", "replay end");
        LOG_INFO(Lib_Pad, "D1 playtrace: replay ended");
        return;
    }
    g_replay_act.store(line.act);
    if (!intercepted) {
        frame = {line.btn, line.lx, line.ly, line.rx, line.ry, line.l2, line.r2};
    }
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        const bool any =
            EnvText("D1_PLAYTRACE") || EnvText("D1_PADREPLAY") || EnvOn("D1_PLAYTRACE_SELFTEST");
        if (any) {
            Start();
        }
        return any;
    }();
    return on;
}

bool ReplayActive() {
    return g_replay_active.load(std::memory_order_relaxed);
}

std::uint32_t ReplayAct() {
    return g_replay_act.load(std::memory_order_relaxed);
}

void NoteAct(std::uint32_t act) {
    g_live_act.store(act, std::memory_order_relaxed);
}

void NoteMouseMotion(float dx, float dy) {
    if (!g_recording.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock{g_motion_mutex};
    g_md_x += dx;
    g_md_y += dy;
}

void OnPadRead(PadFrame& frame, bool intercepted) {
    if (ReplayActive()) {
        StepReplay(frame, intercepted);
    }
    if (!g_recording.load(std::memory_order_relaxed)) {
        return;
    }
    const std::int64_t now = NowMs();
    const std::int64_t last = g_last_sample_ms.load();
    if (last >= 0 && now - last < g_interval_ms) {
        return;
    }
    if (last >= 0 && now - last > GapMs) {
        Event("gap", std::to_string(now - last));
    }
    g_last_sample_ms.store(now);
    if (g_cursor_dirty.exchange(false)) {
        const int x = static_cast<int>(std::lround(g_cursor_x.load()));
        const int y = static_cast<int>(std::lround(g_cursor_y.load()));
        if (x != g_cursor_sent_x || y != g_cursor_sent_y) {
            g_cursor_sent_x = x;
            g_cursor_sent_y = y;
            Event("cursor", fmt::format("{} {}", x, y));
        }
    }

    Sample s;
    s.t = now;
    s.frame = D1FrameRate::FlipCount();
    if (g_flip_intervals.load(std::memory_order_relaxed) > 0) {
        const std::int64_t longest =
            std::max(g_max_flip_us.exchange(0), SteadyUs() - g_last_flip_us.load());
        s.ft = static_cast<float>(longest) / 1000.0f;
    }
    s.btn = frame.buttons;
    s.lx = frame.lx;
    s.ly = frame.ly;
    s.rx = frame.rx;
    s.ry = frame.ry;
    s.l2 = frame.l2;
    s.r2 = frame.r2;
    s.act = ReplayActive() ? ReplayAct() : g_live_act.load(std::memory_order_relaxed);
    {
        std::lock_guard lock{g_motion_mutex};
        s.mdx = static_cast<std::int32_t>(std::llround(g_md_x));
        s.mdy = static_cast<std::int32_t>(std::llround(g_md_y));
        g_md_x -= s.mdx;
        g_md_y -= s.mdy;
    }
    if (IsSupportedD1Build()) {
        float pos[3];
        float yaw;
        if (D1Teleport::ReadPlayer(pos, &yaw)) {
            s.x = pos[0];
            s.y = pos[1];
            s.z = pos[2];
        }
        if (std::isfinite(yaw)) {
            s.yaw = yaw;
        }
    }
    const std::string line = FormatSample(s);
    std::lock_guard lock{g_mutex};
    AppendLocked(line);
}

void NoteKey(const char* name, bool down) {
    if (name == nullptr || *name == '\0') {
        return;
    }
    InputEvent e;
    e.kind = InputEvent::Kind::Key;
    e.down = down;
    e.key = name;
    Event("key", FormatInputEvent(e).substr(4));
}

void NoteMouseButton(int button, bool down) {
    InputEvent e;
    e.kind = InputEvent::Kind::MouseButton;
    e.down = down;
    e.button = button;
    Event("mbtn", FormatInputEvent(e).substr(5));
}

void NoteWheel(float dy) {
    InputEvent e;
    e.kind = InputEvent::Kind::Wheel;
    e.dy = dy;
    Event("wheel", FormatInputEvent(e).substr(6));
}

void NoteCursor(float x, float y) {
    if (!g_recording.load(std::memory_order_relaxed)) {
        return;
    }
    g_cursor_x.store(x, std::memory_order_relaxed);
    g_cursor_y.store(y, std::memory_order_relaxed);
    g_cursor_dirty.store(true, std::memory_order_relaxed);
}

void SetInputInjector(InputInjector injector) {
    g_injector.store(injector);
}

void NoteFocus(bool focused) {
    Event("focus", focused ? "on" : "off");
}

void NoteMouseLock(bool locked) {
    Event("mouse_lock", locked ? "on" : "off");
}

void NoteTeleport(float x, float y, float z) {
    Event("teleport", fmt::format("{:.3f} {:.3f} {:.3f}", x, y, z));
}

void NoteFlip() {
    const std::int64_t now = SteadyUs();
    const std::int64_t last = g_last_flip_us.exchange(now);
    if (last == 0) {
        return;
    }
    g_flip_intervals.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t dt = now - last;
    std::int64_t seen = g_max_flip_us.load(std::memory_order_relaxed);
    while (dt > seen && !g_max_flip_us.compare_exchange_weak(seen, dt)) {
    }
}

void NoteDebugLine(std::string_view line) {
    if (!g_recording.load(std::memory_order_relaxed)) {
        return;
    }
    static constexpr std::string_view Marker = "Entering state '";
    const size_t at = line.find(Marker);
    if (at == std::string_view::npos) {
        return;
    }
    line.remove_prefix(at + Marker.size());
    std::string name{line.substr(0, line.find('\'')).substr(0, NoteMaxBytes)};
    for (char& c : name) {
        c = c == ' ' || static_cast<unsigned char>(c) < 0x20 ? '_' : c;
    }
    if (!name.empty()) {
        Event("state", name);
    }
}

void NoteShaderCompile(std::int64_t ms, std::uint64_t hash) {
    if (ms > 50) {
        Event("shader", fmt::format("{} {:x}", ms, hash));
    }
}

void NoteResolution(int width, int height, const char* mode) {
    const std::string text = fmt::format("{}x{} {}", width, height, mode);
    {
        std::lock_guard lock{g_res_mutex};
        if (g_res == text) {
            return;
        }
        g_res = text;
    }
    Event("res", text);
}

void NoteCrash(std::uint32_t code, const void* address) noexcept {
    try {
        if (!g_recording.load()) {
            return;
        }
        std::unique_lock lock{g_mutex, std::try_to_lock};
        if (!lock.owns_lock()) {
            return;
        }
        std::string where = fmt::format("?+{:#x}", reinterpret_cast<std::uintptr_t>(address));
        const auto eboot = static_cast<std::uintptr_t>(MemoryPatcher::g_eboot_address);
        const auto at = reinterpret_cast<std::uintptr_t>(address);
#ifdef _WIN32
        HMODULE module{};
        char name[MAX_PATH]{};
        if (address != nullptr &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(address), &module) &&
            GetModuleFileNameA(module, name, MAX_PATH) != 0) {
            const char* slash = std::strrchr(name, '\\');
            where = fmt::format("{}+{:#x}", slash ? slash + 1 : name,
                                at - reinterpret_cast<std::uintptr_t>(module));
        } else
#endif
            if (eboot != 0 && at >= eboot && at - eboot < 0x8000000) {
            where = fmt::format("eboot+{:#x}", at - eboot);
        }
        const std::int64_t t = NowMs();
        g_buffer += fmt::format("E {} crash {:x} {}\nE {} stop crash\n", t, code, where, t);
        g_recording.store(false);
        std::string pending;
        pending.swap(g_buffer);
        lock.unlock();
        std::unique_lock io{g_io_mutex, std::try_to_lock};
        if (io.owns_lock() && g_file.is_open()) {
            g_file.write(pending.data(), static_cast<std::streamsize>(pending.size()));
            g_file.flush();
        }
    } catch (...) {
    }
}

} // namespace Core::D1PlayTrace
