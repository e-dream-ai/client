#!/usr/bin/env python3
"""Build content_folder_test (ContentDownloader/PathManager.cpp alone, with stub Log.h
and Settings.h) and run it: changing the content folder (#603, #925).

    ./run.py
    ./run.py --volume /mnt/small     a folder on another, small volume (Linux)

macOS makes a 320 MB RAM disk for the cases that need another disk (copying, running
out of room partway, cancelling) and ejects it afterwards. A move leaves 200 MB free, so
a --volume needs more room than that. Elsewhere those cases run only with --volume.
Builds with ASan and UBSan; needs clang++ or g++ (or $CXX) with C++17.
"""
import argparse
import os
import platform
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CLIENT_GENERIC = os.path.dirname(os.path.dirname(HERE))
DOWNLOADER = os.path.join(CLIENT_GENERIC, "ContentDownloader")


def ram_disk(size_mb):
    """Attaches and formats a RAM disk; returns (device, mount point)."""
    device = subprocess.run(["hdiutil", "attach", "-nomount", f"ram://{size_mb * 2048}"],
                            check=True, capture_output=True, text=True).stdout.split()[0]
    name = f"cftest{os.getpid()}"
    subprocess.run(["diskutil", "erasevolume", "HFS+", name, device],
                   check=True, capture_output=True)
    return device, f"/Volumes/{name}"


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--volume", help="a folder on another volume, for the copy cases")
    args = ap.parse_args()

    cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    if not cxx:
        sys.exit("no C++ compiler found (set CXX)")

    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "content_folder_test")
        subprocess.run([cxx, "-std=c++17", "-g", "-fsanitize=address,undefined",
                        "-I", os.path.join(HERE, "stub"), "-I", DOWNLOADER,
                        os.path.join(HERE, "content_folder_test.cpp"),
                        os.path.join(DOWNLOADER, "PathManager.cpp"),
                        "-o", exe], check=True)

        device = None
        volume = args.volume
        if not volume and platform.system() == "Darwin":
            device, volume = ram_disk(320)
        try:
            cmd = [exe, os.path.join(tmp, "work")] + ([volume] if volume else [])
            return subprocess.run(cmd).returncode
        finally:
            if device:
                subprocess.run(["hdiutil", "detach", device, "-force"], capture_output=True)


if __name__ == "__main__":
    sys.exit(main())
