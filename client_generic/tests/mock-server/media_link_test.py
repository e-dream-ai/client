#!/usr/bin/env python3
"""A dream's download link from the server is only followed if it's a web link (#1008).

The client asks the server for a link to each dream's video and used whatever came back.
libcurl took any protocol it was built with (file, ftp, smb and more on Windows and with a
system libcurl), and the decoder opened anything that didn't start with http as a local
file. So a server, or whoever answered in its place, could have the client read a local
file into its cache, or open a network share, which on Windows sends the user's login.

The server sends a hostile link for the last of its three dreams, one fresh client per case:

  path      the path of a local file
  file-url  a file: URL to the same file

The file is a copy of that dream's own video, so a client that did keep what it read would
end up with a video in its cache that passes the md5 check, without a single media request.
Each case checks that the client refuses the link where it arrives, that the dream's video
never reaches the cache, and that the other dreams play. About half a minute.

Before the fix, on Windows, libcurl rejected the bare path as a URL but opened and read the
file: URL; the download then failed only because a file has no HTTP status.

    venv/bin/python media_link_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import shutil
import sys
import tempfile
import time
from pathlib import Path

import harness as h

REFUSED = "Not using the link for dream"
REFUSE_TIMEOUT = 60
# How long a client that does follow the link gets to copy the file into its cache.
COPY_WAIT = 8
CASES = ["path", "file-url"]


def scenario(run, uuid):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client plays another dream", beat["current"] != uuid, beat["current"][:8])
    try:
        h.wait_for("the hostile link to be sent", lambda: bool(run.events("hostile_link")),
                   REFUSE_TIMEOUT)
        h.wait_for("the client to refuse the link",
                   lambda: f"{REFUSED} {uuid}" in run.log_text(), 10)
        h.check("The client refused the link", True)
    except h.Failed as failure:
        h.check("The client refused the link", False, str(failure))
    time.sleep(COPY_WAIT)
    run.require_alive()
    cached = sorted(p.name for p in (run.data / "content").rglob(f"{uuid}*"))
    videos = [name for name in cached if not name.endswith(".json")]
    h.check("The dream's video never reached the cache", not videos, ", ".join(videos))
    fetched = [e for e in run.events("media_end") if e.get("uuid") == uuid]
    h.check("Its video was never asked for either", not fetched, f"{len(fetched)} requests")
    h.check("Client is still playing", run.heartbeats()[-1]["current"] not in ("-", uuid),
            run.heartbeats()[-1]["current"][:8])


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--case", action="append", choices=CASES, help="run only these")
    parser.add_argument("--keep", action="store_true", help="keep the run folders even if they pass")
    args = parser.parse_args()
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    uuid = list(h.load_dreams(args.media_dir, 3, 900))[-1]
    root = Path(tempfile.mkdtemp(prefix="infinidream-media-link-"))
    print(f"Run folder: {root}", flush=True)
    planted = root / "planted.mp4"
    shutil.copyfile(Path(args.media_dir) / f"{uuid}.mp4", planted)
    links = {"path": str(planted), "file-url": planted.as_uri()}

    before = h.snapshot_real_installs()
    for name in args.case or CASES:
        print(f"\n== {name}: {links[name]}", flush=True)
        run = h.Run(root / name, args.app, args.media_dir, screenshots=False,
                    server_args=("--hostile-link", f"{uuid}={links[name]}"))
        try:
            run.start()
            scenario(run, uuid)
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
