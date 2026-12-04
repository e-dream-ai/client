#!/usr/bin/env python3
"""The client keeps its login when the server ends, rotates or refuses its session (#901).

Runs the server with --sessions, so it checks logins as the real one does: a session can be
refreshed once, and a request with an ended session gets a 401 that clears the cookie. The
client signs in with a test session instead of the API key. Checks:
- at launch it refreshes the session and uses the new one;
- a session the server rotates in a Set-Cookie on a good answer is used from then on (#656);
- an empty wos-session cookie is not taken for a session;
- when the session expires and requests on several threads are refused together, it is
  refreshed exactly once, no refresh is refused, every refused request is made again and
  answered, and the client stays signed in and playing.

The timing that makes the last one happen: each refresh takes REFRESH_DELAY seconds, and the
link is slow, so most dreams are still not cached when the session expires. The test then
asks for two uncached dreams and switches playlist, a moment apart: each needs a request on
a thread of its own, and the later ones are refused while the first refresh is under way.

    venv/bin/python auth_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"

The client opens a window, and the screen must stay unlocked.
"""
import argparse
import sys
import tempfile
import time

import harness as h
import server

DREAMS = 6
REFRESH_DELAY = 3.0
SLOW_LINK = 600_000  # Bytes a second: the set's larger dreams don't finish downloading.
SETTLE = 6  # Seconds for the retries after a refresh to finish.
SIGNED_OUT = ("Session refresh rejected", "Session token rejected", "No sealed session",
              "Auth refresh rejected by server", "session is invalid, wiping")


def session_of(event):
    cookie = event.get("cookie") or ""
    return cookie.partition("wos-session=")[2] or None


def api_calls(run, since=0.0):
    return [e for e in run.events("http")
            if e["path"].startswith("/api/v1/") and e["t"] >= since]


def make_requests(run, playlists):
    """Has the client call the API from several threads: a playlist switch (the playlist and
    its dreams' records), and dreams to stream (their download links)."""
    run.send("play_playlist", uuid=next(playlists))
    run.send("next")
    run.send("next")


def wait_for_call(run, since, what, wanted=lambda e: e["status"] == 200):
    def found():
        run.require_alive()
        return next((e for e in api_calls(run, since) if wanted(e)), None)
    return h.wait_for(what, found, 30)


def scenario(run):
    run.wait_until_ready()
    run.wait_until_playing()
    playlists = iter([server.playlist_uuid(n) for n in (2, 1, 2, 1, 2, 1, 2, 1)])

    # Launch.
    refreshes = run.events("refresh")
    h.check("At launch the client refreshed its session",
            len(refreshes) == 1 and refreshes[0]["old"] == server.FIRST_SESSION,
            f"{len(refreshes)} refreshes")
    current = refreshes[-1]["new"] if refreshes else None
    used = {session_of(e) for e in api_calls(run)}
    h.check("and used the new one for every call", used == {current}, f"used {sorted(map(str, used))}")

    # Rotation.
    began = time.time()
    run.control("rotate-session")
    make_requests(run, playlists)
    rotated = h.wait_for("the server to rotate the session",
                         lambda: run.require_alive() or run.events("session_rotated"), 30)[0]
    time.sleep(SETTLE)
    began = time.time()
    make_requests(run, playlists)
    call = wait_for_call(run, began, "a call after the rotation")
    newest = (run.events("refresh") + [rotated])
    newest = max(newest, key=lambda e: e["t"])["new"]
    h.check("A session rotated by Set-Cookie was used from then on",
            session_of(call) == newest, f"rotated to {rotated['new']}, then used {session_of(call)}")
    time.sleep(SETTLE)

    # An empty cookie.
    run.control("clear-cookie")
    began = time.time()
    make_requests(run, playlists)
    h.wait_for("the server to send an empty cookie",
               lambda: run.require_alive() or run.events("cookie_cleared"), 30)
    cleared = run.events("cookie_cleared")[0]
    time.sleep(SETTLE)
    began = time.time()
    make_requests(run, playlists)
    call = wait_for_call(run, began, "a call after the empty cookie", lambda e: True)
    h.check("An empty wos-session cookie was not taken for a session",
            session_of(call) == cleared["session"] and call["status"] == 200,
            f"then used {session_of(call)}, answered {call['status']}")
    time.sleep(SETTLE)

    # Expiry, with requests on several threads.
    cached = {p.stem for p in (run.data / "content" / "mp4").glob("*.mp4")}
    uncached = [u for u in run.dreams if u not in cached]
    if len(uncached) < 2:
        raise h.Failed(f"Only {len(uncached)} dreams left to download; the link is too fast")
    refreshes_before = len(run.events("refresh"))
    run.control("expire-sessions")
    expired_at = time.time()
    # The order matters. Commands are handled one at a time, and a playlist switch holds
    # that thread until its playlist arrives, so it goes last. play_dream hands the work to
    # other threads, each of which asks for a download link.
    for uuid in uncached[:2]:
        run.send("play_dream", uuid=uuid)
        time.sleep(0.3)
    run.send("play_playlist", uuid=next(playlists))
    refresh = h.wait_for("a refresh after the session expired",
                         lambda: run.require_alive() or run.events("refresh")[refreshes_before:], 30)[0]
    time.sleep(REFRESH_DELAY + SETTLE)
    make_requests(run, playlists)
    time.sleep(SETTLE)

    refused = [e for e in run.events("session_refused") if e["t"] >= expired_at]
    # Refused before the first refresh was answered: these waited for it, or raced it.
    together = [e for e in refused if e["t"] <= refresh["t"] + REFRESH_DELAY]
    h.check("Several requests were refused while the session was being refreshed",
            len(together) >= 2, f"{len(together)}: {', '.join(e['path'] for e in together)}")
    after = run.events("refresh")[refreshes_before:]
    h.check("The session was refreshed exactly once", len(after) == 1, f"{len(after)} refreshes")
    answered = {e["path"] for e in api_calls(run, expired_at) if e["status"] == 200}
    lost = sorted({e["path"] for e in refused} - answered)
    h.check("Every refused request was made again and answered", not lost, ", ".join(lost))
    last = api_calls(run, expired_at)[-1]
    h.check("The client went on with the refreshed session",
            session_of(last) == refresh["new"] and last["status"] == 200,
            f"last call used {session_of(last)}, answered {last['status']}")

    # The whole run.
    refused_refreshes = run.events("refresh_refused")
    h.check("No refresh was refused", not refused_refreshes,
            ", ".join(f"{e['session']} ({e['reason']})" for e in refused_refreshes))
    log = run.log_text()
    signs = [text for text in SIGNED_OUT if text in log]
    h.check("The client never treated its session as dead", not signs, "; ".join(signs))
    run.wait_until_playing()
    h.check("The client is still playing", True)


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

    work = tempfile.mkdtemp(prefix="infinidream-auth-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False, session=server.FIRST_SESSION,
                server_args=("--sessions", "--refresh-delay", str(REFRESH_DELAY),
                             "--dreams", str(DREAMS), "--media-rate", str(SLOW_LINK)))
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
