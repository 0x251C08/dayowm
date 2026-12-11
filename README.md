# dayo

A tiling Wayland compositor written in C++20 on top of wlroots 0.20.
Version 0.1.0.

```sh
cmake -S . -B build
cmake --build build -j4
ctest --test-dir build          # unit tests + headless integration test
./build/dayo --config dayo.conf # start (see Configuration below)
```

## Requirements

- CMake ≥ 3.20, a C++20 compiler, `pkg-config`
- `wlroots-0.20`, `wayland-server`, `wayland-client` (tests/fake client),
  `xkbcommon`, `libinput`, `pixman-1`
- `wayland-scanner` (build time), Python 3 (integration test)
- Optional at runtime: an `Xwayland` binary for X11 clients (the
  compositor starts fine without it; XWayland surfaces simply never appear)

## Usage

```
dayo [--config PATH] [--check] [--help] [--version]
dayoctl [--socket PATH] <command...>
```

Config file search order: `--config`, `$DAYO_CONFIG`,
`$XDG_CONFIG_HOME/dayo/dayo.conf`, `~/.config/dayo/dayo.conf`, `./dayo.conf`.
`dayo --check` validates a config and exits. With **no** config file, dayo
runs with built-in defaults and a small built-in binding set.

Run a session from a TTY (needs a `logind` session for the DRM/libinput
backends), or nested for a quick look:

```sh
DAYO_HEADLESS_OUTPUT=1280x720 dayo &   # headless backend, one virtual output
DAYO_SOCKET=$XDG_RUNTIME_DIR/dayo.sock dayoctl query
```

`DAYO_HEADLESS_OUTPUT=WxH` is a testing/CI aid: dayo uses the headless
backend with one output of the given size instead of probing real hardware.

## Configuration (`dayo.conf`)

Line-based `key = value` files with `[section]` headers and `$variables`
(forward references and `$$` escaping supported). A commented, ready-to-use
default file ships as [`dayo.conf`](dayo.conf). Sections:

| Section | Contents |
|---|---|
| `[vars]` | variables (`$mod` defaults to `Super`) |
| `[core]` | tags, xwayland on/off, cursor theme/size, focus behaviour |
| `[appearance]` | border width, smart borders, colours (`#rrggbb`/`#rrggbbaa`) |
| `[layout]` | `layout = tile`, `mfact`, `nmaster`, inner/outer gaps, smart gaps |
| `[input]` | keyboard layout/variant/model/options, repeat, pointer accel/profile, natural scroll, tap/drag/click/scroll methods, disable-while-typing |
| `[output NAME]` / `[output *]` | enabled, mode (`WxH[@Hz]`/`preferred`), position, scale, transform, adaptive sync |
| `[startup]` | `exec_once = …` commands run at startup |
| `[bindings]` | `chord = action` (keyboard, mouse button and wheel chords) |
| `[rule label]` | window rules matched by `app_id`/`title` regex, `xwayland`, `dialog`; properties: tags, output, floating, fullscreen, focus, border width, size, position |

All parse errors are collected and reported with line numbers
(`dayo --check` exits non-zero and prints them).

### Layout

Dayo is **tiling-only**. The single layout is `tile`: masters in a left
column (`mfact` of the width, `nmaster` masters), stack windows in the
right column. Floating and fullscreen windows keep their own geometry on
top of the tiling.

Layout parameters (`mfact`, `nmaster`, gaps toggle) are kept **per tag**
per output on this branch: `setmfact`/`setnmaster`/`togglegaps` act on the
lowest viewed tag. Floating geometry is per window.

## Actions (bindings & IPC)

`spawn`, `close`, `togglefloating`, `togglefullscreen`, `zoom`, `center`,
`focusstack next|prev`, `focusdir left|right|up|down`,
`swap left|right|up|down`, `tag`, `toggletag`, `view` (tag or `next|prev`),
`toggleview`, `focusoutput`, `moveoutput`, `setlayout`, `cyclelayout`,
`setmfact`, `setnmaster`, `togglegaps`, `movemouse`, `resizemouse`,
`reload` (re-reads the config live), `quit`.

## dayoctl

`dayoctl` talks to the compositor over a Unix socket
(`$DAYO_SOCKET`, else `$XDG_RUNTIME_DIR/dayo.sock`, else `/tmp/dayo-<uid>.sock`;
the compositor exports `DAYO_SOCKET` to children it spawns):

```sh
dayoctl ping
dayoctl query                  # outputs, windows, focus (machine-readable lines)
dayoctl view 2
dayoctl setlayout tile
dayoctl spawn foot
dayoctl reload
dayoctl quit
```

Any action text that is valid on the right-hand side of a binding works.

## Protocols & features (v0.1.0)

- xdg-shell toplevels and popups, XWayland (when enabled and the binary exists)
- wlr-layer-shell with exclusive zones (usable area), layer keyboard focus on click
- seat with keyboard group (config keymap/repeat), pointer (drag move/resize
  via mouse bindings and client requests), touch forwarding
- virtual-keyboard and virtual-pointer managers
- output management (`wlr-output-manager` + xdg-output), fractional scaling,
  viewporter, screencopy (for screenshots), xdg-activation (urgent hints),
  data-control (clipboard managers), idle-inhibit
- output hotplug with window migration, multi-output focus/move by step or direction
- focus-follows-mouse / focus-on-click / warp-cursor, urgent borders,
  smart gaps/borders, window rules, live config reload

Not in v0.1.0: workspaces protocol (`ext-workspace`), session lock,
minimisation, titlebars/decoration
beyond coloured borders.

## Architecture

| Path | Role |
|---|---|
| `core/config.*` | `dayo.conf` model + parser (no wlroots dependency) |
| `layout/layout.*` | pure tiling geometry engine |
| `core/wm.*` | pure window-manager state machine: tags, outputs, focus, rules, actions |
| `core/ipc.*` | `dayoctl` wire protocol (parsing shared with bindings) |
| `render/render.*` | pure colour/border helpers |
| `core/server.*` | wlroots adapter: scene graph, clients, input, IPC socket, spawning |
| `core/main.cpp` | CLI, config discovery, built-in fallback bindings |
| `ctl/dayoctl.cpp` | IPC command-line client |

The compositor is layered so all policy (geometry, tags, focus, rules) is
testable without a display; `core/server.cpp` only translates wlroots
events into core calls and core results back into client configures.

Note on wlroots headers: some installs omit the generated protocol headers
that wlroots' public headers include, and a few wlroots C headers use C-only
syntax (`[static N]` bounds, fields named `namespace`/`class`). The build
therefore generates `wlr-layer-shell-unstable-v1-protocol.h` from the vendored
protocol XML in `tests/protocols/` and compiles against mechanically patched
copies of the affected headers (see `CMakeLists.txt`).

## Tests

```sh
ctest --test-dir build
```

- `config_tests` — parser units, including randomized-input robustness
- `layout_tests` — exact geometry and randomized invariants for every layout
- `wm_tests` — core state machine, including 3000 randomized action sequences
- `ipc_tests` — protocol parsing, socket path resolution, render helpers
- `integration` (`tests/integration_test.py`) — boots dayo on the headless
  backend and drives it with `tests/fake_client.c` (xdg toplevels, popups,
  layer-shell bar, virtual-keyboard `Super+q` binding) through `dayoctl`

Sanitizer build: `cmake -S . -B build-asan -DDAYO_SANITIZE=ON`.
