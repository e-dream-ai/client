#!/usr/bin/env python3
"""Which data folder the Mac client uses, and that a read-only content folder doesn't crash it
(#902).

The first macOS user keeps /Users/Shared/infinidream.ai/; any other user gets
/Users/Shared/infinidream.ai-<username>/. The client picks, in order: its own -<username>
folder if it exists; the common folder if it doesn't exist or is its own; else a new
-<username> folder. Each test points the client at a fresh folder in place of /Users/Shared
(INFINIDREAM_SHARED_DIR) and checks it took the right one, made it private (0700), and took
its instance lock there in a file named "lock". A folder another user made under this user's
name is never used (#957).

Cases:
  fresh             nothing there yet: creates the common folder.
  other-users       the common folder belongs to another user (here a link to a folder root
                    owns): creates this user's own folder.
  own-old-folder    the common folder is this user's, made by an older client: mode 755 and
                    a .instance-lock file. Uses it, makes it 0700, drops .instance-lock, plays.
  own-folder-first  both the common folder and this user's own exist: uses its own, plays.
  planted           this user's own folder exists but belongs to another user (here a link
                    to a folder root owns), as when someone made it to read the session or
                    to supply the settings. The client must say so and exit, without using
                    that folder or the common one.
  read-only-content the content folder and its subfolders exist but can't be written to, as
                    when another user made them. The client must find that out at launch,
                    keep running and log the failed saves, not crash: saving
                    evicted_uuids.json there ended the app in 0.17.2. (It doesn't play: it
                    keeps the playlist in that folder.)

fresh and other-users only start the client until it has taken its lock (it has no settings
yet, so it shows the first-run wizard); planted waits for it to exit; the others are full runs
against the mock server.

    venv/bin/python data_root_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"

Mac only. The client opens a window, and the screen must stay unlocked.
"""
import argparse
import getpass
import os
import re
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import harness as h

BASE = "infinidream.ai"
LOCK_TIMEOUT = 30
PLAY_SECONDS = 5  # how long read-only-content keeps playing before it's checked


def user_folder_name():
    # Matches the client: a user named "stage..." would collide with the stage folders.
    user = getpass.getuser()
    return f"{BASE}-{os.getuid() if user.startswith('stage') else user}"


def mode(path):
    return stat.S_IMODE(path.stat().st_mode)


def check_folder(name, folder):
    h.check(f"{name}: the folder is private (0700)", folder.exists() and mode(folder) == 0o700,
            f"{folder} " + (f"{mode(folder):o}" if folder.exists() else "missing"))
    h.check(f"{name}: the instance lock is the file \"lock\"", (folder / "lock").exists() and
            not (folder / ".instance-lock").exists(),
            ", ".join(sorted(p.name for p in folder.iterdir())) if folder.exists() else "")


def launch_until_locked(name, app, work, shared, expected, unexpected):
    """Starts the client with no settings, waits for its lock, and stops it."""
    shared.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, "INFINIDREAM_DATA_DIR": str(work / "unused-data-dir"),
           "INFINIDREAM_SHARED_DIR": str(shared), "INFINIDREAM_API_KEY": h.API_KEY}
    with open(work / f"{name}-client-output.log", "w") as output:
        client = subprocess.Popen([str(app)], env=env, stdout=output, stderr=subprocess.STDOUT)
    try:
        def locked():
            if client.poll() is not None:
                raise h.Failed(f"{name}: client exited with {client.returncode}")
            return (expected / "lock").exists()
        h.wait_for(f"{name}: the lock in {expected}", locked, LOCK_TIMEOUT)
    finally:
        client.terminate()
        try:
            client.wait(10)
        except subprocess.TimeoutExpired:
            client.kill()
            client.wait()
    h.check(f"{name}: used {expected.name}", True)
    check_folder(name, expected)
    if unexpected is not None:
        h.check(f"{name}: left {unexpected.name} alone", not (unexpected / "lock").exists())


def launch_until_refused(name, app, work, shared, planted, common):
    """Starts the client where its own folder is another user's, and waits for it to exit."""
    env = {**os.environ, "INFINIDREAM_DATA_DIR": str(work / "unused-data-dir"),
           "INFINIDREAM_SHARED_DIR": str(shared), "INFINIDREAM_API_KEY": h.API_KEY}
    output_path = work / f"{name}-client-output.log"
    with open(output_path, "w") as output:
        client = subprocess.Popen([str(app)], env=env, stdout=output, stderr=subprocess.STDOUT)
    try:
        client.wait(LOCK_TIMEOUT)
    except subprocess.TimeoutExpired:
        client.kill()
        client.wait()
        h.check(f"{name}: the client exits", False, f"still running after {LOCK_TIMEOUT} s")
        return
    h.check(f"{name}: the client exits with an error", client.returncode == 1,
            f"exit code {client.returncode}")
    h.check(f"{name}: says whose folder it is",
            f"{planted} belongs to another user (root)" in output_path.read_text(errors="replace"))
    h.check(f"{name}: wrote nothing through the planted folder",
            not (planted / "lock").exists() and not (planted / "settings.json").exists())
    h.check(f"{name}: didn't fall back to the common folder", not common.exists())


def full_run(name, args, work, shared, data_dir, prepare=None, body=None, play=True):
    """A full run against the mock server, with the client choosing its folder under shared."""
    shared.mkdir(parents=True, exist_ok=True)
    if prepare:
        prepare()
    run = h.Run(work / name, args.app, args.media_dir, screenshots=False,
                shared_dir=shared, data_dir=data_dir)
    try:
        run.start()
        run.wait_until_ready()
        if play:
            run.wait_until_playing()
            h.check(f"{name}: plays", True)
        h.check(f"{name}: logged its data folder as {data_dir.name}",
                f"Data folder: {data_dir}/" in run.log_text())
        if body:
            body(run)
    except h.Failed as failure:
        h.check(f"{name} scenario", False, str(failure))
    finally:
        run.stop()
    if run.client:
        h.verify_process(run)
    return run


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    if sys.platform != "darwin":
        sys.exit("Mac only: other platforms keep their data per user already.")
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    work = Path(tempfile.mkdtemp(prefix="infinidream-data-root-"))
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    mine = user_folder_name()

    print("\n== fresh", flush=True)
    shared = work / "fresh"
    launch_until_locked("fresh", args.app, work, shared, shared / BASE, shared / mine)

    print("\n== other-users", flush=True)
    shared = work / "other-users"
    shared.mkdir()
    (shared / BASE).symlink_to("/usr")  # owned by root, so not this user's
    launch_until_locked("other-users", args.app, work, shared, shared / mine, None)

    print("\n== own-old-folder", flush=True)
    shared = work / "own-old-folder"
    common = shared / BASE

    def old_folder():
        common.mkdir(parents=True)
        common.chmod(0o755)
        (common / ".instance-lock").write_text("")
    full_run("own-old-folder", args, work, shared, common, prepare=old_folder)
    check_folder("own-old-folder", common)

    print("\n== own-folder-first", flush=True)
    shared = work / "own-folder-first"
    full_run("own-folder-first", args, work, shared, shared / mine,
             prepare=lambda: (shared / BASE).mkdir(parents=True))
    check_folder("own-folder-first", shared / mine)
    h.check("own-folder-first: left the common folder alone", not (shared / BASE / "lock").exists())

    print("\n== planted", flush=True)
    shared = work / "planted"
    shared.mkdir()
    (shared / mine).symlink_to("/usr")  # owned by root, so not this user's
    launch_until_refused("planted", args.app, work, shared, shared / mine, shared / BASE)

    print("\n== read-only-content", flush=True)
    shared = work / "read-only-content"
    content = shared / BASE / "content"
    folders = [content / "json" / "dream", content / "json" / "playlist", content / "mp4",
               content / "json", content]

    def read_only():
        for folder in folders:
            folder.mkdir(parents=True, exist_ok=True)
        for folder in folders:
            folder.chmod(0o555)

    def keeps_running(run):
        time.sleep(PLAY_SECONDS)
        run.require_alive()
        h.check("read-only-content: still running after the hello", True)
        h.check("read-only-content: found at launch that the content folder isn't writable",
                "isn't writable" in run.log_text())
        # Not full, just unwritable: the indicator says "Disk", not "Disk full".
        h.check("read-only-content: the disk state is \"can't write\", not full",
                "Disk state: can't write" in run.log_text() and "Disk state: full" not in run.log_text())
    try:
        run = full_run("read-only-content", args, work, shared, shared / BASE,
                       prepare=read_only, body=keeps_running, play=False)
        # The save runs as the client stops, so this is checked after the quit.
        log = run.log_text()
        # The log names the file and the cause, not only that it failed (#903).
        h.check("read-only-content: logged the failed save of evicted_uuids.json with its "
                "cause, and quit cleanly",
                bool(re.search(r"Couldn't .*evicted_uuids\.json.*: Permission denied", log)))
    finally:
        for folder in reversed(folders):
            folder.chmod(0o755)  # so the run folder can be deleted

    h.check("Real installs were not changed", before == h.snapshot_real_installs())
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
