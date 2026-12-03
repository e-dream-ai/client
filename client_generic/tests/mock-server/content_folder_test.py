#!/usr/bin/env python3
"""The content folder from the settings, present or missing at launch (#603, #925).

  custom   settings.content.sheepdir names an existing folder outside the data folder.
           The client must save the dreams it plays there, not in the default folder.
  missing  it names a folder that isn't there, like one on a drive that isn't plugged in.
           The client must not create it (it used to make an empty /Volumes/<drive> on the
           boot disk and fill it), must say so in the log, and must play anyway, keeping
           dreams in the default folder (data/content) until the folder is back. The
           setting stays as it was.

Moving the content to a new folder is tested by ../content-folder/run.py.

    venv/bin/python content_folder_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
    venv/bin/python content_folder_test.py --app ... --case missing

Mac only for now. The client opens a window, and the screen must stay unlocked.
"""
import argparse
import json
import sys
import tempfile
import time
from pathlib import Path

import harness as h

SAVE_TIMEOUT = 90  # for a played dream to be saved


def mp4s(folder):
    return sorted(p.name for p in (folder / "mp4").glob("*.mp4")) if (folder / "mp4").exists() else []


def wait_for_mp4(folder):
    deadline = time.time() + SAVE_TIMEOUT
    while time.time() < deadline:
        if mp4s(folder):
            return True
        time.sleep(1)
    return False


def stored_sheepdir(run):
    try:
        settings = json.loads((run.data / "settings.json").read_text())
        return settings["settings"]["content"].get("sheepdir")
    except (OSError, ValueError, KeyError) as error:
        return f"unreadable: {error}"


def custom(run, folder):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client is playing", True, f"{beat['current'][:8]} at frame {beat['frame']}")
    h.check("A dream was saved in the custom folder", wait_for_mp4(folder),
            f"{folder / 'mp4'}: {mp4s(folder)}")
    default = run.data / "content"
    h.check("Nothing was saved in the default folder", not mp4s(default),
            f"{default / 'mp4'}: {mp4s(default)}")


def missing(run, folder):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client is playing", True, f"{beat['current'][:8]} at frame {beat['frame']}")
    h.check("The missing folder wasn't created", not folder.exists(), str(folder))
    h.check("The log says it's missing", f"Content folder {folder} can't be found" in run.log_text())
    default = run.data / "content"
    h.check("Dreams are saved in the default folder meanwhile", wait_for_mp4(default),
            f"{default / 'mp4'}: {mp4s(default)}")
    h.check("The missing folder still wasn't created", not folder.exists(), str(folder))


CASES = {
    "custom": (lambda work: work / "custom", custom),
    "missing": (lambda work: work / "Volumes" / "unplugged", missing),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--case", action="append", choices=list(CASES), help="run only these")
    parser.add_argument("--keep", action="store_true", help="keep the run folders even if they pass")
    args = parser.parse_args()
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    root = Path(tempfile.mkdtemp(prefix="infinidream-content-folder-"))
    print(f"Run folder: {root}", flush=True)
    before = h.snapshot_real_installs()
    for name in args.case or list(CASES):
        make_folder, scenario = CASES[name]
        work = root / name
        folder = make_folder(work)
        if name == "custom":
            folder.mkdir(parents=True)
        print(f"\n== {name}: content folder {folder}", flush=True)
        run = h.Run(work, args.app, args.media_dir, screenshots=False,
                    content_settings={"sheepdir": str(folder)})
        try:
            run.start()
            scenario(run, folder)
        except h.Failed as failure:
            h.check(f"{name} scenario", False, str(failure))
        finally:
            run.stop()
        if run.client:
            h.verify_process(run)
            h.check("The content folder setting is unchanged", stored_sheepdir(run) == str(folder),
                    str(stored_sheepdir(run)))
    h.check("Real installs were not changed",
            not [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v])
    h.finish(root, args.keep)


if __name__ == "__main__":
    main()
