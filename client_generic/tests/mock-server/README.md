# Mock server

A small stand-in for the infinidream backend, for testing the client without real
servers (#733). It has a total rate limit on media and can send any socket message, including
malformed ones, but no other faults or chaos yet. Written for the Mac; all the tests also run on
Windows (see "On Windows").

- `server.py` serves the client API, the `/remote-control` socket and media on one port. Media
  can be limited to a set total rate with `--media-rate`, or during a run with
  `POST /control/media-rate?bytes_per_second=N`. `--pick largest` serves the biggest videos.
  `POST /control/emit` sends any Socket.IO event, or a raw frame, to the client.
  `--stall PATH=SECONDS` holds API requests for that path (a prefix if it ends in `*`), like a
  server that has stopped answering; 0 holds them until `POST /control/release`.
  `--sessions` checks logins as the real server does: sessions that end, refresh once and are
  rotated, driven by `POST /control/expire-sessions`, `rotate-session` and `clear-cookie`.
  With it, `--refresh-unavailable N` answers the first N session refreshes with 503, so the
  client starts offline on its cache and signs in when it retries 60 s later.
  `--unknown-playlist` adds a playlist whose dreams have no records, so the client's playlist is
  empty (off by default, so the chaos tests don't pick it).
  Hello is the POST (e-dream-ai/backend#550), with `nsfw` and `dislikesUpdatedAt`;
  `--legacy-hello` answers it with 404, as an older backend, so the client falls back to the GET.
  `--nsfw-dream UUID` marks a dream NSFW, `--account-nsfw` has Hello allow NSFW, and
  `POST /control/account` with `{"nsfw": …, "dislikes": [...]}` changes the account during a run.
- `harness.py` is shared by the tests: it launches the client in its own data folder, drives
  it over the socket, stops it with the test-only `quit` command, and makes the checks every
  test needs, including crash and hang detection (below).
- `e2e_test.py` watches the client play, sends `next` and `pause`, and checks the results,
  including screenshots: the client's own frames, and on the Mac captures of the window too.
- `commands_test.py` sends `next` five times, `previous`, `play_dream` with and without a
  frame number, `forward` and `backward`, and checks each one's effect in the heartbeat. The
  `next`s run over a slow link, so some start a dream that is still downloading, and each
  must add its dream to the play history (#771).
- `chaos_test.py` sends about 200 random commands a minute (including `play_dream` at random
  frames and near the end, and `play_playlist` across the server's four playlists) while
  changing the media rate every few seconds, then checks the client recovers. `--seed N`
  replays a run; every action goes to `actions.jsonl` in the run folder. It finds more
  with a sanitized build (see "Sanitizers").
- `navigation_chaos_test.py` is the same with only `next`, `previous`, `forward`, `backward`,
  `play_playlist` and `play_dream`, and the rate changing every 1 to 4 seconds.
- `keyframe_test.py` plays a keyframed playlist from a snapshot set (default `wanderlust-v1`)
  and checks every move against its keyframe graph: along a chain with `next`, when dreams end
  by themselves, from a dead end and inside a cycle. A move must take an unplayed dream that
  starts where the current one ends, if there is one, and be seamless exactly when it does. A
  natural end may only go to a cached dream (by design, #269), so there only cached matches
  count. `--rate N` streams over a limited link.
- `auth_test.py` signs in with a session, not the API key, and checks the client keeps its
  login when the server rotates the session, sends an empty cookie, or ends the session while
  requests are under way on several threads: one refresh, none refused, every request retried
  (#901). The client takes the session from `INFINIDREAM_TEST_SESSION` and keeps its
  replacements in memory; over plain http it still never reads or writes the stored login.
- `hello_test.py` checks Hello (#1083, #1076), with the hourly refresh cut to 8 s
  (`INFINIDREAM_TEST_HELLO_REFRESH_SECONDS`). `post`: launch sends `{"reason": "start"}`, an
  NSFW dream is left out for an account that doesn't allow it, the dislikes are fetched only
  when `dislikesUpdatedAt` changes, a refresh records a dislike and the NSFW setting made on
  the "website" (`/control/account`), an emptied list clears the local one, and turning NSFW
  off while an NSFW dream plays moves on to the next. `legacy`: against `--legacy-hello`,
  launch falls back to the GET without a session refresh, and the refresh to `/client/quota`.
  `lost`: a session the server doesn't know at launch signs out and forgets the saved
  account (NSFW, dislikes, playlist). `signout`: the test-only `sign_out` command (honored,
  like `quit`, only when `INFINIDREAM_DATA_DIR` is set) signs out while the server holds a
  refresh; its reply, which allows NSFW and adds a dislike, must be dropped. `switch`: account
  A signs out and account B signs in in place (the test-only
  `INFINIDREAM_TEST_SIGN_IN_AFTER_SIGN_OUT` names B's session, accepted by the server's
  `--extra-session`); B must get its own NSFW setting, dislikes, playlist and session. Both
  shortcuts go once tests drive the real settings and wizard (#1090). About three and a half
  minutes.
- `timeout_test.py` has the server hold a download link request, then a playlist request,
  without answering, and checks the client gives up after 20 s and 60 s (the limits in
  `Networking.h`), doesn't ask again at once, keeps playing, and that the request works once
  the server answers again (#894). `POST /control/stall` starts a stall during a run.
- `repro_test.py` reproduces client bugs found with these tests, one fresh client per case:
  `seek-past-end` (#775), `seek-near-end` (its control), `previous-after-wrap` and
  `previous-two-dreams` (#776), and `switch-as-dream-ends`, a `play_dream` to an uncached dream
  over a slow link just before the current dream ends, which must still fade in (#890), from
  a last frame that holds still (#936: it stuttered between two frames);
  `launch-metadata-stall`, where the server holds the dream metadata request a resuming client
  makes at launch and the render loop must keep going (#913: it froze the Mac app's main
  thread); and `previous-empty-playlist` and `previous-at-launch`, a `previous` on an empty
  playlist and before the playlist has loaded, which must not crash (#914). `previous-at-launch`
  first runs a client until it has cached a dream, since the crash needs something in the
  cache. `preload-at-sign-in` starts a client offline on a full cache, holds its sign-in retry
  until it begins preloading the next dream, then lets it through: the playlist set up on
  sign-in left the dropped preload marked in progress, so the dream froze on its last frame
  while the client pinged ~120-240 times a second, which took the real server down (#1047).
  Each checks the right behavior, so it fails until the bug is
  fixed and then guards against it coming back.
- Every test that calls `verify_server` also checks the client never sent more than 10 pings
  in any second (#1047).
- `crash_test.py` sends malformed remote-control messages, one per fresh client, and checks
  the client survives each. `--list` shows the cases; `--case NAME` runs one.
- `throttle_test.py` serves the largest videos over a limited link, drops the rate below
  the client's 10% adaptive-speed floor and raises it again, and checks that the client rebuffers and
  recovers while its render loop keeps going, and that the buffering moon is up while it's starved
  (the client logs `Buffering moon shown` / `hidden`). It takes about 45 seconds, and runs
  without screenshots, because taking them stalls the render loop. It plays at 30 fps
  (`--fps`), above the client's default 20, because a rebuffer used to wait for a second of
  frames, more than the decoder queues above 21 fps, and never end.
- `moon_test.py` lets the client download every dream, then sends `next` 8 times between
  cached dreams and checks the buffering moon never shows (#823). The incoming decoder takes
  ~100 ms to fill its first frames, which holds the crossfade briefly, and that used to flash the
  moon nearly every time. About a minute.
- `resume_test.py` lets the client download every dream, then pauses and resumes it 6 times
  and checks that no tick is clamped (#747): the first tick after a resume used to count the
  whole pause as one frame and jump the timeline 100 ms. Then it switches between speed 1 and 9
  6 times, each at a different point within a frame, and checks that no frame is discarded:
  speeding up used to carry up to half a second into the faster rate and skip up to 12 frames.
  About a minute.
- `playlist_fade_test.py` lets the client download every dream, then 3 times seeks the middle
  dream to 10 s before its end with `play_dream` and times `play_playlist` so that the old
  dream's end-of-dream fade window opens during the switch's 1 s crossfade. It checks that
  happened, and that no crossfade went back (#826): the end-of-dream crossfade used to start
  on top of the switch's and restart it. Needs at least 3 dreams. About a minute and a half.
- `playlist_interrupt_test.py` serves 4 dreams with a 5 s end-of-dream fade
  (`--transition-time`), and sends `play_playlist` at 10, 30, 40, 60, 70 and 90% of the way through
  an end-of-dream crossfade (`--fractions`), while both pipelines are busy. It prints how far
  each interrupted crossfade had got and whether the outgoing dream ran out before the switch's
  own fade ended (the client logs `Playlist switch interrupted crossfade ...` and
  `Crossfade to ... continues from the last frame ...`), and checks the client settles on the new playlist. About two
  minutes.
- `slow_link_test.py` checks adaptive playback speed (#770) over a limited link, on the
  `alpha-v1` set's two long Pink Floyd dreams by default: at 0.6x the first dream's rate it
  slows below 100% and keeps moving with at most 2 rebuffers; at 0.15x it goes below the old
  25% floor; a `play_dream` into the middle of the other dream holds its crossfade while the
  new dream buffers, and no crossfade goes back (the client logs both); and full speed
  returns when the rate goes back up. About three minutes.
- `speed_preload_test.py` serves the `alpha-v1` set's Wankel Rotary Engine playlist (193-frame
  dreams) at 80 fps, and changes the speed right after the next dream has been preloaded: down to
  speed 7, then up to speed 9. It checks that the preloaded dream, and the one after it, take as
  long as their frames at the new speed (#833): the preloaded clip used to keep the old speed for
  its whole length. About a minute and a half.
- `uncached_playlist_test.py` starts on a one-dream playlist of the `alpha-v1` set at 80 fps,
  waits for the downloader to go idle, switches to the Wankel Rotary Engine playlist with none of
  its dreams cached, and checks that the first 4 dreams after the switch are all different and in
  order (#835): the first dream used to replay until the downloader, asleep for up to 10 s, had
  fetched the second. Runs twice, on a fast link and on a 1.5 MB/s one, where the next dream must
  be streamed. About two minutes.
- `resume_past_end_test.py` starts a client set to resume its first dream at 3 times its
  length (`last_played_frame`) and checks it plays that dream from the start (#666). The decoder
  used to find no frames there, so the dream ended unseen. About a minute.
- `bad_setting_test.py` stores `last_played_frame` as 1e23 and as 120.5, which boost::json's
  `as_uint64()` throws on, and as 120.0 as a control. One fresh client per case; each must play,
  quit cleanly and leave an integer behind (#666). The first two crash the client until #666's
  JSONStorage fix lands, and make macOS show a crash dialog (see below).
- `corrupt_settings_test.py` starts a client on a `settings.json` cut off in the middle, with a
  marker where the login is, and checks the marker isn't logged, the broken file is kept as
  `settings.json.corrupt`, and a valid `settings.json` replaces it (code review X8). It runs
  without the mock server, with https sent to a proxy that isn't there, since a client
  without settings would ask the real server. A few seconds.
- `zero_quota_test.py` serves with `--quota 0`, so nothing is downloaded in the background, and
  starts a client set to resume its first dream at its last frame. It checks the streamed dream
  is cached and played again when it ends, without busy-looping (#666, #725). A few seconds.
- `data_root_test.py` (Mac only) points the client at a scratch folder in place of
  /Users/Shared (`INFINIDREAM_SHARED_DIR`) and checks which data folder it picks: the common
  `infinidream.ai/` for the first user, `infinidream.ai-<username>/` for any other. Also that it
  makes the folder private, takes its lock in `lock`, and survives a read-only content folder
  (#902), and that it refuses a folder of its own name that another user made (#957). About
  two minutes.
- `power_assertion_test.py` (Mac only) starts the client fullscreen and checks, with `pmset -g
  assertions`, that it keeps the display awake with one display-sleep and one system-sleep
  assertion, then clicks View > Exit Full Screen and checks both are released (code review M3):
  going fullscreen made them twice and leaked the first pair, so the display never slept again.
  The second half needs Accessibility permission for the terminal, and is skipped without it.
  Half a minute.
- `disk_full_test.py` puts the data folder on a small volume from `small_volume.py`: a RAM
  disk on the Mac, a VHDX on Windows (see "On Windows"), a loop-mounted ext4 image in RAM on
  Linux (see "On Linux"). Full at launch: the
  client must keep running, connect, and show the red "Disk full" indicator (#664).
  Filling up while playing: it must keep playing (#669), leave no truncated video or broken
  JSON, stop downloading until its next check, and download again once space is freed (#903).
  `INFINIDREAM_MIN_FREE_BYTES` lowers the 5 GB free-space floor so a small disk can fill up.
  About four minutes.
- `content_folder_test.py` sets the content folder (`settings.content.sheepdir`).
  An existing folder must get the dreams. A missing one, like a folder on an unplugged drive,
  must not be created; the client logs it, plays anyway, and keeps dreams in the default folder
  until it's back (#603, #925). The same for a file in place of the folder, and for an empty
  folder that can't be written (it used to play nothing). A read-only folder with dreams
  in it is played read-only, not replaced. Moving the content is tested by `../content-folder/run.py`.
  About a minute.
- `web_url_test.py` serves every dream with a `frontendUrl` (`--frontend-url`) that would run
  something if the client opened it unchecked: a script's path on Windows, a `file:` URL to a
  `.command` script on the Mac, and an https URL that closes a shell quote on Linux. It sends
  `web`, and checks the client refuses it and nothing runs (#959). A few seconds.
- `uuid_path_test.py` serves a dream whose uuid is a path (`--hostile-dream-uuid ../../../x`)
  and checks the client skips it, names no file after it, and plays the others: the uuid names
  the dream's record and video files (security review, N4). A few seconds.
- `media_link_test.py` has the server send, as one dream's download link, a local file's
  path and then a `file:` URL to it (`--hostile-link UUID=TEXT`), the file being a copy of
  that dream's video. It checks the client refuses the link, never ends up with that video
  in its cache, and plays the other dreams (#1008): a link was used whatever it was, by
  libcurl with every protocol it has and by the decoder as a file name. Half a minute.
- `home_unset_test.py` starts the Linux client with no `HOME` in its environment, as a systemd
  unit or `env -i` does, and checks it plays (code review L12): it aborted at startup, building
  its data folder's path from a null pointer. Linux only. About 20 seconds.
- `format_string_test.py` serves the dream records as text that isn't JSON and is full of `%s`
  and `%n` (`--malformed`), and checks the client logs it as it came and doesn't crash: it used
  to pass such a reply to the logger as the printf format (security review, N3). A few seconds.
- `server_bounce_test.py` has the server drop the client's socket and refuse it
  (`/control/drop-sockets?seconds=N`), for 15 s and then for 80 s. It checks that the short drop
  shows no Server indicator, and the long one shows it once it has lasted 60 s, then the green
  "back" (#1050): a harmless bounce, such as a server deploy, used to flash it red. It reads the
  client's log lines for this. About three and a half minutes.
- `saver_keys_test.py` (Windows only) starts the client as Windows starts a screensaver (`/s`)
  and checks that it opens no web page (security review C1): the V key and the remote `web`
  command are refused, and so is Ctrl+R, which opened the
  remote-control page. A Right arrow must still skip to the next dream. One fresh client per
  case, fullscreen on every monitor; hands off the keyboard and mouse, which close a
  screensaver. About a minute.
- `run_all.py` runs every test above in turn and prints a summary (see "Running the tests").
- `fixtures.py` makes and checks fixture sets (see "Videos").
- `screens.py` collects about one screenshot of the client's window a second, to catch a
  black or frozen picture. It can't see individual dropped frames. On every platform the
  client saves the frame it presents (`INFINIDREAM_TEST_SCREENSHOT_DIR`) to the run's
  `screens/`: no permission needed, no stall of the render loop, and GNOME on Wayland lets no
  other program capture a window. On the Mac the text overlays are layers above the Metal
  view, so the client draws them over its copy (`renderInContext:`), as they are a frame or
  two later. On Windows it copies its back buffer just before `Present`. On the Mac, a test can also ask for captures of the window
  with `screencapture` (`window_screenshots`, in `window-screens/`), which show what actually
  reached the screen; `e2e_test.py` checks both.

## Running the tests

```bash
python3 -m venv venv
venv/bin/pip install -r requirements.txt
brew install ffmpeg   # for ffprobe

APP="/path/to/infinidream.app/Contents/MacOS/infinidream"
venv/bin/python run_all.py --app "$APP"              # all 18, about 27 minutes
venv/bin/python run_all.py --app "$APP" --only moon resume
venv/bin/python moon_test.py --app "$APP"            # or any one test by itself
```

`run_all.py` runs the tests one after another, writes each one's output to `<name>.log` in a
temp folder (or `--out DIR`), and prints a line per test and a total. Options after `--app`
that it doesn't know, like `--keep`, go to every test. A new test must be added to `TESTS` in
`run_all.py`: the run fails if a `*_test.py` in this folder isn't listed. `keyframe_test.py`
needs the `wanderlust-v1` set, `slow_link_test.py`, `speed_preload_test.py` and
`uncached_playlist_test.py` need `alpha-v1`, and the rest serve `local-v1` (see "Videos").

Each takes `--set NAME` to serve a different fixture set, `--media-dir DIR` to serve a folder of
videos instead, `--fullscreen` to start the client
fullscreen instead of in a window, `--no-keep-awake` to let the screen sleep (see below), and
`--keep` to keep the run folder (logs, server events, crash reports, stack samples) even when
everything passes; it's always kept when a check fails.

The client writes its own screenshots, which need nothing. On the Mac the checks made on
window captures need Screen Recording permission for your terminal (System Settings > Privacy
& Security); without it they're skipped, and the test says so.

The client opens a window, and the screen has to stay unlocked, because a locked screen
stops the render loop. Each test keeps the screen saver, lock and sleep away until it exits,
with `caffeinate` on the Mac, `gnome-session-inhibit` (or `systemd-inhibit`) on Linux and
`SetThreadExecutionState` plus turning the screen saver off for the session on Windows; `--no-keep-awake` turns that off. Quit any other running
client first, or the check that real installs are unchanged may fail. A test that crashes the
client makes macOS show a crash dialog; `defaults write com.apple.CrashReporter DialogType none`
turns those off (the reports are still written) and
`defaults delete com.apple.CrashReporter DialogType` turns them back on.

### On Windows

All 18 tests have been run on Windows (Release | x64 build), and since then `disk_full_test.py`
and `content_folder_test.py`; `data_root_test.py` is Mac only (Windows keeps each user's data in
their own `%LOCALAPPDATA%`).
You need Python 3 and `ffprobe` (`winget install Gyan.FFmpeg`). The video cache defaults to
`%LOCALAPPDATA%\Infinidream\content\mp4`, and the real-installs check looks at
`%LOCALAPPDATA%\Infinidream` and `Infinidream-stage`.

The disk tests (`disk_full_test.py`, `../content-folder/run.py`) need small volumes:
`small_volume.py` makes VHDXs in `%LOCALAPPDATA%\infinidream-test-volumes`, mounted on folders
there, and leaves them attached until a reboot, so later runs reuse them without asking.
Attaching needs an administrator: a UAC prompt the first time after a boot. To never be asked,
run `python small_volume.py --install` once yourself (one prompt): it registers two scheduled
tasks that attach and detach exactly these volumes as administrator, from
`%ProgramData%\infinidream-test-volumes`, which only administrators can change. It is a
standing way around UAC for these volumes, so it's your choice; `--uninstall` removes it.
`--detach` removes the volumes. On Windows a deleted file's space can take a while to come back
(Defender scans new files), so the tests wait for it after emptying a volume.

```bat
python -m venv venv
venv\Scripts\pip install -r requirements.txt
set APP=C:\path\to\client_generic\MSVC\Release\infinidream.exe
venv\Scripts\python fixtures.py fetch --set alpha-v1 --env-file ..\..\..\..\python-api\.env
venv\Scripts\python slow_link_test.py --app %APP%
venv\Scripts\python throttle_test.py --app %APP% --set alpha-v1 --playlist bd5615c2-5a68-4e33-b9c1-6649fb09dc03
```

`throttle_test.py` needs `--playlist` with `alpha-v1`, which has only two dreams of 900 frames or
more; the Pink Floyd playlist serves those two. Crash reports, stack samples and the
screen-lock check are Mac only, so on Windows a locked screen shows up as a hang.
Screenshots work as on the other platforms: the client writes its own frames. A partial
`.tmp` download can be left after a clean quit, because the shutdown watchdog ends the process
before the decoder that would delete it is torn down; the client removes it on its next start.
Until that's fixed (#800), the harness prints a `NOTE` for it on Windows instead of failing.

### On Linux

All the tests run on Linux (Ubuntu 26.04, Vulkan build) except `data_root_test.py`, which is
Mac only (Linux keeps each user's data in `~/.config` already) and which `run_all.py` skips. You need `ffmpeg` (for `ffprobe`) and
`python3-venv`. The video cache defaults to `~/.config/infinidream/content/mp4`, and the
real-installs check looks at `~/.config/infinidream` and `~/.config/infinidream-stage`.

```bash
APP=~/e-dream-ai/client/client_generic/LinuxBuild/build/infinidream
mkdir -p ~/.cache/infinidream-tests
export TMPDIR=~/.cache/infinidream-tests   # see below
venv/bin/python fixtures.py fetch --set alpha-v1 --env-file ~/e-dream-ai/python-api/.env \
    --from-cache ~/.config/infinidream/content/mp4
venv/bin/python e2e_test.py --app "$APP" --set alpha-v1 --playlist e45d0e8c-ac8d-47c4-b32b-c615066d3663
```

Run folders, including each test client's video cache, go in the temp folder. On Ubuntu `/tmp`
is a RAM disk of half the memory, and a few kept runs fill it past the client's 5 GB
low-disk limit, which turns on the red Disk light. Set `TMPDIR` to a folder on disk.

The disk tests (`disk_full_test.py`, `content_folder_test.py`, `../content-folder/run.py`)
get small volumes from `small_volume.py`: ext4 images in `/dev/shm`, mounted with `udisksctl`
under `/run/media/<user>/`. That needs `udisks2` and `e2fsprogs`, and no password in a local
desktop session (not over ssh). A killed test's volumes are removed by the next run.

A hang saves every thread's stack with `gdb` (install it): in a test run the client lets the
harness's own children attach, which Ubuntu's `ptrace_scope=1` would otherwise refuse. The
screen-lock check asks GNOME (`org.gnome.ScreenSaver`), or the session's `LockedHint`. Crash
reports are Mac only; a crash shows as the client killed by a signal. Screenshots are what the
client presented, so they show the client's own drawing, not anything the compositor adds.
A `.tmp` can be left after a clean quit here too (#800), and the harness only notes it, as on
Windows. On Linux it has been seen with a streamed download that had finished well before the
quit, mostly in `bad_setting_test.py`.
`repro_test.py`'s `previous-*` cases need exactly 2 or 3 dreams, so they skip with
`--playlist`; run them on the default media folder instead.

## Crashes and hangs

Every test ends with these checks:

- **The client kept running** until the test stopped it.
- **It quit cleanly when asked.** The harness sends the test-only `quit` command, which takes
  the same path as Cmd-Q and which the client honors only when `INFINIDREAM_DATA_DIR` is set.
  If the client doesn't exit within 15 s, the harness samples its stacks, then sends SIGTERM.
  After a clean quit, no partial (`.tmp`) downloads may be left (on Windows and Linux, only noted; #800).
  A test that signs out passes `verify_process(run, signed_out=True)`: signing out closes the
  socket, so the client can't be asked to quit, and must instead obey the SIGTERM.
- **No crash report.** macOS crash reports for the client's process are copied into the run
  folder and summarized. On master the client catches SIGSEGV and calls `exit(0)` (#769), so
  a report often shows a second crash during that exit; the summary then also shows the
  original fault, the frames just below the client's signal handler.
- **No Metal misuse** (Mac). The harness turns on Metal API validation (`MTL_DEBUG_LAYER=1`),
  as Xcode's Run does, so a misused Metal call stops the client with a `failed assertion`
  message in `client-output.log` and a crash report. Release builds run without it.
- **No crash hidden by that handler:** `RECEIVED SIGSEGV` in the log fails the run even when
  no report was written.
- **No network request on the render thread.** The client logs `Network request on the render
  thread` with the URL whenever one is made there, in every build, and a Debug build also
  asserts. Such a request stops drawing until the server answers; on the Mac the render thread
  is the main thread, so a slow server froze the app until macOS killed it (#913).
- **No hang:** no heartbeat for 3 s, or the current clip's frame not moving for 5 s while the
  client says it's neither paused nor buffering. Holding a seek crossfade while the incoming
  dream buffers counts as buffering: the outgoing dream waits on its last frame under the
  buffering moon, which a burst of `next`s over a slow link can stretch past 5 s. The stacks are sampled (`stacks-hang.txt`).
  A locked screen also stops heartbeats, so it's reported as that instead.
- **Heartbeat performance figures are sane** (#1067): in every heartbeat, CPU between 0 and
  100% per core, GPU and frame times under a second (a wrapped GPU timestamp gives a huge
  one, #1039), and the HUD's time within the frame's. No limits on what playback costs, which
  depends on the machine: the test prints the averages (`Performance: cpu 12% (all apps 54%,
  of 400%), cpu_frame 0.54 ms, hud 0.01 ms, gpu 1.50 ms`), and `run_all.py` shows CPU and GPU
  for each test, to compare runs.

## Sanitizers

Any test, or `run_all.py`, can run against a sanitized client build (#871). On the Mac:

    cd client_generic/MacBuild
    python3 build.py --sanitize asan    # AddressSanitizer + UndefinedBehaviorSanitizer
    python3 build.py --sanitize tsan    # ThreadSanitizer (can't be combined with ASan)

Each builds only the app, Debug and unsigned, incrementally in `build-asan/` or `build-tsan/`,
and prints the binary's path for `--app`. The screensaver isn't sanitized: a `.saver` runs
inside `legacyScreenSaver`, and a sanitizer runtime must be loaded when the process starts.

On Linux, configure a separate CMake tree with `INFINIDREAM_SANITIZE` (GCC or Clang):

    cd client_generic/LinuxBuild
    cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DINFINIDREAM_SANITIZE=asan
    cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DINFINIDREAM_SANITIZE=tsan
    cmake --build build-tsan -j$(nproc)    # binary: build-tsan/infinidream

On Windows (#888), MSVC has AddressSanitizer only: no ThreadSanitizer, UBSan or LeakSanitizer.

    cd client_generic\WinBuild
    python build.py --sanitize asan     # MSVC\build-asan\infinidream.exe

It builds only the app (no `.scr`), with Release | x64's settings but unoptimized, unsigned, in
its own folder with the ASan runtime DLL and the `.pdb` next to the exe, so it starts from
anywhere and reports have file and line. `std::string` and `std::vector` container annotations
are off there, because vcpkg's static SpoutDX library isn't instrumented and the linker refuses
to mix the two; overflows into a string's or vector's spare capacity aren't seen. All 18 tests
pass against it with no report, so there is no `asan.supp` yet.

On Linux, ASan comes with LeakSanitizer. The client ends with `_exit()`, which skips LSan's
check at exit, so an ASan build runs the check itself just before (`ForceExitProcess` in
`client.h`); leaks make it exit with status 1. The Mac (arm64) and MSVC have no LeakSanitizer.

The harness finds out from the binary which sanitizer it was built with; no option is needed.
It then:

- sets `ASAN_OPTIONS`/`UBSAN_OPTIONS` or `TSAN_OPTIONS`. Under ASan the client's SIGSEGV
  handler is kept out (`allow_user_segv_handler=0`), so a segfault gets a full ASan report
  instead of being swallowed. On Windows the client has no such handler, and an access
  violation gets an ASan report (`access-violation`) and exit status 1 like any other; the
  Mac-only options and `detect_stack_use_after_return` (a compile-time switch on MSVC) are
  left out. TSan reports every race and carries on. Suppressions, for code we
  don't own, go in `asan.supp`, `lsan.supp` and `tsan.supp` here, each with its reason. On Linux,
  `tsan.supp` drops races inside GLib, GIO, Pango, fontconfig, glycin and PulseAudio (threads
  started by the window decorations and font loading) and ffmpeg's lock-order report; without
  it a short e2e run has over 200 reports, none in our code.
- multiplies the hang limits by 3 (ASan) or 5 (TSan), since sanitized builds run slower.
- adds the check **No asan report** (or tsan): any `AddressSanitizer`, `LeakSanitizer`,
  `runtime error:` or `ThreadSanitizer` report in the client's output fails it, and all reports
  are saved to `sanitizer-reports.txt` in the run folder. Each leak counts as one report.

ffmpeg, Boost and OpenSSL come prebuilt (from vcpkg, or the distro on Linux) without instrumentation, so bugs inside
them aren't seen. Heap misuse in our own code still is, since ASan replaces malloc.

## Frame timing

With `INFINIDREAM_HEARTBEAT_SECONDS=1`, the client logs a heartbeat every second with late
ticks (more than 1.5 display intervals), ticks clamped at 100 ms and the time they lost, and
for each clip the frames discarded to catch up and the number of rebuffers. It also carries
what playback costs (#1067): `gpu_ms`, the GPU time of the last frame measured; `cpu` and
`cpu_total`, this app's and all apps' CPU at 100% per busy core, of `cores` × 100 (-1 before
the first measurement); and `cpu_frame_ms` and `hud_ms`, the client's CPU time per frame and
the HUD's part of it, averaged since the last heartbeat. To check these
counters, `INFINIDREAM_TEST_STALL_MS=150` makes the render thread spin for 150 ms every
`INFINIDREAM_TEST_STALL_EVERY_MS` (default 5000). A stall of 3 s or more trips the hang check.

## Videos

No videos are stored in this repo. The tests serve a **fixture set**, a frozen folder of
`<uuid>.mp4` files with a manifest of md5s, so every run plays the same videos. Unless a test
picks its own (`keyframe_test.py` serves `wanderlust-v1`; `slow_link_test.py`,
`speed_preload_test.py` and `uncached_playlist_test.py` serve `alpha-v1`), it serves `local-v1`:
6 dreams of 900 frames, 4.5 to 113 MB. The server serves the three smallest (or with
`--pick largest`, the largest) that have at least 900 frames, so a dream doesn't end by itself
during a test. `--set NAME` serves another set.

`--media-dir DIR` serves a folder of videos instead, such as the alpha client's cache at
`/Users/Shared/infinidream.ai/content/mp4`. Nothing in it is changed, but that cache changes as
the client runs, so the videos a test gets change with it: a new, mostly black dream once failed
`e2e_test.py`'s black-screen check. To make a set from it:

```bash
venv/bin/python fixtures.py import-cache --set local-v1   # 6 videos spread across sizes
venv/bin/python fixtures.py list
venv/bin/python e2e_test.py --app "$APP" --set local-v1
```

Sets live in `~/edream-fixtures/<name>/` (or under `INFINIDREAM_FIXTURES`), and each run checks
the set's md5s before starting.

`fixtures.py snapshot` makes a set from real playlists on alpha, through the same client API
the client uses, with an API key read from `INFINIDREAM_FIXTURES_KEY` or an env file (it is
sent only to the API server and never printed). It saves the raw API responses under `api/`,
and can be rerun to resume. The server then serves that set's real dream records and its real
playlists (cut to the dreams taken, keyframes kept) beside the made-up ones.

```bash
venv/bin/python fixtures.py snapshot --set alpha-v1 --env-file ~/e-dream-ai/python-api/.env \
    --playlist e45d0e8c-ac8d-47c4-b32b-c615066d3663:20 \
    --playlist bd5615c2-5a68-4e33-b9c1-6649fb09dc03:2 \
    --playlist d9726526-b8f2-4221-a0bf-67fbacc01f4d:40
venv/bin/python chaos_test.py --app "$APP" --set alpha-v1 --dreams 0 --min-frames 0
```

Every test also takes `--playlist ID` with a snapshot set: the server then serves only that
real playlist's dreams, whatever their length, and starts the client on it. Tests that assume
long dreams can fail there for reasons of their own; `throttle_test.py` says it doesn't apply
when the first dream is shorter than 30 s.

`alpha-v1` is 62 dreams and 2.8 GB: the first 20 of Infinite Visions (31-68 MB, 727 frames),
the first 2 of Pink Floyd (605-787 MB, 11-12k frames) and the first 40 of Wankel Rotary Engine
(4-9 MB, 193 frames). Most are shorter than 900 frames, so they end by themselves during a
run; tests that rely on a dream not ending can still pick long ones with `--min-frames 900`.

### Getting the sets on another machine

The videos aren't in git, but each set's manifest and recorded API responses are, in
`fixture-sets/<name>/`: `alpha-v1`, `wanderlust-v1` and `local-v1`. `fixtures.py fetch`
rebuilds a set from that record into `~/edream-fixtures/<name>/`, downloading every video
through alpha's client API (`--env-file` or `INFINIDREAM_FIXTURES_KEY`, as for `snapshot`) and
checking every md5. It skips videos already there, and `--from-cache DIR` copies matching ones
from a folder instead of downloading.

```bash
venv/bin/python fixtures.py fetch --set alpha-v1 --env-file ~/e-dream-ai/python-api/.env
```

After making a new set, `fixtures.py record --set NAME` copies its manifest and API responses
into `fixture-sets/` to commit. It drops URL query strings on the way, since those are signed
links into storage and this repo is public; the mock server doesn't use those URLs. If alpha
re-processes or deletes a dream in a set, `fetch` fails its md5 check, and the set needs a new
version (`-v2`).
