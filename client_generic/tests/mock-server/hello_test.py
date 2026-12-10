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

    venv/bin/python hello_test.py --app .../LinuxBuild/build/infinidream [--case post|legacy]

About a minute and a half for both.
"""
import argparse
import json
import re
import shutil
import sys
import tempfile
import time

import harness as h

REFRESH_SECONDS = 8
STARTED = re.compile(r"starting playback(?: anyway)? for (\S+)")
DISLIKES = "/api/v1/client/user/dislikes"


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


CASES = {"post": post_case, "legacy": legacy_case}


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
