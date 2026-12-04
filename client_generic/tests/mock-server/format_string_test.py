#!/usr/bin/env python3
"""Text from the server is never used as a printf format (security review finding N3).

The client logs a reply it can't parse together with its contents. It used to pass that whole
string to the logger as the format, so a % in the reply read arguments that weren't there:
a crash, or stack contents in the log.

Serves the dream records as text that isn't JSON and is full of %s and %n, and checks that the
client logs it as it came and doesn't crash. (It has no dreams then, so it doesn't play.) A
few seconds.

    venv/bin/python format_string_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import sys
import tempfile
import time
from pathlib import Path

import harness as h

DREAMS_PATH = "/api/v1/client/dream"
# What the log must hold, as the server sent it (server.py's MALFORMED_BODY).
DIRECTIVES = "%n%s%s%s%s%s%s%s%s%s%s%s%s"
LOG_TIMEOUT = 30


def scenario(run):
    run.wait_until_ready()
    h.wait_for("the malformed reply to be sent", lambda: bool(run.events("malformed")),
               LOG_TIMEOUT)
    try:
        h.wait_for("the reply in the log", lambda: DIRECTIVES in run.log_text(), LOG_TIMEOUT)
        h.check("The client logged the reply as it came", True)
    except h.Failed:
        h.check("The client logged the reply as it came", False,
                f"no {DIRECTIVES} in the log")
    time.sleep(3)
    run.require_alive()
    h.check("Client is still running", True)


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

    work = tempfile.mkdtemp(prefix="infinidream-format-string-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, server_args=("--malformed", DREAMS_PATH),
                screenshots=False)
    try:
        run.start()
        scenario(run)
    except h.Failed as failure:
        h.check("Scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
        h.verify_server(run, before, require_download=False, require_media=False)
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
