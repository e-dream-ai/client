#!/usr/bin/env python3
"""Running out of disk space (#903): full at launch, and filling up while playing.

Each case puts the client's data folder on a small RAM disk (INFINIDREAM_DATA_DIR), so the
real disk and install are never touched, and fills the disk with a filler file.

Cases:
  full-at-launch      the disk is full when the client starts. It must keep running, show the
                      logo and the red "Disk full" indicator, and answer the server (it used to take the failed lock file for another
                      copy running and go offline), not crash (#664) or sit on a black window.
  fills-while-playing the client starts with some room and downloads until the disk is full.
                      It must keep playing what it has (#669), leave no truncated video it
                      would play, keep its JSON files readable, stop downloading until its next
                      check rather than retry every few seconds, and download again once space
                      is freed.
  full-with-cache     full at launch with two of three dreams cached but not the playlist's
                      first: it must play a cached one, not try to stream (it can't save
                      anything) and sit on the buffering moon.
  full-resuming-uncached  the same, with the client last playing the uncached dream.

In fills-while-playing and the two cached cases the Logs folder is linked off the RAM disk, so the harness can
                      still read its heartbeats while the disk is full.

    venv/bin/python disk_full_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"

Mac only for now (a RAM disk from hdiutil). The client opens a window, and the screen must
stay unlocked.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import harness as h

MB = 1024 * 1024
LAUNCH_SECONDS = 20       # how long full-at-launch watches the client
DISK_MB = 96              # fills-while-playing: the RAM disk
ROOM_MB = 40              # fills-while-playing: free at launch, less than the dreams served
FULL_TIMEOUT = 180        # for the downloads to fill the disk
PLAY_ON_SECONDS = 30      # how long the client must keep playing once the disk is full
RESUME_TIMEOUT = 120      # for a download to complete after space is freed (it rechecks a minute)
FULL_BYTES = 2 * MB       # "full": less than this left


def create_ram_disk(name, size_bytes):
    attach = subprocess.run(["hdiutil", "attach", "-nomount", f"ram://{size_bytes // 512}"],
                            capture_output=True, text=True)
    if attach.returncode:
        raise h.Failed(f"hdiutil attach failed: {attach.stderr.strip()}")
    device = attach.stdout.split()[0]
    erase = subprocess.run(["diskutil", "erasevolume", "HFS+", name, device],
                           capture_output=True, text=True)
    if erase.returncode:
        subprocess.run(["hdiutil", "detach", device, "-force"], capture_output=True)
        raise h.Failed(f"diskutil erasevolume failed: {erase.stderr.strip()}")
    return device, Path("/Volumes") / name


def eject(device):
    subprocess.run(["hdiutil", "detach", device, "-force"], capture_output=True)


def free_bytes(path):
    stat = os.statvfs(path)
    return stat.f_bavail * stat.f_frsize


def fill(path, leave):
    """Writes path/<filler> until about `leave` bytes are free; returns the filler file."""
    filler = path / f"filler-{time.time_ns()}.bin"
    chunk = b"\0" * MB
    with open(filler, "wb") as out:
        try:
            while free_bytes(path) - len(chunk) >= leave:
                out.write(chunk)
                out.flush()
            rest = free_bytes(path) - leave
            if rest > 0:
                out.write(b"\0" * rest)
            out.flush()
            os.fsync(out.fileno())
        except OSError:
            pass  # full already, which is the point
    return filler


def md5(path):
    digest = hashlib.md5()
    with open(path, "rb") as file:
        for block in iter(lambda: file.read(MB), b""):
            digest.update(block)
    return digest.hexdigest()


def frames_advance(run, seconds):
    """True if the heartbeat's frame number moved over `seconds`."""
    def frame():
        beat = run.heartbeats()[-1] if run.heartbeats() else {}
        return beat.get("current"), beat.get("frame")
    before = frame()
    time.sleep(seconds)
    run.require_alive()
    return frame() != before and frame()[1] is not None


def lit_fraction(path):
    """The fraction of a screenshot's pixels that aren't near black."""
    from PIL import Image
    gray = Image.open(path).convert("L")
    histogram = gray.histogram()
    return sum(histogram[64:]) / max(1, sum(histogram))


def red_lower_right(path):
    """True if the lower-right quarter of a screenshot has red text in it."""
    from PIL import Image
    image = Image.open(path).convert("RGB")
    width, height = image.size
    corner = image.crop((width // 2, height // 2, width, height))
    # Clearly red rather than an exact colour: the thumbnails are small JPEGs.
    return sum(1 for r, g, b in corner.getdata() if r > 150 and r > g + 80 and r > b + 80) >= 10


def check_json_files(name, data):
    files = [data / "settings.json"] + [data / "content" / f for f in
                                        ("diskcached.json", "history.json", "evicted_uuids.json")]
    broken = []
    for path in files:
        if path.exists():
            try:
                json.loads(path.read_text())
            except (ValueError, OSError) as error:
                broken.append(f"{path.name}: {error}")
    h.check(f"{name}: settings.json and the cache's JSON files are readable", not broken,
            "; ".join(broken))


def check_no_temp_saves(name, data):
    """Saves write <file>.N.saving and rename it over the file; a failed one removes it.
    Checked after the client quits, since a save may be under way while it runs."""
    left = sorted(str(p.relative_to(data)) for p in data.rglob("*.saving"))
    h.check(f"{name}: no half-done saves (.saving files) left", not left, ", ".join(left))


def check_videos(name, run, media_dir):
    """Every .mp4 in the cache must be a whole video: the client plays any .mp4 it finds."""
    served = {p.stem: p for p in Path(media_dir).glob("*.mp4")}
    bad = []
    for video in sorted((run.data / "content" / "mp4").glob("*.mp4")):
        source = served.get(video.stem)
        if source is None or video.stat().st_size != source.stat().st_size or md5(video) != md5(source):
            bad.append(f"{video.name} ({video.stat().st_size} bytes)")
    h.check(f"{name}: no truncated video in the cache", not bad, ", ".join(bad))


def full_at_launch(args, work):
    name = "full-at-launch"
    device, volume = create_ram_disk(f"idream-full-{os.getpid()}", 16 * MB)
    try:
        # Room for the harness's settings.json, then nothing.
        fill(volume, 256 * 1024)
        run = h.Run(work / name, args.app, args.media_dir, data_dir=volume / "data")
        try:
            run.start()
            fill(volume, 0)
            run.wait_until_ready()
            h.check(f"{name}: said hello to the server and connected", True)
            deadline = time.time() + LAUNCH_SECONDS
            while time.time() < deadline:
                run.require_alive()
                time.sleep(1)
            h.check(f"{name}: kept running for {LAUNCH_SECONDS} s", True)
            output = run.client_output.read_text(errors="replace")
            log = output + (run.log_text() if (run.data / "Logs").exists() else "")
            h.check(f"{name}: logged that the disk is full", "Disk state: full" in log)
            check_disk_log(name, log)
            h.check(f"{name}: not in multiple-instances mode", "busy mode" not in log)
            if run.watcher:
                # The logo is a small picture on black, so look for its pixels rather
                # than at the mean brightness, which stays near black either way.
                late = sorted(p for p in (run.work / "screens").glob("*.jpg")
                              if float(p.stem) > run.started_at + 5)
                blank = [p.name for p in late if lit_fraction(p) < 0.01]
                h.check(f"{name}: the window shows something (the logo), not just black",
                        late and not blank, f"{len(blank)} of {len(late)} screenshots blank"
                        if late else "no screenshots")
                # The red "Disk full" indicator, lower right, stays while nothing plays.
                red = [p.name for p in late if red_lower_right(p)]
                h.check(f"{name}: the red disk indicator shows in the lower right",
                        late and len(red) == len(late), f"in {len(red)} of {len(late)} screenshots")
        except h.Failed as failure:
            h.check(f"{name} scenario", False, str(failure))
        finally:
            run.stop()
        if run.client:
            h.verify_process(run)
            check_no_temp_saves(name, run.data)
    finally:
        eject(device)


def check_disk_log(name, log):
    """The red indicator only says "Disk full"; the log must say where and why (#903)."""
    lines = [line for line in log.splitlines() if "Disk state: full" in line]
    detail = re.compile(r"Disk state: full \((/\S+: \d+ bytes free, \d+ needed|/\S+\.tmp: .+)\)")
    h.check(f"{name}: the disk-full log line names the folder and the free space or error",
            bool(lines) and all(detail.search(line) for line in lines), lines[0] if lines else "none")
    # A download that hit the full disk logs its file and the system's error.
    failed = [line for line in log.splitlines()
              if "Ran out of disk space downloading" in line or "Couldn't write dream" in line]
    if failed:
        h.check(f"{name}: a failed download write logs the file and the error",
                all(".tmp" in line and "No space left on device" in line for line in failed),
                failed[0])


def fills_while_playing(args, work):
    name = "fills-while-playing"
    device, volume = create_ram_disk(f"idream-fill-{os.getpid()}", DISK_MB * MB)
    try:
        data = volume / "data"
        logs = work / name / "logs"
        logs.mkdir(parents=True)
        data.mkdir()
        (data / "Logs").symlink_to(logs)
        filler = fill(volume, ROOM_MB * MB)
        print(f"{free_bytes(volume) // MB} MB free at launch", flush=True)
        os.environ["INFINIDREAM_MIN_FREE_BYTES"] = str(MB)
        run = h.Run(work / name, args.app, args.media_dir, screenshots=False,
                    data_dir=data, server_args=("--dreams", "0"))
        try:
            run.start()
            run.wait_until_ready()
            run.wait_until_playing()
            h.check(f"{name}: plays", True)
            h.wait_for("the downloads to fill the disk",
                       lambda: run.require_alive() or free_bytes(volume) < FULL_BYTES, FULL_TIMEOUT)
            print(f"Disk full: {free_bytes(volume) // 1024} KB free", flush=True)
            h.check(f"{name}: keeps playing for {PLAY_ON_SECONDS} s with the disk full",
                    frames_advance(run, PLAY_ON_SECONDS))
            # Once it ran out, it waits for its next check (a minute); it used to start
            # another download every few seconds, refilling the disk each time.
            h.check(f"{name}: logged that the disk is full", "Disk state: full" in run.log_text())
            check_disk_log(name, run.log_text())
            failures = run.log_text().count("giving up after")
            h.check(f"{name}: stopped downloading once the disk was full", failures <= 2,
                    f"{failures} failed downloads")
            check_videos(name, run, args.media_dir)
            check_json_files(name, data)

            before = {p.name for p in (data / "content" / "mp4").glob("*.mp4")}
            filler.unlink()
            print(f"Freed the filler: {free_bytes(volume) // MB} MB free", flush=True)

            def new_video():
                run.require_alive()
                return {p.name for p in (data / "content" / "mp4").glob("*.mp4")} - before
            got = h.wait_for("a download to complete after space was freed", new_video,
                             RESUME_TIMEOUT)
            h.check(f"{name}: downloads again once space is freed", True, ", ".join(sorted(got)))
            # The downloader looks again within a minute and clears the indicator.
            h.wait_for("the disk state to clear", lambda: run.require_alive() or
                       "Disk state: ok" in run.log_text(), RESUME_TIMEOUT)
            h.check(f"{name}: the disk indicator clears once space is freed", True)
        except h.Failed as failure:
            h.check(f"{name} scenario", False, str(failure))
        finally:
            run.stop()
            os.environ.pop("INFINIDREAM_MIN_FREE_BYTES", None)
        if run.client:
            h.verify_process(run)
            check_videos(name, run, args.media_dir)
            check_json_files(name, data)
            check_no_temp_saves(name, data)
    finally:
        eject(device)


def warm_cache(args, work, dreams):
    """A content folder with all `dreams` cached, from a client run to fill it."""
    run = h.Run(work / "warm-up", args.app, args.media_dir, screenshots=False,
                server_args=("--dreams", str(dreams)))
    mp4 = run.data / "content" / "mp4"
    try:
        run.start()
        run.wait_until_ready()
        h.wait_for(f"{dreams} dreams to be cached",
                   lambda: run.require_alive() or len(list(mp4.glob("*.mp4"))) >= dreams, 180)
    finally:
        run.stop()
    if not run.quit_cleanly:
        raise h.Failed("The warm-up client didn't quit cleanly")
    return run.data / "content"


def full_with_cache(args, work, name, resume):
    """Full at launch with two of three dreams cached, the playlist's first one not: it
    must play a cached one, not try to stream the first and sit on the buffering moon.
    With resume, the client was last playing the uncached one."""
    dreams = 3
    content = warm_cache(args, work / name, dreams)
    first = h.first_dream(args.media_dir, h.load_dreams(args.media_dir, dreams, 900))["uuid"]
    (content / "mp4" / f"{first}.mp4").unlink()  # still listed in diskcached.json, as for real
    cached = {p.stem for p in (content / "mp4").glob("*.mp4")}
    device, volume = create_ram_disk(f"idream-{name}-{os.getpid()}", 128 * MB)
    try:
        data = volume / "data"
        data.mkdir()
        shutil.copytree(content, data / "content")
        logs = work / name / "logs"  # off the full disk, so heartbeats can be read
        logs.mkdir()
        (data / "Logs").symlink_to(logs)
        fill(volume, 256 * 1024)  # room for the harness's settings.json, then nothing
        run = h.Run(work / name / "run", args.app, args.media_dir, screenshots=False,
                    data_dir=data, server_args=("--dreams", str(dreams)),
                    content_settings=h.resume_settings(first, 0) if resume else None)
        try:
            run.start()
            fill(volume, 0)
            run.wait_until_ready()
            beat = run.wait_until_playing(timeout=60)
            playing = beat.get("current", "")
            h.check(f"{name}: plays a cached dream", playing in cached,
                    f"{playing[:8]}; cached: {', '.join(sorted(u[:8] for u in cached))}")
            log = run.log_text()
            h.check(f"{name}: didn't try to stream the uncached dream",
                    f"Opening remote decoder asynchronously for {first}" not in log)
        except h.Failed as failure:
            h.check(f"{name} scenario", False, str(failure))
        finally:
            run.stop()
        if run.client:
            h.verify_process(run)
            check_no_temp_saves(name, run.data)
    finally:
        eject(device)


CASES = {"full-at-launch": full_at_launch, "fills-while-playing": fills_while_playing,
         "full-with-cache": lambda args, work: full_with_cache(args, work, "full-with-cache", False),
         "full-resuming-uncached": lambda args, work: full_with_cache(args, work,
                                                                      "full-resuming-uncached", True)}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)
    parser.add_argument("--case", action="append", choices=list(CASES), help="run only these")
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()
    if sys.platform != "darwin":
        sys.exit("Mac only for now: it needs a RAM disk from hdiutil.")
    h.resolve_media(args)
    if h.screen_locked():
        sys.exit("The screen is locked, which stops the render loop. Unlock it and run again.")

    work = Path(tempfile.mkdtemp(prefix="infinidream-disk-full-"))
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    for name in args.case or list(CASES):
        print(f"\n== {name}", flush=True)
        try:
            CASES[name](args, work)
        except h.Failed as failure:
            h.check(f"{name} setup", False, str(failure))
    h.check("Real installs were not changed", before == h.snapshot_real_installs())
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
