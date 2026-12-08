#!/usr/bin/env python3
"""A settings.json that can't be parsed is kept, and its contents stay out of the log
(code review X8).

settings.json holds the login: sealed_session, refresh_token, api_key. When it couldn't be
parsed, say cut short by a crash or a full disk, the client wrote the whole file to the log at
Error level, the log users send to support, then started from empty settings and wrote
defaults over the file at its next save, with no copy kept.

Starts a client on a settings.json cut off in the middle, with a marker in place of the login,
and checks that the marker isn't in the log, that the broken file is kept byte for byte as
settings.json.corrupt, and that the new settings.json is valid. A few seconds.

No mock server: without its settings the client doesn't know where the server is. It would
ask the real one, so https goes to a proxy that isn't there (https_proxy), and nothing leaves
this machine. The client is killed at the end, since there is no socket to send quit on.

    venv/bin/python corrupt_settings_test.py --app ".../infinidream.app/Contents/MacOS/infinidream"
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import harness as h

MARKER = "SECRET_THAT_MUST_NOT_BE_LOGGED"
# Valid JSON up to where it's cut off, inside the last string.
BROKEN = ('{"settings": {"app": {"firsttimesetup": true}, "content": {"sealed_session": "'
          + MARKER + '-session", "refresh_token": "' + MARKER + '-refresh", "api_key": "' + MARKER)
DEAD_PROXY = "http://127.0.0.1:9"
LOG_TIMEOUT = 30


def log_text(data):
    logs = data / "Logs"
    return "".join(p.read_text(encoding="utf-8", errors="replace")
                   for p in sorted(logs.glob("*.log"))) if logs.exists() else ""


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--app", required=True, help="client binary inside the .app")
    h.add_media_args(parser)  # Not used; run_all.py passes every test the same options.
    parser.add_argument("--keep", action="store_true", help="keep the run folder even if it passes")
    args = parser.parse_args()

    work = Path(tempfile.mkdtemp(prefix="infinidream-corrupt-settings-"))
    print(f"Run folder: {work}", flush=True)
    before = h.snapshot_real_installs()
    data = work / "data"
    data.mkdir()
    settings, kept = data / "settings.json", data / "settings.json.corrupt"
    settings.write_text(BROKEN)

    env = {**os.environ, "INFINIDREAM_DATA_DIR": str(data), "INFINIDREAM_API_KEY": h.API_KEY,
           "https_proxy": DEAD_PROXY, "HTTPS_PROXY": DEAD_PROXY}
    env.pop("INFINIDREAM_TEST_SESSION", None)
    with open(work / "client-output.log", "w") as output:
        client = subprocess.Popen([str(args.app)], env=env, stdout=output, stderr=subprocess.STDOUT)
    try:
        # The settings are read, and written again, before the log file is opened.
        try:
            h.wait_for("the client to open its log",
                       lambda: client.poll() is not None or log_text(data), LOG_TIMEOUT)
        except h.Failed as failure:
            h.check("The client opened its log", False, str(failure))
        time.sleep(3)  # Time to log what it has to say.
        h.check("Client is still running", client.poll() is None,
                "" if client.poll() is None else h.describe_exit(client.returncode))
    finally:
        if client.poll() is None:
            client.kill()
        client.wait()

    # The console output too: on Windows the settings are first read before the log file opens.
    text = log_text(data) + (work / "client-output.log").read_text(encoding="utf-8", errors="replace")
    h.check("Neither the log nor the console output has a setting from the broken file",
            MARKER not in text,
            f"{text.count(MARKER)} times" if MARKER in text else "")
    h.check("The broken file is kept as settings.json.corrupt",
            kept.exists() and kept.read_text() == BROKEN,
            "" if kept.exists() else "no settings.json.corrupt")
    try:
        json.loads(settings.read_text())
        h.check("The new settings.json is valid", True)
    except (OSError, ValueError) as error:
        h.check("The new settings.json is valid", False, str(error))
    h.check("Real installs were not changed",
            not [k for k, v in h.snapshot_real_installs().items() if before.get(k) != v])
    h.finish(work, args.keep)


if __name__ == "__main__":
    main()
