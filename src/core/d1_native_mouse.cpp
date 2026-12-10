// SPDX-FileCopyrightText: Copyright 2026 d1reimagined contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// D1 (CUSA00219, executable 56578): the engine's own keyboard/mouse layer, fed from the host.
// The menu cursor update at 0x985D00 (01.29 0x984060; the span `mov ebx,[r15+0x210]`, followed by
// the elapsed-ms subtract and the call to the mouse getter 0xAD670) runs once a frame while a
// cursor exists, with the UI root in r15 and the cursor position as floats at +0x350/+0x354.
//   D1_MOUSE_PROBE=1   log the UI root and cursor position at the first hits; change nothing.
//   D1_MOUSE_CURSOR=1  move the cursor by the host mouse's movement since the last frame, while the
//                      game window has focus (Windows, Linux, macOS; D1_MOUSE_SENS scales it,
//                      default 1: the engine adds mouse counts to the cursor unscaled).
//   D1_MOUSE_LOOK=1    also mouse look in gameplay (implies the cursor): at the look site 0x91C7DC
//                      (01.29 0x91AB3C, span `mov [rbp-0x320],rbx`), when r13 is player 0's input
//                      record (base+0x273EFE0), the mouse movement is added to the record's look
//                      rates
//                      (+0x2CC yaw, +0x2D4 pitch) scaled by the frame's dt at [rbp-0x2DC]. This is
//                      the 01.29 implementation's fallback route. The movement is the raw input
//                      (SDL relative mode, Windows raw input: no pointer acceleration, no cursor
//                      re-centring), switched on while no menu cursor is up and the game window
//                      has focus, so the turn per count is the same at every frame rate.
//                      D1_MOUSE_RAW=0 keeps the earlier route that re-centres the system cursor.
//   D1_MOUSE_LOOK_SENS  look sensitivity (default D1_MOUSE_SENS, else 1).
//   D1_MOUSE_ADS_SENS   multiplies it while aim (L2, control 0) is held (default 1).
//   D1_MOUSE_INVERT_Y=1 inverts the mouse's pitch (the game's own invert setting acts on the
//                      stick only).
//                      No reticle friction or slowdown is added to the mouse, as on Destiny 2's PC
//                      mouse; the weapons' own bullet magnetism is the game's and applies as on
//                      the console. For the console's full stick aim assist, aim with a pad.
//   D1_MOUSE_BUTTONS=1 mouse buttons merged into player 0's controls after pad selection (0x9284EF,
//                      01.29 0x92684F): in menus LMB = cross, RMB = circle; in gameplay LMB = R2
//                      (fire), RMB = L2 (aim), middle = R3 (melee), Mouse4 = square, Mouse5 =
//                      circle.
//   D1_KBM=1           the engine's own PC keyboard layer: at the KBM builder entry 0x926965 (01.29
//                      0x924CC5, right after 0xAD120 clears the blocks) the 104 keys are written,
//                      in the engine's order, to the key table that follows the mouse state at
//                      0x1AD4860, and the mouse-enable byte 0x1AD40D3 is set, so the engine reads
//                      the keyboard with its own bindings. Mouse counts stay zero (look goes
//                      through D1_MOUSE_LOOK).
//   D1_KBM_MAP=R=E,1=R  rebinds the layer: each HOST=ENGINE pair makes the host key press that
//   engine
//                      key instead of its own (names as in EngineKeyNames, any case). The engine's
//                      keys are a developer layout (builder 0x926910): Space = cross, Q = circle, E
//                      = square (reload / interact), R = triangle (weapon), T / G = d-pad up /
//                      down, End = L2, Ins = R2, PgDn / PgUp = controls 6 / 7, Z = 8, B = R3, WASD
//                      move, arrows look.
//   D1_PC_LAYOUT=1     the PC layout (input/d1_pc_layout.h, d1/PC-CONTROLS.md): the keyboard
//                      through the pad config, plus the cursor, buttons and raw look above, and
//                      Esc: circle (back) while a menu cursor is up, else Options (the character
//                      screen).

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>

#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/d1_mouse_look.h"
#include "core/d1_native_mouse.h"
#include "core/d1_playtrace.h"
#include "core/d1_video.h"
#include "input/d1_pc_layout.h"

namespace Core::D1NativeMouse {

namespace {

constexpr u64 CursorSite = 0x985D00;
constexpr std::array<u8, 7> CursorSpan = {0x41, 0x8B, 0x9F, 0x10, 0x02, 0x00, 0x00};
std::atomic<int> g_probe_hits{0};
[[maybe_unused]] float g_sensitivity = 1.0f;
[[maybe_unused]] bool g_absolute = false;  // D1 (Platinum Banner): D1_MOUSE_CURSOR_ABS
[[maybe_unused]] bool g_recentre = false;  // D1: D1_MOUSE_CURSOR_RECENTRE
[[maybe_unused]] bool g_aim_latch = false; // D1: D1_MOUSE_AIM_LATCH
[[maybe_unused]] float g_space_w = 0.0f;
[[maybe_unused]] float g_space_h = 0.0f;
[[maybe_unused]] bool g_raw = true;
[[maybe_unused]] bool g_menu_esc = false;
// D1: atomics, since the F10 panel (D1Video) changes them while the game thread reads them.
std::atomic<float> g_look_sensitivity{1.0f};
std::atomic<float> g_ads_sensitivity{1.0f};
std::atomic<bool> g_invert_y{false};

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && *v != '0';
}

void PS4_SYSV_ABI ProbeCursor(D1DetourRegisters* regs, u64 site) {
    const int n = g_probe_hits.fetch_add(1);
    if (n >= 3) {
        return;
    }
    float xy[2]{};
    std::memcpy(xy, reinterpret_cast<const void*>(regs->r15 + 0x350), sizeof(xy));
    LOG_INFO(Input, "D1 mouse probe: cursor site {:#x} hit {}: UI root {:#x}, cursor ({}, {})",
             site, n + 1, regs->r15, xy[0], xy[1]);
}

// D1: Windows reads the host mouse and keyboard directly (GetCursorPos, GetAsyncKeyState).
// Elsewhere (Linux X11/Wayland, macOS) the main thread's event loop feeds the state below through
// OnHostEvent, since SDL's own state getters belong to the event thread and Wayland does not allow
// warping the pointer: look and the re-centring menu cursor use SDL's relative mouse mode.
constexpr u64 LookSite = 0x91C7DC;
constexpr std::array<u8, 7> LookSpan = {0x48, 0x89, 0x9D, 0xE0, 0xFC, 0xFF, 0xFF};
constexpr u64 PlayerZeroInputRecord = 0x273EFE0; // per-player array 0x273ED40 + 0x2A0
constexpr u64 DeltaTimeRbpOffset = 0x2DC;
constexpr u64 LookYawRate = 0x2CC;
constexpr u64 LookPitchRate = 0x2D4;
#ifdef _WIN32
constexpr float MaxCountsPerFrame = 400.0f; // the re-centring route only
#endif
std::atomic<u64> g_cursor_tick{0};
MotionAccumulator g_motion;
std::atomic<int> g_relative{-1}; // the relative mode last asked for: -1 never, 0 off, 1 on

#ifdef _WIN32
u64 NowMs() {
    return GetTickCount64();
}

bool HostButtonDown(size_t i) {
    static constexpr std::array<int, 5> vk{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1,
                                           VK_XBUTTON2};
    return (GetAsyncKeyState(vk[i]) & 0x8000) != 0;
}

bool HostKeyDown(u16 vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}
#else
u64 NowMs() {
    return SDL_GetTicks();
}
// Host state fed by OnHostEvent on the main thread, read by the game thread.
std::atomic<bool> g_focus{false};
std::atomic<u32> g_buttons{0}; // bit i: LMB, RMB, MMB, X1, X2 (our order)
std::array<std::atomic<u8>, SDL_SCANCODE_COUNT> g_keys{}; // 1 while the scancode is down
std::atomic<float> g_ptr_x{0.0f};                         // window coordinates of the pointer
std::atomic<float> g_ptr_y{0.0f};
std::atomic<float> g_win_w{0.0f};
std::atomic<float> g_win_h{0.0f};
std::atomic<bool> g_ptr_moved{false};
std::atomic<bool> g_look_installed{false}; // MouseLookRaw owns relative mode when it is
MotionAccumulator g_cursor_motion; // pointer travel while not in relative mode (the menu cursor)

bool HostButtonDown(size_t i) {
    return (g_buttons.load(std::memory_order_relaxed) >> i & 1u) != 0;
}

bool HostKeyDown(u16 scancode) {
    if (scancode >= g_keys.size()) {
        return false;
    }
    if (g_keys[scancode].load(std::memory_order_relaxed) != 0) {
        return true;
    }
    // The numpad's Enter presses Enter, as the Windows virtual key does.
    return scancode == SDL_SCANCODE_RETURN &&
           g_keys[SDL_SCANCODE_KP_ENTER].load(std::memory_order_relaxed) != 0;
}
#endif

constexpr u64 ActionsSite = 0x9284EF;
constexpr std::array<u8, 5> ActionsSpan = {0xE8, 0x4C, 0x4C, 0x78, 0xFF}; // call 0xAD140
constexpr size_t ActionStride = 20;                                       // 21 controls

struct Key {
    u16 held_ms{};
    u8 frames{};
};

constexpr u64 KbmSite = 0x926965;
constexpr std::array<u8, 7> KbmSpan = {0x48, 0x8D, 0x05, 0xD4,
                                       0x83, 0xE1, 0x01}; // lea rax,[0x273ED40]
constexpr u64 MouseState =
    0x1AD4860; // 24-byte mouse block, then 104 x {u16 held_ms, u8 frames, u8 flags}
constexpr u64 MouseEnableByte = 0x1AD40D3;
// The engine's key order (Xbox 56578's table; 01.29's queries agree: WASD = 0x20/0x2D/0x2E/0x2F,
// arrows 0x4D..0x50, space 0x48), as Windows virtual keys (SDL scancodes elsewhere).
#ifndef _WIN32
#define K(name) static_cast<u16>(SDL_SCANCODE_##name)
constexpr std::array<u16, 104> EngineKeys = {K(ESCAPE),
                                             K(F1),
                                             K(F2),
                                             K(F3),
                                             K(F4),
                                             K(F5),
                                             K(F6),
                                             K(F7),
                                             K(F8),
                                             K(F9),
                                             K(F10),
                                             K(F11),
                                             K(F12),
                                             K(F13),
                                             K(SCROLLLOCK),
                                             K(F15),
                                             K(GRAVE),
                                             K(1),
                                             K(2),
                                             K(3),
                                             K(4),
                                             K(5),
                                             K(6),
                                             K(7),
                                             K(8),
                                             K(9),
                                             K(0),
                                             K(MINUS),
                                             K(EQUALS),
                                             K(BACKSPACE),
                                             K(TAB),
                                             K(Q),
                                             K(W),
                                             K(E),
                                             K(R),
                                             K(T),
                                             K(Y),
                                             K(U),
                                             K(I),
                                             K(O),
                                             K(P),
                                             K(LEFTBRACKET),
                                             K(RIGHTBRACKET),
                                             K(BACKSLASH),
                                             K(CAPSLOCK),
                                             K(A),
                                             K(S),
                                             K(D),
                                             K(F),
                                             K(G),
                                             K(H),
                                             K(J),
                                             K(K),
                                             K(L),
                                             K(SEMICOLON),
                                             K(APOSTROPHE),
                                             K(RETURN),
                                             K(LSHIFT),
                                             K(Z),
                                             K(X),
                                             K(C),
                                             K(V),
                                             K(B),
                                             K(N),
                                             K(M),
                                             K(COMMA),
                                             K(PERIOD),
                                             K(SLASH),
                                             K(RSHIFT),
                                             K(LCTRL),
                                             K(LGUI),
                                             K(LALT),
                                             K(SPACE),
                                             K(RALT),
                                             K(RGUI),
                                             K(APPLICATION),
                                             K(RCTRL),
                                             K(UP),
                                             K(DOWN),
                                             K(LEFT),
                                             K(RIGHT),
                                             K(INSERT),
                                             K(HOME),
                                             K(PAGEUP),
                                             K(DELETE),
                                             K(END),
                                             K(PAGEDOWN),
                                             K(NUMLOCKCLEAR),
                                             K(KP_DIVIDE),
                                             K(KP_MULTIPLY),
                                             K(KP_0),
                                             K(KP_1),
                                             K(KP_2),
                                             K(KP_3),
                                             K(KP_4),
                                             K(KP_5),
                                             K(KP_6),
                                             K(KP_7),
                                             K(KP_8),
                                             K(KP_9),
                                             K(KP_MINUS),
                                             K(KP_PLUS),
                                             K(RETURN),
                                             K(KP_PERIOD)};
#undef K
#else
constexpr std::array<u16, 104> EngineKeys = {
    VK_ESCAPE,   VK_F1,      VK_F2,        VK_F3,         VK_F4,      VK_F5,       VK_F6,
    VK_F7,       VK_F8,      VK_F9,        VK_F10,        VK_F11,     VK_F12,      VK_F13,
    VK_SCROLL,   VK_F15,     VK_OEM_3,     '1',           '2',        '3',         '4',
    '5',         '6',        '7',          '8',           '9',        '0',         VK_OEM_MINUS,
    VK_OEM_PLUS, VK_BACK,    VK_TAB,       'Q',           'W',        'E',         'R',
    'T',         'Y',        'U',          'I',           'O',        'P',         VK_OEM_4,
    VK_OEM_6,    VK_OEM_5,   VK_CAPITAL,   'A',           'S',        'D',         'F',
    'G',         'H',        'J',          'K',           'L',        VK_OEM_1,    VK_OEM_7,
    VK_RETURN,   VK_LSHIFT,  'Z',          'X',           'C',        'V',         'B',
    'N',         'M',        VK_OEM_COMMA, VK_OEM_PERIOD, VK_OEM_2,   VK_RSHIFT,   VK_LCONTROL,
    VK_LWIN,     VK_LMENU,   VK_SPACE,     VK_RMENU,      VK_RWIN,    VK_APPS,     VK_RCONTROL,
    VK_UP,       VK_DOWN,    VK_LEFT,      VK_RIGHT,      VK_INSERT,  VK_HOME,     VK_PRIOR,
    VK_DELETE,   VK_END,     VK_NEXT,      VK_NUMLOCK,    VK_DIVIDE,  VK_MULTIPLY, VK_NUMPAD0,
    VK_NUMPAD1,  VK_NUMPAD2, VK_NUMPAD3,   VK_NUMPAD4,    VK_NUMPAD5, VK_NUMPAD6,  VK_NUMPAD7,
    VK_NUMPAD8,  VK_NUMPAD9, VK_SUBTRACT,  VK_ADD,        VK_RETURN,  VK_DECIMAL};
#endif
constexpr std::array<const char*, 104> EngineKeyNames = {
    "Esc",  "F1",    "F2",     "F3",       "F4",   "F5",   "F6",    "F7",   "F8",   "F9",   "F10",
    "F11",  "F12",   "F13",    "ScrLk",    "F15",  "`",    "1",     "2",    "3",    "4",    "5",
    "6",    "7",     "8",      "9",        "0",    "-",    "=",     "Back", "Tab",  "Q",    "W",
    "E",    "R",     "T",      "Y",        "U",    "I",    "O",     "P",    "[",    "]",    "\\",
    "Caps", "A",     "S",      "D",        "F",    "G",    "H",     "J",    "K",    "L",    ";",
    "'",    "Enter", "LShift", "Z",        "X",    "C",    "V",     "B",    "N",    "M",    ",",
    ".",    "/",     "RShift", "LCtrl",    "LWin", "LAlt", "Space", "RAlt", "RWin", "Apps", "RCtrl",
    "Up",   "Down",  "Left",   "Right",    "Ins",  "Home", "PgUp",  "Del",  "End",  "PgDn", "NumLk",
    "Num/", "Num*",  "Num0",   "Num1",     "Num2", "Num3", "Num4",  "Num5", "Num6", "Num7", "Num8",
    "Num9", "Num-",  "Num+",   "NumEnter", "Num."};
// The host keys that press each engine key: itself, unless D1_KBM_MAP moves it.
std::array<std::vector<u16>, 104> g_key_sources;
bool GameHasFocus() {
#ifdef _WIN32
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() && !D1Video::IsOpen(); // D1: overlay owns input
#else
    return g_focus.load(std::memory_order_relaxed) && !D1Video::IsOpen();
#endif
}

void SDLCALL ApplyRelativeMode(void*) {
    // On the main thread. The window is remembered from when it had focus, to switch back off.
    static SDL_Window* window = nullptr;
    if (SDL_Window* focus = SDL_GetKeyboardFocus(); focus != nullptr) {
        window = focus;
    }
    if (window != nullptr) {
        SDL_SetWindowRelativeMouseMode(window, g_relative.load() == 1);
    }
}

/// Asks the window for relative (raw) mouse mode on or off; true when that changed the request.
bool SetRelativeMode(bool on) {
    if (g_relative.exchange(on ? 1 : 0) == (on ? 1 : 0)) {
        return false;
    }
    SDL_RunOnMainThread(ApplyRelativeMode, nullptr, false);
    D1PlayTrace::NoteMouseLock(on);
    return true;
}

/// D1 (Platinum Banner): D1_MOUSE_CURSOR_ABS=1. The menu cursor is placed where the host pointer
/// is over the game picture, instead of being moved by the pointer's travel, so the two cannot
/// drift apart. The cursor's coordinate space is D1_MOUSE_CURSOR_SPACE=WxH; without it the first
/// position seen is taken as the centre. It only writes when the pointer moved, so a pad's stick
/// still moves the cursor.
bool MoveCursorAbsolute(D1DetourRegisters* regs) {
    float xy[2];
    std::memcpy(xy, reinterpret_cast<const void*>(regs->r15 + 0x350), sizeof(xy));
    static int logged = 0;
    if (logged < 3) {
        ++logged;
        LOG_INFO(Input, "D1 mouse: menu cursor at ({}, {}), UI root {:#x}", xy[0], xy[1],
                 regs->r15);
    }
    if (!g_absolute) {
        return false;
    }
    if (g_raw) {
        SetRelativeMode(false);
    }
    if (g_space_w <= 0.0f || g_space_h <= 0.0f) {
        g_space_w = xy[0] * 2.0f;
        g_space_h = xy[1] * 2.0f;
        LOG_INFO(Input, "D1 mouse: cursor space taken as {} x {} (first position as centre)",
                 g_space_w, g_space_h);
        if (g_space_w <= 0.0f || g_space_h <= 0.0f) {
            return true;
        }
    }
    if (!GameHasFocus()) {
        return true;
    }
    float px, py, cw, ch; // the pointer and the client area, in window coordinates
#ifdef _WIN32
    static POINT last_abs{-1, -1};
    HWND window = GetForegroundWindow();
    RECT rect{};
    POINT p{};
    if (!GetClientRect(window, &rect) || !GetCursorPos(&p)) {
        return true;
    }
    if (p.x == last_abs.x && p.y == last_abs.y) {
        return true; // an idle pointer leaves the stick's cursor alone
    }
    last_abs = p;
    if (!ScreenToClient(window, &p)) {
        return true;
    }
    px = static_cast<float>(p.x);
    py = static_cast<float>(p.y);
    cw = static_cast<float>(rect.right - rect.left);
    ch = static_cast<float>(rect.bottom - rect.top);
#else
    g_cursor_motion.Clear();
    if (!g_ptr_moved.exchange(false)) {
        return true; // an idle pointer leaves the stick's cursor alone
    }
    px = g_ptr_x.load();
    py = g_ptr_y.load();
    cw = g_win_w.load();
    ch = g_win_h.load();
#endif
    if (cw <= 0.0f || ch <= 0.0f) {
        return true;
    }
    // The game picture keeps its aspect ratio inside the client area.
    const float aspect = g_space_w / g_space_h;
    float iw = cw, ih = cw / aspect;
    if (ih > ch) {
        ih = ch;
        iw = ch * aspect;
    }
    const float nx = (px - (cw - iw) * 0.5f) / iw;
    const float ny = (py - (ch - ih) * 0.5f) / ih;
    if (nx < 0.0f || nx > 1.0f || ny < 0.0f || ny > 1.0f) {
        return true; // outside the picture
    }
    xy[0] = nx * g_space_w;
    xy[1] = ny * g_space_h;
    std::memcpy(reinterpret_cast<void*>(regs->r15 + 0x350), xy, sizeof(xy));
    return true;
}

void PS4_SYSV_ABI MoveCursor(D1DetourRegisters* regs, u64) {
    [[maybe_unused]] const u64 previous_tick =
        g_cursor_tick.exchange(NowMs(), std::memory_order_acq_rel);
    if (MoveCursorAbsolute(regs)) {
        return;
    }
#ifndef _WIN32
    // The menu cursor moves by the pointer's travel. With D1_MOUSE_CURSOR_RECENTRE the window is in
    // relative mode, so the pointer has no edge to stop at (the Windows route warps it back to the
    // centre instead; Wayland does not allow that).
    const bool focus = GameHasFocus();
    if (g_raw) {
        SetRelativeMode(g_recentre && focus);
    }
    if (previous_tick == 0 || NowMs() - previous_tick >= 100 || !focus) {
        g_motion.Clear(); // the first update of a menu, or another window: no stale travel
        g_cursor_motion.Clear();
        return;
    }
    const auto [dx, dy] =
        g_relative.load() == 1 ? g_motion.Take() : g_cursor_motion.Take(); // as events arrived
    if (dx != 0.0f || dy != 0.0f) {
        float xy[2];
        std::memcpy(xy, reinterpret_cast<const void*>(regs->r15 + 0x350), sizeof(xy));
        xy[0] += dx * g_sensitivity;
        xy[1] += dy * g_sensitivity;
        std::memcpy(reinterpret_cast<void*>(regs->r15 + 0x350), xy, sizeof(xy));
    }
#else
    static POINT last{};
    static bool have_last = false;
    if (g_raw && SetRelativeMode(false)) {
        have_last = false; // leaving relative mode may move the system cursor
    }
    POINT now{};
    if (!GetCursorPos(&now)) {
        return;
    }
    if (have_last && GameHasFocus()) {
        const float dx = static_cast<float>(now.x - last.x) * g_sensitivity;
        const float dy = static_cast<float>(now.y - last.y) * g_sensitivity;
        if (dx != 0.0f || dy != 0.0f) {
            float xy[2];
            std::memcpy(xy, reinterpret_cast<const void*>(regs->r15 + 0x350), sizeof(xy));
            xy[0] += dx;
            xy[1] += dy;
            std::memcpy(reinterpret_cast<void*>(regs->r15 + 0x350), xy, sizeof(xy));
        }
    }
    last = now;
    have_last = true;
    // D1_MOUSE_CURSOR_RECENTRE=1: the menu cursor moves by the host pointer's motion, so a host
    // pointer stopped at a screen edge stopped the game's cursor short of its own edge (parts of
    // a menu were out of reach unless the mouse moved fast). While the game has focus the hidden
    // host pointer goes back to the window's centre each update, as mouse look does, so there is
    // always room to move. (D1_MOUSE_CURSOR_ABS returns above and never gets here.)
    if (g_recentre && GameHasFocus()) {
        RECT rect{};
        HWND window = GetForegroundWindow();
        if (GetClientRect(window, &rect)) {
            POINT centre{(rect.right - rect.left) / 2, (rect.bottom - rect.top) / 2};
            ClientToScreen(window, &centre);
            if (centre.x != now.x || centre.y != now.y) {
                SetCursorPos(centre.x, centre.y);
                last = centre;
            }
        }
    }
#endif
}
bool CursorActive() {
    const u64 tick = g_cursor_tick.load(std::memory_order_acquire);
    return tick != 0 && NowMs() - tick < 100;
}

float LoadFloat(u64 address) {
    float v;
    std::memcpy(&v, reinterpret_cast<const void*>(address), sizeof(v));
    return v;
}

void StoreFloat(u64 address, float v) {
    std::memcpy(reinterpret_cast<void*>(address), &v, sizeof(v));
}

#ifdef _WIN32
void PS4_SYSV_ABI MouseLook(D1DetourRegisters* regs, u64) {
    static bool have_centre = false;
    if (regs->r13 != MemoryPatcher::g_eboot_address + PlayerZeroInputRecord) {
        return;
    }
    if (CursorActive() || !GameHasFocus()) {
        have_centre = false; // a menu or another window: the next gameplay frame starts clean
        return;
    }
    RECT rect{};
    HWND window = GetForegroundWindow();
    if (!GetClientRect(window, &rect)) {
        return;
    }
    POINT centre{(rect.right - rect.left) / 2, (rect.bottom - rect.top) / 2};
    ClientToScreen(window, &centre);
    POINT now{};
    GetCursorPos(&now);
    SetCursorPos(centre.x, centre.y);
    if (!have_centre) {
        have_centre = true;
        return;
    }
    const float dt = LoadFloat(regs->rbp - DeltaTimeRbpOffset);
    if (!(dt > 0.0001f && dt <= 0.25f)) {
        return;
    }
    const float dx =
        std::clamp(static_cast<float>(now.x - centre.x), -MaxCountsPerFrame, MaxCountsPerFrame);
    const float dy =
        std::clamp(static_cast<float>(now.y - centre.y), -MaxCountsPerFrame, MaxCountsPerFrame);
    if (dx == 0.0f && dy == 0.0f) {
        return; // an idle mouse leaves the stick's look alone
    }
    const float gain = StickSecondsPerCount * g_look_sensitivity.load() / dt;
    const float yaw = LoadFloat(regs->r13 + LookYawRate) - dx * gain;
    const float pitch = LoadFloat(regs->r13 + LookPitchRate) + dy * gain;
    if (std::isfinite(yaw) && std::isfinite(pitch)) {
        StoreFloat(regs->r13 + LookYawRate, yaw);
        StoreFloat(regs->r13 + LookPitchRate, pitch);
    }
}
#endif

/// Mouse look from raw input: the counts since the last gameplay frame, in relative mode.
void PS4_SYSV_ABI MouseLookRaw(D1DetourRegisters* regs, u64) {
    if (regs->r13 != MemoryPatcher::g_eboot_address + PlayerZeroInputRecord) {
        return;
    }
    const bool play = !CursorActive() && GameHasFocus();
#ifdef _WIN32
    SetRelativeMode(play);
#else
    // A re-centring menu cursor keeps relative mode on, so the two do not flip it every frame.
    const bool menu_relative = g_recentre && !g_absolute && CursorActive() && GameHasFocus();
    SetRelativeMode(play || menu_relative);
#endif
    if (!play) {
#ifndef _WIN32
        if (menu_relative) {
            return; // the menu cursor takes these counts
        }
#endif
        g_motion.Clear(); // a menu or another window: no turn saved up for later
        return;
    }
    const float dt = LoadFloat(regs->rbp - DeltaTimeRbpOffset);
    if (!ValidLookDt(dt)) {
        return; // the counts wait for the next frame
    }
    const auto [dx, dy] = g_motion.Take();
    if (dx == 0.0f && dy == 0.0f) {
        return; // an idle mouse leaves the stick's look alone
    }
    const auto* aim = reinterpret_cast<const u8*>(regs->r13); // control 0: L2, aim
    const float sensitivity =
        EffectiveSensitivity(g_look_sensitivity.load(), g_ads_sensitivity.load(), aim[2] != 0);
    const LookAdd add = LookRates(dx, dy, dt, sensitivity, g_invert_y.load());
    const float yaw = LoadFloat(regs->r13 + LookYawRate) + add.yaw;
    const float pitch = LoadFloat(regs->r13 + LookPitchRate) + add.pitch;
    if (std::isfinite(yaw) && std::isfinite(pitch)) {
        StoreFloat(regs->r13 + LookYawRate, yaw);
        StoreFloat(regs->r13 + LookPitchRate, pitch);
    }
}
/// The mouse buttons now (LMB, RMB, MMB, X1, X2), as held time and frame count.
std::array<Key, 5> SampleButtons() {
    static std::array<u64, 5> down_since{};
    static std::array<u8, 5> frames{};
    std::array<Key, 5> out{};
    const bool focus = GameHasFocus();
    const u64 now = NowMs();
    for (size_t i = 0; i < out.size(); ++i) {
        const bool down = focus && HostButtonDown(i);
        if (!down) {
            down_since[i] = 0;
            frames[i] = 0;
            continue;
        }
        if (down_since[i] == 0) {
            down_since[i] = now;
        }
        frames[i] = static_cast<u8>(std::min(255, frames[i] + 1));
        out[i] = {static_cast<u16>(std::min<u64>(0xFFFF, now - down_since[i])), frames[i]};
    }
    return out;
}

/// Esc as held time and frame count; a press that began outside the game (closing the Video
/// panel, another window) is ignored until it is released.
Key SampleEscape() {
    static u64 down_since = 0;
    static u8 frames = 0;
    static bool blocked = false;
    const bool focus = GameHasFocus();
#ifdef _WIN32
    const bool down = HostKeyDown(VK_ESCAPE);
#else
    const bool down = HostKeyDown(SDL_SCANCODE_ESCAPE);
#endif
    if (!down) {
        blocked = false;
    } else if (!focus) {
        blocked = true;
    }
    if (!down || blocked) {
        down_since = 0;
        frames = 0;
        return {};
    }
    const u64 now = NowMs();
    if (down_since == 0) {
        down_since = now;
    }
    frames = static_cast<u8>(std::min(255, frames + 1));
    return {static_cast<u16>(std::min<u64>(0xFFFF, now - down_since)), frames};
}

Key Either(Key a, Key b) {
    return {std::max(a.held_ms, b.held_ms), std::max(a.frames, b.frames)};
}

/// D1: the keys a replayed `act` mask holds, with held time and frame counts like a live press.
std::array<Key, 21> ReplayKeys(u32 act) {
    static std::array<u64, 21> down_since{};
    static std::array<u8, 21> frames{};
    std::array<Key, 21> out{};
    const u64 now = NowMs();
    for (size_t i = 0; i < out.size(); ++i) {
        if ((act & (1u << i)) == 0) {
            down_since[i] = 0;
            frames[i] = 0;
            continue;
        }
        if (down_since[i] == 0) {
            down_since[i] = now;
        }
        frames[i] = static_cast<u8>(std::min(255, frames[i] + 1));
        out[i] = {static_cast<u16>(std::min<u64>(0xFFFF, now - down_since[i])), frames[i]};
    }
    return out;
}

/// 01.29's ActionMerge: merge the mouse buttons into the selected pad's controls, keeping the pad.
void PS4_SYSV_ABI MergeButtons(D1DetourRegisters*, u64) {
    static std::array<Key, 21> previous{};
    // D1: what this merge wrote into each action last time. When the pad builder does not rewrite
    // an action in a frame (on spawn, after the Ghost is put away), the record still holds that
    // write, and reading its frame count back as "the pad holds it" latched aim on for good. A
    // record equal to our own last write is our echo, not the pad: a pad that really holds the
    // control rewrites it each frame with a new held time.
    static std::array<std::array<u8, 12>, 21> written{};
    static std::array<bool, 21> wrote{};
    auto* record = reinterpret_cast<u8*>(MemoryPatcher::g_eboot_address + PlayerZeroInputRecord);
    const bool menu = CursorActive();
    const auto buttons = SampleButtons();
    std::array<Key, 21> mouse{};
    const bool replay = D1PlayTrace::ReplayActive();
    mouse[menu ? 10 : 1] = buttons[0]; // LMB: confirm / fire
    mouse[menu ? 11 : 0] = buttons[1]; // RMB: back / aim
    if (!menu) {
        mouse[9] = buttons[2];  // MMB: right stick click (melee by default)
        mouse[12] = buttons[3]; // Mouse4: square (reload / interact)
        mouse[11] = buttons[4]; // Mouse5: circle (crouch / slide)
    }
    if (g_menu_esc) {
        const unsigned esc = menu ? 11u : 6u; // Esc: circle (back) in menus, else Options
        mouse[esc] = Either(mouse[esc], SampleEscape());
    }
    if (D1PlayTrace::Enabled()) {
        // D1: the play trace's `act` is the held mask of this merge's mouse and Esc keys.
        if (replay) {
            mouse = ReplayKeys(D1PlayTrace::ReplayAct());
        }
        u32 act = 0;
        for (size_t i = 0; i < mouse.size(); ++i) {
            act |= mouse[i].frames != 0 ? 1u << i : 0u;
        }
        D1PlayTrace::NoteAct(act);
    }
    static constexpr std::array<unsigned, 7> merged_controls{0, 1, 9, 10, 11, 12, 6};
    for (const unsigned i : std::span(merged_controls).first(g_menu_esc ? 7 : 6)) {
        u8* action = record + i * ActionStride;
        u16 held;
        float value;
        std::memcpy(&held, action, 2);
        std::memcpy(&value, action + 8, 4);
        // D1_MOUSE_AIM_LATCH=1 (off by default): avoid treating unsaturated echoes from our own
        // previous frame write as held pad input; stop checking once frames saturates at 255 (~4s).
        const bool echo = g_aim_latch && wrote[i] && action[2] < 255 &&
                          std::memcmp(action, written[i].data(), written[i].size()) == 0;
        if (echo) {
            held = 0;
            value = 0.0f;
        }
        const bool down = (!echo && action[2] != 0) || mouse[i].frames != 0;
        Key merged{};
        merged.frames = down ? static_cast<u8>(std::min(255, previous[i].frames + 1)) : 0;
        merged.held_ms = down ? std::max(held, mouse[i].held_ms) : 0;
        action[3] = previous[i].frames;
        action[2] = merged.frames;
        std::memcpy(action, &merged.held_ms, 2);
        if (!down) {
            value = 0.0f;
        }
        if (mouse[i].frames != 0) {
            value = std::max(value, 1.0f);
        }
        std::memcpy(action + 8, &value, 4);
        previous[i] = merged;
        std::memcpy(written[i].data(), action, written[i].size());
        wrote[i] = true;
    }
}
/// The engine's KBM layer: write the 104 keys after the builder cleared them, and enable the layer.
void PS4_SYSV_ABI InjectKeys(D1DetourRegisters*, u64) {
    static std::array<u64, 104> down_since{};
    static std::array<u8, 104> frames{};
    const u64 base = MemoryPatcher::g_eboot_address;
    const bool focus = GameHasFocus();
    const u64 now = NowMs();
    auto* keys = reinterpret_cast<u8*>(base + MouseState + 24);
    for (size_t i = 0; i < EngineKeys.size(); ++i) {
        bool down = false;
        for (const u16 vk : g_key_sources[i]) {
            down = down || (focus && HostKeyDown(vk));
        }
        if (!down) {
            down_since[i] = 0;
            frames[i] = 0;
        } else {
            if (down_since[i] == 0) {
                down_since[i] = now;
            }
            frames[i] = static_cast<u8>(std::min(255, frames[i] + 1));
        }
        const u16 held = down ? static_cast<u16>(std::min<u64>(0xFFFF, now - down_since[i])) : 0;
        std::memcpy(keys + i * 4, &held, 2);
        keys[i * 4 + 2] = frames[i];
    }
    *reinterpret_cast<u8*>(base + MouseEnableByte) = focus ? 1 : 0;
}

int KeyIndex(const std::string& name) {
    for (size_t i = 0; i < EngineKeyNames.size(); ++i) {
        const std::string candidate = EngineKeyNames[i];
        if (candidate.size() == name.size() &&
            std::equal(candidate.begin(), candidate.end(), name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            })) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// Each engine key starts pressed by its own host key; D1_KBM_MAP's HOST=ENGINE pairs move a host
/// key.
void LoadKeyMap() {
    for (size_t i = 0; i < EngineKeys.size(); ++i) {
        g_key_sources[i] = {EngineKeys[i]};
    }
    const char* map = std::getenv("D1_KBM_MAP");
    if (map == nullptr || *map == '\0') {
        return;
    }
    std::vector<std::pair<int, int>> pairs;
    std::string text = map;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = std::min(text.find(',', start), text.size());
        const std::string item = text.substr(start, end - start);
        // The engine name may itself be "=", so split at the first '=' after the host name.
        const size_t eq = item.find('=', 1);
        const int host = eq == std::string::npos ? -1 : KeyIndex(item.substr(0, eq));
        const int engine = eq == std::string::npos ? -1 : KeyIndex(item.substr(eq + 1));
        if (host < 0 || engine < 0) {
            LOG_ERROR(Input, "D1 KBM: ignoring map entry '{}' (HOST=ENGINE key names)", item);
        } else {
            pairs.emplace_back(host, engine);
        }
        start = end + 1;
    }
    for (const auto& [host, engine] : pairs) {
        for (auto& sources : g_key_sources) {
            std::erase(sources, EngineKeys[host]);
        }
    }
    for (const auto& [host, engine] : pairs) {
        g_key_sources[engine].push_back(EngineKeys[host]);
        LOG_INFO(Input, "D1 KBM: host {} presses engine {}", EngineKeyNames[host],
                 EngineKeyNames[engine]);
    }
}

} // namespace

void OnHostMouseMotion(float xrel, float yrel) {
    if (D1PlayTrace::ReplayActive()) {
        return; // D1: a replay stands in for the live mouse
    }
    if (g_relative.load(std::memory_order_relaxed) == 1) {
        g_motion.Add(xrel, yrel); // raw counts: SDL's relative mode
        D1PlayTrace::NoteMouseMotion(xrel, yrel);
    }
#ifndef _WIN32
    else {
        g_cursor_motion.Add(xrel, yrel); // the pointer's travel, for the menu cursor
    }
#endif
}

void OnHostEvent([[maybe_unused]] const SDL_Event& event) {
#ifndef _WIN32
    // Focus is the keyboard focus; losing it releases everything held, so nothing sticks.
    const bool focus = SDL_GetKeyboardFocus() != nullptr;
    if (!focus && g_focus.exchange(false)) {
        g_buttons.store(0);
        for (auto& key : g_keys) {
            key.store(0, std::memory_order_relaxed);
        }
        g_ptr_moved.store(false);
    } else if (focus) {
        g_focus.store(true);
    }
    // Cursor-only mode (no look detour) has nothing else to release relative mode once the menu
    // cursor stops updating, so release it here, on the main thread.
    if (!g_look_installed.load() && g_relative.load() == 1 && !CursorActive()) {
        g_relative.store(0);
        ApplyRelativeMode(nullptr);
    }
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION: {
        if (g_relative.load(std::memory_order_relaxed) == 1) {
            break; // relative motion carries no pointer position (it would be stale later)
        }
        g_ptr_x.store(event.motion.x);
        g_ptr_y.store(event.motion.y);
        SDL_Window* window = SDL_GetWindowFromID(event.motion.windowID);
        int w = 0, h = 0;
        if (window != nullptr && SDL_GetWindowSize(window, &w, &h)) {
            g_win_w.store(static_cast<float>(w));
            g_win_h.store(static_cast<float>(h));
        }
        g_ptr_moved.store(true);
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        // Our order: LMB, RMB, MMB, Mouse4, Mouse5.
        static constexpr std::array<u8, 5> buttons{SDL_BUTTON_LEFT, SDL_BUTTON_RIGHT,
                                                   SDL_BUTTON_MIDDLE, SDL_BUTTON_X1, SDL_BUTTON_X2};
        for (u32 i = 0; i < buttons.size(); ++i) {
            if (buttons[i] == event.button.button) {
                if (event.button.down) {
                    g_buttons.fetch_or(1u << i);
                } else {
                    g_buttons.fetch_and(~(1u << i));
                }
            }
        }
        break;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (static_cast<size_t>(event.key.scancode) < g_keys.size()) {
            g_keys[event.key.scancode].store(event.key.down ? 1 : 0, std::memory_order_relaxed);
        }
        break;
    default:
        break;
    }
#endif
}

void AddReplayMotion(float dx, float dy) {
#ifdef _WIN32
    g_motion.Add(dx, dy);
#endif
}

namespace {
float EnvFloat(const char* name, float fallback) {
    const char* s = std::getenv(name);
    if (s == nullptr || *s == '\0') {
        return fallback;
    }
    const float v = static_cast<float>(std::atof(s));
    return std::isfinite(v) && v > 0.0f ? v : fallback;
}
} // namespace

void Install() {
    g_sensitivity = EnvFloat("D1_MOUSE_SENS", 1.0f);
    g_look_sensitivity = EnvFloat("D1_MOUSE_LOOK_SENS", g_sensitivity);
    g_ads_sensitivity = EnvFloat("D1_MOUSE_ADS_SENS", 1.0f);
    g_invert_y = EnvOn("D1_MOUSE_INVERT_Y");
    g_absolute = EnvOn("D1_MOUSE_CURSOR_ABS");
    g_recentre = EnvOn("D1_MOUSE_CURSOR_RECENTRE");
    g_aim_latch = EnvOn("D1_MOUSE_AIM_LATCH");
    if (const char* space = std::getenv("D1_MOUSE_CURSOR_SPACE"); space != nullptr) {
        float w = 0.0f, h = 0.0f;
        if (std::sscanf(space, "%fx%f", &w, &h) == 2 && w > 0.0f && h > 0.0f) {
            g_space_w = w;
            g_space_h = h;
        }
    }
    if (const char* raw = std::getenv("D1_MOUSE_RAW"); raw && std::strcmp(raw, "0") == 0) {
        g_raw = false;
#ifndef _WIN32
        LOG_INFO(Input, "D1 mouse: D1_MOUSE_RAW=0 is Windows-only; using relative mouse mode");
        g_raw = true; // warping the pointer back is not possible on Wayland
#endif
    }
    const bool pc_layout = Input::D1PcLayout::Enabled();
    g_menu_esc = pc_layout;
    if (EnvOn("D1_KBM")) {
        LoadKeyMap();
        if (InstallD1Detour(KbmSite, KbmSpan, InjectKeys)) {
            LOG_INFO(Input, "D1 KBM: the engine's own keyboard layer is fed and enabled");
        } else {
            LOG_ERROR(Input, "D1 KBM: the builder detour was refused");
        }
    }
    const bool buttons = pc_layout || EnvOn("D1_MOUSE_BUTTONS");
    const bool look = pc_layout || EnvOn("D1_MOUSE_LOOK");
    if (pc_layout || EnvOn("D1_MOUSE_CURSOR") || look || buttons) {
        if (InstallD1Detour(CursorSite, CursorSpan, MoveCursor)) {
            LOG_INFO(Input, "D1 mouse: the menu cursor follows the host mouse (sensitivity {})",
                     g_sensitivity);
        } else {
            LOG_ERROR(Input, "D1 mouse: the cursor detour was refused");
        }
        if (buttons) {
            if (InstallD1Detour(ActionsSite, ActionsSpan, MergeButtons)) {
                LOG_INFO(Input, "D1 mouse: buttons merged into player 0's controls{}",
                         g_menu_esc ? " (and Esc)" : "");
            } else {
                LOG_ERROR(Input, "D1 mouse: the buttons detour was refused");
            }
        }
        if (look) {
#ifdef _WIN32
            const auto look_detour = g_raw ? MouseLookRaw : MouseLook;
#else
            const auto look_detour = MouseLookRaw;
#endif
            if (InstallD1Detour(LookSite, LookSpan, look_detour)) {
#ifndef _WIN32
                g_look_installed.store(true);
#endif
                LOG_INFO(Input,
                         "D1 mouse: mouse look in gameplay (player 0, look-rate route, {}; "
                         "sensitivity {}, aiming x{}{})",
                         g_raw ? "raw input" : "cursor re-centring", g_look_sensitivity.load(),
                         g_ads_sensitivity.load(), g_invert_y.load() ? ", inverted" : "");
            } else {
                LOG_ERROR(Input, "D1 mouse: the look detour was refused");
            }
        }
        return;
    }
    if (EnvOn("D1_MOUSE_PROBE") && !InstallD1Detour(CursorSite, CursorSpan, ProbeCursor)) {
        LOG_ERROR(Input, "D1 mouse probe: the cursor detour was refused");
    }
}

LookSettings GetLookSettings() {
    return {g_look_sensitivity.load(), g_ads_sensitivity.load(), g_invert_y.load()};
}

void SetLookSettings(const LookSettings& settings) {
    if (std::isfinite(settings.sensitivity) && settings.sensitivity > 0.0f) {
        g_look_sensitivity.store(settings.sensitivity);
    }
    if (std::isfinite(settings.ads_sensitivity) && settings.ads_sensitivity > 0.0f) {
        g_ads_sensitivity.store(settings.ads_sensitivity);
    }
    g_invert_y.store(settings.invert_y);
}

bool HidesHostPointer() {
    return g_absolute && CursorActive();
}

} // namespace Core::D1NativeMouse
