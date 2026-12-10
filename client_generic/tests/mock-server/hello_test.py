#!/usr/bin/env python3
"""Hello as a POST, at launch and every hour, with the NSFW setting and dislike sync (#1083, #1076).

Two cases, each a fresh client with the hourly refresh shortened to a few seconds
(INFINIDREAM_TEST_HELLO_REFRESH_SECONDS):

- `post`: the server has the POST (e-dream-ai/backend#550) and marks one dream NSFW, for an
  account that doesn't allow it. Checks launch sends `{"reason": "start"}` and never the GET or
  /client/quota, the NSFW dream is left out of the playlist and never plays, and the dislike
  list is fetched once (a first sync). Then, as if on the website, it dislikes a dream and
  allows NSFW: the next refresh (`"refresh"`) must fetch the dislikes again, record the dream,
  record the setting and filter the playlist again. A refresh with nothing changed must not
  fetch the list. Then it removes every dislike: the next refresh must leave the local list
  empty, which before #1076 read as a failed fetch and kept the old one.
- `legacy`: the server answers the POST with 404, as a backend from before it. Launch must
  fall back to the GET without taking the 404 for a rejected session (no session refresh), and
  the refresh to /client/quota.
  Then it plays the NSFW dream and turns NSFW off: the refresh must move on to another dream at
  once.
- `lost`: launches with a session the server doesn't know, and an account's state saved: NSFW
  allowed, a dislike and its time, a playlist. The session is dropped at launch, which signs
  out, so that state must go too, as at sign-out (#1076).
- `switch`: account A (NSFW allowed, one dislike) signs out, and account B (no NSFW, another
  dislike) signs in in place, with the test-only INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT until
  tests can drive the wizard. B must get its own NSFW setting, dislikes and playlist, with its
  own session on the requests and the socket.
- `signout`: signs out (the test-only `sign_out` event) while a refresh is held by the server,
  after the account changed to allow NSFW and dislike a dream. The reply comes after the sign-out
  forgot the account, and must be dropped: NSFW stays off, the dislike list stays empty, the
  NSFW dream doesn't play, and no more refreshes go out (#1076).

    venv/bin/python hello_test.py --app .../LinuxBuild/build/infinidream [--case post|legacy|lost|signout|switch]

About three and a half minutes for all five.
"""
import argparse
import json
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

import harness as h
import server

REFRESH_SECONDS = 8
STARTED = re.compile(r"starting playback(?: anyway)? for (\S+)")
DISLIKES = "/api/v1/client/user/dislikes"
HELLO = "/api/v1/client/hello"


def evicted(run):
    files = list(run.data.rglob("evicted_uuids.json"))
    if not files:
        return None
    listed = json.loads(files[0].read_text()).get("evictedUUIDs", [])
    # boost's ptree writes an empty list as "", which the client reads back as empty.
    return [] if listed == "" else listed


def dislike_fetches(run):
    return sum(e["path"] == DISLIKES for e in run.events("http"))


def refreshes(run):
    return [e for e in run.events("hello") if e.get("reason") == "refresh"]


def wait_for_refresh(run, after, what):
    """Waits for a refresh sent after time `after` to be answered and dealt with: the one after
    it, so the client has finished with it."""
    def two_more():
        run.require_alive()
        return len([e for e in refreshes(run) if e["t"] > after]) >= 2
    h.wait_for(what, two_more, REFRESH_SECONDS * 3 + 10)


def account(run, **fields):
    return run._control("/control/account", fields)


def wait_for_dream(run, description, accept, timeout=30):
    """Waits for a heartbeat after now whose current dream passes accept(uuid)."""
    sent = time.time()
    def arrived():
        run.require_alive()
        beats = run.heartbeats()
        beat = beats[-1] if beats else None
        return bool(beat and beat["time"] > sent and beat.get("current", "-") != "-"
                    and accept(beat["current"]))
    h.wait_for(description, arrived, timeout)


def saved_settings(run):
    return json.loads((run.data / "settings.json").read_text()).get("settings", {})


def post_case(args, dreams):
    uuids = list(dreams)
    nsfw = uuids[1]
    disliked = uuids[0]
    work = tempfile.mkdtemp(prefix="infinidream-hello-post-")
    print(f"Run folder: {work}; NSFW dream {nsfw[:8]}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False,
                server_args=("--nsfw-dream", nsfw),
                client_env={"INFINIDREAM_TEST_HELLO_REFRESH_SECONDS": str(REFRESH_SECONDS)})
    try:
        run.start()
        run.wait_until_playing()
        log = run.log_text
        hellos = run.events("hello")
        h.check("Launch sent POST Hello with reason start",
                bool(hellos) and hellos[0]["method"] == "POST" and hellos[0]["reason"] == "start",
                json.dumps(hellos[:1]))
        h.check("Never sent the GET Hello", all(e["method"] == "POST" for e in hellos))
        h.check("The NSFW dream was left out of the playlist", "left out 1 NSFW dreams" in log())
        h.wait_for("a first dislike sync", lambda: run.require_alive() or dislike_fetches(run) >= 1, 30)
        h.check("First Hello fetched the dislikes once (never synced)", dislike_fetches(run) == 1)

        # Nothing changed: refreshes don't fetch the list.
        wait_for_refresh(run, time.time(), "two refreshes")
        h.check("Refreshes with nothing changed didn't fetch the dislikes",
                dislike_fetches(run) == 1, f"{dislike_fetches(run)} fetches")
        h.check("The NSFW dream never played while not allowed",
                nsfw not in [m[1] for m in STARTED.finditer(log())])

        # Disliked on the website, and NSFW allowed.
        changed = time.time()
        account(run, dislikes=[disliked], nsfw=True)
        wait_for_refresh(run, changed, "refreshes after the account changed")
        h.check("The refresh fetched the dislikes again", dislike_fetches(run) == 2,
                f"{dislike_fetches(run)} fetches")
        h.check("The disliked dream is in the local list", evicted(run) == [disliked], str(evicted(run)))
        h.check("The refresh recorded NSFW allowed", "NSFW setting changed: allowed" in log())
        h.check("and filtered the playlist again", "Reloading the playlist: NSFW setting changed" in log())

        # Every dislike removed: an empty list clears the local one (#1076).
        cleared = time.time()
        account(run, dislikes=[])
        wait_for_refresh(run, cleared, "refreshes after the dislikes were removed")
        h.check("The refresh fetched the empty list", dislike_fetches(run) == 3,
                f"{dislike_fetches(run)} fetches")
        h.check("The local list is empty", evicted(run) == [], str(evicted(run)))

        # NSFW turned off while the NSFW dream plays: it moves on at once, not at its end.
        run.send("play_dream", uuid=nsfw)
        wait_for_dream(run, "the NSFW dream to play", lambda u: u == nsfw)
        turned_off = time.time()
        account(run, nsfw=False)
        wait_for_refresh(run, turned_off, "refreshes after NSFW was turned off")
        h.check("The refresh recorded NSFW not allowed", "NSFW setting changed: not allowed" in log())
        h.check("and moved on from the NSFW dream", "the current dream is hidden now; next" in log())
        wait_for_dream(run, "another dream to play", lambda u: u != nsfw)

        h.check("Every refresh was a POST", all(e["method"] == "POST" for e in refreshes(run)),
                f"{len(refreshes(run))} refreshes")
        quota = [e for e in run.events("http") if e["path"].startswith("/api/v1/client/quota")]
        h.check("Never asked /client/quota", not quota, f"{len(quota)} requests")
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        h.verify_server(run, before)
    return work


def legacy_case(args, dreams):
    work = tempfile.mkdtemp(prefix="infinidream-hello-legacy-")
    print(f"Run folder: {work}", flush=True)
    run = h.Run(work, args.app, args.media_dir, screenshots=False, server_args=("--legacy-hello",),
                client_env={"INFINIDREAM_TEST_HELLO_REFRESH_SECONDS": str(REFRESH_SECONDS)})
    try:
        run.start()
        run.wait_until_playing()
        hellos = run.events("hello")
        h.check("Launch tried the POST, then sent the GET",
                len(hellos) >= 2 and hellos[0].get("missing") and hellos[1]["method"] == "GET",
                json.dumps(hellos[:2]))
        refreshed = [e for e in run.events("http") if e["path"].startswith("/api/v2/auth/refresh")]
        h.check("The 404 wasn't taken for a rejected session", not refreshed,
                f"{len(refreshed)} session refreshes")
        h.check("Handshake succeeded", "Handshake with server successful" in run.log_text())

        def quota_asked():
            run.require_alive()
            return any(e["path"].startswith("/api/v1/client/quota") for e in run.events("http"))
        h.wait_for("the refresh to fall back to /client/quota", quota_asked, REFRESH_SECONDS * 2 + 10)
        h.check("The refresh fell back to /client/quota", True)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    # verify_server would count the POST's 404s as server errors, which here they are meant to be.
    if run.client:
        h.verify_process(run)
    return work


def signout_case(args, dreams):
    uuids = list(dreams)
    nsfw = uuids[1]
    disliked = uuids[0]
    work = tempfile.mkdtemp(prefix="infinidream-hello-signout-")
    print(f"Run folder: {work}; NSFW dream {nsfw[:8]}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False, session=server.FIRST_SESSION,
                server_args=("--sessions", "--nsfw-dream", nsfw),
                client_env={"INFINIDREAM_TEST_HELLO_REFRESH_SECONDS": str(REFRESH_SECONDS)})
    try:
        run.start()
        run.wait_until_playing()
        log = run.log_text
        h.wait_for("a first dislike sync", lambda: run.require_alive() or dislike_fetches(run) >= 1, 30)

        # The account changes on the website, and the next refresh is held.
        account(run, dislikes=[disliked], nsfw=True)
        run.stall(HELLO)
        held = lambda: [e for e in run.events("stall") if e["path"].startswith(HELLO)]
        h.wait_for("a refresh to be held", lambda: run.require_alive() or held(), REFRESH_SECONDS * 2 + 10)

        run.send("sign_out")
        h.wait_for("the sign-out to forget the account",
                   lambda: run.require_alive() or "Forgetting the account" in log(), 30)
        fetches = dislike_fetches(run)

        # Now the held refresh is answered, with NSFW allowed and a new dislike.
        run.control("release")
        h.wait_for("the held refresh to be answered",
                   lambda: run.require_alive() or run.events("stall_end"), 10)
        # Long enough to deal with the reply (and fetch the dislikes, were it applied), and for
        # another refresh, which mustn't come.
        time.sleep(REFRESH_SECONDS + 2)
        run.require_alive()

        h.check("The reply after the sign-out was dropped",
                "Hello: signed out while waiting for the reply; dropped" in log())
        h.check("NSFW wasn't recorded as allowed", "NSFW setting changed: allowed" not in log())
        content = saved_settings(run).get("content", {})
        h.check("The saved NSFW setting is off", content.get("nsfw_allowed") in (False, "false", None),
                str(content.get("nsfw_allowed")))
        h.check("The dislike time wasn't saved", not content.get("dislikes_updated_at"),
                str(content.get("dislikes_updated_at")))
        h.check("The dislikes weren't fetched after the sign-out", dislike_fetches(run) == fetches,
                f"{dislike_fetches(run) - fetches} more")
        h.check("The local dislike list is empty", not evicted(run), str(evicted(run)))
        # The server logs the held refresh as it answers it, at the release: count after that.
        answered = run.events("stall_end")[0]["t"]
        later = [e for e in refreshes(run) if e["t"] > answered + 0.5]
        h.check("No refresh was sent after the sign-out", not later, f"{len(later)} refreshes")
        h.check("The NSFW dream never played", nsfw not in [m[1] for m in STARTED.finditer(log())])
        h.check("It played the cache after signing out",
                "Initializing offline playlist on the player thread" in log())
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run, signed_out=True)
        h.verify_server(run, before)
    return work


def lost_case(args, dreams):
    uuids = list(dreams)
    nsfw = uuids[1]
    disliked = uuids[0]
    work = tempfile.mkdtemp(prefix="infinidream-hello-lost-")
    print(f"Run folder: {work}; NSFW dream {nsfw[:8]}", flush=True)
    before = h.snapshot_real_installs()
    # The account's dislike list, as the content folder keeps it.
    seed = Path(work) / "seed-content"
    seed.mkdir()
    (seed / "evicted_uuids.json").write_text(json.dumps({"evictedUUIDs": [disliked]}))
    run = h.Run(work, args.app, args.media_dir, screenshots=False, session="mock-session-99",
                seed_content=seed,
                server_args=("--sessions", "--nsfw-dream", nsfw),
                content_settings={"nsfw_allowed": True, "dislikes_updated_at": "2026-01-01T00:00:00Z",
                                  "current_playlist_uuid": "4f1c2b9e-0000-4000-8000-000000000000"})
    try:
        run.start()
        log = run.log_text
        # Signed out with nothing cached, it has nothing to play: wait for the forgetting.
        h.wait_for("the session to be dropped",
                   lambda: run.require_alive() or "Forgetting the account" in log(), 60)
        h.check("The session was dropped at launch", "Session lost (rejected at launch)" in log())
        saved = saved_settings(run).get("content", {})
        h.check("The saved NSFW setting is off", saved.get("nsfw_allowed") in (False, "false"),
                str(saved.get("nsfw_allowed")))
        h.check("The dislike time is cleared", not saved.get("dislikes_updated_at"),
                str(saved.get("dislikes_updated_at")))
        h.check("The playlist is cleared", not saved.get("current_playlist_uuid"),
                str(saved.get("current_playlist_uuid")))
        h.check("The local dislike list is empty", not evicted(run), str(evicted(run)))
        time.sleep(5)
        run.require_alive()
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run, signed_out=True)
        # Not verify_server: signed out from the start, the client opens no socket, and its
        # requests after the session is dropped carry the test's API key.
        sent = json.dumps(run.events("http"))
        h.check("Stored login was never sent",
                h.STORED_SESSION not in sent and h.STORED_KEY not in sent)
        changed = [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v]
        h.check("Real installs were not changed", not changed, ", ".join(changed))
    return work


SECOND_SESSION = "mock-session-100"  # Account B's, accepted by --extra-session.


def switch_case(args, dreams):
    uuids = list(dreams)
    nsfw = uuids[1]
    disliked_a, disliked_b = uuids[0], uuids[2]
    work = tempfile.mkdtemp(prefix="infinidream-hello-switch-")
    print(f"Run folder: {work}; NSFW dream {nsfw[:8]}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False, session=server.FIRST_SESSION,
                server_args=("--sessions", "--account-nsfw", "--nsfw-dream", nsfw,
                             "--extra-session", SECOND_SESSION),
                client_env={"INFINIDREAM_TEST_HELLO_REFRESH_SECONDS": str(REFRESH_SECONDS),
                            "INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT": SECOND_SESSION})
    try:
        run.start()
        run.wait_until_playing()
        log = run.log_text

        # Account A allows NSFW and dislikes one dream.
        changed = time.time()
        account(run, dislikes=[disliked_a])
        wait_for_refresh(run, changed, "account A's dislike to sync")
        h.check("Account A: NSFW allowed", saved_settings(run)["content"].get("nsfw_allowed") in (True, "true"))
        h.check("Account A: its dislike is in the local list", evicted(run) == [disliked_a], str(evicted(run)))

        # Sign out; account B, which doesn't allow NSFW and dislikes another dream, signs in.
        run.send("sign_out")
        h.wait_for("the sign-out to forget account A",
                   lambda: run.require_alive() or "Forgetting the account" in log(), 30)
        # Account A sends nothing after its sign-out: what comes later is account B's.
        b_starts = time.time()
        account(run, nsfw=False, dislikes=[disliked_b])
        h.wait_for("account B to sign in",
                   lambda: run.require_alive() or "Test run: signing in with" in log(), 20)
        h.wait_for("account B's playlist to load",
                   lambda: run.require_alive() or "Initializing online playlist"
                   in log().split("Test run: signing in with")[-1], 30)
        h.wait_for("account B's dislikes to sync", lambda: run.require_alive() or
                   any(e["path"] == DISLIKES and e["t"] > b_starts for e in run.events("http")), 20)
        time.sleep(2)

        after = log().split("Test run: signing in with")[-1]
        content = saved_settings(run).get("content", {})
        h.check("Account B: NSFW not allowed", content.get("nsfw_allowed") in (False, "false"),
                str(content.get("nsfw_allowed")))
        h.check("Account B: only its dislike is in the local list", evicted(run) == [disliked_b],
                str(evicted(run)))
        h.check("Account B: its dislike time was saved", bool(content.get("dislikes_updated_at")))
        h.check("Account B's playlist leaves the NSFW dream out", "left out 1 NSFW dreams" in after)
        hellos = [e for e in run.events("http") if e["path"] == HELLO and e["t"] > b_starts]
        h.check("Account B's Hello used its session",
                bool(hellos) and all(e["cookie"] == f"wos-session={SECOND_SESSION}" for e in hellos),
                f"{len(hellos)} Hellos")
        opens = run.events("ws_open")
        h.check("The socket reconnected with account B's session",
                len(opens) >= 2 and SECOND_SESSION in (opens[-1].get("cookie") or ""),
                f"{len(opens)} connections")
        h.check("The NSFW dream didn't play for account B",
                nsfw not in [m[1] for m in STARTED.finditer(after)])
        wait_for_refresh(run, time.time(), "account B's refreshes")
        h.check("Account B's refreshes come", True)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        h.verify_server(run, before)
    return work


CASES = {"post": post_case, "legacy": legacy_case, "lost": lost_case, "signout": signout_case,
         "switch": switch_case}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary")
    parser.add_argument("--case", choices=sorted(CASES), action="append",
                        help="run only this case; repeatable (default: all)")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folders even if they pass")
    args = parser.parse_args()
    if args.playlist:
        sys.exit("--playlist isn't supported: the test picks its own NSFW dream")
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    dreams = h.load_dreams(args.media_dir, 3, 900)
    works = []
    for name in args.case or sorted(CASES, reverse=True):
        print(f"== {name}", flush=True)
        works.append(CASES[name](args, dreams))
    passed = bool(h.results) and all(h.results)
    print(f"\n{sum(h.results)} of {len(h.results)} checks passed", flush=True)
    for work in works:
        if passed and not args.keep:
            shutil.rmtree(work)
        else:
            print(f"Artifacts kept in {work}", flush=True)
    sys.exit(0 if passed else 1)


if __name__ == "__main__":
    main()
