# Play trace (d1-playtrace v1)

The emulator can record what a player does in the game, and replay a recording. Both are off unless a
knob is set; with neither set the cost is one cached check per pad read.

| Knob | Effect |
|---|---|
| `D1_PLAYTRACE=<path>` | Record to `<path>` (UTF-8 text, LF). Nothing is written without it. |
| `D1_PLAYTRACE_HZ=N` | Samples a second. Default 30, clamped 5-60. |
| `D1_PLAYTRACE_MAX_MB=N` | Size cap. Default 200. At the cap the trace ends with `E <t> stop cap`. |
| `D1_PADREPLAY=<trace>` | Feed a trace's `S` lines into pad 0 and the D1 PC layer by time, in place of live input. |
| `D1_PLAYTRACE_SELFTEST=1` | At the first pad read, write and re-parse 10 synthetic lines and log the result (`D1 playtrace selftest`). |

## What is recorded

Header lines (`# d1-playtrace 1`, `# start_utc`, `# build`, `# emulator`, `# rate_hz`) and the column
line `H t frame ft btn lx ly rx ry l2 r2 act mdx mdy x y z yaw`, then one record per line, fields
separated by single spaces. `# build` names the one game build the recorder supports (positions are
read only on it), not a value read from the running game; `# emulator` is the fork commit, or
`unknown` when the build has no git revision.

`S` (sample), at `rate_hz`, taken on the guest's `scePadRead` path for pad 0:

- `t` ms since recording started; `frame` the presented-frame count; `ft` the longest presented-frame
  interval since the previous `S` line in ms (1 decimal; includes a stall still in progress), `-`
  before the second flip.
- `btn` the pad button mask and `lx ly rx ry l2 r2` the axes (0-255, sticks centre 128), exactly as
  the game's read returns them. Keyboard keys that go through the pad config appear here.
- `act` the held mask (hex) of the engine control index from the mouse and Esc merge: bit i is set when
  control i of the game's 21-slot action record is held by a mouse button or Esc through the D1 merge
  (`D1_MOUSE_BUTTONS` / `D1_PC_LAYOUT`). In play: 0 = L2/aim (RMB), 1 = R2/fire (LMB), 9 = R3 (MMB),
  12 = square (Mouse4), 11 = circle (Mouse5), 6 = options (Esc); with a menu cursor up LMB/RMB move to
  10/11 and Esc is 11. Keyboard keys go through the pad config and appear in `btn`, not `act`. 0 when the
  merge is not installed. A replay feeds the same mask back through the merge.
- `mdx mdy` raw mouse counts summed since the previous `S` line, as the native mouse look sees them
  (only while the layer has asked for relative mouse mode).
- `x y z yaw` the local Guardian's position (metres, 3 decimals) and facing (radians, 4 decimals), each
  `-` when it cannot be read. The read is the checked, read-only chain used by the F7 teleport.

`E <t> <kind> [text]` events: `start`, `stop clean|cap|crash`, `focus on|off`, `pause on|off`,
`teleport x y z` (destination), `mouse_lock on|off`, `gap <ms>` (no sample for over 500 ms),
`state <name>` (the game's `Entering state 'name'` debug line, tapped where the guest's stdout/stderr reaches the log),
`shader <ms> <hash hex>` (a pipeline compile over 50 ms), `crash <code hex> <module+offset>` and
`stop crash` (from the crash path), `res <w>x<h> <windowed|borderless|fullscreen>` (at start and on change),
`key down|up <SDL key name>` (every physical key press and release the game window gets, e.g. `W`, `Left Shift`; auto-repeat is not recorded, and nothing is recorded while a text field has input focus), `mbtn down|up <1-5>` (1 left, 2 middle, 3 right, 4 and 5 side), `wheel <dy>`, `cursor <x> <y>` (window pixels; only while the cursor is visible, not in relative mouse mode; at most once per sample interval and only when it moved),
`note <text>`. Readers must ignore unknown `#` lines and unknown `E` kinds.

The trace has no screen capture, audio, text entry, account id, key or name. It is flushed by a writer
thread at least every 2 s; the guest only formats a line into a buffer.

## Replay

`D1_PADREPLAY` starts at the first pad read, open loop: each read returns the latest `S` line whose
`t` has passed. `btn`, the axes, `act` and `mdx/mdy` replace live input; live mouse motion and mouse
buttons are ignored until the trace ends (then live input returns). A live trace gets
`E <t> note replay start` and `note replay end`. Mouse look only turns while the game window has
focus and no menu cursor is up, as with live input.

### Raw keyboard and mouse replay

The `key`, `mbtn`, `wheel` and `cursor` events are re-injected at their `t` by a replay thread, as SDL
events pushed to the window's own queue (`SDL_PushEvent` is thread-safe) with the device id
`0xD1D1D1D1`, so the window can tell them from live ones. The cursor is moved with
`SDL_WarpMouseInWindow` on the main thread, so the D1 menu cursor (which reads the host pointer)
follows it. While a replay runs, live key, text, button, wheel and motion events are dropped, from
process start until the trace ends. Key events carry no modifier state; the D1 layers read
physical keys and buttons through the pad (`btn`) and `act`, which the replay feeds directly, so the
SDL events matter for menus, ImGui and the emulator's own hotkeys. Text-entry events are never
recorded.
