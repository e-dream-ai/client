#!/usr/bin/env python3
"""In shuffle mode, next always moves to a different dream (#1066).

Shuffle picked next at random from the dreams not yet in the play history. The dream on
screen right after a playlist starts isn't in the history yet, and after every dream has
played the history is cleared, so in both cases next could pick the dream already playing
and crossfade it into itself: on screen, next did nothing but restart the dream.
chaos_test.py caught it now and then ("next still works after the chaos").

Serves 4 dreams over an unlimited link and waits until all are downloaded, so streaming
plays no part. Turns shuffle on, then:
  1. starts the playlist again and sends next, ROUNDS times: each first next after a
     playlist starts had a 1 in 4 chance of picking the dream on screen;
  2. sends next NEXTS times in a row, which goes through several history resets.
Every next must change the dream. The client's log must also show no shuffle pick of the
current position, which catches a bad pick even when the heartbeats miss it. Without the
fix this fails nearly every run (each round alone fails 1 time in 4).

    venv/bin/python shuffle_next_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"

The client opens a window, and the screen must stay unlocked.
"""
import argparse
import re
import sys
import tempfile
import time

import harness as h
import server

DREAMS = 4
ROUNDS = 12    # playlist starts, each followed by one next
NEXTS = 12     # nexts in a row, through several shuffle history resets
CHANGE_TIMEOUT = 15  # s for next to change the dream; a crossfade takes 1 s
PLAY_TIMEOUT = 60

# preflight logs the position it starts from, then the shuffle pick.
SHUFFLE_PICK = re.compile(r"m_currentPosition: (\d+), forceNext: \d\)\n"
                          r"[^\n]*Shuffle mode - random position (\d+)")


def cached(run):
    folder = run.data / "content" / "mp4"
    return {p.stem for p in folder.glob("*.mp4")} if folder.exists() else set()


def latest(run):
    run.require_alive()
    beats = run.heartbeats()
    return beats[-1] if beats else None


def playing_since(run, sent):
    """Waits for three heartbeats after sent of one dream whose frames advance."""
    def playing():
        run.require_alive()
        beats = [b for b in run.heartbeats()[-4:] if b["time"] > sent]
        if (len(beats) >= 3 and all(b.get("current", "-") != "-" for b in beats)
                and beats[-1]["current"] == beats[-3]["current"]
                and beats[-1]["frame"] != beats[-3]["frame"]
                and beats[-1].get("transitioning") == "0"):
            return beats[-1]
        return None
    return h.wait_for("the dream to play", playing, PLAY_TIMEOUT)


def next_changes(run):
    """Sends next and returns (old, new) dream; new is None if it stayed on old."""
    now = latest(run)["current"]
    run.send("next")
    sent = time.time()

    def changed():
        beat = latest(run)
        if beat and beat["time"] > sent and beat.get("current", "-") not in ("-", now):
            return beat
        return None

    try:
        return now, h.wait_for("next to change the dream", changed, CHANGE_TIMEOUT)["current"]
    except h.Failed:
        return now, None


def scenario(run):
    run.wait_until_ready()
    run.wait_until_playing()
    h.check("Client is playing", True)

    def all_cached():
        run.require_alive()
        return set(run.dreams) <= cached(run)

    h.wait_for(f"the client to download all {len(run.dreams)} dreams", all_cached, 180)
    h.check("Every dream is on the local disk", True, f"{len(run.dreams)} dreams")

    start = len(run.log_text())
    run.send("shuffle")
    h.wait_for("shuffle mode", lambda: "Playback mode: Shuffle" in run.log_text()[start:], 10)
    h.check("Shuffle is on", True)

    stayed = []
    for i in range(ROUNDS):
        run.send("play_playlist", uuid=server.PLAYLIST_UUID)
        playing_since(run, time.time())
        old, new = next_changes(run)
        if new is None:
            stayed.append(old[:8])
    h.check(f"First next after a playlist start changed the dream, {ROUNDS} times",
            not stayed, f"stayed on {', '.join(stayed)}" if stayed else "")

    stayed = []
    for i in range(NEXTS):
        old, new = next_changes(run)
        if new is None:
            stayed.append(old[:8])
    resets = run.log_text()[start:].count("Shuffle mode - all dreams played, resetting history")
    h.check(f"{NEXTS} nexts in a row each changed the dream", not stayed,
            f"{len(stayed)} stayed ({', '.join(stayed)}); {resets} history resets" if stayed
            else f"{resets} history resets")

    picks = SHUFFLE_PICK.findall(run.log_text()[start:])
    same = sum(1 for current, pick in picks if current == pick)
    h.check("No shuffle pick chose the dream already playing", picks and not same,
            f"{same} of {len(picks)} picks did")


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

    work = tempfile.mkdtemp(prefix="infinidream-shuffle-next-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False,
                server_args=("--dreams", str(DREAMS), "--min-frames", "900"))
    try:
        run.start()
        scenario(run)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        h.verify_server(run, before)
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
