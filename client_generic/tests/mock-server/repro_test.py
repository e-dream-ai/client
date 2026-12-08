#!/usr/bin/env python3
"""Reproductions of client bugs found with the mock server (client#733), one fresh client per
case. Each case checks the right behavior, so it fails while the bug is there and stays as a
regression test once it's fixed. Mac only for now.

    venv/bin/python repro_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
    venv/bin/python repro_test.py --app ... --case previous-after-wrap
    venv/bin/python repro_test.py --list

Cases:
  seek-past-end        play_dream at a frame past the end must move on to another dream, not
                       sit on the last frame while "playing".
  seek-near-end        play_dream 10 frames before the end: the control for seek-past-end.
  previous-after-wrap  3 dreams, A next B next C next A next B: previous must go back to A. The
                       play history doubles as the back stack and is reset at the wrap.
  previous-two-dreams  2 dreams, A next B next A next B: previous must go back to A, not
                       restart B.
  switch-as-dream-ends play_dream an uncached dream over a slow link about 2 s before the
                       current dream ends, so the current one runs out of frames while the new
                       one buffers. The new dream must still fade in, not cut in: its crossfade
                       must take its full length, fading from the old dream's last frame. It
                       used to jump to the end on its first frame (#890). The old dream's
                       last frame must hold still, not stutter between two frames (#936).
  launch-metadata-stall
                       A fresh client resuming a dream at launch, with the server holding the
                       dream metadata request. The render loop must keep going while it waits:
                       the playlist used to be parsed, and its metadata fetched, on the render
                       thread, which on the Mac is the main thread, so the app froze and macOS
                       killed it (#913).
  preload-at-sign-in   A client that started offline (the server's sign-in answered 503) and
                       plays its cache signs in while it is preloading the next dream. The
                       playlist set up on sign-in dropped the preload but left it marked in
                       progress, so the dream froze on its last frame for good while the
                       player paused and unpaused every frame, pinging the server each time:
                       ~240 pings a second, which took the real server down (#1047). Playback
                       must move on, with no more than a few pings a second.
  previous-empty-playlist
                       play_playlist to a playlist whose dreams the server has no records for,
                       so the client's playlist is empty, then previous. Must not crash:
                       getPreviousDream returns null for an empty playlist, and ReturnToPrevious
                       used it without checking (#914).
  previous-at-launch   previous while the server holds the launch hello, so no playlist has
                       been loaded yet, on a client with dreams cached from a warm-up run (#914).
"""
import argparse
import re
import sys
import tempfile
import time
from pathlib import Path

import harness as h
import server

COMMAND_TIMEOUT = 15
MOVE_ON_TIMEOUT = 20  # for the client to leave a dream after seeking to or past its end


def current(run):
    run.require_alive()
    beats = run.heartbeats()
    return beats[-1] if beats else {}


def full(run, short):
    found = [u for u in run.dreams if u.startswith(short or "-")]
    return found[0] if len(found) == 1 else short


def wait_for_dream(run, description, accept, timeout=COMMAND_TIMEOUT):
    sent = time.time()
    def arrived():
        beat = current(run)
        uuid = full(run, beat.get("current"))
        return beat if beat and beat["time"] > sent and uuid in run.dreams and accept(uuid) else None
    return h.wait_for(description, arrived, timeout)


def names(run):
    return {u: "ABCDEFG"[i] for i, u in enumerate(run.dreams)}


def wait_until_all_cached(run):
    """Waits until every served dream is downloaded, so a natural end has somewhere to go
    (natural transitions only go to cached dreams, by design)."""
    mp4 = run.data / "content" / "mp4"
    h.wait_for("every dream to be cached",
               lambda: run.require_alive() or len(list(mp4.glob("*.mp4"))) >= len(run.dreams), 120)


def seek(run, frames_from_end):
    """play_dream the dream after the current one at frames_from_end from its end (negative is
    past it). The requested dream must appear, then the client must move on."""
    run.wait_until_ready()
    start = full(run, run.wait_until_playing()["current"])
    wait_until_all_cached(run)
    start = full(run, current(run).get("current"))
    target = next(u for u in run.dreams if u != start)
    frames = run.dream_frames[target]
    frame = frames - frames_from_end
    print(f"play_dream {target[:8]} ({frames} frames) at frame {frame}", flush=True)
    offset = len(run.log_text())
    run.send("play_dream", uuid=target, frameNumber=frame)
    # The log, not the 1 Hz heartbeat: a dream seeked near its end is on screen for under a second.
    logged = lambda text: run.require_alive() or text in run.log_text()[offset:]
    try:
        h.wait_for("the requested dream to start", lambda: logged(f"starting playback for {target}"),
                   COMMAND_TIMEOUT)
        h.check(f"play_dream at frame {frame} of {frames} showed the requested dream", True)
    except h.Failed:
        beat = current(run)
        why = "the decoder found no frames there" if logged(
            f"Decoder ended with no frames available for {target}") else "it never started"
        h.check(f"play_dream at frame {frame} of {frames} showed the requested dream", False,
                f"{why}; still on {beat.get('current', '?')[:8]}, the dream before")
        return
    try:
        h.wait_for("the client to move on", lambda: logged(f"Finished dream {target}"), MOVE_ON_TIMEOUT)
        h.check(f"Moved on after play_dream at frame {frame} of {frames}", True,
                f"now {current(run).get('current', '?')[:8]}")
    except h.Failed:
        beat = current(run)
        h.check(f"Moved on after play_dream at frame {frame} of {frames}", False,
                f"still on {beat.get('current', '?')[:8]} at frame {beat.get('frame')} after "
                f"{MOVE_ON_TIMEOUT} s, paused={beat.get('paused')} buffering={beat.get('buffering_pause')}")


def previous_after_nexts(run, nexts):
    """Sends next `nexts` times, then previous, and checks previous went back to the dream
    shown before the current one."""
    run.wait_until_ready()
    letter = names(run)
    order = [full(run, run.wait_until_playing()["current"])]
    for number in range(nexts):
        time.sleep(2)
        run.send("next")
        beat = wait_for_dream(run, f"next #{number + 1} to change the dream", lambda u: u != order[-1])
        order.append(full(run, beat["current"]))
    time.sleep(2)
    run.send("previous")
    try:
        beat = wait_for_dream(run, "previous to change the dream", lambda u: u != order[-1])
        went = full(run, beat["current"])
    except h.Failed:
        went = order[-1]
    path = " -> ".join(letter.get(u, u[:8]) for u in order)
    h.check("previous went back to the dream shown before", went == order[-2],
            f"{path}, previous -> {letter.get(went, went[:8])}"
            + ("" if went == order[-2] else f", expected {letter.get(order[-2])}"))


SWITCH_LEAD_SECONDS = 2.0  # how long before the current dream's end to send play_dream
SWITCH_SLOW_RATE = 8 * 1024  # bytes a second: the new dream's first frames take far longer


def switch_as_dream_ends(run):
    """With zero quota only the streamed first dream A is cached. Near A's end, slows the link
    and sends play_dream for uncached B, so A runs out of frames while B buffers. Then restores
    the link so B can start, and checks B's crossfade ran its full length."""
    run.wait_until_ready()
    a = full(run, run.wait_until_playing()["current"])
    b = next(u for u in run.dreams if u != a)
    frames = run.dream_frames[a]

    def frame_of(beat):
        return int(beat["frame"].split("/")[0])

    def rate_and_frame():
        beats = [x for x in run.heartbeats() if full(run, x.get("current")) == a and "frame" in x]
        if len(beats) < 3 or beats[-1]["time"] - beats[0]["time"] < 2:
            return None
        rate = (frame_of(beats[-1]) - frame_of(beats[0])) / (beats[-1]["time"] - beats[0]["time"])
        return (rate, beats[-1]) if rate > 0 else None
    rate, _ = h.wait_for(f"{a[:8]}'s frame rate", lambda: run.require_alive() or rate_and_frame(), 30)
    near = frames - int(SWITCH_LEAD_SECONDS * rate)
    print(f"{a[:8]} plays at {rate:.0f} frames/s; waiting for frame {near} of {frames}", flush=True)
    def near_end():
        found = run.require_alive() or rate_and_frame()
        return found and frame_of(found[1]) >= near
    h.wait_for(f"{a[:8]} to near its end", near_end, frames / rate + 10)

    offset = len(run.log_text())
    run.set_media_rate(SWITCH_SLOW_RATE)
    print(f"play_dream {b[:8]} (uncached) at {SWITCH_SLOW_RATE // 1024} KB/s", flush=True)
    run.send("play_dream", uuid=b)
    log = lambda: run.require_alive() or run.log_text()[offset:]
    ran_out = f"marking dream {a} as finished"
    started = f"starting playback for {b}"
    try:
        h.wait_for(f"{a[:8]} to run out of frames", lambda: ran_out in log() or started in log(),
                   SWITCH_LEAD_SECONDS + 10)
    finally:
        run.set_media_rate(0)
    h.wait_for(f"{b[:8]} to start", lambda: started in log(), COMMAND_TIMEOUT)
    text = log()
    h.check(f"{a[:8]} ran out of frames while {b[:8]} buffered (the setup)",
            0 <= text.find(ran_out) < text.find(started),
            "it did" if 0 <= text.find(ran_out) < text.find(started) else
            f"{b[:8]} was ready first, so this run didn't reproduce the case")
    done = h.wait_for(f"{b[:8]}'s crossfade to finish", lambda: re.search(
        r"Crossfade to " + re.escape(b) + r" done: ([\d.]+)s of ([\d.]+)s", log()), COMMAND_TIMEOUT)
    took, planned = float(done[1]), float(done[2])
    # A cut ends the fade on the frame it starts; held or not, a real fade takes its length.
    h.check(f"{b[:8]} faded in rather than cutting in", took >= 0.8 * planned,
            f"the crossfade took {took:.2f}s of {planned:.2f}s")
    # The held frame must stay still (#936). A's clock used to keep running, so every frame
    # period it tried for a frame, failed and logged this again, and the cubic blend slid
    # toward the next frame and snapped back: a 20 Hz stutter for the rest of the fade.
    tries = log().count(ran_out)
    h.check(f"{a[:8]}'s last frame held still through the fade", tries == 1,
            f"it ran out {tries} times" + ("" if tries == 1 else
                                           ", once a frame period: its clock kept running"))
    wait_for_dream(run, f"the client to settle on {b[:8]}", lambda u: u == b)


STALL_SECONDS = 10  # how long launch-metadata-stall watches the render loop while the server holds
MAX_RENDER_GAP = 3.0  # seconds without a heartbeat that count as a frozen render loop


def wait_for_event(run, kind, path, timeout):
    """Waits for the server to log a kind ("stall", ...) event for this API path, and returns it.
    Only checks the client is still running, not the hang watchdog: a hang is what some cases
    look for, and they report it themselves."""
    def logged():
        if not run.alive():
            raise h.Failed(f"Client exited with {run.client.returncode}")
        return next((e for e in run.events(kind) if e["path"].split("?")[0] == path), None)
    return h.wait_for(f"the server to {kind} {path}", logged, timeout)


def render_gaps(run, since, until):
    """The longest time without a heartbeat between since and until, and when it started."""
    times = [since] + [b["time"] for b in run.heartbeats() if since < b["time"] < until] + [until]
    gap, start = max((b - a, a) for a, b in zip(times, times[1:]))
    return gap, start


def launch_metadata_stall(run):
    """The server holds the metadata request a fresh client makes while setting up its playlist
    at launch. The render loop (the heartbeat) must keep going; then the server answers and the
    client must play."""
    held = wait_for_event(run, "stall", "/api/v1/client/dream", 60)
    print(f"Server is holding {held['method']} {held['path']}; watching the render loop "
          f"for {STALL_SECONDS} s", flush=True)
    time.sleep(STALL_SECONDS)
    # The gap is measured up to now, before sampling: gdb on Linux stops every thread while it
    # takes the stacks, which is itself a gap of several seconds in an ASan build.
    until = time.time()
    gap, start = render_gaps(run, held["t"], until)
    # The watchdog can't see this: the render loop stops before its first heartbeat.
    stacks = run.sample_stacks("stall")
    where = ""
    if stacks and stacks.exists():
        text = stacks.read_text(errors="replace")
        main = text.split("Thread_", 2)[1] if text.count("Thread_") >= 2 else text
        if "FetchDreamsMetadataBatch" in main and "drawInMTKView" in main:
            where = f"; the main thread is in FetchDreamsMetadataBatch under drawInMTKView ({stacks.name})"
    h.check("Render loop kept going while the server held the dream metadata", gap < MAX_RENDER_GAP,
            f"longest gap without a heartbeat {gap:.1f} s, from {start - held['t']:+.1f} s after "
            f"the request was held{where}")
    run.release()
    try:
        def playing():
            if not run.alive():
                raise h.Failed(f"Client exited with {run.client.returncode}")
            beats = [b for b in run.heartbeats() if b["time"] > until
                     and b.get("current", "-") != "-" and "frame" in b]
            return len(beats) >= 3 and beats[-1]["frame"] != beats[-3]["frame"]
        h.wait_for("the client to play once the server answers", playing, 60)
        h.check("Client played once the server answered", True)
    except h.Failed as failure:
        h.check("Client played once the server answered", False, str(failure))


AFTER_PREVIOUS_SECONDS = 5  # how long to watch the client after previous


def send_previous_and_watch(run, situation):
    offset = len(run.log_text())
    run.send("previous")
    time.sleep(AFTER_PREVIOUS_SECONDS)
    survived = run.alive()
    log = run.log_text()[offset:]
    if survived:
        detail = "it did"
    else:
        detail = f"client exited with {h.describe_exit(run.client.returncode)}"
        if "RECEIVED SIGSEGV" in log:
            detail += " (segfault; the log says RECEIVED SIGSEGV)"
    h.check(f"Client survived previous {situation}", survived, detail)
    return survived


def previous_empty_playlist(run):
    """Switches to a playlist whose dreams have no records, so the client keeps none of them,
    then sends previous."""
    run.wait_until_ready()
    run.wait_until_playing()
    unknown = server.UNKNOWN_PLAYLIST
    offset = len(run.log_text())
    run.send("play_playlist", uuid=unknown)
    h.wait_for("the client to switch to the empty playlist",
               lambda: run.require_alive() or unknown in run.log_text()[offset:], COMMAND_TIMEOUT)
    time.sleep(2)  # for the switch to be applied on the player thread
    send_previous_and_watch(run, "on an empty playlist")


def warm_cache(root, app, media_dir, dreams, cache_all=False):
    """Runs a client until it has cached a dream (cache_all: every dream) and quits it, and
    returns its content folder, for a case that needs a client launched with dreams already on
    disk."""
    run = h.Run(root, app, media_dir, screenshots=False, server_args=("--dreams", str(dreams)))
    mp4 = run.data / "content" / "mp4"
    want = dreams if cache_all else 1
    try:
        run.start()
        run.wait_until_ready()
        h.wait_for(f"{want} dream(s) to be cached",
                   lambda: run.require_alive() or len(list(mp4.glob("*.mp4"))) >= want, 180)
    finally:
        run.stop()
    if not run.quit_cleanly or not (run.data / "content" / "diskcached.json").exists():
        raise h.Failed("The warm-up client didn't quit cleanly with its cache saved")
    print(f"Warm-up client cached {len(list(mp4.glob('*.mp4')))} dreams", flush=True)
    return run.data / "content"


def previous_at_launch(run):
    """Sends previous while the server holds the launch hello, before any playlist is loaded,
    on a client with dreams cached from an earlier run. (With nothing cached the null dream's
    uuid is never read, so a fresh client survives.)"""
    def connected():
        run.require_alive()
        return any(e["data"].startswith("40/remote-control") for e in run.events("ws_recv"))
    wait_for_event(run, "stall", "/api/v1/client/hello", 60)
    h.wait_for("the client's socket to connect", connected, 60)
    time.sleep(1)  # for the namespace connect to be acknowledged
    if send_previous_and_watch(run, "before the playlist loaded"):
        run.release()
        run.wait_until_playing()


PING = '42/remote-control,["ping"'
MAX_PINGS_PER_SECOND = 5
SIGN_IN_PRELOAD_WAIT = 15  # the client gives up on a held refresh after 20 s without a byte
MOVE_ON_AFTER_SIGN_IN = 60


def max_pings_per_second(run, since):
    times = sorted(e["t"] for e in run.events("ws_recv") if e["t"] >= since and e["data"].startswith(PING))
    return h.peak_per_second(times)


def preload_at_sign_in(run):
    """The server answered the launch refresh 503, so the client started offline on its cache
    and will retry in 60 s. Holds that retry until the client starts preloading the next
    dream, then lets it through, so the sign-in sets up the playlist mid-preload."""
    h.wait_for("the launch refresh to fail", lambda: run.require_alive() or run.events("refresh_unavailable"), 60)
    run.stall("/api/v2/auth/refresh")
    run.wait_until_playing()
    held = wait_for_event(run, "stall", "/api/v2/auth/refresh", 120)
    offset = len(run.log_text())
    print("Server is holding the sign-in retry; waiting for a preload", flush=True)
    try:
        h.wait_for("a preload of the next dream", lambda: run.require_alive() or
                   "Preloading initiated for" in run.log_text()[offset:], SIGN_IN_PRELOAD_WAIT)
    except h.Failed as failure:
        run.release()
        raise h.Failed(f"Setup: no preload began while the retry was held ({failure})")
    run.release()
    h.wait_for("the signed-in playlist to be set up", lambda: run.require_alive() or
               "Initializing online playlist on the player thread" in run.log_text()[offset:], 30)
    log = run.log_text()[offset:]
    before_init = log[:log.index("Initializing online playlist on the player thread")]
    since_preload = before_init[before_init.rindex("Preloading initiated for"):]
    h.check("Setup: the signed-in playlist was set up mid-preload",
            "transition complete" not in since_preload)
    signed_in = time.time()
    resumed = h.wait_for("a heartbeat after signing in",
                         lambda: run.require_alive() or latest_current(run, signed_in), 10)

    def moved_on():
        run.require_alive()
        current = latest_current(run, signed_in)
        return current and current != resumed
    try:
        h.wait_for("playback to move on from the resumed dream", moved_on, MOVE_ON_AFTER_SIGN_IN)
        h.check("Playback moved on after signing in mid-preload", True)
    except h.Failed as failure:
        h.check("Playback moved on after signing in mid-preload", False,
                f"still on {resumed}: {failure}")
    peak = max_pings_per_second(run, held["t"])
    h.check(f"No more than {MAX_PINGS_PER_SECOND} pings in any second", peak <= MAX_PINGS_PER_SECOND,
            f"peak {peak} a second")


def latest_current(run, since):
    beats = [b for b in run.heartbeats() if b["time"] > since and b.get("current", "-") != "-"]
    return beats[-1]["current"] if beats else None


# name: (dreams served, scenario, extra server options, settings for a fresh client)
CASES = {
    "seek-past-end": (3, lambda run: seek(run, -50), ()),
    "seek-near-end": (3, lambda run: seek(run, 10), ()),
    "previous-after-wrap": (3, lambda run: previous_after_nexts(run, 4), ()),
    "previous-two-dreams": (2, lambda run: previous_after_nexts(run, 3), ()),
    # Zero quota, so the background downloader leaves B uncached.
    "switch-as-dream-ends": (3, switch_as_dream_ends, ("--quota", "0")),
    # Resume, so launch takes SetPlaylistAtDream as in the report; nothing is cached yet, so the
    # playlist's metadata must be fetched.
    "launch-metadata-stall": (3, launch_metadata_stall,
                              ("--stall", "/api/v1/client/dream=0"), "resume"),
    # Fast playback (dreams of ~15 s) and long fades, so a preload starts while the sign-in
    # retry is held.
    "preload-at-sign-in": (3, preload_at_sign_in,
                           ("--sessions", "--refresh-unavailable", "1", "--transition-time", "6"),
                           "warm-cache-offline"),
    "previous-empty-playlist": (3, previous_empty_playlist, ("--unknown-playlist",)),
    "previous-at-launch": (3, previous_at_launch, ("--stall", "/api/v1/client/hello=0"),
                           "warm-cache"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--case", action="append", choices=list(CASES), help="run only these")
    parser.add_argument("--list", action="store_true", help="list the cases")
    parser.add_argument("--keep", action="store_true", help="keep the run folders even if they pass")
    args = parser.parse_args()
    if args.list:
        print("\n".join(CASES))
        return
    if not args.app:
        parser.error("--app is required")
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    root = Path(tempfile.mkdtemp(prefix="infinidream-repro-"))
    print(f"Run folder: {root}", flush=True)
    before = h.snapshot_real_installs()
    for name in args.case or list(CASES):
        dreams, body, server_args, *settings = CASES[name]
        print(f"\n== {name}", flush=True)
        # The previous-* cases count on exactly this many dreams, so the nexts wrap around.
        # --playlist serves the whole playlist instead.
        if h.PLAYLIST and name.startswith("previous-"):
            print(f"SKIP  {name}: needs exactly {dreams} dreams, so it can't run with --playlist",
                  flush=True)
            continue
        content_settings = seed = session = None
        player_settings = {}
        if settings and settings[0].startswith("warm-cache"):
            try:
                seed = warm_cache(root / f"{name}-warm-up", args.app, args.media_dir, dreams,
                                  cache_all=settings == ["warm-cache-offline"])
            except h.Failed as failure:
                h.check(f"{name} warm-up", False, str(failure))
                continue
        if settings in (["resume"], ["warm-cache-offline"]):
            first = h.first_dream(args.media_dir, h.load_dreams(args.media_dir, dreams, 900))
            content_settings = h.resume_settings(first["uuid"], 0)
        if settings == ["warm-cache-offline"]:
            session = server.FIRST_SESSION
            player_settings = {"perceptual_fps": 60}
        # A stuck frame is what seek-past-end looks for, so give the hang check room.
        run = h.Run(root / name, args.app, args.media_dir, screenshots=False,
                    max_stuck=MOVE_ON_TIMEOUT + 10, server_args=("--dreams", str(dreams), *server_args),
                    content_settings=content_settings, seed_content=seed, session=session,
                    player_settings=player_settings)
        try:
            run.start()
            body(run)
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
