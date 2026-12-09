#!/usr/bin/env python3
"""The Linux client starts and plays with HOME unset (code review L12).

A systemd unit or `env -i` starts a program with no HOME. The client built its data folder's
path with std::string(getenv("HOME")), which throws on a null pointer, so it aborted before
its log was even open. It now falls back to the password database's home folder.

Starts the client with HOME removed from its environment and checks it plays and quits
cleanly. (The test's data folder still comes from INFINIDREAM_DATA_DIR, so nothing is written
to the real home folder.) Linux only. About 20 seconds.

    venv/bin/python home_unset_test.py --app ../../LinuxBuild/build/infinidream
"""
import argparse
import sys
import tempfile

import harness as h


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    work = tempfile.mkdtemp(prefix="infinidream-home-unset-")
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    run = h.Run(work, args.app, args.media_dir, screenshots=False, client_env={"HOME": None})
    try:
        run.start()
        run.wait_until_ready()
        h.check("The client started without HOME", True)
        run.wait_until_playing()
        h.check("The client plays without HOME", True)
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
