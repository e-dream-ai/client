#!/usr/bin/env python3
"""The client gives up on a server that has stopped answering, and carries on (#894).

A request to a server that accepts it and then says nothing used to wait a minute, three
times over, or for ever. Every request now has a limit (Network::Timeouts in Networking.h).
The server here holds one kind of request at a time without answering, and the test checks
how long the client waits, that it doesn't ask again at once, that it keeps playing
meanwhile, and that the same request works once the server answers again:
- a small API call, a dream's download link: dropped after 20 s without a byte;
- a large one, a playlist: dropped after 60 s, since a long playlist can take the server a
  while to prepare.

    venv/bin/python timeout_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"

Takes about two minutes. The client opens a window, and the screen must stay unlocked.
"""
import argparse
import re
import sys
import tempfile
import time
from datetime import datetime

import harness as h
import server

DREAMS = 6
SLOW_LINK = 600_000  # Bytes a second: the set's larger dreams don't finish downloading.
QUICK_STALL = 20  # kQuickTimeouts.stall
LARGE_STALL = 60  # kLargeTimeouts.stall
EARLY, LATE = 2, 8  # Seconds around the limit that still count as on time.
RETRY_AT_ONCE = 0.5  # A second request this soon after a timeout is a retry in the same call.
TIMED_OUT = re.compile(r"Transfer failed on a timeout: .*\(http://[^/]+(/\S+)\)")
LINE = re.compile(r"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) - \w+\]: (.*)$", re.M)


def log_lines(run, since):
    """(seconds since `since`, text) for each of the client's log lines after it."""
    lines = []
    for stamp, text in LINE.findall(run.log_text()):
        at = datetime.strptime(stamp, "%Y-%m-%d %H:%M:%S.%f").timestamp()
        if at >= since:
            lines.append((at - since, text))
    return lines


def stalled_request(run, name, path, limit, trigger, part):
    """Holds requests for `path`, has the client make one with trigger(), and checks it
    gives up after `limit` seconds, once, while playing; then that it works again."""
    stalls_before = len(run.events("stall"))
    run.stall(path)
    began = time.time()
    trigger()
    h.wait_for(f"the {name} request to reach the server",
               lambda: run.require_alive() or len(run.events("stall")) > stalls_before, 30)

    def timeouts():
        """(seconds since began, path) for each request of this kind the client gave up on."""
        found = []
        for at, text in log_lines(run, began):
            url = TIMED_OUT.search(text)
            if url and part in url[1]:
                found.append((at, url[1]))
        return found

    def gave_up():
        run.require_alive()
        return timeouts()
    # Other threads may ask for the same kind of thing: each request is timed by itself.
    requests = lambda: [e for e in run.events("stall")[stalls_before:] if part in e["path"]]
    try:
        at, path = h.wait_for(f"the client to give up on the {name}", gave_up, limit * 3 + 30)[0]
        asked = min(e["t"] - began for e in requests() if e["path"] == path)
        waited = at - asked
        h.check(f"The {name} request was dropped after about {limit} s",
                limit - EARLY <= waited <= limit + LATE, f"{waited:.1f} s")
    except h.Failed:
        h.check(f"The {name} request was dropped after about {limit} s", False,
                f"still waiting after {time.time() - began:.0f} s")

    # Asking again at once would wait as long again. A caller may try again later by
    # itself; what must not happen is the same request again the moment it times out.
    time.sleep(3)
    again = []
    for at, path in timeouts():
        again += [e["path"] for e in requests()
                  if e["path"] == path and 0 <= (e["t"] - began) - at < RETRY_AT_ONCE]
    h.check(f"It didn't ask for the {name} again at once", not again,
            f"{len(requests())} requests, {len(timeouts())} timeouts" +
            (f"; asked again: {', '.join(sorted(set(again)))}" if again else ""))

    beats = [b for b in run.heartbeats() if "frame" in b]
    h.check("The client kept playing meanwhile", run.alive() and len(beats) >= 3)

    run.release()
    answered_from = time.time()
    trigger()

    def answered():
        run.require_alive()
        return any(e["t"] >= answered_from and part in e["path"] and e["status"] == 200
                   for e in run.events("http"))
    try:
        h.wait_for(f"a {name} request to be answered", answered, 60)
        h.check(f"Once the server answered again, the {name} request worked", True)
    except h.Failed as failure:
        h.check(f"Once the server answered again, the {name} request worked", False, str(failure))
    run.wait_until_playing()


def scenario(run):
    run.wait_until_ready()
    run.wait_until_playing()

    cached = {p.stem for p in (run.data / "content" / "mp4").glob("*.mp4")}
    uncached = [u for u in run.dreams if u not in cached]
    if len(uncached) < 2:
        raise h.Failed(f"Only {len(uncached)} dreams left to download; the link is too fast")
    # The first, to stream a dream that isn't cached, needs its link; the second, on the
    # retry, is a different dream, so the client can't be answering from what it has.
    targets = iter(uncached)
    stalled_request(run, "download link", "/api/v1/client/dream/*", QUICK_STALL,
                    lambda: run.send("play_dream", uuid=next(targets)), "/url")

    playlists = iter([server.playlist_uuid(2), server.playlist_uuid(1)])
    stalled_request(run, "playlist", "/api/v1/client/playlist/*", LARGE_STALL,
                    lambda: run.send("play_playlist", uuid=next(playlists)), "/client/playlist/")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    work = tempfile.mkdtemp(prefix="infinidream-timeout-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    # A dream that ends while the next one's link is held stays on its last frame until
    # the client gives up on the link, which isn't a hang.
    run = h.Run(work, args.app, args.media_dir, screenshots=False,
                max_stuck=QUICK_STALL + LATE + 10,
                server_args=("--dreams", str(DREAMS), "--media-rate", str(SLOW_LINK)))
    try:
        run.start()
        scenario(run)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        h.verify_server(run, before, require_download=False)
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
