#!/usr/bin/env python3
"""Runs every mock-server test, one after another, and prints a summary.

Each test gets the same --app and any extra options given after it (for example
--keep or --no-keep-awake). Each test's output goes to <name>.log in the output folder,
and a test's own run folder is kept when it fails, as usual. Takes about 20 minutes.

    venv/bin/python run_all.py --app ".../infinidream.app/Contents/MacOS/infinidream"
    venv/bin/python run_all.py --app ... --only moon resume
    venv/bin/python run_all.py --app ... --keep

A new test goes in TESTS below. The run fails if a *_test.py here isn't listed, so none
gets left out.
"""
import argparse
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent

# (name, extra options[, platforms]). Every test also gets --app and the options passed to
# run_all.py. One with platforms (sys.platform prefixes) is skipped elsewhere.
TESTS = [
    ("e2e", []),
    ("commands", []),
    ("crash", []),
    ("throttle", []),
    ("moon", []),
    ("resume", []),
    ("playlist_fade", []),
    ("playlist_interrupt", []),
    ("slow_link", []),
    ("chaos", []),
    ("navigation_chaos", []),
    ("shuffle_next", []),
    ("keyframe", []),  # serves the wanderlust-v1 set by default
    ("repro", []),
    ("speed_preload", []),  # serves alpha-v1's Wankel playlist by default
    ("uncached_playlist", []),  # serves alpha-v1 by default
    ("resume_past_end", []),
    ("bad_setting", []),
    ("corrupt_settings", []),
    ("zero_quota", []),
    ("hello", []),
    # Mac only: the other platforms keep each user's data in their own folder already.
    ("data_root", [], ("darwin",)),
    # Mac only: the fullscreen power assertions are made by the Mac window.
    ("power_assertion", [], ("darwin",)),
    ("disk_full", []),
    ("content_folder", []),
    ("auth", []),
    ("timeout", []),
    ("web_url", []),
    ("uuid_path", []),
    ("format_string", []),
    ("media_link", []),
    ("server_bounce", []),
    # Linux only: the Mac takes its home folder from the password database already.
    ("home_unset", [], ("linux",)),
    # Windows only: it starts the client as Windows starts a screensaver, and presses keys.
    ("saver_keys", [], ("win32",)),
]


def unlisted():
    listed = {t[0] for t in TESTS}
    return sorted(p.name for p in HERE.glob("*_test.py")
                  if p.name[:-len("_test.py")] not in listed)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--app", required=True, help="client binary inside the .app")
    ap.add_argument("--only", nargs="+", metavar="NAME",
                    help="run only these tests (names as in TESTS, e.g. moon)")
    ap.add_argument("--out", help="folder for the logs; a new temp folder if not given")
    args, passthrough = ap.parse_known_args()

    missing = unlisted()
    if missing:
        print("Not in run_all.py's TESTS: " + ", ".join(missing))
        return 2

    tests = TESTS
    if args.only:
        names = {t[0] for t in TESTS}
        bad = [n for n in args.only if n not in names]
        if bad:
            print("Unknown tests: " + ", ".join(bad))
            return 2
        tests = [t for t in TESTS if t[0] in args.only]

    out = Path(args.out) if args.out else Path(tempfile.mkdtemp(prefix="infinidream-all-"))
    out.mkdir(parents=True, exist_ok=True)
    print(f"Logs: {out}\n")

    results, skipped = [], 0
    for name, extra, *platforms in tests:
        if platforms and not sys.platform.startswith(platforms[0]):
            print(f"{name:20s} SKIP             (only on {', '.join(platforms[0])})")
            skipped += 1
            continue
        log = out / f"{name}.log"
        cmd = [sys.executable, str(HERE / f"{name}_test.py"), "--app", args.app,
               *extra, *passthrough]
        print(f"{name:20s} ", end="", flush=True)
        start = time.monotonic()
        with open(log, "w") as f:
            code = subprocess.call(cmd, stdout=f, stderr=subprocess.STDOUT, cwd=HERE)
        secs = time.monotonic() - start
        text = log.read_text(errors="replace")
        m = re.findall(r"(\d+) of (\d+) checks passed", text)
        checks = f"{m[-1][0]}/{m[-1][1]} checks" if m else "no summary"
        status = "PASS" if code == 0 else f"FAIL (exit {code})"
        # The test's averages from the heartbeat (client#1067), from its last Performance: line.
        perf = re.findall(r"^Performance: .*$", text, re.M)
        cpu = re.search(r"\bcpu (\d+%)", perf[-1]) if perf else None
        gpu = re.search(r"\bgpu ([\d.]+ ms)", perf[-1]) if perf else None
        perf_note = "".join([f"   cpu {cpu[1]}" if cpu else "", f", gpu {gpu[1]}" if gpu else ""])
        print(f"{status:16s} {checks:16s} {secs:5.0f} s{perf_note}")
        if code != 0:
            for line in text.splitlines():
                if line.lstrip().startswith("FAIL") or line.startswith("Run folder"):
                    print(f"    {line.strip()}")
        results.append(code == 0)

    passed = sum(results)
    print(f"\n{passed} of {len(results)} tests passed"
          + (f" ({skipped} skipped on this platform)" if skipped else ""))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
