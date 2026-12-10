"""Shared parts of the mock server tests (client#733): launching the client against the mock
server, driving it over the socket, and the checks every test makes, including crash and
hang detection. Runs on Mac, Windows and Linux. Crash reports are Mac only; screenshots are
on all three; stack samples and the screen-lock check are Mac and Linux.
"""
import atexit
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
from datetime import datetime
from pathlib import Path

import screens
import server

HERE = Path(__file__).resolve().parent
PORT = 8765
BASE = f"http://127.0.0.1:{PORT}"
API_KEY = "mock-server-test-key"
STORED_SESSION = "STORED_SESSION_MUST_NOT_BE_SENT"
STORED_KEY = "STORED_KEY_MUST_NOT_BE_SENT"
IS_MAC = sys.platform == "darwin"
REAL_INSTALLS = server.REAL_INSTALLS
CRASH_REPORTS = Path.home() / "Library" / "Logs" / "DiagnosticReports"

# Hang detection. Heartbeats come every second with INFINIDREAM_HEARTBEAT_SECONDS=1.
MAX_HEARTBEAT_GAP = 3.0  # seconds without a heartbeat
MAX_STUCK_SECONDS = 5.0  # seconds a playing clip's frame may stay the same

BEAT_LINE = re.compile(
    r"^\[(?P<time>\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) - info\]: Heartbeat (?P<fields>.*)$",
    re.MULTILINE)
FIELD = re.compile(r"(\w+)=(\S+)")
# Each clip's state (playing, buffering or rebuffering) is a bare word after its queue= field.
CLIP_STATE = re.compile(r"\b(current|next)=\S+ frame=\S+ queue=\S+ (\w+)")


# Sanitized builds (#871: MacBuild/build.py --sanitize asan|tsan; #888: WinBuild/build.py
# --sanitize asan). The harness finds out from the binary itself which sanitizer it was built
# with, so no option is needed. They run slower, so the hang limits are multiplied by SLOWDOWN.
SANITIZER_MARKERS = {"asan": (b"__asan_init", b"clang_rt.asan"),
                     "tsan": (b"__tsan_init", b"clang_rt.tsan")}
SLOWDOWN = {None: 1, "asan": 3, "tsan": 5}
SANITIZER_OPTIONS = {
    # allow_user_segv_handler=0 keeps ASan's SIGSEGV handler in place of the client's, which
    # would swallow the fault and exit 0. abort_on_error=0 exits with an error code instead of
    # aborting, so macOS doesn't spend seconds writing a crash report for an ASan stop.
    # intercept_strndup=0: macOS CoreGraphics' PDF lexer (SwiftUI loading a vector image, e.g.
    # the OSD icons) calls strndup on a string that isn't NUL-terminated within the length.
    # ASan's interceptor reports that, and even when suppressed its strlen runs off the mapped
    # page (BUS). It's Apple's code, and ours never calls strndup.
    "asan": {"ASAN_OPTIONS": "halt_on_error=1:abort_on_error=0:allow_user_segv_handler=0:"
                             "detect_stack_use_after_return=1:strict_string_checks=1:"
                             "intercept_strndup=0",
             "UBSAN_OPTIONS": "print_stacktrace=1",
             # LeakSanitizer (Linux): the client runs the check itself before its final
             # _exit(). Report each leak with its own stack.
             "LSAN_OPTIONS": "print_suppressions=0"},
    # TSan reports every race it sees and carries on, so one run finds them all. By default it
    # then aborts at exit when it reported anything; exitcode=0 and abort_on_error=0 leave the
    # verdict to the "No tsan report" check instead of also failing the clean quit.
    "tsan": {"TSAN_OPTIONS": "halt_on_error=0:abort_on_error=0:exitcode=0:"
                             "second_deadlock_stack=1:history_size=4"},
}
SUPPRESSIONS = {"asan": [("ASAN_OPTIONS", HERE / "asan.supp"), ("LSAN_OPTIONS", HERE / "lsan.supp")],
                "tsan": [("TSAN_OPTIONS", HERE / "tsan.supp")]}
if sys.platform == "win32":
    # MSVC's ASan (#888) has no UBSan or LeakSanitizer. allow_user_segv_handler doesn't exist
    # there (the client installs no exception filter on Windows, so ASan's own reports an
    # access violation), intercept_strndup is a Mac workaround, and
    # detect_stack_use_after_return needs /fsanitize-address-use-after-return at compile time.
    # The process exits with status 1 after a report.
    SANITIZER_OPTIONS["asan"] = {
        "ASAN_OPTIONS": "halt_on_error=1:abort_on_error=0:strict_string_checks=1"}
    SUPPRESSIONS["asan"] = [("ASAN_OPTIONS", HERE / "asan.supp")]
# The start of each kind of report, in the client's output.
SANITIZER_REPORT = re.compile(
    r"^(==\d+==ERROR: (?:AddressSanitizer|LeakSanitizer).*|.*: runtime error: .*|"
    r"WARNING: ThreadSanitizer: .*)$",
    re.MULTILINE)
_sanitizers = {}


def sanitizer_of(app):
    """"asan", "tsan" or None: which sanitizer the client binary was built with. Looks for the
    sanitizer's init symbol (static runtime) or runtime library name (dynamic) in the binary,
    and in the <binary>.debug.dylib that holds a Mac Debug build's code."""
    app = str(app)
    if app not in _sanitizers:
        files = [Path(app), Path(app + ".debug.dylib")]
        data = b"".join(f.read_bytes() for f in files if f.is_file())
        _sanitizers[app] = next((name for name, markers in SANITIZER_MARKERS.items()
                                 if any(m in data for m in markers)), None)
    return _sanitizers[app]


def sanitizer_reports(text):
    """Each sanitizer report in the client's output, as a string. An ASan report runs to its
    ABORTING line, a TSan one to its closing row of =; a UBSan report is its line plus the
    stack after it. LeakSanitizer lists every leak in one report; each leak is returned on
    its own, as "LeakSanitizer: Direct leak of ..." and its stack."""
    reports = []
    for match in SANITIZER_REPORT.finditer(text):
        rest = text[match.start():]
        if "LeakSanitizer" in match.group(1):
            end = rest.find("\nSUMMARY: AddressSanitizer")
            body = rest[:end if end > 0 else len(rest)]
            reports += ["LeakSanitizer: " + leak.strip()
                        for leak in re.split(r"\n(?=(?:Direct|Indirect) leak of )", body)[1:]]
            continue
        if "AddressSanitizer" in match.group(1):
            end = rest.find("==ABORTING")
        elif "ThreadSanitizer" in match.group(1):
            end = rest.find("\n==================", 1)
        else:  # UBSan: the stack is the indented lines that follow.
            lines = rest.splitlines()
            n = 1
            while n < len(lines) and lines[n].startswith("    #"):
                n += 1
            end = len("\n".join(lines[:n]))
        reports.append(rest[:end if end > 0 else 4000].rstrip())
    return reports


def report_kind(report):
    """A short name for a report, like "heap-use-after-free" or "data race"."""
    first = report.splitlines()[0]
    if "runtime error: " in first:
        return "UB: " + " ".join(first.split("runtime error: ", 1)[1].split()[:3]).rstrip(":")
    if first.startswith("LeakSanitizer: "):
        return first.split(" leak of ")[0].replace("LeakSanitizer: ", "").lower() + " leak"
    first = re.sub(r"^==\d+==ERROR: AddressSanitizer: |^WARNING: ThreadSanitizer: ", "", first)
    return re.sub(r" (on|in|at) .*$| \(pid=\d+\)$", "", first)


class Failed(Exception):
    pass


results = []


def check(name, passed, detail=""):
    results.append(passed)
    print(f"{'PASS' if passed else 'FAIL'}  {name}{f' ({detail})' if detail else ''}", flush=True)


def wait_for(description, condition, timeout):
    """Polls until condition() returns something truthy, and returns it."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        value = condition()
        if value:
            return value
        time.sleep(0.25)
    raise Failed(f"Timed out after {timeout} s waiting for {description}")


def screen_locked():
    if IS_MAC:
        return b"CGSSessionScreenIsLocked" in subprocess.check_output(
            ["ioreg", "-n", "Root", "-d1"])
    if sys.platform.startswith("linux"):
        return linux_screen_locked()
    return False  # Not detected on Windows: a hang there may be a locked screen.


def linux_screen_locked():
    """GNOME's screen shield, or the session's LockedHint for other desktops; False when
    neither answers."""
    try:
        active = subprocess.run(
            ["gdbus", "call", "--session", "--dest", "org.gnome.ScreenSaver",
             "--object-path", "/org/gnome/ScreenSaver",
             "--method", "org.gnome.ScreenSaver.GetActive"],
            capture_output=True, text=True, timeout=5)
        if active.returncode == 0:
            return "true" in active.stdout
        session = os.environ.get("XDG_SESSION_ID")
        if session:
            hint = subprocess.run(["loginctl", "show-session", session, "-p", "LockedHint",
                                   "--value"], capture_output=True, text=True, timeout=5)
            return hint.stdout.strip() == "yes"
    except (OSError, subprocess.TimeoutExpired):
        pass
    return False


def snapshot_real_installs():
    """What a test run must not change. Only meaningful with no other client running."""
    state = {}
    for root in REAL_INSTALLS:
        for path in [root / "settings.json", *sorted((root / "Logs").glob("*.log"))]:
            if path.exists():
                stat = path.stat()
                state[str(path)] = (stat.st_mtime, stat.st_size)
        mp4s = root / "content" / "mp4"
        if mp4s.exists():
            state[str(mp4s)] = sorted(p.name for p in mp4s.iterdir())
    return state


def parse_beats(text):
    """Heartbeats in a stretch of client log, as dicts of their fields plus 'time' (epoch seconds).

    Leaves out the last line, which the client may be partway through writing."""
    complete = text.rpartition("\n")[0]
    beats = []
    for match in BEAT_LINE.finditer(complete):
        # Fields after next= describe the next clip and reuse names like frame=, so prefix them.
        beat, prefix = {}, ""
        for key, value in FIELD.findall(match["fields"]):
            beat[prefix + key] = value
            if key == "next" and not prefix:
                prefix = "next_"
        for clip, state in CLIP_STATE.findall(match["fields"]):
            beat["state" if clip == "current" else "next_state"] = state
        beat["time"] = datetime.strptime(match["time"], "%Y-%m-%d %H:%M:%S.%f").timestamp()
        beats.append(beat)
    return beats


class Watchdog(threading.Thread):
    """Watches the client while a test runs: an unexpected exit, or a hang.

    A hang is no heartbeat for MAX_HEARTBEAT_GAP seconds, or the current clip's frame not
    moving for MAX_STUCK_SECONDS while the client says it is neither paused nor buffering.
    Holding a seek crossfade while the incoming clip buffers counts as buffering: the outgoing
    clip waits on its last frame, under the buffering moon, without setting buffering_pause.
    A locked screen stops rendering too, so it's reported as that, not as a hang. On a hang,
    the client's stacks are sampled once into the run folder."""

    def __init__(self, run, max_gap=MAX_HEARTBEAT_GAP, max_stuck=MAX_STUCK_SECONDS):
        super().__init__(daemon=True)
        self.test_run, self.max_gap, self.max_stuck = run, max_gap, max_stuck
        self.stopping = threading.Event()
        self.hang = None  # Description of the first hang seen.
        self.locked = False

    def stop(self):
        self.stopping.set()
        self.join(10)

    def check_once(self, now):
        run = self.test_run
        if not run.alive():
            return
        beats = run.heartbeats()
        if not beats:
            return  # Still starting up.
        last = beats[-1]
        gap = now - last["time"]
        problem = None
        if gap > self.max_gap:
            problem = f"no heartbeat for {gap:.1f} s"
        else:
            stuck_since = None
            for beat in reversed(beats):
                same = (beat.get("current") == last.get("current")
                        and beat.get("frame") == last.get("frame"))
                held = (beat.get("pending_seek_crossfade") == "1"
                        and beat.get("next_state") in ("buffering", "rebuffering"))
                moving = (beat.get("paused") == "0" and beat.get("buffering_pause") == "0"
                          and not held and beat.get("current", "-") != "-")
                if not (same and moving):
                    break
                stuck_since = beat["time"]
            if stuck_since is not None and last["time"] - stuck_since >= self.max_stuck:
                problem = (f"frame {last.get('frame')} of {last.get('current', '?')[:8]} stuck for "
                           f"{last['time'] - stuck_since:.0f} s while playing")
        if not problem:
            return
        if screen_locked():
            if not self.locked:
                print(f"NOTE  Screen is locked, which stops rendering ({problem})", flush=True)
            self.locked = True
            return
        self.hang = problem
        print(f"HANG  {problem}; sampling the client's stacks", flush=True)
        run.sample_stacks("hang")

    def run(self):  # threading.Thread entry point
        while not self.stopping.wait(0.5) and self.hang is None:
            try:
                self.check_once(time.time())
            except Exception as error:  # Never let the watchdog kill a test.
                print(f"Watchdog error: {error}", flush=True)


class Run:
    def __init__(self, work, app, media_dir, server_args=(), screenshots=True,
                 window_screenshots=False,
                 max_gap=MAX_HEARTBEAT_GAP, max_stuck=MAX_STUCK_SECONDS, content_settings=None,
                 player_settings=None, seed_content=None, shared_dir=None, data_dir=None,
                 session=None, client_args=(), client_env=None):
        # Changes to the client's environment: a name with a value sets it, one with None
        # removes it, such as HOME (code review L12).
        self.client_env = dict(client_env or {})
        # Extra command-line arguments for the client, such as /s (Windows screensaver mode).
        self.client_args = tuple(client_args)
        # Signs in with this session instead of the API key, for a server run with
        # --sessions (#901).
        self.session = session
        self.work = Path(work)
        # data_dir puts the data folder somewhere other than work/data, such as a small
        # volume (#903). With shared_dir, the Mac client chooses its data folder under
        # shared_dir as it would under /Users/Shared (#902), and data_dir is the folder it
        # should choose.
        self.shared_dir = shared_dir
        # A content folder (videos, metadata, diskcached.json) from an earlier run, copied in
        # before launch, as for a client that already has dreams cached.
        self.seed_content = seed_content
        self.content_settings = content_settings or {}  # Extra settings.content values.
        self.player_settings = player_settings or {}  # settings.player values, e.g. perceptual_fps.
        self.data = Path(data_dir) if data_dir else self.work / "data"
        self.data_dir_given = bool(data_dir)
        self.event_path = self.work / "events.jsonl"
        self.client_output = self.work / "client-output.log"
        self.app = app
        self.media_dir = media_dir
        self.server = None
        self.client = None
        self.watcher = None
        self.window_watcher = None
        self.watchdog = None
        self.marks = {}
        self.server_args = server_args
        # screenshots: the frames the client presents, in work/screens. window_screenshots:
        # on the Mac, also the window as screencapture sees it, in work/window-screens, which
        # includes the text overlays and what actually reached the screen, but needs Screen
        # Recording permission and stalls the render loop.
        self.screenshots = screenshots
        self.window_screenshots = window_screenshots
        self.sanitizer = sanitizer_of(app)
        slowdown = SLOWDOWN[self.sanitizer]
        self.max_gap, self.max_stuck = max_gap * slowdown, max_stuck * slowdown
        if self.sanitizer:
            print(f"NOTE  Client built with {self.sanitizer}; hang limits x{slowdown}", flush=True)
        self.started_at = None
        self.exit_code = None
        self.died_during_run = None  # Exit code if the client exited before the test stopped it.
        self.ignored_sigterm = False
        self.quit_cleanly = None  # Whether the client obeyed the test-only quit command.
        self.exited_on_quit = False  # It exited after quit, though maybe not with status 0.

    # What the client and server did.

    def events(self, kind=None):
        if not self.event_path.exists():
            return []
        events = [json.loads(line) for line in self.event_path.read_text().splitlines() if line.strip()]
        return [e for e in events if kind is None or e["kind"] == kind]

    def log_text(self):
        # The client logs UTF-8; without the encoding Windows reads it as cp1252, and lines with
        # non-ASCII text, like the downloader's "already cached — nothing to download", don't match.
        return "".join(p.read_text(encoding="utf-8", errors="replace")
                       for p in sorted((self.data / "Logs").glob("*.log"))) \
            if (self.data / "Logs").exists() else ""

    def heartbeats(self):
        # Read the log file, not the console output, which arrives in delayed chunks.
        return parse_beats(self.log_text())

    def alive(self):
        return self.client is not None and self.client.poll() is None

    def require_alive(self):
        """Raises Failed if the client has exited or hung; scenarios call it while waiting."""
        if not self.alive():
            raise Failed(f"Client exited during the run with {self.client.returncode}")
        if self.watchdog and self.watchdog.hang:
            raise Failed(f"Client hung: {self.watchdog.hang}")

    # Driving the client.

    def _control(self, path, body=None):
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(f"{BASE}{path}", data=data, method="POST",
                                         headers={"Content-Type": "application/json"})
        return json.load(urllib.request.urlopen(request))

    def send(self, event, **fields):
        """Sends a remote-control command, such as next or play_dream with uuid=..."""
        sockets = self._control("/control/emit",
                                {"args": ["new_remote_control_event", {"event": event, **fields}]})["sockets"]
        if sockets != 1:
            raise Failed(f"Sent {event} to {sockets} sockets, expected 1")

    def set_media_rate(self, bytes_per_second):
        """Limits all media downloads together to this many bytes a second; 0 removes the limit."""
        self._control(f"/control/media-rate?bytes_per_second={int(bytes_per_second)}")

    def drop_sockets(self, seconds):
        """Has the server close the client's socket and refuse it for seconds, as a server
        that restarts. Returns how many sockets it closed."""
        return self._control(f"/control/drop-sockets?seconds={seconds}")["sockets"]

    def control(self, action):
        """POSTs /control/<action>, such as expire-sessions (see server.py)."""
        self._control(f"/control/{action}")

    def stall(self, path, seconds=0):
        """Has the server hold requests for path (a prefix if it ends in *) from now on:
        for seconds, or until release() if 0."""
        self._control(f"/control/stall?path={urllib.parse.quote(path)}&seconds={seconds}")

    def release(self):
        """Answers every API request the server is holding for --stall, and stops holding more."""
        self._control("/control/release")

    def emit(self, args=None, raw=None):
        """Sends any Socket.IO event, or a raw text frame, to the client."""
        body = {"raw": raw} if raw is not None else {"args": args}
        sockets = self._control("/control/emit", body)["sockets"]
        if sockets != 1:
            raise Failed(f"Sent a socket message to {sockets} sockets, expected 1")

    # Starting and stopping.

    def start(self, before_client=None):
        """Starts the server, then the client. before_client, if given, is called once
        settings.json is written and the server is up, just before the client starts: the
        place to fill the disk, so the client never sees it with room left."""
        self.work.mkdir(parents=True, exist_ok=True)
        self.data.mkdir(parents=True, exist_ok=self.data_dir_given)
        if self.seed_content:
            shutil.copytree(self.seed_content, self.data / "content")
        # Stored credentials that must be ignored, because the server is plain http.
        (self.data / "settings.json").write_text(json.dumps({"settings": {
            "player": self.player_settings,
            "content": {"server": BASE, "sealed_session": STORED_SESSION, "api_key": STORED_KEY,
                        **self.content_settings}}}))
        self.server = subprocess.Popen([
            sys.executable, str(HERE / "server.py"), "--media-dir", str(self.media_dir),
            "--port", str(PORT), "--event-log", str(self.event_path), *self.server_args,
            # Last, so they win over the test's own choice of dreams.
            *(("--playlist", PLAYLIST, "--dreams", "0", "--min-frames", "0") if PLAYLIST else ())])

        def healthy():
            if self.server.poll() is not None:
                raise Failed(f"Mock server exited with {self.server.returncode}")
            try:
                return json.load(urllib.request.urlopen(f"{BASE}/control/health", timeout=1))
            except OSError:
                return None

        health = wait_for("the server to start", healthy, 60)
        self.dreams, self.dream_fps = health["dreams"], health["fps"]
        self.dream_frames, self.playlists = health["frames"], health["playlists"]
        self.nsfw_dreams = set(health["nsfw"])
        env = {**os.environ, "INFINIDREAM_DATA_DIR": str(self.data),
               "INFINIDREAM_API_KEY": API_KEY, "INFINIDREAM_HEARTBEAT_SECONDS": "1",
               **SANITIZER_OPTIONS.get(self.sanitizer, {})}
        env.pop("INFINIDREAM_TEST_SESSION", None)
        if sys.platform == "darwin":
            # Metal API validation, as Xcode's Run turns on: a misused Metal call stops the
            # client with a "failed assertion" message, which fails the test as a crash.
            env["MTL_DEBUG_LAYER"] = "1"
        if self.session:
            env["INFINIDREAM_TEST_SESSION"] = self.session
        if self.shared_dir:
            # INFINIDREAM_DATA_DIR stays set, for its other test-run effects; the client
            # ignores it as a folder when INFINIDREAM_SHARED_DIR is set.
            env["INFINIDREAM_DATA_DIR"] = str(self.work / "unused-data-dir")
            env["INFINIDREAM_SHARED_DIR"] = str(self.shared_dir)
        if self.sanitizer:
            for variable, path in SUPPRESSIONS[self.sanitizer]:
                if path.exists():
                    # Quoted, because a Windows path has a colon, which separates options.
                    env[variable] = env.get(variable, "") + f":suppressions='{path}'"
        for variable, value in self.client_env.items():
            if value is None:
                env.pop(variable, None)
            else:
                env[variable] = value
        if before_client:
            before_client()
        watcher = None
        if self.screenshots and screens.can_capture():
            watcher = screens.ScreenWatcher(None, self.work / "screens")
            watcher.folder.mkdir(parents=True, exist_ok=True)
            env.update(watcher.client_env())
        self.started_at = time.time()
        with open(self.client_output, "w") as output:
            command = [str(self.app), *(["--fullscreen"] if FULLSCREEN else []), *self.client_args]
            self.client = subprocess.Popen(command, env=env, stdout=output,
                                           stderr=subprocess.STDOUT)
        if watcher:
            watcher.pid = self.client.pid
            self.watcher = watcher
            self.watcher.start()
        if self.window_screenshots and screens.can_capture(window=True):
            self.window_watcher = screens.ScreenWatcher(self.client.pid,
                                                        self.work / "window-screens", window=True)
            self.window_watcher.start()
        self.watchdog = Watchdog(self, self.max_gap, self.max_stuck)
        self.watchdog.start()

    def wait_until_ready(self):
        """Waits for the client's hello and its socket connect on /remote-control."""
        def ready():
            self.require_alive()
            hello = any("/client/hello" in e["path"] for e in self.events("http"))
            connected = any(e["data"].startswith("40/remote-control") for e in self.events("ws_recv"))
            return hello and connected
        wait_for("the client's hello and socket connect", ready, 60)

    def wait_until_playing(self, timeout=120):
        """Waits for three heartbeats of a clip whose frames advance, and returns the last."""
        def playing():
            self.require_alive()
            beats = [b for b in self.heartbeats() if b.get("current", "-") != "-" and "frame" in b]
            if len(beats) >= 3 and beats[-1]["frame"] != beats[-3]["frame"]:
                return beats[-1]
            return None
        return wait_for("heartbeats with advancing frames", playing, timeout)

    def sample_stacks(self, label):
        """Saves the client's stacks, for a hang or a slow exit: a few seconds of samples on
        the Mac, every thread's backtrace from gdb on Linux (in a test run the client lets
        this harness's children attach, despite ptrace_scope=1)."""
        linux = sys.platform.startswith("linux")
        if not self.alive() or not (IS_MAC or linux):
            return None
        path = self.work / f"stacks-{label}.txt"
        try:
            if IS_MAC:
                subprocess.run(["sample", str(self.client.pid), "3", "-file", str(path)],
                               capture_output=True, timeout=30)
            elif not shutil.which("gdb"):
                print("Couldn't sample the client: gdb isn't installed", flush=True)
                return None
            else:
                gdb = subprocess.run(["gdb", "-p", str(self.client.pid), "-batch", "-nx",
                                      "-ex", "set pagination off",
                                      "-ex", "thread apply all bt 40"],
                                     capture_output=True, text=True, timeout=60)
                if "Thread" not in gdb.stdout:
                    print(f"Couldn't sample the client: {gdb.stderr.strip()[:300]}", flush=True)
                    return None
                path.write_text(gdb.stdout)
        except (OSError, subprocess.TimeoutExpired) as error:
            print(f"Couldn't sample the client: {error}", flush=True)
            return None
        print(f"Stacks saved to {path}", flush=True)
        return path

    def stop(self, quit_timeout=15):
        """Stops the client and the server.

        Sends the test-only quit command first, the same path as the user quitting. If the
        client doesn't exit within quit_timeout, falls back to SIGTERM, then kills it after
        15 s more. Returns the client's exit code, as Popen reports it: negative for a signal."""
        if self.watchdog:
            self.watchdog.stop()
        if self.watcher:
            self.watcher.stop()
        if self.window_watcher:
            self.window_watcher.stop()
        if self.client:
            if not self.alive():
                self.died_during_run = self.client.returncode
            else:
                self.quit_cleanly = False
                try:
                    self.send("quit")
                    self.client.wait(quit_timeout)
                    self.exited_on_quit = True
                    self.quit_cleanly = self.client.returncode == 0
                except (Failed, OSError) as error:
                    print(f"Couldn't send quit: {error}", flush=True)
                except subprocess.TimeoutExpired:
                    print(f"Client didn't quit within {quit_timeout} s; sampling it and sending SIGTERM",
                          flush=True)
                    self.sample_stacks("ignored-quit")
            if self.alive():
                self.client.send_signal(signal.SIGTERM)
                try:
                    self.client.wait(15)
                except subprocess.TimeoutExpired:
                    print("Client ignored SIGTERM for 15 s; sampling and killing it", flush=True)
                    self.ignored_sigterm = True
                    self.sample_stacks("ignored-sigterm")
                    self.client.kill()
                    self.client.wait()
            self.exit_code = self.client.returncode
        if self.server:
            self.server.terminate()
            self.server.wait()
        return self.exit_code


# Command-line options every test shares.

# The fixture set a test serves when given neither --set nor --media-dir: a fixed set of videos,
# so a run doesn't change when the alpha client's cache does. A test can choose its own with
# parser.set_defaults(set=...).
MAX_PINGS_PER_SECOND = 10  # verify_server's limit (#1047)
DEFAULT_SET = "local-v1"


# A real playlist of a snapshot set to serve instead of made-up playlists (--playlist).
PLAYLIST = None

# Start the client fullscreen instead of in a window (--fullscreen).
FULLSCREEN = False


def add_media_args(parser):
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--set", help="fixture set to serve (see fixtures.py), by name or path; "
                       f"defaults to {DEFAULT_SET}")
    group.add_argument("--media-dir", help="folder of <uuid>.mp4 to serve instead of a fixture set, "
                       f"such as the alpha client's cache, {server.CLIENT_CACHE}")
    parser.add_argument("--playlist", help="serve only this real playlist of a snapshot --set, all "
                        "its dreams whatever their length, and start the client on it")
    parser.add_argument("--fullscreen", action="store_true",
                        help="start the client fullscreen instead of in a window")
    parser.add_argument("--no-keep-awake", action="store_true",
                        help="let the screen blank, lock or sleep during the run")


def first_dream(media_dir, dreams):
    """The record of the dream the client plays first: the start of the --playlist, or else
    the first dream the server lists."""
    if PLAYLIST:
        import server
        manifest = json.loads((Path(media_dir) / "manifest.json").read_text())
        order = next(p["uuids"] for p in manifest["playlists"] if p["id"] == PLAYLIST)
        records = server.snapshot_records(media_dir)
        return next(records[u] for u in order if u in records)
    return next(iter(dreams.values()))


def resume_settings(dream_uuid, frame):
    """settings.content values that make a fresh client resume dream_uuid at frame, as if it
    had been quit there. The client resumes only when the playlist it saved matches the one
    the server starts it on, so that is saved too. frame goes into settings.json as it is,
    so a float or an out-of-range number can be stored."""
    return {"current_playlist_uuid": PLAYLIST or server.PLAYLIST_UUID,
            "last_played_uuid": dream_uuid, "last_played_frame": frame}


def load_dreams(media_dir, count, min_frames, pick="smallest"):
    """The dreams a test's server will serve: server.load_dreams, or with --playlist up to count
    of that playlist's dreams of any length."""
    import server
    if PLAYLIST:
        dreams = server.load_dreams(media_dir, 0, 0, pick, PLAYLIST)
        return dict(list(dreams.items())[:count])
    return server.load_dreams(media_dir, count, min_frames, pick)


def keep_awake():
    """Keeps the screen from blanking, locking or sleeping until this process exits, since a
    locked screen stops the client's render loop. Uses caffeinate on the Mac,
    gnome-session-inhibit (or systemd-inhibit) on Linux, and SetThreadExecutionState on
    Windows. Turned off with --no-keep-awake."""
    pid = str(os.getpid())
    if sys.platform == "win32":
        import ctypes
        # SetThreadExecutionState keeps the display and system awake but doesn't stop the screen
        # saver, which would start the installed client (writing to the real install) and lock
        # the screen. So the screen saver is also turned off for this session, without
        # SPIF_UPDATEINIFILE so the registry is untouched, and turned back on at exit.
        user32 = ctypes.windll.user32
        SPI_GETSCREENSAVEACTIVE, SPI_SETSCREENSAVEACTIVE = 0x0010, 0x0011
        active = ctypes.c_int(0)
        if (user32.SystemParametersInfoW(SPI_GETSCREENSAVEACTIVE, 0, ctypes.byref(active), 0)
                and active.value):
            if user32.SystemParametersInfoW(SPI_SETSCREENSAVEACTIVE, 0, None, 0):
                atexit.register(user32.SystemParametersInfoW, SPI_SETSCREENSAVEACTIVE, 1, None, 0)
                print("Turned the screen saver off during the run", flush=True)
            else:
                print("Couldn't turn the screen saver off; it may stop the run", flush=True)
        # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED, held until the process exits.
        if ctypes.windll.kernel32.SetThreadExecutionState(0x80000000 | 0x1 | 0x2):
            print("Keeping the screen awake during the run", flush=True)
            return
    elif IS_MAC:
        command = ["caffeinate", "-dimsu", "-w", pid]
    elif shutil.which("gnome-session-inhibit"):
        command = ["gnome-session-inhibit", "--inhibit", "idle:suspend", "--reason",
                   "infinidream mock-server tests", "tail", f"--pid={pid}", "-f", "/dev/null"]
    else:
        command = ["systemd-inhibit", "--what=idle:sleep", "--why=infinidream mock-server tests",
                   "tail", f"--pid={pid}", "-f", "/dev/null"]
    if sys.platform != "win32":
        try:
            # Ends by itself when this process exits, however it exits.
            inhibitor = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                         start_new_session=True)
            try:
                inhibitor.wait(0.5)  # exits at once when it can't inhibit, e.g. no session
            except subprocess.TimeoutExpired:
                print(f"Keeping the screen awake during the run ({command[0]})", flush=True)
                return
        except OSError:
            pass
    print("Couldn't keep the screen awake; a screen saver or lock may stop the run", flush=True)


def resolve_media(args):
    """Points args.media_dir at the chosen fixture set, after checking its md5s. With neither
    --set nor --media-dir, that's DEFAULT_SET."""
    global PLAYLIST, FULLSCREEN
    PLAYLIST = getattr(args, "playlist", None)
    FULLSCREEN = getattr(args, "fullscreen", False)
    if PLAYLIST and not args.set:
        sys.exit("--playlist needs --set, a snapshot fixture set")
    if PLAYLIST:
        print(f"Serving only playlist {PLAYLIST}", flush=True)
    if not getattr(args, "no_keep_awake", False):
        keep_awake()
    if not args.set and not args.media_dir:
        args.set = DEFAULT_SET
    if not args.set:
        return
    import fixtures
    folder = fixtures.set_dir(args.set)
    problems = fixtures.verify(folder)
    if problems:
        sys.exit(f"Fixture set {folder} failed its check: {'; '.join(problems[:3])}")
    args.media_dir = str(folder)
    print(f"Serving fixture set {folder}", flush=True)


# Checks that apply to every run.

def describe_exit(code):
    if code is None:
        return "still running"
    if code >= 0xC0000000:  # A Windows exception, such as 0xC0000005 for an access violation.
        return f"crashed with exception 0x{code:08X}"
    if code < 0:
        try:
            return f"killed by {signal.Signals(-code).name}"
        except ValueError:
            return f"killed by signal {-code}"
    return f"exit status {code}"


def collect_crash_reports(run, wait=10):
    """Copies the crash reports macOS wrote for this run's client into the run folder.

    ReportCrash writes them a few seconds after the process dies, so this waits up to `wait`
    seconds when the exit looks like a crash. Returns a list of (path, summary)."""
    if not run.client:
        return []
    pid = run.client.pid
    deadline = time.time() + wait
    found = []
    while True:
        for path in CRASH_REPORTS.glob("infinidream*.ips"):
            if path.stat().st_mtime < run.started_at - 1 or any(path == f[0] for f in found):
                continue
            header, _, body = path.read_text(errors="replace").partition("\n")
            try:
                report = json.loads(body)
            except ValueError:
                continue
            if report.get("pid") != pid:
                continue
            copy = run.work / path.name
            shutil.copy(path, copy)
            found.append((path, summarize_crash(report)))
        if found or time.time() > deadline:
            return [(run.work / p.name, s) for p, s in found]
        time.sleep(1)


# The client's own signal handler. When a crash goes through it, the frames just below it are
# where the fault really happened; what's above is the handler's exit() going wrong (#769).
SIGNAL_HANDLER_FRAMES = ("signal_handler", "_sigtramp")
NOISE_IMAGES = ("libsystem_", "libc++abi", "libobjc")


def _frame_text(frame, images):
    index = frame.get("imageIndex")
    image = images[index].get("name", "?") if index is not None and index < len(images) else "?"
    where = f" {frame['sourceFile']}:{frame['sourceLine']}" if frame.get("sourceFile") else ""
    return image, f"  {image}  {frame.get('symbol', '?')}{where}"


def summarize_crash(report, frames=8):
    """The exception, the original fault if the client's signal handler caught one, and the
    top of the crashed thread's stack, from an .ips report."""
    exception = report.get("exception", {})
    lines = [f"{exception.get('type', '?')} {exception.get('signal', '')}".strip()]
    for text in (report.get("asi") or {}).values():
        lines.append(" ".join(text))
    images = report.get("usedImages", [])
    try:
        for number, thread in enumerate(report.get("threads", [])):
            stack = thread.get("frames", [])
            caught = next((i for i, f in enumerate(stack)
                           if any(s in (f.get("symbol") or "") for s in SIGNAL_HANDLER_FRAMES)), None)
            if caught is None:
                continue
            below = [f for f in stack[caught + 1:]
                     if not any(s in (f.get("symbol") or "") for s in SIGNAL_HANDLER_FRAMES)]
            lines.append(f"original fault, caught by the client's signal handler (thread {number}):")
            lines += [_frame_text(f, images)[1] for f in below[:frames]]
            break
        thread = report["threads"][report["faultingThread"]]
        lines.append(f"crashed thread {report['faultingThread']} "
                     f"{thread.get('name') or thread.get('queue') or ''}".rstrip() + ":")
        shown = 0
        for frame in thread["frames"]:
            image, text = _frame_text(frame, images)
            if image.startswith(NOISE_IMAGES):
                continue
            lines.append(text)
            shown += 1
            if shown == frames:
                break
    except (KeyError, IndexError, TypeError):
        pass
    return "\n".join(lines)


RENDER_THREAD_REQUEST = re.compile(r"Network request on the render thread\b.*?\): (\S+)")


def check_performance(run):
    """The heartbeat's performance figures (client#1067): checks only that they're sane, which
    holds on any machine, and prints their averages, which run_all.py shows per test. CPU is in %
    at 100 per busy core (-1 before the first measurement); the times are ms per frame (-1 for
    none). No limits: what playback costs depends on the machine."""
    beats = [b for b in run.heartbeats() if "cpu" in b]
    if not beats:
        return

    def num(beat, key):
        try:
            return float(beat.get(key, "-1"))
        except ValueError:
            return float("nan")

    problems = []
    for beat in beats:
        cores = num(beat, "cores")
        top = 100 * max(cores, 1) * 1.05 + 5  # sampling noise
        bad = []
        if not cores >= 1:
            bad.append(f"cores={beat.get('cores')}")
        for key in ("cpu", "cpu_total"):
            v = num(beat, key)
            if not (v == -1 or 0 <= v <= top):
                bad.append(f"{key}={beat.get(key)}")
        gpu = num(beat, "gpu_ms")
        if not (gpu == -1 or 0 <= gpu < 1000):  # a timestamp wrap gives a huge one (#1039)
            bad.append(f"gpu_ms={beat.get('gpu_ms')}")
        frame, hud = num(beat, "cpu_frame_ms"), num(beat, "hud_ms")
        for key, v in (("cpu_frame_ms", frame), ("hud_ms", hud)):
            if not (v == -1 or 0 <= v < 5000):
                bad.append(f"{key}={beat.get(key)}")
        if frame >= 0 and hud > frame + 0.05:  # the HUD is part of the frame
            bad.append(f"hud_ms={beat.get('hud_ms')} > cpu_frame_ms={beat.get('cpu_frame_ms')}")
        if bad:
            problems.append(", ".join(bad))
    check("Heartbeat performance figures are sane", not problems,
          f"{len(problems)} of {len(beats)} heartbeats: {problems[0]}" if problems else "")

    def mean(key, positive=False):
        values = [num(b, key) for b in beats]
        values = [v for v in values if (v > 0 if positive else v >= 0)]
        return sum(values) / len(values) if values else None

    cores = int(num(beats[-1], "cores"))
    parts = []
    if (cpu := mean("cpu")) is not None:
        total = mean("cpu_total")
        parts.append(f"cpu {cpu:.0f}%" + (f" (all apps {total:.0f}%" if total is not None else " (")
                     + f", of {100 * cores}%)")
    for key, label in (("cpu_frame_ms", "cpu_frame"), ("hud_ms", "hud"), ("gpu_ms", "gpu")):
        if (v := mean(key, positive=key == "gpu_ms")) is not None:
            parts.append(f"{label} {v:.2f} ms")
    if parts:
        print(f"Performance: {', '.join(parts)}, over {len(beats)} heartbeats", flush=True)


def verify_process(run, signed_out=False):
    """Crash and hang verdicts. Call after run.stop(). signed_out: the client signed out, which
    closes its socket until the next sign-in, so it can't be asked to quit; SIGTERM ends it."""
    if not run.client:
        return
    code = run.exit_code
    check("Client kept running until the test stopped it", run.died_during_run is None,
          describe_exit(run.died_during_run) if run.died_during_run is not None else "")
    if run.died_during_run is None and signed_out and sys.platform == "win32":
        # Windows has no signals: send_signal(SIGTERM) is TerminateProcess(handle, 1), which the
        # client can't catch or ignore, so status 1 is the only one it can end with.
        check("Signed out, so stopped with TerminateProcess", code == 1, describe_exit(code))
    elif run.died_during_run is None and signed_out:
        check("Signed out, so stopped with SIGTERM, which it obeyed",
              code == -signal.SIGTERM and not run.ignored_sigterm,
              describe_exit(code) + (" after ignoring SIGTERM" if run.ignored_sigterm else ""))
    elif run.died_during_run is None:
        check("Client quit cleanly when asked", bool(run.quit_cleanly),
              describe_exit(code) if run.quit_cleanly else
              # A sanitizer report at exit (e.g. LeakSanitizer's leaks) makes the status 1.
              f"exited on quit with {describe_exit(code)}" if run.exited_on_quit else
              f"didn't quit; then {describe_exit(code)}" + (" after ignoring SIGTERM" if run.ignored_sigterm else ""))
        if run.quit_cleanly:
            leftovers = sorted(p.name for p in (run.data / "content").rglob("*.tmp"))
            listed = ", ".join(leftovers[:5]) + (f" and {len(leftovers) - 5} more" if len(leftovers) > 5 else "")
            if leftovers and not IS_MAC:
                # Known on Windows and Linux (#800): a .tmp can outlive a clean quit, and the next
                # start removes it. Noted, not failed, until fixed.
                print(f"NOTE  Partial downloads left after quitting, known on Windows and Linux (#800): {listed}",
                      flush=True)
            else:
                check("No partial downloads left after quitting", not leftovers, listed)
    crashy = code is not None and code < 0 and code != -signal.SIGTERM
    reports = collect_crash_reports(run, wait=10 if crashy or run.died_during_run is not None else 2)
    check("No crash report", not reports, ", ".join(p.name for p, _ in reports))
    for path, summary in reports:
        print(f"Crash report {path}:\n{summary}", flush=True)
    swallowed = "RECEIVED SIGSEGV" in run.log_text()
    check("No crash hidden by the client's SIGSEGV handler", not swallowed,
          "the log says RECEIVED SIGSEGV" if swallowed else "")
    # The client logs this in every build (and asserts in Debug): a request on the render thread
    # stops drawing until it's answered, and froze the Mac app until macOS killed it (#913).
    urls = RENDER_THREAD_REQUEST.findall(run.log_text())
    check("No network request on the render thread", not urls,
          f"{len(urls)}: {', '.join(sorted(set(urls))[:3])}" if urls else "")
    hang = run.watchdog.hang if run.watchdog else None
    check("No hang", hang is None, hang or "")
    check_performance(run)
    if run.sanitizer:
        output = run.client_output.read_text(encoding="utf-8", errors="replace") \
            if run.client_output.exists() else ""
        reports = sanitizer_reports(output)
        kinds = sorted({report_kind(r) for r in reports})
        check(f"No {run.sanitizer} report", not reports,
              f"{len(reports)}: {'; '.join(kinds[:3])}" if reports else "")
        if reports:
            (run.work / "sanitizer-reports.txt").write_text("\n\n".join(reports) + "\n")
            print(f"First report (all in {run.work / 'sanitizer-reports.txt'}):", flush=True)
            print("\n".join(reports[0].splitlines()[:40]), flush=True)


def peak_per_second(times):
    """The most of these sorted times within any one second."""
    peak, start = 0, 0
    for end, t in enumerate(times):
        while t - times[start] >= 1.0:
            start += 1
        peak = max(peak, end - start + 1)
    return peak


def verify_server(run, before, require_download=True, require_media=True):
    """What the server saw, credentials, downloads and real installs. require_media=False is
    for a run in which the client is given no dreams, so asks for no video at all."""
    http = run.events("http")
    socket_opens = run.events("ws_open")

    sent = json.dumps(http + socket_opens)
    check("Stored login was never sent", STORED_SESSION not in sent and STORED_KEY not in sent)
    api_calls = [e for e in http if e["path"].startswith("/api/")]
    if run.session:
        # A session wins over the key, and each one came from the test or the server.
        ours = lambda e: not e["api_key"] and re.fullmatch(r"wos-session=mock-session-\d+", e["cookie"] or "")
        check("Every API call used a test session, not the key",
              bool(api_calls) and all(ours(e) for e in api_calls), f"{len(api_calls)} calls")
        check("Socket connected with a test session", bool(socket_opens) and all(ours(e) for e in socket_opens))
    else:
        check("Every API call used the env key",
              bool(api_calls) and all(e["api_key"] == API_KEY for e in api_calls),
              f"{len(api_calls)} calls")
        check("Socket connected with the env key",
              bool(socket_opens) and all(e["api_key"] == API_KEY for e in socket_opens))
    # The install ID (#910) and mode (#907), on every API call and the socket (headers and
    # query), and the ID is the one saved in settings.json.
    saved_id = json.loads((run.data / "settings.json").read_text()).get("settings", {}) \
        .get("app", {}).get("client_id")
    ids = {e.get("client_id") for e in api_calls + socket_opens} | \
        {e.get("query_client_id") for e in socket_opens}
    check("Every API call and the socket sent the saved install ID",
          bool(saved_id) and re.fullmatch(r"[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}",
                                          saved_id) is not None and ids == {saved_id},
          f"saved {saved_id}, sent {sorted(map(str, ids))}")
    modes = {e.get("client_mode") for e in api_calls + socket_opens} | \
        {e.get("query_client_mode") for e in socket_opens}
    check("Every API call and the socket sent mode app", modes == {"app"},
          f"sent {sorted(map(str, modes))}")
    check("Stored settings were left alone", all(
        s in (run.data / "settings.json").read_text() for s in (STORED_SESSION, STORED_KEY)))

    # With sessions, a 401 for an ended session is the server working; the test checks those.
    refused = {e["path"] for e in run.events("session_refused")}
    unexpected = [e for e in http if e["status"] >= 400
                  and not (e["status"] == 401 and e["path"] in refused)]
    check("Server returned no errors", not unexpected, json.dumps(unexpected[:3]) if unexpected else "")
    # A client that pinged on every frame took the real server down (#1047). A few at once
    # are fine (connecting flushes the ones queued before it).
    pings = sorted(e["t"] for e in run.events("ws_recv") if e["data"].startswith('42/remote-control,["ping"'))
    peak = peak_per_second(pings)
    check(f"Client never pinged more than {MAX_PINGS_PER_SECOND} times in a second",
          peak <= MAX_PINGS_PER_SECOND, f"peak {peak}, {len(pings)} pings in all")
    unhandled = run.events("unhandled")
    check("Client asked for nothing the server lacks", not unhandled,
          ", ".join(sorted({e["path"] for e in unhandled})))
    media = [e for e in http if e["path"].startswith("/media/")]
    if require_media:
        check("Client downloaded media over http", bool(media), f"{len(media)} requests")

    records = {}
    for path in (run.data / "content" / "json").rglob("*.json"):
        try:
            for dream in json.loads(path.read_text()).get("data", {}).get("dreams", []):
                records[dream["uuid"]] = dream
        except (ValueError, AttributeError):
            pass
    cached = list((run.data / "content" / "mp4").glob("*.mp4"))
    wrong = [p.name for p in cached if p.stem in records
             and hashlib.md5(p.read_bytes()).hexdigest() != records[p.stem]["md5"]]
    checked = sum(p.stem in records for p in cached)
    check("Finished downloads match their md5", (checked > 0 or not require_download) and not wrong,
          f"{checked} checked" + (f", wrong: {wrong}" if wrong else ""))

    check("Client's log is in the test folder", "Attaching Log" in run.log_text())
    changed = [k for k, v in snapshot_real_installs().items() if before.get(k) != v]
    check("Real installs were not changed", not changed, ", ".join(changed))


def finish(work, keep):
    """Prints the totals, removes the run folder if everything passed, and exits."""
    passed = bool(results) and all(results)
    print(f"\n{sum(results)} of {len(results)} checks passed", flush=True)
    if passed and not keep:
        shutil.rmtree(work)
    else:
        print(f"Artifacts kept in {work}", flush=True)
    sys.exit(0 if passed else 1)
