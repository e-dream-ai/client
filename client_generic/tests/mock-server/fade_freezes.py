#!/usr/bin/env python3
"""Counts outgoing clips that froze mid-clip during a crossfade (#1070), from a kept run
folder's client log.

The client logs "Crossfade to X continues from the last frame at N%: outgoing clip Y
finished" when the outgoing clip stops during a fade. That's expected when Y really ran out
of frames (#890). It's the bug when Y's last heartbeat showed it well before its last frame:
the fade's deadline cut it off with frames still to show, and the picture froze.

    python fade_freezes.py C:\\Users\\...\\Temp\\infinidream-navigation-xxxxxxxx
"""
import glob
import re
import sys

MARGIN = 60  # frames before the end that still count as "at the end"


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    logs = glob.glob(f"{sys.argv[1]}/data/Logs/*.log")
    if not logs:
        sys.exit(f"No client log under {sys.argv[1]}/data/Logs")
    last, frozen, at_end, examples = {}, 0, 0, []
    for log in logs:
        for line in open(log, encoding="utf-8", errors="replace"):
            m = re.search(r"current=(\S+) frame=(\d+)/(\d+)", line)
            if m:
                last[m.group(1)] = (int(m.group(2)), int(m.group(3)))
            m = re.search(r"continues from the last frame at (\d+)%: outgoing clip (\S+) finished", line)
            if m:
                frame, total = last.get(m.group(2), (0, 0))
                if total and frame < total - MARGIN:
                    frozen += 1
                    examples.append(f"{m.group(2)[:8]}@{frame}/{total}({m.group(1)}%)")
                else:
                    at_end += 1
    print(f"froze mid-clip during a fade: {frozen} {' '.join(examples[:4])} | at the real end: {at_end}")
    sys.exit(1 if frozen else 0)


if __name__ == "__main__":
    main()
