#!/usr/bin/env python3
"""Fullscreen keeps the display awake with one pair of power assertions, released on leaving
fullscreen (Mac only, code review M3).

Going fullscreen made its "Full Screen Video (e-dream)" assertions twice, once for the
toggle and again from windowWillEnterFullScreen:, and kept only the second pair's IDs. The
first pair was never released, so after leaving fullscreen the display could no longer go
to sleep by itself until the app quit.

Starts the client fullscreen and checks, with `pmset -g assertions`, that it holds exactly one
display-sleep and one system-sleep assertion. Then it clicks View > Exit Full Screen
through the Accessibility API and checks that both are gone. That half needs Accessibility
permission for the terminal (System Settings > Privacy & Security), and is skipped without
it. Half a minute.

    venv/bin/python power_assertion_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import re
import subprocess
import sys
import tempfile
import time

import harness as h

NAME = "Full Screen Video (e-dream)"
KINDS = ("PreventUserIdleDisplaySleep", "PreventUserIdleSystemSleep")


def assertions(pid):
    """How many of the client's fullscreen assertions of each kind pmset lists."""
    # Other processes' assertion names aren't always UTF-8.
    text = subprocess.run(["pmset", "-g", "assertions"], capture_output=True,
                          text=True, errors="replace").stdout
    counts = dict.fromkeys(KINDS, 0)
    for line in text.splitlines():
        found = re.match(r"\s*pid (\d+)\(.*?\): \[\w+\] [\d:]+ (\w+) named: \"(.*?)\"", line)
        if found and int(found[1]) == pid and found[3] == NAME and found[2] in counts:
            counts[found[2]] += 1
    return counts


def leave_fullscreen(pid):
    """Clicks View > Exit Full Screen, as a user would. False if Accessibility isn't allowed."""
    script = (f'tell application "System Events" to tell (first process whose unix id is {pid}) '
              'to click menu item "Exit Full Screen" of menu 1 of menu bar item "View" '
              'of menu bar 1')
    result = subprocess.run(["osascript", "-e", script], capture_output=True, text=True)
    if result.returncode != 0:
        print(f"Couldn't click Exit Full Screen: {result.stderr.strip()}", flush=True)
    return result.returncode == 0


def scenario(run):
    run.wait_until_ready()
    run.wait_until_playing()
    pid = run.client.pid
    one_each = dict.fromkeys(KINDS, 1)
    # The assertions are made when the fullscreen transition ends, a moment after launch.
    try:
        h.wait_for("the fullscreen assertions", lambda: assertions(pid) == one_each, 15)
    except h.Failed:
        pass
    counts = assertions(pid)
    h.check("Fullscreen holds one assertion of each kind", counts == one_each, str(counts))

    if not leave_fullscreen(pid):
        print("Skipped the check after leaving fullscreen", flush=True)
        return
    none = dict.fromkeys(KINDS, 0)
    try:
        h.wait_for("the assertions to be released", lambda: assertions(pid) == none, 15)
    except h.Failed:
        pass
    counts = assertions(pid)
    h.check("Leaving fullscreen releases them", counts == none, str(counts))
    run.require_alive()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    if sys.platform != "darwin":
        sys.exit("Mac only: the power assertions are made by the Mac window.")
    h.resolve_media(args)
    h.FULLSCREEN = True
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    work = tempfile.mkdtemp(prefix="infinidream-power-assertion-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False)
    try:
        run.start()
        scenario(run)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        # Short: the run can end before a download finishes, and downloads aren't its point.
        h.verify_server(run, before, require_download=False)
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
