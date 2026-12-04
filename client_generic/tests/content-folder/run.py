#!/usr/bin/env python3
"""Build content_folder_test (ContentDownloader/PathManager.cpp alone, with stub Log.h
and Settings.h) and run it: changing the content folder (#603, #925).

    ./run.py
    ./run.py --volume /mnt/small     a folder on another, small volume of your own

For the cases that need another disk (copying, running out of room partway, cancelling)
it uses a 320 MB volume (small_volume.py: a RAM disk on macOS; on Windows a VHDX, which
asks for administrator rights once per boot; on Linux an ext4 image in RAM, mounted with
udisksctl). A move leaves 200 MB free, so a --volume needs more room than that.

Builds with ASan and UBSan; needs clang++ or g++ (or $CXX) with C++17. On Windows, with
neither, it uses MSVC (ASan only).
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CLIENT_GENERIC = os.path.dirname(os.path.dirname(HERE))
DOWNLOADER = os.path.join(CLIENT_GENERIC, "ContentDownloader")
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "mock-server"))
import small_volume  # noqa: E402


def find_vcvars():
    """vcvars64.bat of the newest Visual Studio with the C++ tools, or None."""
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if not os.path.exists(vswhere):
        return None
    install = subprocess.run([vswhere, "-latest", "-products", "*", "-requires",
                              "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                              "-property", "installationPath"],
                             capture_output=True, text=True).stdout.strip()
    path = os.path.join(install, "VC", "Auxiliary", "Build", "vcvars64.bat")
    return path if install and os.path.exists(path) else None


def build_msvc(vcvars, sources, exe, tmp):
    """Builds with MSVC and ASan (MSVC has no UBSan). Its ASan runtime DLL sits with cl.exe,
    so the test runs with that folder on PATH (see main)."""
    cl = (f'cl /nologo /std:c++17 /EHsc /Zi /MD /fsanitize=address /utf-8 '
          f'/I"{os.path.join(HERE, "stub")}" /I"{DOWNLOADER}" '
          + " ".join(f'"{s}"' for s in sources) + f' /Fe"{exe}" /Fo"{tmp}\\\\"')
    script = os.path.join(tmp, "build.bat")
    with open(script, "w") as f:
        f.write(f'@call "{vcvars}" >nul\r\n{cl}\r\n@if errorlevel 1 exit /b 1\r\n'
                f'@for %%i in (cl.exe) do @echo %%~dp$PATH:i> "{tmp}\\cldir.txt"\r\n')
    subprocess.run(["cmd", "/c", script], check=True)
    with open(os.path.join(tmp, "cldir.txt")) as f:
        os.environ["PATH"] = f.read().strip() + os.pathsep + os.environ["PATH"]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--volume", help="a folder on another volume, for the copy cases")
    args = ap.parse_args()

    cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    vcvars = None if cxx or sys.platform != "win32" else find_vcvars()
    if not cxx and not vcvars:
        sys.exit("no C++ compiler found (set CXX)")

    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "content_folder_test")
        sources = [os.path.join(HERE, "content_folder_test.cpp"),
                   os.path.join(DOWNLOADER, "PathManager.cpp")]
        if vcvars:
            build_msvc(vcvars, sources, exe + ".exe", tmp)
        else:
            subprocess.run([cxx, "-std=c++17", "-g", "-fsanitize=address,undefined",
                            "-I", os.path.join(HERE, "stub"), "-I", DOWNLOADER,
                            *sources, "-o", exe], check=True)

        cmd = [exe, os.path.join(tmp, "work")]
        if args.volume:
            return subprocess.run(cmd + [args.volume]).returncode
        try:
            with small_volume.Volumes({"other": 320}) as volumes:
                return subprocess.run(cmd + [str(volumes["other"])]).returncode
        except small_volume.Unavailable as error:
            print(f"No second volume ({error})")
            return subprocess.run(cmd).returncode


if __name__ == "__main__":
    sys.exit(main())
