#!/usr/bin/env python3
"""A quick drop of the server connection shows no indicator; a long one does (#1050).

The red Server indicator showed on the first frame the websocket was down, so a harmless
bounce, such as a server deploy, flashed it red, then green. It now shows only once the
connection has been down for 60 s, and the green "back" flash only if red showed.

One client. The server drops its socket and refuses it:

  short     for 15 s: the client reconnects, and no indicator shows
  long      for 80 s: Server shows once it has been down 60 s, and green once it's back

The test reads the client's log lines for this. Network works the same way with 10 s, but a
test can't take the network away. About three and a half minutes.

    venv/bin/python server_bounce_test.py --app .../infinidream
"""
import argparse
import re
import sys
import tempfile
import time
from pathlib import Path

import harness as h

SHORT = 15
LONG = 80
DELAY = 60
SHOWN = re.compile(r"Server indicator shown: the server connection has been down for (\d+) s")
BACK = re.compile(r"Server connection back after ([\d.]+) s(: too short for the Server indicator)?")


def connections(run):
    return run.log_text().count("WebSocket connected successfully")


def drop(run, seconds):
    """Drops the socket for seconds; returns the log's lines from then on, once it's back."""
    before_log = len(run.log_text())
    before = connections(run)
    closed = run.drop_sockets(seconds)
    h.check(f"{seconds} s drop: the server closed the client's socket", closed == 1, f"{closed}")
    h.wait_for("the client to reconnect", lambda: run.require_alive() or connections(run) > before,
               seconds + 60)
    time.sleep(2)  # The render loop notices on its next connectivity check.
    return run.log_text()[before_log:]


def scenario(run):
    run.wait_until_ready()
    run.wait_until_playing()
    h.wait_for("the socket to connect", lambda: connections(run) > 0, 30)

    text = drop(run, SHORT)
    h.check(f"{SHORT} s drop: no Server indicator", not SHOWN.search(text),
            (SHOWN.search(text) or [""])[0])
    back = BACK.search(text)
    h.check(f"{SHORT} s drop: the client saw it go and come back, too short to show",
            bool(back and back.group(2)), back[0] if back else "no 'back' line")
    refused = len(run.events("ws_refused"))
    h.check(f"{SHORT} s drop: the client tried to reconnect while refused", refused > 0,
            f"{refused} refused")

    text = drop(run, LONG)
    shown = SHOWN.search(text)
    h.check(f"{LONG} s drop: Server shows", bool(shown), shown[0] if shown else "no 'shown' line")
    if shown:
        h.check(f"{LONG} s drop: only once it has been down {DELAY} s",
                DELAY <= int(shown.group(1)) <= DELAY + 2, f"{shown.group(1)} s")
    back = BACK.search(text)
    h.check(f"{LONG} s drop: the client saw it come back, after the indicator",
            bool(back and not back.group(2) and float(back.group(1)) >= DELAY),
            back[0] if back else "no 'back' line")
    run.require_alive()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    root = Path(tempfile.mkdtemp(prefix="infinidream-server-bounce-"))
    print(f"Run folder: {root}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(root / "run", args.app, args.media_dir, screenshots=False)
    try:
        run.start()
        scenario(run)
    except h.Failed as failure:
        h.check("scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
    h.check("Real installs were not changed",
            not [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v])
    h.finish(root, args.keep)


if __name__ == "__main__":
    main()
