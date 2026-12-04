#!/usr/bin/env python3
"""A dream's uuid from the server can't name a file outside the content folder (security
review finding N4).

The client names a dream's record, video and partial download after its uuid, and used to
take any text for it. A uuid of "../../../x" put x.json in the data folder, and the video
would have gone one folder above that.

Serves a dream with such a uuid first in the playlist, with a real dream's record, and checks
that the client skips it, writes no file of that name anywhere in the run folder, and plays
the other dreams. A few seconds.

    venv/bin/python uuid_path_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import sys
import tempfile
import time
from pathlib import Path

import harness as h

NAME = "uuid-path-escaped"
HOSTILE_UUID = f"../../../{NAME}"
REFUSED = "isn't a UUID"


def scenario(run, work):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client plays the other dreams", NAME not in beat["current"], beat["current"][:8])
    time.sleep(5)  # for a download of the hostile dream to have started, if it were going to
    run.require_alive()
    h.check("The client skipped the dream", REFUSED in run.log_text())
    escaped = sorted(str(p.relative_to(work)) for p in Path(work).rglob(f"*{NAME}*"))
    h.check("No file was named after the uuid", not escaped, ", ".join(escaped))
    asked = [e["path"] for e in run.events("http") if NAME in e["path"]]
    h.check("The uuid was never put in a request's path", not asked, ", ".join(asked[:3]))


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

    work = tempfile.mkdtemp(prefix="infinidream-uuid-path-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir,
                server_args=("--hostile-dream-uuid", HOSTILE_UUID), screenshots=False)
    try:
        run.start()
        scenario(run, work)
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
