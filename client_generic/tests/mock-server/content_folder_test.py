#!/usr/bin/env python3
"""The content folder from the settings, present or missing at launch (#603, #925).

  custom   settings.content.sheepdir names an existing folder outside the data folder.
           The client must save the dreams it plays there, not in the default folder.
  missing  it names a folder that isn't there, like one on a drive that isn't plugged in.
           The client must not create it (it used to make an empty /Volumes/<drive> on the
           boot disk and fill it), must say so in the log, and must play anyway, keeping
           dreams in the default folder (data/content) until the folder is back. The
           setting stays as it was.
  file     it names a file, not a folder: the same, and the log says it isn't a folder.
  readonly it names an empty folder that can't be written. With nothing cached and nowhere
           to save a stream, the client used to play nothing at all; it must fall back to
           the default folder as for a missing one, and leave the folder alone.
  readonly-dreams  a read-only folder with dreams cached in it, like a full drive. It must
           not fall back: it plays those dreams, read-only, and changes nothing there.

Moving the content to a new folder is tested by ../content-folder/run.py.

    venv/bin/python content_folder_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
    venv/bin/python content_folder_test.py --app ... --case missing

The client opens a window, and the screen must stay unlocked.
"""
import argparse
import json
import shutil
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


def falls_back(run, folder, log_says):
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Client is playing", True, f"{beat['current'][:8]} at frame {beat['frame']}")
    h.check("The log says why", f"Content folder {folder} {log_says}" in run.log_text())
    default = run.data / "content"
    h.check("Dreams are saved in the default folder", wait_for_mp4(default),
            f"{default / 'mp4'}: {mp4s(default)}")


def not_a_folder(run, folder):
    falls_back(run, folder, "isn't a folder")
    h.check("The file is untouched", folder.is_file() and folder.read_text() == "not a folder")


def read_only(run, folder):
    falls_back(run, folder, "can't be written and has no dreams")
    h.check("Nothing was written in the read-only folder", not any(folder.iterdir()),
            str(sorted(p.name for p in folder.iterdir())))


def read_only_with_dreams(run, folder):
    before = snapshot(folder)
    cached = {Path(name).stem for name in mp4s(folder)}
    run.wait_until_ready()
    beat = run.wait_until_playing()
    h.check("Plays a dream from the read-only folder", beat["current"] in cached,
            f"{beat['current'][:8]}; cached: {', '.join(sorted(u[:8] for u in cached))}")
    log = run.log_text()
    h.check("Uses the folder read-only, not the default",
            f"Content folder {folder} isn't writable" in log and "has no dreams" not in log)
    default = run.data / "content"
    h.check("Nothing was saved in the default folder", not mp4s(default),
            f"{default / 'mp4'}: {mp4s(default)}")
    h.check("The read-only folder is unchanged", snapshot(folder) == before)


def snapshot(folder):
    return sorted((str(p.relative_to(folder)), p.stat().st_size, p.stat().st_mtime_ns)
                  for p in folder.rglob("*"))


def set_writable(folder, writable):
    if sys.platform == "win32":
        # The read-only attribute doesn't stop anyone creating files in a folder; deny
        # Everyone writing and deleting what is inside (DC; denying D too would stop listing
        # the folder), inherited by all inside, as for a read-only share.
        import subprocess
        change = (["/remove:d", "*S-1-1-0"] if writable
                  else ["/deny", "*S-1-1-0:(OI)(CI)(WD,AD,WEA,WA,DC)"])
        subprocess.run(["icacls", str(folder), *change, "/T", "/C", "/Q"],
                       check=True, capture_output=True)
        return
    paths = [folder, *folder.rglob("*")]
    for path in paths if writable else reversed(paths):  # a folder's contents before it
        if path.is_dir():
            path.chmod(0o755 if writable else 0o555)
        else:
            path.chmod(0o644 if writable else 0o444)


def make_custom(work, args):
    path = work / "custom"
    path.mkdir(parents=True)
    return path


def make_file(work, args):
    work.mkdir(parents=True)
    path = work / "notafolder"
    path.write_text("not a folder")
    return path


def make_read_only(work, args):
    path = work / "readonly"
    path.mkdir(parents=True)
    set_writable(path, False)
    return path


def make_read_only_with_dreams(work, args):
    """A content folder filled by a client run, then made read-only."""
    dreams = 3
    warm = h.Run(work / "warm-up", args.app, args.media_dir, screenshots=False,
                 server_args=("--dreams", str(dreams)))
    mp4 = warm.data / "content" / "mp4"
    try:
        warm.start()
        warm.wait_until_ready()
        h.wait_for(f"{dreams} dreams to be cached",
                   lambda: warm.require_alive() or len(list(mp4.glob("*.mp4"))) >= dreams, 180)
    finally:
        warm.stop()
    if not warm.quit_cleanly:
        raise h.Failed("The warm-up client didn't quit cleanly")
    path = work / "readonly-dreams"
    shutil.copytree(warm.data / "content", path)
    set_writable(path, False)
    return path


CASES = {
    "custom": (make_custom, custom),
    "missing": (lambda work, args: work / "Volumes" / "unplugged", missing),
    "file": (make_file, not_a_folder),
    "readonly": (make_read_only, read_only),
    "readonly-dreams": (make_read_only_with_dreams, read_only_with_dreams),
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
        try:
            folder = make_folder(work, args)
        except h.Failed as failure:
            h.check(f"{name} setup", False, str(failure))
            continue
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
        if name.startswith("readonly"):
            set_writable(folder, True)  # so the run folder can be removed
        if run.client:
            h.verify_process(run)
            h.check("The content folder setting is unchanged", stored_sheepdir(run) == str(folder),
                    str(stored_sheepdir(run)))
    h.check("Real installs were not changed",
            not [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v])
    h.finish(root, args.keep)


if __name__ == "__main__":
    main()
