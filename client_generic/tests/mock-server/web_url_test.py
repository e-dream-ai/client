#!/usr/bin/env python3
"""The web command doesn't open a dream's frontendUrl unless it is a plain https link (#959).

The URL comes from the server's dream metadata, and the server can send the web command
itself. The client used to hand it to the system unchecked: on Linux through a shell, so a
quote in it ran a command; on Windows to ShellExecute, which runs a program if that is what
the string names; and on the Mac to NSWorkspace, which opens a file: URL, and Terminal runs
a .command file that is opened.

Serves every dream with a frontendUrl that would create a marker file if the client did
either, sends `web`, and checks the client logs that it refused and that no marker appears.
The Windows URL is the path of a script, the Mac one a file: URL to a script, and the Linux
one an https URL that closes the shell's quote. A good URL isn't tested, since it would open
the browser. A few seconds.

    venv/bin/python web_url_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import os
import sys
import tempfile
import time
from pathlib import Path

import harness as h

REFUSED = "Not opening dream"
REFUSE_TIMEOUT = 15
# How long a script or shell command the client did start gets to make its marker.
MARKER_WAIT = 5


def hostile_url(work):
    """A frontendUrl that makes the marker file if it's run, and the marker's path."""
    marker = Path(work) / "web-url-ran"
    if sys.platform == "win32":
        script = Path(work) / "web-url.cmd"
        script.write_text(f'@echo ran> "{marker}"\r\n')
        return str(script), marker
    if sys.platform == "darwin":
        script = Path(os.path.realpath(work)) / "web-url.command"
        script.write_text(f"#!/bin/sh\ntouch '{marker}'\n")
        script.chmod(0o755)
        return script.as_uri(), marker
    return f"https://example.invalid/'; touch '{marker}'; '", marker


def scenario(run, url, marker):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client is playing", True, beat["current"][:8])
    time.sleep(2)

    run.send("web")
    try:
        h.wait_for("the client to refuse the URL", lambda: REFUSED in run.log_text(), REFUSE_TIMEOUT)
        h.check("The client refused the dream's URL", True, url)
    except h.Failed:
        h.check("The client refused the dream's URL", False, f"no '{REFUSED}' in the log; URL {url}")
    time.sleep(MARKER_WAIT)
    h.check("Nothing in the URL was run", not marker.exists(),
            f"{marker} was created" if marker.exists() else "")
    run.require_alive()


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

    work = tempfile.mkdtemp(prefix="infinidream-web-url-")
    print(f"Run folder: {work}", flush=True)
    url, marker = hostile_url(work)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, server_args=("--frontend-url", url),
                screenshots=False)
    try:
        run.start()
        scenario(run, url, marker)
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
