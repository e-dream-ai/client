---
name: test-suite
description: Run the client's mock-server test suite (client_generic/tests/mock-server/run_all.py) against a local build, on Mac, Windows or Linux, and report what passed and failed. Use when the user asks to run the tests, the test suite, or particular mock-server tests.
argument-hint: "[asan|tsan] [test names, e.g. moon resume]"
---

Run the mock-server test suite and report the results. The suite and every option are
documented in `client_generic/tests/mock-server/README.md`: read its "Running the tests"
section and your platform's section before a first run, and follow it where it differs
from this.

Arguments: `$ARGUMENTS`. A leading `asan` or `tsan` means run against that sanitized build.
Any other words are test names for `--only` (as in `TESTS` in `run_all.py`, e.g. `moon`,
`disk_full`). With no names, run all of them.

1. **Find the app binary** (paths are from the repo root):
   - **Windows:** `client_generic/MSVC/Release/infinidream.exe`; asan:
     `client_generic/MSVC/build-asan/infinidream.exe`. There is no tsan on Windows.
   - **Linux:** `client_generic/LinuxBuild/build/infinidream`; asan/tsan:
     `client_generic/LinuxBuild/build-asan/infinidream` or `build-tsan/infinidream`.
   - **Mac:** `infinidream.app/Contents/MacOS/infinidream` under the scheme's
     `BUILT_PRODUCTS_DIR` (see AGENTS.md, "everyday development"); for asan/tsan, the path
     that `MacBuild/build.py --sanitize asan|tsan` prints.

   If it's missing, or older than the last commit or than source files you changed, build it
   first (AGENTS.md "Commands"; README.md "Sanitizers" for sanitized builds) and say so.
   Don't test a stale binary without telling the user.

2. **Set up** in `client_generic/tests/mock-server`, only what's missing: the `venv` with
   `requirements.txt`, and `ffprobe` on the PATH. Never install system packages
   or run `small_volume.py --install` yourself: tell the user what's needed. The fixture sets
   (`fixture-sets/local-v1`, `alpha-v1`, `wanderlust-v1`) must be present; if one is missing,
   report which tests need it rather than fetching it, since fetching needs API credentials.

3. **Before running:** quit any running infinidream client (the real-installs check fails
   otherwise). On Windows the disk tests attach small VHDX volumes, which needs a UAC prompt
   unless the user ran `small_volume.py --install`; warn that a prompt may appear. On Linux
   set `TMPDIR` to a folder on disk (e.g. `~/.cache/infinidream-tests`), not `/tmp`.

4. **Run** from `client_generic/tests/mock-server`:

   ```
   venv/bin/python run_all.py --app "<binary>" [--only <names>]          # Mac, Linux
   venv\Scripts\python run_all.py --app "<binary>" [--only <names>]      # Windows
   ```

   The whole suite takes about half an hour (longer with a sanitizer), so run it in the
   background and wait for it to finish; don't poll. The client opens a window and the screen
   must stay unlocked: the harness keeps the screen awake itself, so don't pass
   `--no-keep-awake`. Don't run two suites at once.

5. **Report:** one line with the pass/fail totals, then a table of the tests (name, result,
   time) from run_all's summary. For each failure, read its `<name>.log` in the output folder,
   give the failed check and the likely cause in a sentence or two, and give the log's full
   path and the kept run folder. Tests skipped on this platform (e.g. `data_root` off the Mac)
   count as skipped, not passed. With a sanitizer, mention any `sanitizer-reports.txt`.
   Don't re-run a failing test to make it pass without saying so: a test that fails and
   then passes is flaky, and that is worth reporting.
