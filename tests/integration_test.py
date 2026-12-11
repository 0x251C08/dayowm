#!/usr/bin/env python3
"""Integration test: run dayo on the headless backend and drive it with
fake Wayland clients + dayoctl. Exits non-zero on the first failure and
prints the compositor log tail."""

import argparse
import os
import re
import select
import signal
import subprocess
import sys
import tempfile
import time

CHECKS = 0


def check(condition, message):
    global CHECKS
    CHECKS += 1
    if not condition:
        raise AssertionError(message)
    print(f"  ok {CHECKS}: {message}")


def parse_query(text):
    outputs = {}
    windows = {}
    focused = None
    current = None
    for line in text.splitlines():
        if line.startswith("focused "):
            value = line.split()[1]
            focused = None if value == "-" else int(value)
        elif line.startswith("current_output "):
            current = line.split()[1]
        elif line.startswith("output "):
            m = re.match(
                r"output (\S+) full=(-?\d+),(-?\d+),(\d+)x(\d+) usable=(-?\d+),(-?\d+),(\d+)x(\d+)"
                r" viewed=([0-9,]+) layout=(\S+) mfact=(\S+) nmaster=(-?\d+) gaps=(\d+)",
                line,
            )
            check(m is not None, f"output line parses: {line}")
            outputs[m.group(1)] = {
                "full": tuple(int(m.group(i)) for i in (2, 3, 4, 5)),
                "usable": tuple(int(m.group(i)) for i in (6, 7, 8, 9)),
                "viewed": sum(1 << (int(t) - 1) for t in m.group(10).split(",") if t),
                "layout": m.group(11),
                "nmaster": int(m.group(13)),
                "gaps": int(m.group(14)),
            }
        elif line.startswith("window "):
            m = re.match(
                r"window id=(\d+) app_id=(\S*) title=(.*?) tags=0x([0-9a-f]+) output=(\S+)"
                r" floating=(\d) fullscreen=(\d) urgent=(\d) visible=(\d)(?: geo=(-?\d+),(-?\d+),(\d+)x(\d+))?",
                line,
            )
            check(m is not None, f"window line parses: {line}")
            win = {
                "id": int(m.group(1)),
                "app_id": m.group(2),
                "title": m.group(3),
                "tags": int(m.group(4), 16),
                "output": m.group(5),
                "floating": int(m.group(6)) == 1,
                "fullscreen": int(m.group(7)) == 1,
                "visible": int(m.group(9)) == 1,
                "geo": None,
            }
            if m.group(10) is not None:
                win["geo"] = tuple(int(m.group(i)) for i in (10, 11, 12, 13))
            windows[win["app_id"]] = win
    return {"outputs": outputs, "windows": windows, "focused": focused, "current": current}


class Client:
    def __init__(self, argv, env, name):
        self.name = name
        self.proc = subprocess.Popen(
            argv, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1
        )
        self.buffer = ""
        self.lines = []

    def _pump(self, timeout):
        fd = self.proc.stdout.fileno()
        ready, _, _ = select.select([fd], [], [], timeout)
        if not ready:
            return
        chunk = os.read(fd, 4096).decode(errors="replace")
        self.buffer += chunk
        while "\n" in self.buffer:
            line, self.buffer = self.buffer.split("\n", 1)
            self.lines.append(line)

    def wait_for(self, prefix, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for line in self.lines:
                if line.startswith(prefix):
                    return line
            if self.proc.poll() is not None:
                self._pump(0.2)
                for line in self.lines:
                    if line.startswith(prefix):
                        return line
                break
            self._pump(0.5)
        raise AssertionError(
            f"{self.name}: timeout waiting for {prefix!r}; lines={self.lines!r} "
            f"exit={self.proc.poll()}"
        )

    def wait_exit(self, timeout=10):
        return self.proc.wait(timeout=timeout)

    def kill(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dayo", required=True)
    parser.add_argument("--ctl", required=True)
    parser.add_argument("--fake", required=True)
    parser.add_argument("--config", required=True, help="path to shipped dayo.conf (sanity reference)")
    args = parser.parse_args()

    # The shipped example config must validate.
    result = subprocess.run([args.dayo, "--check", "--config", args.config], capture_output=True, text=True)
    check(result.returncode == 0, f"shipped dayo.conf validates: {result.stdout.strip()} {result.stderr.strip()}")

    tmp = tempfile.mkdtemp(prefix="dayo-it-")
    runtime = os.path.join(tmp, "runtime")
    os.mkdir(runtime, 0o700)
    conf_path = os.path.join(tmp, "test.conf")
    good_conf = (
        "[core]\n"
        "tags = 1 2 3\n"
        "xwayland = false\n"
        "new_is_master = true\n"
        "[layout]\n"
        "layout = tile\n"
        "mfact = 0.5\n"
        "nmaster = 1\n"
        "gaps_inner = 0\n"
        "gaps_outer = 0\n"
        "[bindings]\n"
        "$mod+q = close\n"
        "$mod+Return = spawn true\n"
    )
    with open(conf_path, "w") as fh:
        fh.write(good_conf)

    env = dict(os.environ)
    env.update(
        {
            "XDG_RUNTIME_DIR": runtime,
            "WAYLAND_DISPLAY": "dayo-it",
            "DAYO_SOCKET": os.path.join(runtime, "dayo.sock"),
            "DAYO_HEADLESS_OUTPUT": "1280x720",
        }
    )
    env.pop("DISPLAY", None)
    log_path = os.path.join(tmp, "dayo.log")
    log = open(log_path, "w")
    dayo = subprocess.Popen([args.dayo, "--config", conf_path], env=env, stdout=log, stderr=subprocess.STDOUT)
    clients = []

    def ctl(*words, expect_ok=True):
        result = subprocess.run(
            [args.ctl, *words], env=env, capture_output=True, text=True, timeout=10
        )
        if expect_ok:
            check(result.returncode == 0, f"dayoctl {' '.join(words)} ok (stderr: {result.stderr.strip()})")
        return result

    def query():
        return parse_query(ctl("query").stdout)

    def query_until(predicate, message, timeout=10):
        deadline = time.time() + timeout
        state = None
        while time.time() < deadline:
            state = query()
            if predicate(state):
                return state
            time.sleep(0.2)
        raise AssertionError(f"timeout: {message}; last state: {state}")

    def win(state, app_id):
        check(app_id in state["windows"], f"window {app_id} present")
        return state["windows"][app_id]

    try:
        # Wait for the IPC socket.
        deadline = time.time() + 30
        pinged = False
        while time.time() < deadline:
            result = subprocess.run([args.ctl, "ping"], env=env, capture_output=True, text=True, timeout=5)
            if result.returncode == 0 and "pong" in result.stdout:
                pinged = True
                break
            time.sleep(0.5)
        check(pinged, "dayoctl ping responds on headless dayo")

        state = query()
        check(state["current"] == "HEADLESS-1", f"current output is HEADLESS-1 ({state['current']})")
        check(state["outputs"]["HEADLESS-1"]["full"] == (0, 0, 1280, 720), "output is 1280x720")
        check(not state["windows"], "no windows initially")
        raw_query = ctl("query").stdout
        check(raw_query.startswith("format=2\n"), "dump format v2 header present")
        check("tagstate HEADLESS-1 tag=1" in raw_query, "per-tag state lines present")

        # Popup round-trip: a toplevel popup configures without disturbing the window list.
        pop = Client([args.fake, "--app-id", "app-pop", "--title", "Pop", "--popup"], env, "pop")
        clients.append(pop)
        pop.wait_for("POPUP_CONFIGURE")
        state = query_until(lambda s: "app-pop" in s["windows"], "popup parent window tracked")
        check(len(state["windows"]) == 1, "popup does not create a managed window")
        pop.kill()
        state = query_until(lambda s: len(s["windows"]) == 0, "popup client cleans up")

        # Spawn client A: single window fills the output.
        a = Client([args.fake, "--app-id", "app-a", "--title", "Alpha"], env, "A")
        clients.append(a)
        a.wait_for("MAP")
        state = query_until(lambda s: "app-a" in s["windows"], "app-a appears")
        wa = win(state, "app-a")
        check(wa["geo"] == (0, 0, 1280, 720), f"single window fills output: {wa['geo']}")
        check(state["focused"] == wa["id"], "first window is focused")

        # Spawn client B: new_is_master makes B the master, both half width.
        b = Client([args.fake, "--app-id", "app-b", "--title", "Beta"], env, "B")
        clients.append(b)
        b.wait_for("MAP")
        a.wait_for("CONFIGURE 640 720")
        state = query_until(
            lambda s: len(s["windows"]) == 2 and all(w["geo"] and w["geo"][2] == 640 for w in s["windows"].values()),
            "two tiled windows at half width",
        )
        check(state["focused"] == s_id(state, "app-b"), "newest window (master) is focused")
        check({w["geo"][0] for w in state["windows"].values()} == {0, 640}, "masters side by side")

        # focusstack cycles.
        ctl("focusstack", "next")
        state = query()
        check(state["focused"] == s_id(state, "app-a"), "focusstack next -> app-a")
        ctl("focusstack", "next")
        state = query()
        check(state["focused"] == s_id(state, "app-b"), "focusstack next wraps -> app-b")

        # Tiling-only: setlayout tile is a no-op; the layout stays "tile".
        ctl("setlayout", "tile")
        state = query()
        check(state["outputs"]["HEADLESS-1"]["layout"] == "tile", "query reports tile (tiling-only)")
        check(all(w["geo"][2] == 640 for w in state["windows"].values()), "still two half-width tiles")

        # Tags: view 2 hides everything, view 1 restores.
        ctl("setlayout", "tile")
        ctl("view", "2")
        state = query_until(
            lambda s: all(not w["visible"] for w in s["windows"].values()), "view 2 hides both windows"
        )
        check(state["focused"] is None, "no focus on empty tag")
        ctl("view", "1")
        state = query_until(
            lambda s: all(w["visible"] for w in s["windows"].values()), "view 1 restores windows"
        )

        # Tag the focused window (app-b after focusstacks) to tag 2, visit it, bring it back.
        ctl("focusstack", "next")
        state = query()
        focused_id = state["focused"]
        ctl("tag", "2")
        state = query()
        moved = [w for w in state["windows"].values() if w["id"] == focused_id][0]
        check(moved["tags"] == 0b010, f"focused window retagged to tag 2 (0x{moved['tags']:x})")
        check(not moved["visible"], "retagged window hidden on tag 1")
        ctl("view", "2")
        state = query_until(lambda s: s["focused"] == focused_id, "focus follows to tag 2")
        ctl("tag", "1")
        ctl("view", "1")
        state = query_until(
            lambda s: all(w["visible"] for w in s["windows"].values()), "window brought back to tag 1"
        )

        # Zoom the stack window into the master slot.
        ctl("focusstack", "next")
        state = query()
        stack_id = state["focused"]
        stack_app = [w["app_id"] for w in state["windows"].values() if w["id"] == stack_id][0]
        check(win(state, stack_app)["geo"][0] == 640, "stack window starts on the right")
        ctl("zoom")
        state = query()
        check(win(state, stack_app)["geo"][0] == 0, "zoomed window becomes master")

        # Floating a master pushes the other window full-width; geometry preserved.
        before = win(state, stack_app)["geo"]
        ctl("togglefloating")
        state = query()
        wf = win(state, stack_app)
        check(wf["floating"], "togglefloating marks the window floating")
        check(wf["geo"] == before, f"floating window keeps its geometry {wf['geo']} == {before}")
        ctl("togglefloating")
        state = query()
        check(not win(state, stack_app)["floating"], "togglefloating again re-tiles")

        # mfact resize.
        ctl("setmfact", "0.25")
        state = query_until(
            lambda s: any(w["geo"] and w["geo"][2] == 320 for w in s["windows"].values()),
            "setmfact 0.25 gives a 320px master",
        )
        ctl("setmfact", "0.5")

        # Layer shell: a 40px top bar with exclusive zone shrinks the usable area.
        layer = Client([args.fake, "--layer-top", "40"], env, "layer")
        clients.append(layer)
        layer.wait_for("LAYER_READY")
        layer.wait_for("LAYER_CONFIGURE 1280 40")
        state = query_until(
            lambda s: s["outputs"]["HEADLESS-1"]["usable"] == (0, 40, 1280, 680),
            "exclusive zone shrinks usable area to y=40 h=680",
        )
        layer.kill()
        state = query_until(
            lambda s: s["outputs"]["HEADLESS-1"]["usable"] == (0, 0, 1280, 720),
            "usable area restored after bar exits",
        )

        # Close via IPC: focused window receives close and exits.
        state = query()
        victim_app = [w["app_id"] for w in state["windows"].values() if w["id"] == state["focused"]][0]
        victim = a if victim_app == "app-a" else b
        ctl("close")
        victim.wait_for("CLOSE")
        check(victim.wait_exit() == 0, "closed client exits 0")
        state = query_until(lambda s: len(s["windows"]) == 1, "one window remains after close")
        survivor_app = "app-b" if victim_app == "app-a" else "app-a"
        check(survivor_app in state["windows"], "the other window survives")
        check(state["focused"] == s_id(state, survivor_app), "focus falls to the survivor")

        # Virtual keyboard: Super+q closes the survivor through the real binding path.
        survivor = b if victim_app == "app-a" else a
        keys = Client([args.fake, "--keys", "125,16"], env, "keys")
        keys.wait_for("KEYS_SENT", timeout=15)
        check(keys.wait_exit() == 0, "virtual keyboard client exits 0")
        survivor.wait_for("CLOSE", timeout=10)
        check(survivor.wait_exit() == 0, "Super+q binding closed the survivor")
        state = query_until(lambda s: len(s["windows"]) == 0, "no windows remain")

        # Reload: bad config is rejected (old config keeps working), good config reloads.
        with open(conf_path, "w") as fh:
            fh.write("[core]\nbogus_key = 1\n")
        result = ctl("reload", expect_ok=False)
        check(result.returncode == 1, f"bad reload rejected (rc={result.returncode}, stderr={result.stderr.strip()!r})")
        with open(conf_path, "w") as fh:
            fh.write(good_conf)
        ctl("reload")
        check(ctl("ping").stdout.strip() == "pong", "compositor still healthy after reloads")

        # Errors surface through dayoctl.
        result = ctl("dance", expect_ok=False)
        check(result.returncode == 1, "unknown action rejected")
        result = ctl("view", "99", expect_ok=False)
        check(result.returncode == 1, "out-of-range tag rejected")

        # Spawn through IPC works (true exits immediately).
        ctl("spawn", "true")
        time.sleep(0.3)
        check(dayo.poll() is None, "compositor alive after spawn")

        # Clean quit with no clients.
        ctl("quit")
        check(dayo.wait(timeout=15) == 0, "dayo exits 0 on quit")
        print(f"integration: all {CHECKS} checks passed")
        return 0
    finally:
        for client in clients:
            client.kill()
        if dayo.poll() is None:
            dayo.send_signal(signal.SIGTERM)
            try:
                dayo.wait(timeout=5)
            except subprocess.TimeoutExpired:
                dayo.kill()
        log.close()
        if os.environ.get("DAYO_IT_KEEP_LOG") != "1":
            try:
                with open(log_path) as fh:
                    tail = [ln for ln in fh if "EGL" not in ln and "GL_" not in ln][-40:]
                print("--- dayo log tail ---")
                print("".join(tail))
            except OSError:
                pass


def s_id(state, app_id):
    return state["windows"][app_id]["id"]


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (AssertionError, subprocess.TimeoutExpired) as exc:
        print(f"integration FAILED: {exc}", file=sys.stderr)
        sys.exit(1)
