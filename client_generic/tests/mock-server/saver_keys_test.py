#!/usr/bin/env python3
"""The Windows screensaver opens no web page (security review C1).

A screensaver may be all that stands in front of a locked session, so whoever is at the
keyboard must not be able to start a browser from it. Three things did: the V key (the
dream's web page), Ctrl+R and Ctrl+B (the remote-control and playlists pages, straight from
the window procedure), and the remote control's "web" command. The playback keys (next,
previous, like, dislike, speed) are meant to work in the saver, and still do.

Starts the client as Windows starts a screensaver (/s), one fresh client per case:

  right    a Right arrow skips to the next dream and the saver stays up (the control: the
           playback keys still work)
  v        the V key is refused, and the saver stays up
  ctrl-r   Ctrl+R (the remote-control page) is refused, and the saver stays up
  web      the remote "web" command is refused, and the saver stays up

Windows only. The saver is fullscreen on every monitor, and any other key or the mouse
closes it, as it does any screensaver: hands off for the minute this takes.

    venv/Scripts/python saver_keys_test.py --app .../MSVC/Release/infinidream.exe
"""
import argparse
import ctypes
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

import harness as h

WM_KEYDOWN, WM_KEYUP = 0x0100, 0x0101
VK_CONTROL, VK_RIGHT = 0x11, 0x27
REFUSED = "running as the screensaver"  # In both of the client's refusals.
FRONTEND_URL = "https://example.invalid/saver-keys-test"
CASES = ["right", "v", "ctrl-r", "web"]


def client_window(pid):
    """The client's main window: its first visible top-level one."""
    user32 = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def visit(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True

    user32.EnumWindows(visit, 0)
    return found[0] if found else None


def press(hwnd, key, ctrl=False):
    """Posts a key press to the window. With ctrl, the Control key is first set down in the
    window thread's keyboard state, which is what GetKeyState reads there."""
    user32, kernel32 = ctypes.windll.user32, ctypes.windll.kernel32
    thread = user32.GetWindowThreadProcessId(hwnd, None)
    state = (ctypes.c_ubyte * 256)()
    if ctrl:
        user32.AttachThreadInput(kernel32.GetCurrentThreadId(), thread, True)
        user32.GetKeyboardState(state)
        state[VK_CONTROL] |= 0x80
        user32.SetKeyboardState(state)
    try:
        user32.PostMessageW(hwnd, WM_KEYDOWN, key, 0x00000001)
        time.sleep(0.5)
        user32.PostMessageW(hwnd, WM_KEYUP, key, 0xC0000001)
    finally:
        if ctrl:
            state[VK_CONTROL] &= 0x7F
            user32.SetKeyboardState(state)
            user32.AttachThreadInput(kernel32.GetCurrentThreadId(), thread, False)


def window_of(run):
    run.wait_until_playing()
    time.sleep(2)
    hwnd = client_window(run.client.pid)
    if not hwnd:
        raise h.Failed("The client has no visible window")
    return hwnd


def refused(run, what):
    try:
        h.wait_for(f"the client to refuse {what}", lambda: REFUSED in run.log_text(), 10)
        h.check(f"The saver refused {what}", True)
    except h.Failed:
        h.check(f"The saver refused {what}", False, f"no '{REFUSED}' in the log")
    run.require_alive()
    h.check("The saver is still up", True)


def scenario(run, name):
    run.wait_until_ready()
    hwnd = window_of(run)
    if name == "right":
        before = run.heartbeats()[-1]["current"]
        press(hwnd, VK_RIGHT)
        try:
            beat = h.wait_for("the next dream",
                              lambda: next((b for b in reversed(run.heartbeats())
                                            if b["current"] not in (before, "-")), None)
                              if run.alive() else run.require_alive(), 15)
            h.check("Right skipped to the next dream", True, f"{before[:8]} -> {beat['current'][:8]}")
        except h.Failed as failure:
            h.check("Right skipped to the next dream", False, str(failure))
        run.require_alive()
        h.check("The saver is still up", True)
    elif name == "v":
        press(hwnd, ord("V"))
        refused(run, "the V key")
    elif name == "ctrl-r":
        press(hwnd, ord("R"), ctrl=True)
        refused(run, "Ctrl+R")
    else:
        run.send("web")
        refused(run, "the web command")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="infinidream.exe")
    h.add_media_args(parser)
    parser.add_argument("--case", action="append", choices=CASES, help="run only these")
    parser.add_argument("--keep", action="store_true", help="keep the run folders even if they pass")
    args = parser.parse_args()
    if sys.platform != "win32":
        sys.exit("saver_keys_test.py is Windows only")
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    root = Path(tempfile.mkdtemp(prefix="infinidream-saver-keys-"))
    print(f"Run folder: {root}", flush=True)
    before = h.snapshot_real_installs()
    for name in args.case or CASES:
        print(f"\n== {name}", flush=True)
        run = h.Run(root / name, args.app, args.media_dir, screenshots=False, client_args=("/s",),
                    server_args=("--frontend-url", FRONTEND_URL))
        try:
            run.start()
            scenario(run, name)
        except h.Failed as failure:
            h.check(f"{name} scenario", False, str(failure))
        finally:
            run.stop()
        if run.client:
            h.verify_process(run)
    h.check("Real installs were not changed",
            not [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v])
    h.finish(root, args.keep)


if __name__ == "__main__":
    main()
