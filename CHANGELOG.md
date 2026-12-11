# Changelog

All notable changes to dayo are documented here.

## Unreleased — branch `expr` (breaking changes)

- **Per-tag layout state:** `mfact`, `nmaster` and the gaps toggle are now
  kept per tag (per output) instead of per output. `setmfact`,
  `setnmaster` and `togglegaps` act on the lowest viewed tag.
- **Config:** `[layout] default = tile` renamed to `[layout] layout = tile`;
  the old `default` key is now rejected as unknown.
- **IPC dump format v2:** `dayoctl query` output starts with `format=2`,
  `viewed=` is a comma-separated list of 1-based tag indices (was a hex
  mask), and per-tag state is reported on `tagstate` lines.

## [0.1.0] — first MVP release

### Added

- Full wlroots 0.20 compositor (`dayo`): xdg-shell toplevels/popups,
  XWayland support (graceful when the binary is absent), layer-shell with
  exclusive zones, virtual keyboard/pointer, output management,
  fractional scaling, viewporter, screencopy, xdg-activation,
  data-control, idle-inhibit.
- Pure window-manager core: per-output tags/layout state, focus MRU,
  directional focus/swap, zoom, floating/fullscreen geometry management,
  window rules (regex app_id/title, xwayland/dialog), urgent flags.
- Tiling layout: `tile` (master/stack) only. Dayo is explicitly
  tiling-only; `setlayout`/`cyclelayout` exist as no-op actions for
  config compatibility and only `tile` parses as a layout name.
- IPC: Unix-socket command server + `dayoctl` client (`ping`, `query`,
  `reload`, `quit`, `spawn`, and every binding action).
- Config: hot reload (`reload` action / `dayoctl reload`), `--check`
  validation mode, config discovery (`--config`, `$DAYO_CONFIG`, XDG paths,
  `./dayo.conf`) and built-in fallback defaults/bindings when no file exists.
- Mouse bindings (drag move/resize, click actions), wheel bindings,
  focus-follows-mouse/click, cursor warp, layer-shell keyboard focus.
- Headless test mode: `DAYO_HEADLESS_OUTPUT=WxH`.
- Shipped default `dayo.conf` (79 bindings) and this README.
- Tests: `layout_tests`, `wm_tests`, `ipc_tests`, a `fake_client` harness
  and a headless `integration` suite driving the compositor via IPC and
  virtual-keyboard input, plus `README.md` build/run documentation.

### Fixed (found by the test rounds below)

- Config parser: binding keys are now variable-expanded like values
  (`$mod+q` previously always failed to parse).
- Layout engine: inner gaps adapt so windows keep at least one pixel
  each on small or heavily-gapped outputs.
- WM core: moving/swapping a window to another output keeps it visible
  there; stale cross-output floating geometry is re-resolved and clamped
  inside the new output; adding an output no longer steals the
  current-output context.
- Compositor: initial xdg/layer configures are scheduled after the first
  commit (wlroots `initialized` requirement); output renderer/cursor
  initialisation (`wlr_output_init_render`); seat capabilities are now
  published via `wlr_seat_set_capabilities`; virtual keyboards are aligned
  to the group keymap before joining the group; all wlroots listener
  lists are unlinked before teardown (destroy-time assertions);
  `WAYLAND_DISPLAY` preset names are honoured.

### Testing rounds

1. Unit suites (`config`, `layout`, `wm`, `ipc`) + first headless
   integration run — found and fixed the items under "Fixed" above plus
   several test-expectation bugs (binding indices, relative `setnmaster`).
2. Sanitizer (ASan/UBSan) build of all suites including the integration
   test against the live compositor.
3. Real-client smoke tests (`foot` under headless dayo; XWayland-enabled
   config with no `Xwayland` binary present).
