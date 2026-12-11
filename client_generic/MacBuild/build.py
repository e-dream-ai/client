#!/usr/bin/env python3
"""
infinidream Unified Build Script

Builds screensaver and app, with optional notarization.
Combines the functionality of build_screensaver.sh, notarize_screensaver.sh,
and build_app_with_screensaver.sh.

Auto-discovers code signing credentials from keychain, with fallback to defaults.
Override via environment variables: DEVELOPER_ID_CERT, TEAM_ID, KEYCHAIN_PROFILE
"""

import argparse
import copy
import hashlib
import os
import plistlib
import re
import shutil
import subprocess
import sys
from datetime import datetime
from pathlib import Path
from typing import Optional


# ANSI color codes
class Colors:
    RED = '\033[0;31m'
    GREEN = '\033[0;32m'
    YELLOW = '\033[1;33m'
    BLUE = '\033[0;34m'
    NC = '\033[0m'  # No Color


def print_color(color: str, message: str) -> None:
    """Print a colored message."""
    print(f"{color}{message}{Colors.NC}")


def print_red(message: str) -> None:
    print_color(Colors.RED, message)


def print_green(message: str) -> None:
    print_color(Colors.GREEN, message)


def print_yellow(message: str) -> None:
    print_color(Colors.YELLOW, message)


def print_blue(message: str) -> None:
    print_color(Colors.BLUE, message)


def run_command(
    cmd: list[str],
    check: bool = True,
    capture_output: bool = False,
    env: Optional[dict] = None,
    cwd: Optional[str] = None,
) -> subprocess.CompletedProcess:
    """Run a command and return the result."""
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)

    try:
        result = subprocess.run(
            cmd,
            check=check,
            capture_output=capture_output,
            text=True,
            env=merged_env,
            cwd=cwd,
        )
        return result
    except subprocess.CalledProcessError as e:
        if capture_output:
            print(f"Command failed: {' '.join(cmd)}")
            if e.stdout:
                print(f"stdout: {e.stdout}")
            if e.stderr:
                print(f"stderr: {e.stderr}")
        raise


def run_command_with_output(cmd: list[str], env: Optional[dict] = None) -> str:
    """Run a command and return its output."""
    result = run_command(cmd, capture_output=True, check=False, env=env)
    return result.stdout.strip() if result.stdout else ""


def discover_developer_id_cert() -> tuple[str, bool]:
    """Auto-discover Developer ID certificate from keychain."""
    env_cert = os.environ.get('DEVELOPER_ID_CERT')
    if env_cert:
        return env_cert, False

    try:
        output = run_command_with_output([
            'security', 'find-identity', '-v', '-p', 'codesigning'
        ])
        for line in output.split('\n'):
            if 'Developer ID Application' in line:
                match = re.search(r'"([^"]+)"', line)
                if match:
                    return match.group(1), True
    except Exception:
        pass

    # Fallback to default
    return "Developer ID Application: Guillaume Louel (3L54M5L5KK)", False


def extract_team_id(cert: str) -> tuple[str, bool]:
    """Extract Team ID from certificate name."""
    env_team = os.environ.get('TEAM_ID')
    if env_team:
        return env_team, False

    match = re.search(r'\(([^)]+)\)', cert)
    if match:
        return match.group(1), True

    # Fallback to default
    return "3L54M5L5KK", False


def get_keychain_profile() -> str:
    """Get keychain profile for notarization."""
    return os.environ.get('KEYCHAIN_PROFILE', 'infinidream-notarization')


def latest_git_tag() -> Optional[str]:
    """Latest Git tag, the same fallback the Xcode Stamp Version phase uses."""
    return run_command_with_output(['git', 'describe', '--tags', '--abbrev=0']) or None


def compute_directory_md5(directory: Path) -> str:
    """Compute MD5 hash of all files in a directory.

    Matches the shell script method:
    find DIR -type f -exec md5 -q {} \\; | sort | md5 -q
    """
    # Use the same method as the shell script for consistency
    result = run_command_with_output([
        'bash', '-c',
        f'find "{directory}" -type f -exec md5 -q {{}} \\; | sort | md5 -q'
    ])
    return result.strip()


def verify_signature(path: str) -> bool:
    """Verify code signature of a bundle."""
    result = run_command(
        ['codesign', '--verify', '--deep', '--strict', path],
        check=False,
        capture_output=True
    )
    return result.returncode == 0


def distribution_signing_problems(path: Path, team_id: str, require_runtime: bool = True) -> list[str]:
    """What keeps a signed bundle from being notarized, per `codesign -dvv`; empty if none.

    Notarization needs a Developer ID Application signature from our team, and for
    code that runs as its own process, the hardened runtime. A plug-in such as the
    .saver runs inside its host's process, so it doesn't need one (released
    screensavers are signed without it and notarize fine).
    """
    result = run_command(['codesign', '-dvv', str(path)], check=False, capture_output=True)
    if result.returncode != 0:
        return ["not signed"]
    info = (result.stderr or '') + (result.stdout or '')
    problems = []
    if 'Authority=Developer ID Application' not in info:
        problems.append("not Developer ID signed")
    if f'TeamIdentifier={team_id}' not in info:
        problems.append(f"team is not {team_id}")
    if require_runtime:
        flags = re.search(r'flags=\S*\(([^)]*)\)', info)
        if not flags or 'runtime' not in flags.group(1).split(','):
            problems.append("no hardened runtime")
    return problems


def has_xcpretty() -> bool:
    """Check if xcpretty is available."""
    return shutil.which('xcpretty') is not None


def run_xcodebuild(args: list[str], env: Optional[dict] = None) -> None:
    """Run xcodebuild with optional xcpretty."""
    if has_xcpretty():
        # Pipe through xcpretty
        xcode_proc = subprocess.Popen(
            ['xcodebuild'] + args,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env={**os.environ, **(env or {})}
        )
        xcpretty_proc = subprocess.Popen(
            ['xcpretty', '--color'],
            stdin=xcode_proc.stdout
        )
        xcode_proc.stdout.close()
        xcpretty_proc.wait()
        xcode_proc.wait()
        if xcode_proc.returncode != 0:
            raise subprocess.CalledProcessError(xcode_proc.returncode, 'xcodebuild')
    else:
        run_command(['xcodebuild'] + args, env=env)


def clean_stale_rpaths(binary_path: Path) -> bool:
    """Remove stale rpaths from a binary. Returns True if any were removed."""
    if not binary_path.exists():
        return False

    output = run_command_with_output(['otool', '-l', str(binary_path)])
    stale_patterns = ['DerivedData', 'Build', 'Intermediates']

    removed_any = False
    lines = output.split('\n')
    for i, line in enumerate(lines):
        if 'LC_RPATH' in line:
            # Look for the path line after LC_RPATH
            for j in range(i, min(i + 5, len(lines))):
                if 'path ' in lines[j]:
                    match = re.search(r'path\s+(\S+)\s+\(offset', lines[j])
                    if match:
                        rpath = match.group(1)
                        if any(pattern in rpath for pattern in stale_patterns):
                            print(f"  Removing stale rpath: {rpath}")
                            run_command(
                                ['install_name_tool', '-delete_rpath', rpath, str(binary_path)],
                                check=False
                            )
                            removed_any = True
                    break

    return removed_any


class BuildConfig:
    """Build configuration settings."""

    def __init__(self, args: argparse.Namespace):
        self.release = args.release
        self.stage = args.stage
        self.notarize = args.notarize
        self.github_release = args.github
        self.version = args.version
        self.force = args.force
        self.sanitize = args.sanitize
        self.saver_only = args.saver
        # A GitHub release always starts from nothing, so it's built only from its tag.
        self.clean = args.clean or args.github

        # Configuration derived from flags
        self.build_config = "Release" if self.release else "Debug"

        if self.stage:
            self.screensaver_scheme = "ScreenSaver Stage"
            self.app_scheme = "infinidream App Stage"
            self.screensaver_name = "infinidream-stage.saver"
            self.app_name = "infinidream stage.app"
        else:
            self.screensaver_scheme = "ScreenSaver Prod"
            self.app_scheme = "infinidream App Prod"
            self.screensaver_name = "infinidream.saver"
            self.app_name = "infinidream.app"

        # Signing configuration
        self.developer_id_cert, self.cert_auto_discovered = discover_developer_id_cert()
        self.team_id, self.team_auto_discovered = extract_team_id(self.developer_id_cert)
        self.keychain_profile = get_keychain_profile()

        # Paths
        self.project = "infinidream.xcodeproj"
        # A sanitized build gets its own folder, outside build/ (which every
        # normal build wipes), so it builds incrementally (#871).
        # --saver likewise builds in build-saver/, kept between runs.
        if self.sanitize:
            self.build_dir = Path(f"build-{self.sanitize}")
        elif self.saver_only:
            self.build_dir = Path("build-saver")
        else:
            self.build_dir = Path("build")
        self.derived_data = self.build_dir / "DerivedData"
        self.products_dir = self.derived_data / "Build" / "Products" / self.build_config

        if self.stage:
            self.app_info_plist = Path("App-Stage-Info.plist")
            self.saver_info_plist = Path("Screensaver-Stage-Info.plist")
        else:
            self.app_info_plist = Path("App-Info.plist")
            self.saver_info_plist = Path("Screensaver-Info.plist")

        # Compute plist version (with -stage suffix for stage builds).
        # Xcode stamps it into the built Info.plist via BUILD_VERSION; the
        # source plists are never modified (#662).
        if self.version and self.stage:
            self.plist_version = f"{self.version}-stage"
        else:
            self.plist_version = self.version or ""

        # If version not provided, use the latest Git tag
        if not self.version:
            self.version = latest_git_tag()
            self.plist_version = self.version or ""


def validate_config(config: BuildConfig) -> None:
    """Validate build configuration."""
    if config.sanitize and (config.release or config.notarize or config.github_release):
        print_red("Error: --sanitize builds are for testing only; it can't be combined with -r, -n or -g")
        sys.exit(1)

    if config.saver_only and (config.sanitize or config.notarize or config.github_release):
        print_red("Error: --saver only builds and installs the screensaver; it can't be combined "
                  "with --sanitize, -n or -g")
        sys.exit(1)

    if config.notarize and not config.release:
        print_red("Error: Notarization requires Release mode. Use -r flag with -n")
        sys.exit(1)

    if config.github_release and not config.version:
        print_red("Error: GitHub release requires version. Use -v flag with -g")
        sys.exit(1)

    # Check gh CLI is available if GitHub release is requested
    if config.github_release and not shutil.which('gh'):
        print_red("Error: GitHub CLI (gh) not found. Install with: brew install gh")
        sys.exit(1)

    # Refuse to release uncommitted changes unless --force is set: the build's
    # revision (git describe --dirty, shown in the log banner, OSD and settings)
    # would end in -dirty, and the tag wouldn't match what was built.
    if config.github_release and not config.force:
        changed = run_command_with_output(
            ['git', 'status', '--porcelain', '--untracked-files=no'])
        if changed:
            print_red("Error: the working tree has uncommitted changes:")
            print(changed)
            print_red("Commit or revert them before a GitHub release, or use --force.")
            sys.exit(1)

    # Refuse to clobber an existing tag/release unless --force is set.
    # We check early so a long build doesn't run only to fail (or worse,
    # silently overwrite hand-edited release notes) at the upload step.
    if config.github_release and not config.force:
        tag = config.version

        local_tag = run_command(
            ['git', 'tag', '-l', tag],
            capture_output=True, check=False
        )
        if local_tag.stdout.strip():
            print_red(f"Error: git tag {tag} already exists locally.")
            print_red("Refusing to overwrite existing release notes. Use --force to override.")
            sys.exit(1)

        remote_tag = run_command(
            ['git', 'ls-remote', '--tags', 'origin', f'refs/tags/{tag}'],
            capture_output=True, check=False
        )
        if remote_tag.stdout.strip():
            print_red(f"Error: git tag {tag} already exists on origin.")
            print_red("Refusing to overwrite existing release notes. Use --force to override.")
            sys.exit(1)

        gh_release = run_command(
            ['gh', 'release', 'view', tag],
            capture_output=True, check=False
        )
        if gh_release.returncode == 0:
            print_red(f"Error: GitHub release {tag} already exists.")
            print_red("Refusing to overwrite existing release notes. Use --force to override.")
            sys.exit(1)


def print_build_info(config: BuildConfig) -> None:
    """Print build configuration information."""
    print("========================================")
    print("infinidream Unified Build")
    print("========================================")

    if config.stage:
        print(f"Environment: {Colors.YELLOW}STAGE{Colors.NC}")
    else:
        print(f"Environment: {Colors.GREEN}PRODUCTION{Colors.NC}")

    print(f"Configuration: {config.build_config}")
    if config.sanitize:
        print(f"Sanitizers: {', '.join(SANITIZERS[config.sanitize]['names'])} (app only)")
    print(f"Screensaver Scheme: {config.screensaver_scheme}")
    print(f"App Scheme: {config.app_scheme}")
    print(f"Notarization: {'Enabled' if config.notarize else 'Disabled'}")
    print(f"GitHub Release: {'Enabled' if config.github_release else 'Disabled'}")

    if config.version:
        print(f"Version: {config.version}")

    # Show signing configuration if Release build
    if config.release:
        print("Code Signing:")
        status = f"{Colors.GREEN}(auto-discovered){Colors.NC}" if config.cert_auto_discovered else f"{Colors.YELLOW}(default){Colors.NC}"
        print(f"  Certificate: {config.developer_id_cert} {status}")

        status = f"{Colors.GREEN}(auto-discovered){Colors.NC}" if config.team_auto_discovered else f"{Colors.YELLOW}(default){Colors.NC}"
        print(f"  Team ID: {config.team_id} {status}")
    else:
        print("Code Signing: Disabled")

    if config.notarize:
        print(f"Notarization Profile: {config.keychain_profile}")

    print("========================================")
    print()


# --sanitize: xcodebuild switches for each choice (#871). ASan and TSan can't be
# combined, so they are separate builds; UBSan is cheap and rides along with ASan.
SANITIZERS = {
    'asan': {
        'names': ['AddressSanitizer', 'UndefinedBehaviorSanitizer'],
        'args': ['-enableAddressSanitizer', 'YES', '-enableUndefinedBehaviorSanitizer', 'YES'],
    },
    'tsan': {
        'names': ['ThreadSanitizer'],
        'args': ['-enableThreadSanitizer', 'YES'],
    },
}


def build_sanitized_app(config: BuildConfig) -> Path:
    """Builds just the app, Debug, with the chosen sanitizers, for the mock-server tests
    (#871). Unsigned and never packaged. The screensaver isn't sanitized: a .saver runs
    inside legacyScreenSaver, and a sanitizer runtime must be loaded when the process starts.
    The app still bundles a plain screensaver from Resources, which is built first if missing.
    Returns the path to the app's binary."""
    project_saver = Path("Resources") / config.screensaver_name
    if not project_saver.exists():
        print_yellow(f"{project_saver} is missing; building a plain Debug screensaver first...")
        saver_config = copy.copy(config)
        saver_config.derived_data = config.build_dir / "DerivedData-saver"
        saver_config.products_dir = saver_config.derived_data / "Build" / "Products" / config.build_config
        copy_screensaver(saver_config, step1_build_screensaver(saver_config))

    print()
    print("========================================")
    print(f"Building app with {', '.join(SANITIZERS[config.sanitize]['names'])}")
    print("========================================")
    env = {'BUILD_VERSION': config.plist_version} if config.plist_version else {}
    run_xcodebuild([
        'build',
        '-project', config.project,
        '-scheme', config.app_scheme,
        '-configuration', config.build_config,
        '-derivedDataPath', str(config.derived_data),
        *SANITIZERS[config.sanitize]['args'],
        'CODE_SIGN_IDENTITY=',
        'CODE_SIGNING_REQUIRED=NO',
        'CODE_SIGNING_ALLOWED=NO',
    ], env=env)

    app = config.products_dir / config.app_name
    info = app / "Contents" / "Info.plist"
    binary = app / "Contents" / "MacOS" / (plistlib.loads(info.read_bytes())["CFBundleExecutable"]
                                           if info.exists() else "infinidream")
    if not binary.exists():
        print_red(f"Build finished but {binary} is missing")
        sys.exit(1)
    print()
    print_green("========================================")
    print_green(f"Sanitized build complete ({config.sanitize})")
    print_green("========================================")
    print(f"App: {app.resolve()}")
    print("Run the mock-server tests against it with:")
    print(f'  cd ../tests/mock-server && venv/bin/python run_all.py --app "{binary.resolve()}"')
    return binary


def build_and_install_saver(config: BuildConfig) -> Path:
    """Builds just the screensaver and installs it in ~/Library/Screen Savers, for trying a
    change in the real screen saver without building the app. The first saver it replaces is
    kept in build-saver/original/ (never overwritten), to put back with:
      rm -rf ~/Library/Screen\\ Savers/<name> && ditto build-saver/original/<name> ~/Library/Screen\\ Savers/<name>
    legacyScreenSaver, which keeps a loaded saver until it exits, is quit so the next run
    loads this build. Returns the installed path."""
    built = step1_build_screensaver(config)
    if not config.release:
        # Debug builds are unsigned; sign them ad hoc so legacyScreenSaver will load them.
        run_command(['codesign', '--force', '--deep', '--sign', '-', str(built)])

    installed = Path.home() / "Library" / "Screen Savers" / config.screensaver_name
    original = config.build_dir / "original" / config.screensaver_name
    if installed.exists():
        if not original.exists():
            original.parent.mkdir(parents=True, exist_ok=True)
            run_command(['ditto', str(installed), str(original)])
            print_yellow(f"Kept the screensaver it replaces in {original}")
        shutil.rmtree(installed)
    installed.parent.mkdir(parents=True, exist_ok=True)
    run_command(['ditto', str(built), str(installed)])
    run_command(['killall', 'legacyScreenSaver'], check=False, capture_output=True)

    print()
    print_green("========================================")
    print_green(f"Installed {config.screensaver_name} ({config.build_config})")
    print_green("========================================")
    print(f"Installed: {installed}")
    print("Select it in System Settings > Screen Saver if it isn't already, then click Preview,")
    print("or start it with: open -a ScreenSaverEngine")
    if original.exists():
        target = str(installed).replace(' ', chr(92) + ' ')
        print(f"To put back the one it replaced: rm -rf {target} && ditto {original} {target}")
    return installed


def clean_previous_builds(build_dir: Path) -> None:
    """Clean previous build directory."""
    print_yellow("Cleaning previous builds...")
    if build_dir.exists():
        try:
            shutil.rmtree(build_dir)
        except Exception:
            print_yellow("Standard cleanup failed, trying alternative method...")
            # Remove .DS_Store files first
            for ds_store in build_dir.rglob('.DS_Store'):
                ds_store.unlink()
            shutil.rmtree(build_dir)


# DMG window layout, in points. dmg/make_background.py draws the background
# for exactly this size and these icon centers; change both together. The
# window height includes the title bar (32pt on recent macOS); the picture is
# 408pt tall so it also fills the window under an older 28pt title bar.
DMG_WINDOW_WIDTH, DMG_WINDOW_HEIGHT = 660, 400 + 32
DMG_APP_X, DMG_APPLICATIONS_X, DMG_ICON_Y = 165, 495, 190


def check_python_requirements() -> None:
    """Check requirements.txt pins up front, not after a long build.

    A missing package is fatal; a different version only warns, since it
    probably still works but may change how the DMG looks.
    """
    from importlib.metadata import PackageNotFoundError, version

    install = "    python3 -m pip install -r requirements.txt"
    missing, mismatched = [], []
    for line in Path("requirements.txt").read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        name, _, pinned = line.partition("==")
        try:
            installed = version(name)
        except PackageNotFoundError:
            missing.append(name)
            continue
        if pinned and installed != pinned:
            mismatched.append(f"{name} {installed} (requirements.txt pins {pinned})")

    if missing:
        print_red(f"Missing Python packages: {', '.join(missing)}. Run:")
        print_red(install)
        sys.exit(1)
    for m in mismatched:
        print_yellow(f"Warning: {m}")
    if mismatched:
        print_yellow("To match the pins:")
        print_yellow(install)


def check_submodules() -> None:
    """Fail early if the Syphon submodule (built by the app targets) is missing."""
    if not Path("../Syphon-Framework/Syphon.xcodeproj").exists():
        print_red("Syphon-Framework submodule is missing. Run:")
        print_red("    git submodule update --init client_generic/Syphon-Framework")
        sys.exit(1)


SPARKLE_HELPERS = [
    "Versions/B/XPCServices/Installer.xpc",
    "Versions/B/XPCServices/Downloader.xpc",
    "Versions/B/Autoupdate",
    "Versions/B/Updater.app",
]


def sign_screensaver_sparkle(config: BuildConfig, screensaver: Path) -> None:
    """Sign the screensaver's Sparkle helpers with our Developer ID.

    The vendored Sparkle.framework is upstream's, ad-hoc signed. Building the
    screensaver signs the framework itself but not the helpers nested in it,
    and nothing later does (the app's own copy is signed by the export step),
    so Apple refuses to notarize the .saver. Sign inside out, as Sparkle
    documents, then re-seal the framework and the screensaver around them.
    """
    sparkle = screensaver / "Contents/Frameworks/Sparkle.framework"
    if not sparkle.exists():
        print_red(f"Sparkle.framework not found in {screensaver}")
        sys.exit(1)

    print_yellow("Signing Sparkle helpers in the screensaver...")
    sign = ['codesign', '--force', '--sign', config.developer_id_cert, '--timestamp']
    for helper in SPARKLE_HELPERS:
        cmd = sign + ['--options', 'runtime']
        if helper.endswith("Downloader.xpc"):
            cmd.append('--preserve-metadata=entitlements')
        run_command(cmd + [str(sparkle / helper)])
    run_command(sign + ['--options', 'runtime', str(sparkle)])
    run_command(sign + ['--preserve-metadata=identifier,entitlements,flags', str(screensaver)])


def verify_sparkle_signing(config: BuildConfig, bundle: Path) -> None:
    """Fail the build unless the Sparkle in an app or screensaver is signed for distribution.

    The vendored Frameworks/Sparkle.framework is never re-signed in the source
    tree (that dirtied git on every release build, #662); the export step signs
    the app's copy and sign_screensaver_sparkle the screensaver's. A helper
    without our Developer ID signature and hardened runtime fails notarization,
    or ships an app that can't update itself, so check here.
    """
    sparkle = bundle / "Contents/Frameworks/Sparkle.framework"
    if not sparkle.exists():
        print_red(f"Sparkle.framework not found in {bundle}")
        sys.exit(1)

    print_yellow(f"Verifying Sparkle.framework signing in {bundle.name}...")
    components = [sparkle / helper for helper in SPARKLE_HELPERS] + [sparkle]
    failed = False
    for component in components:
        problems = distribution_signing_problems(component, config.team_id)
        if problems:
            failed = True
            print_red(f"  {component.name}: {', '.join(problems)}")
        else:
            print(f"  {component.name}: ok")

    if not verify_signature(str(sparkle)):
        failed = True
        print_red("  Sparkle.framework fails codesign --verify --deep --strict")

    if failed:
        print_red(f"Sparkle.framework in {bundle.name} is not signed for distribution")
        sys.exit(1)
    print_green("Sparkle.framework signing verified")


def step1_build_screensaver(config: BuildConfig) -> Path:
    """Build the screensaver. Returns path to built screensaver."""
    print()
    print("========================================")
    print("STEP 1: Building Screensaver")
    print("========================================")

    env = {'BUILD_VERSION': config.plist_version} if config.plist_version else {}

    common_args = [
        '-project', config.project,
        '-scheme', config.screensaver_scheme,
        '-configuration', config.build_config,
        '-derivedDataPath', str(config.derived_data),
    ]

    if config.release:
        # Release build with manual code signing
        args = common_args + [
            'CODE_SIGN_STYLE=Manual',
            f'CODE_SIGN_IDENTITY={config.developer_id_cert}',
            f'DEVELOPMENT_TEAM={config.team_id}',
            'OTHER_CODE_SIGN_FLAGS=--timestamp',
        ]
    else:
        # Debug build without code signing
        args = common_args + [
            'CODE_SIGN_IDENTITY=',
            'CODE_SIGNING_REQUIRED=NO',
            'CODE_SIGNING_ALLOWED=NO',
        ]

    run_xcodebuild(args, env=env)

    # Verify screensaver build
    screensaver_path = config.products_dir / config.screensaver_name
    if not screensaver_path.exists():
        print_red(f"Failed to build {config.screensaver_name}")
        print_red(f"Expected at: {screensaver_path}")
        sys.exit(1)

    print_green(f"{config.screensaver_name} built successfully")

    # Verify code signing for Release builds
    if config.release:
        sign_screensaver_sparkle(config, screensaver_path)
        verify_sparkle_signing(config, screensaver_path)
        print_yellow("Verifying code signature...")
        if verify_signature(str(screensaver_path)):
            print_green("Code signature verified")

            # Catch what would make Apple reject it now, not after a notarization
            # round trip. (Gatekeeper's spctl can't tell us: before notarization it
            # rejects every Developer ID build; step 2 asks it after stapling.)
            problems = distribution_signing_problems(
                screensaver_path, config.team_id, require_runtime=False)
            if not problems:
                print_green(f"Signed with Developer ID (team {config.team_id})")
            elif config.notarize:
                print_red(f"Screensaver can't be notarized: {', '.join(problems)}")
                sys.exit(1)
            else:
                print_yellow(f"Warning: not signed for distribution: {', '.join(problems)}")
        else:
            print_red("Code signature verification failed")
            print("This may cause notarization to fail.")

    return screensaver_path


def copy_screensaver(config: BuildConfig, source_path: Path) -> tuple[Path, Path, Path]:
    """Copy screensaver to output and Resources directories. Returns (output_saver, project_saver, zip_path)."""
    output_dir = config.build_dir / config.build_config
    output_dir.mkdir(parents=True, exist_ok=True)

    # Copy to output directory
    print_yellow("Copying screensaver to output directory...")
    output_saver = output_dir / config.screensaver_name
    if output_saver.exists():
        shutil.rmtree(output_saver)
    # Use ditto for proper macOS bundle copying (preserves resource forks and extended attributes)
    run_command(['ditto', str(source_path), str(output_saver)])

    if not output_saver.exists():
        print_red("Failed to copy screensaver to output directory")
        sys.exit(1)

    # Copy to project Resources directory
    print_yellow("Copying screensaver to project Resources directory...")
    project_saver = Path("Resources") / config.screensaver_name

    if project_saver.exists():
        print_yellow("Removing existing screensaver in Resources...")
        shutil.rmtree(project_saver)

    # Use ditto for proper macOS bundle copying
    run_command(['ditto', str(source_path), str(project_saver)])

    if not project_saver.exists():
        print_red("Failed to copy screensaver to project Resources")
        sys.exit(1)

    # Verify copy with MD5
    print_yellow("Verifying copy integrity with MD5...")
    source_md5 = compute_directory_md5(source_path)
    dest_md5 = compute_directory_md5(project_saver)

    if source_md5 != dest_md5:
        print_red("MD5 mismatch! Copy verification failed")
        print(f"Source MD5: {source_md5}")
        print(f"Dest MD5: {dest_md5}")
        sys.exit(1)

    print_green("MD5 verification passed - screensaver copied correctly")

    # Create zip for notarization
    print_yellow("Creating zip of screensaver for notarization...")
    screensaver_zip = output_dir / "screensaver.zip"
    run_command(['ditto', '-c', '-k', '--keepParent', str(source_path), str(screensaver_zip)])

    if not screensaver_zip.exists():
        print_red("Failed to create zip file")
        sys.exit(1)

    return output_saver, project_saver, screensaver_zip


def step2_notarize_screensaver(config: BuildConfig, project_saver: Path, screensaver_zip: Path) -> None:
    """Notarize the screensaver."""
    if not config.notarize:
        return

    print()
    print("========================================")
    print("STEP 2: Notarizing Screensaver")
    print("========================================")

    print_yellow("Submitting screensaver to Apple for notarization...")
    print_yellow("This may take several minutes...")

    result = run_command(
        ['xcrun', 'notarytool', 'submit', str(screensaver_zip),
         '--keychain-profile', config.keychain_profile, '--wait'],
        capture_output=True,
        check=False
    )

    notary_output = result.stdout + (result.stderr or "")
    print(notary_output)

    # Extract submission ID
    submission_id = None
    match = re.search(r'id: ([a-f0-9-]+)', notary_output)
    if match:
        submission_id = match.group(1)

    # Check for invalid or rejected status
    if 'status: Invalid' in notary_output or 'status: Rejected' in notary_output:
        print()
        print_red("Screensaver notarization failed - Status: Invalid/Rejected")
        print()
        if submission_id:
            print(f"Submission ID: {submission_id}")
            print()
            print("To see why notarization failed, run:")
            print(f"  xcrun notarytool log {submission_id} --keychain-profile '{config.keychain_profile}'")
            print()
        print("Common issues:")
        print("- Missing code signature")
        print("- Invalid or expired certificate")
        print("- Unsigned binaries in the bundle")
        print("- Missing entitlements")
        sys.exit(1)

    if 'status: Accepted' not in notary_output:
        print()
        print_red("Screensaver notarization failed")
        print()
        print("Troubleshooting tips:")
        print(f"1. Ensure keychain profile '{config.keychain_profile}' is configured:")
        print(f"   xcrun notarytool store-credentials '{config.keychain_profile}' \\")
        print("   --apple-id YOUR_APPLE_ID --team-id YOUR_TEAM_ID")
        print()
        print("2. Check notarization history:")
        print(f"   xcrun notarytool history --keychain-profile '{config.keychain_profile}'")
        sys.exit(1)

    print_green("Screensaver notarization successful")

    # Staple the notarization ticket
    print_yellow("Stapling notarization ticket to screensaver...")
    result = run_command(
        ['xcrun', 'stapler', 'staple', str(project_saver)],
        check=False
    )

    if result.returncode != 0:
        print_red("Failed to staple notarization ticket")
        print("The screensaver was notarized but stapling failed.")
        print("You may continue, but the screensaver will need internet access to verify.")
        sys.exit(1)

    print_green("Notarization ticket stapled successfully")

    # Verify stapling
    print_yellow("Verifying notarization...")
    result = run_command(
        ['spctl', '--assess', '--type', 'install', '-vvv', str(project_saver)],
        check=False,
        capture_output=True
    )

    if 'accepted' in (result.stderr or result.stdout or ''):
        print_green("Notarization verification passed")
    else:
        print_yellow("Warning: Could not verify notarization (this may be normal for screensavers)")


def step3_archive_app(config: BuildConfig) -> Path:
    """Archive the app. Returns path to archive."""
    print()
    print("========================================")
    print("STEP 3: Archiving App")
    print("========================================")

    print_green("Found notarized screensaver in project Resources")

    print_yellow(f"Archiving app ({config.app_scheme})...")

    archive_path = config.build_dir / config.build_config / f"{config.app_name}.xcarchive"

    env = {'BUILD_VERSION': config.plist_version} if config.plist_version else {}

    common_args = [
        'archive',
        '-project', config.project,
        '-scheme', config.app_scheme,
        '-configuration', config.build_config,
        '-derivedDataPath', str(config.derived_data),
        '-archivePath', str(archive_path),
        # Only the .app may be installed into the archive. The Syphon
        # subproject's framework target doesn't set SKIP_INSTALL, so without
        # this it lands in Products/Library/Frameworks as a second product,
        # Xcode makes a "generic" archive, and -exportArchive fails with
        # 'key "method" expected one {} but found developer-id'. Keying on
        # WRAPPER_EXTENSION (not just SKIP_INSTALL_Syphon=YES) keeps Swift
        # package targets skipped too, as they are by default.
        'SKIP_INSTALL_app=NO',
        'SKIP_INSTALL=$(SKIP_INSTALL_$(WRAPPER_EXTENSION):default=YES)',
    ]

    if config.release:
        args = common_args + [
            'CODE_SIGN_STYLE=Manual',
            f'CODE_SIGN_IDENTITY={config.developer_id_cert}',
            f'DEVELOPMENT_TEAM={config.team_id}',
            'OTHER_CODE_SIGN_FLAGS=--timestamp',
        ]
    else:
        args = common_args + [
            'CODE_SIGN_IDENTITY=',
            'CODE_SIGNING_REQUIRED=NO',
            'CODE_SIGNING_ALLOWED=NO',
        ]

    run_xcodebuild(args, env=env)

    if not archive_path.exists():
        print_red("Failed to create app archive")
        print_red(f"Expected at: {archive_path}")
        sys.exit(1)

    print_green("App archive created successfully")
    return archive_path


def upload_dsyms_to_bugsnag(config: BuildConfig, archive_path: Path) -> None:
    """Upload dSYM files from the xcarchive to Bugsnag."""
    if not config.release:
        return

    print()
    print("========================================")
    print("Uploading dSYMs to Bugsnag")
    print("========================================")

    if not shutil.which('bugsnag-cli'):
        print_yellow("Warning: bugsnag-cli not found. Install with: brew install bugsnag/tap/bugsnag-cli")
        print_yellow("Skipping dSYM upload.")
        return

    api_key = get_bugsnag_api_key(config.app_info_plist)
    if not api_key:
        print_yellow("Warning: Could not read Bugsnag API key from Info.plist")
        print_yellow("Skipping dSYM upload.")
        return

    print_yellow("Uploading dSYMs to Bugsnag...")
    result = run_command(
        [
            'bugsnag-cli', 'upload', 'xcode-archive',
            '--api-key', api_key,
            '--scheme', config.app_scheme,
            '--configuration', config.build_config,
            '--xcode-project', config.project,
            str(archive_path),
        ],
        check=False,
        capture_output=True,
    )

    if result.returncode == 0:
        print_green("dSYMs uploaded to Bugsnag successfully")
    else:
        print_yellow("Warning: dSYM upload to Bugsnag failed (non-fatal)")
        if result.stderr:
            print(f"  {result.stderr.strip()}")
        if result.stdout:
            print(f"  {result.stdout.strip()}")


def get_bugsnag_api_key(plist_path: Path) -> Optional[str]:
    """Read Bugsnag API key from Info.plist."""
    try:
        with open(plist_path, 'rb') as f:
            plist = plistlib.load(f)
        bugsnag = plist.get('bugsnag', {})
        return bugsnag.get('apiKey')
    except Exception:
        return None


def step4_export_app(config: BuildConfig, archive_path: Path) -> Path:
    """Export the app from archive. Returns path to exported app."""
    print()
    print("========================================")
    print("STEP 4: Exporting App")
    print("========================================")

    export_path = config.build_dir / config.build_config / "AppExport"
    if export_path.exists():
        shutil.rmtree(export_path)
    export_path.mkdir(parents=True)

    if config.release:
        # Signed Release: use xcodebuild -exportArchive with Developer ID
        export_options_path = config.build_dir / config.build_config / "AppExportOptions.plist"
        export_options = {
            'method': 'developer-id',
            'teamID': config.team_id,
            'signingStyle': 'automatic',
            'signingCertificate': 'Developer ID Application',
        }
        with open(export_options_path, 'wb') as f:
            plistlib.dump(export_options, f)

        print_yellow("Exporting app for distribution...")
        run_xcodebuild([
            '-exportArchive',
            '-archivePath', str(archive_path),
            '-exportPath', str(export_path),
            '-exportOptionsPlist', str(export_options_path),
        ])
    else:
        # Unsigned Debug: copy .app straight from the archive (no cert required).
        # Without signing, xcodebuild often installs under Products/Users/.../Applications
        # instead of Products/Applications.
        print_yellow("Copying unsigned app from archive (Debug, no codesigning)...")
        products_dir = archive_path / "Products"
        archive_apps = list((products_dir / "Applications").glob("*.app"))
        if not archive_apps:
            archive_apps = list(products_dir.rglob("*.app"))
            # Prefer the top-level app bundle, not nested Sparkle Updater.app etc.
            archive_apps = [
                p for p in archive_apps
                if 'Contents/Frameworks' not in str(p) and 'Contents/Resources' not in str(p)
            ]
        if not archive_apps:
            print_red(f"No .app found under {products_dir}")
            sys.exit(1)
        run_command(['ditto', str(archive_apps[0]), str(export_path / archive_apps[0].name)])

    # Find the exported app
    exported_apps = list(export_path.glob("*.app"))
    if not exported_apps:
        print_red("Failed to export app")
        print("Export path contents:")
        if export_path.exists():
            for item in export_path.iterdir():
                print(f"  {item}")
        else:
            print("Export path not found")
        sys.exit(1)

    exported_app = exported_apps[0]
    print_green("App exported successfully")
    print(f"Exported app: {exported_app}")

    # Clean up stale build rpaths
    print_yellow("Cleaning up stale rpaths from app binary...")
    app_binary = exported_app / "Contents" / "MacOS" / config.app_name.replace('.app', '')

    # Try without .app suffix first, then with the actual binary name
    if not app_binary.exists():
        # Look for any executable in MacOS folder
        macos_dir = exported_app / "Contents" / "MacOS"
        if macos_dir.exists():
            for item in macos_dir.iterdir():
                if item.is_file() and os.access(item, os.X_OK):
                    app_binary = item
                    break

    if app_binary.exists():
        if clean_stale_rpaths(app_binary):
            print_green("Stale rpaths removed")
            # Re-sign the binary after modification
            run_command(['codesign', '--force', '--sign', '-', str(app_binary)], check=False)
        else:
            print("  No stale rpaths found")

    if config.release:
        verify_sparkle_signing(config, exported_app)

    return exported_app


def step5_notarize_app(config: BuildConfig, exported_app: Path) -> None:
    """Notarize the app."""
    if not config.notarize:
        return

    print()
    print("========================================")
    print("STEP 5: Notarizing App")
    print("========================================")

    # Create zip for notarization
    print_yellow("Creating zip of app for notarization...")
    app_zip = config.build_dir / config.build_config / "app.zip"
    run_command(['ditto', '-c', '-k', '--keepParent', str(exported_app), str(app_zip)])

    # Submit for notarization
    print_yellow("Submitting app to Apple for notarization...")
    print_yellow("This may take several minutes...")

    result = run_command(
        ['xcrun', 'notarytool', 'submit', str(app_zip),
         '--keychain-profile', config.keychain_profile, '--wait'],
        capture_output=True,
        check=False
    )

    notary_output = result.stdout + (result.stderr or "")
    print(notary_output)

    # Extract submission ID
    submission_id = None
    match = re.search(r'id: ([a-f0-9-]+)', notary_output)
    if match:
        submission_id = match.group(1)

    # Check for invalid or rejected status
    if 'status: Invalid' in notary_output or 'status: Rejected' in notary_output:
        print()
        print_red("App notarization failed - Status: Invalid/Rejected")
        print()
        if submission_id:
            print(f"Submission ID: {submission_id}")
            print()
            print("To see why notarization failed, run:")
            print(f"  xcrun notarytool log {submission_id} --keychain-profile '{config.keychain_profile}'")
            print()
        print("Common issues:")
        print("- Missing code signature")
        print("- Invalid or expired certificate")
        print("- Unsigned binaries in the bundle")
        print("- Missing entitlements")
        print("- Embedded screensaver not properly signed")
        print()
        print("The app has been built and exported.")
        print("To retry notarization after fixing issues:")
        print(f"1. ditto -c -k --keepParent '{exported_app}' '{app_zip}'")
        print(f"2. xcrun notarytool submit '{app_zip}' --keychain-profile '{config.keychain_profile}' --wait")
        print(f"3. xcrun stapler staple '{exported_app}'")
        app_zip.unlink()
        sys.exit(1)

    if 'status: Accepted' not in notary_output:
        print()
        print_red("App notarization failed")
        print()
        print("The app has been built but notarization failed.")
        print("You can try notarizing manually or check your credentials.")
        print()
        print("To notarize manually:")
        print(f"1. xcrun notarytool submit '{app_zip}' --keychain-profile '{config.keychain_profile}' --wait")
        print(f"2. xcrun stapler staple '{exported_app}'")
        app_zip.unlink()
        sys.exit(1)

    print_green("App notarization successful")

    # Staple the notarization ticket
    print_yellow("Stapling notarization ticket to app...")
    result = run_command(
        ['xcrun', 'stapler', 'staple', str(exported_app)],
        check=False
    )

    if result.returncode != 0:
        print_red("Failed to staple notarization ticket to app")
        print("The app was notarized but stapling failed.")
        print("Users will need internet access to verify the app on first launch.")
    else:
        print_green("Notarization ticket stapled successfully")

    # Verify notarization
    print_yellow("Verifying app notarization...")
    result = run_command(
        ['spctl', '--assess', '--type', 'execute', '-vvv', str(exported_app)],
        check=False,
        capture_output=True
    )

    if 'accepted' in (result.stderr or result.stdout or ''):
        print_green("App notarization verification passed")
    else:
        print_yellow("Warning: Could not fully verify notarization (app may still be valid)")

    # Clean up app zip
    app_zip.unlink()


def step6_create_distribution(config: BuildConfig, exported_app: Path, output_saver: Path) -> Path:
    """Create final distribution DMG. Returns path to the .dmg."""
    print()
    print("========================================")
    print("STEP 6: Creating Distribution Package")
    print("========================================")

    # Determine output filename
    stage_suffix = "-stage" if config.stage else ""
    if config.version:
        final_dmg = config.build_dir / config.build_config / f"infinidream-{config.version}{stage_suffix}.dmg"
    else:
        date_str = datetime.now().strftime("%Y%m%d")
        final_dmg = config.build_dir / config.build_config / f"infinidream-{date_str}{stage_suffix}.dmg"

    if final_dmg.exists():
        final_dmg.unlink()

    # The Finder window layout (background, icon positions, no toolbar) lives
    # in the image's .DS_Store, which hdiutil can't write; dmgbuild writes it
    # directly, without scripting Finder. APFS + lzfse (ULFO) is Sparkle's
    # recommended DMG format.
    import dmgbuild

    volume_name = "infinidream stage" if config.stage else "infinidream"
    print_yellow(f"Creating DMG ({volume_name})...")
    dmg_dir = Path("dmg")
    settings = {
        'format': 'ULFO',
        'filesystem': 'APFS',
        'files': [str(exported_app)],
        'symlinks': {'Applications': '/Applications'},
        # The app icon cut to a circle (dmg/make_volume_icon.py): a volume
        # icon is drawn unmasked, so the full-bleed app icon shows as a square.
        'icon': str(dmg_dir / 'volume.icns'),
        # background.png + background@2x.png, drawn by dmg/make_background.py;
        # window size and icon positions below must match that script.
        'background': str(dmg_dir / 'background.png'),
        'window_rect': ((200, 120), (DMG_WINDOW_WIDTH, DMG_WINDOW_HEIGHT)),
        'icon_size': 128,
        'text_size': 13,
        'icon_locations': {
            exported_app.name: (DMG_APP_X, DMG_ICON_Y),
            'Applications': (DMG_APPLICATIONS_X, DMG_ICON_Y),
        },
        'default_view': 'icon-view',
        'show_toolbar': False,
        'show_sidebar': False,
        'show_status_bar': False,
        'show_pathbar': False,
        'show_tab_view': False,
    }
    dmgbuild.build_dmg(str(final_dmg), volume_name, settings=settings)
    print_green(f"DMG created: {final_dmg}")

    if config.notarize:
        notarize_and_staple_dmg(config, final_dmg)

    return final_dmg


def notarize_and_staple_dmg(config: BuildConfig, dmg_path: Path) -> None:
    """Codesign, notarize, and staple the distribution DMG."""
    print()
    print("========================================")
    print("STEP 6b: Notarizing Distribution DMG")
    print("========================================")

    print_yellow("Codesigning DMG...")
    result = run_command(
        [
            'codesign', '--force', '--sign', config.developer_id_cert,
            '--timestamp', str(dmg_path),
        ],
        check=False,
        capture_output=True,
    )
    if result.returncode != 0:
        print_red("Failed to codesign DMG")
        print(result.stderr or result.stdout)
        sys.exit(1)
    print_green("DMG codesigned")

    print_yellow("Submitting DMG to Apple for notarization...")
    print_yellow("This may take several minutes...")
    result = run_command(
        [
            'xcrun', 'notarytool', 'submit', str(dmg_path),
            '--keychain-profile', config.keychain_profile, '--wait',
        ],
        capture_output=True,
        check=False,
    )

    notary_output = result.stdout + (result.stderr or "")
    print(notary_output)

    submission_id = None
    match = re.search(r'id: ([a-f0-9-]+)', notary_output)
    if match:
        submission_id = match.group(1)

    if 'status: Invalid' in notary_output or 'status: Rejected' in notary_output:
        print()
        print_red("DMG notarization failed - Status: Invalid/Rejected")
        print()
        if submission_id:
            print(f"Submission ID: {submission_id}")
            print()
            print("To see why notarization failed, run:")
            print(f"  xcrun notarytool log {submission_id} --keychain-profile '{config.keychain_profile}'")
            print()
        sys.exit(1)

    if 'status: Accepted' not in notary_output:
        print()
        print_red("DMG notarization failed")
        print()
        print("To notarize manually:")
        print(f"1. codesign --force --sign '{config.developer_id_cert}' --timestamp '{dmg_path}'")
        print(f"2. xcrun notarytool submit '{dmg_path}' --keychain-profile '{config.keychain_profile}' --wait")
        print(f"3. xcrun stapler staple '{dmg_path}'")
        sys.exit(1)

    print_green("DMG notarization successful")

    print_yellow("Stapling notarization ticket to DMG...")
    result = run_command(
        ['xcrun', 'stapler', 'staple', str(dmg_path)],
        check=False,
    )
    if result.returncode != 0:
        print_red("Failed to staple notarization ticket to DMG")
        print("The DMG was notarized but stapling failed.")
        print("Users will need internet access to verify on first open.")
    else:
        print_green("Notarization ticket stapled to DMG")

    print_yellow("Verifying DMG signature...")
    result = run_command(
        ['spctl', '--assess', '--type', 'open', '--context', 'context:primary-signature',
         '-vv', str(dmg_path)],
        check=False,
        capture_output=True,
    )
    assessment = (result.stderr or "") + (result.stdout or "")
    if 'accepted' in assessment:
        print_green("DMG Gatekeeper assessment passed")
    else:
        print_yellow("Warning: Could not fully verify DMG Gatekeeper assessment (may still be valid)")
        if assessment.strip():
            print(assessment.strip())


def get_dir_size(path: Path) -> str:
    """Get human-readable size of a directory."""
    result = run_command_with_output(['du', '-sh', str(path)])
    return result.split()[0] if result else "?"


def get_file_size(path: Path) -> str:
    """Get human-readable size of a file."""
    result = run_command_with_output(['du', '-h', str(path)])
    return result.split()[0] if result else "?"


def tag_release(config: BuildConfig) -> None:
    """Create the local release tag at HEAD before building, so the build's
    `git describe` (BuildData.json revision: log banner, OSD, settings) names
    this release rather than the previous one. Step 7 pushes it."""
    tag = config.version
    if run_command_with_output(['git', 'tag', '-l', tag]):
        print_yellow(f"Deleting existing local tag {tag}...")
        run_command(['git', 'tag', '-d', tag], check=False, capture_output=True)
    print_yellow(f"Creating git tag {tag}...")
    run_command(['git', 'tag', tag], capture_output=True)
    print_green(f"Tag {tag} created")


def step7_github_release(config: BuildConfig, final_dmg: Path) -> Optional[str]:
    """Create GitHub release with tag and upload DMG. Returns release URL or None."""
    if not config.github_release:
        return None

    print()
    print("========================================")
    print("STEP 7: Creating GitHub Release")
    print("========================================")

    tag = config.version
    release_name = f"v{config.version}"

    # The local tag was created before the build (tag_release); push it here.
    # Check if tag exists on remote
    result = run_command(
        ['git', 'ls-remote', '--tags', 'origin', f'refs/tags/{tag}'],
        capture_output=True,
        check=False
    )
    tag_exists_remote = bool(result.stdout.strip())

    # Delete an existing remote tag so we can push the one at the current commit
    if tag_exists_remote:
        print_yellow(f"Deleting existing remote tag {tag}...")
        run_command(['git', 'push', 'origin', f':refs/tags/{tag}'], check=False, capture_output=True)

    print_yellow(f"Pushing tag {tag} to origin...")
    result = run_command(
        ['git', 'push', 'origin', tag],
        check=False,
        capture_output=True
    )
    if result.returncode != 0:
        print_red(f"Failed to push tag {tag}")
        print(result.stderr or result.stdout)
        return None
    print_green(f"Tag {tag} pushed to origin")

    # Check if release already exists
    result = run_command(
        ['gh', 'release', 'view', tag],
        check=False,
        capture_output=True
    )
    release_exists = result.returncode == 0

    if release_exists:
        print_yellow(f"Release {tag} already exists, deleting it...")
        run_command(
            ['gh', 'release', 'delete', tag, '--yes'],
            check=False,
            capture_output=True
        )

    # Create new release with auto-generated notes as prerelease
    print_yellow(f"Creating GitHub release {release_name}...")
    result = run_command(
        [
            'gh', 'release', 'create', tag,
            str(final_dmg),
            '--title', release_name,
            '--generate-notes',
            '--prerelease'
        ],
        check=False,
        capture_output=True
    )
    if result.returncode != 0:
        print_red("Failed to create GitHub release")
        print(result.stderr or result.stdout)
        return None
    print_green(f"GitHub release {release_name} created as prerelease")

    # Clean up release notes - remove "by @user in <link>" from each line
    print_yellow("Cleaning up release notes...")
    result = run_command(
        ['gh', 'release', 'view', tag, '--json', 'body', '-q', '.body'],
        check=False,
        capture_output=True
    )
    if result.returncode == 0 and result.stdout:
        original_notes = result.stdout
        # Remove "by @username in https://..." pattern from each line
        cleaned_notes = re.sub(r' by @[\w-]+ in https://[^\s]+', '', original_notes)

        if cleaned_notes != original_notes:
            # Update the release with cleaned notes
            result = run_command(
                ['gh', 'release', 'edit', tag, '--notes', cleaned_notes],
                check=False,
                capture_output=True
            )
            if result.returncode == 0:
                print_green("Release notes cleaned up")
            else:
                print_yellow("Warning: Could not update release notes")

    # Get release URL
    result = run_command(
        ['gh', 'release', 'view', tag, '--json', 'url', '-q', '.url'],
        check=False,
        capture_output=True
    )
    release_url = result.stdout.strip() if result.returncode == 0 else None

    if release_url:
        print_green(f"Release URL: {release_url}")

    return release_url


def print_summary(
    config: BuildConfig,
    output_saver: Path,
    project_saver: Path,
    screensaver_zip: Path,
    archive_path: Path,
    exported_app: Path,
    final_dmg: Path,
    release_url: Optional[str] = None,
) -> None:
    """Print build summary."""
    saver_size = get_dir_size(output_saver)
    app_size = get_dir_size(exported_app)
    dmg_size = get_file_size(final_dmg)

    print()
    print_green("========================================")
    print_green("Build Complete!")
    print_green("========================================")

    if config.stage:
        print("Environment: STAGE")
    else:
        print("Environment: PRODUCTION")

    print(f"Configuration: {config.build_config}")

    if config.version:
        print(f"Version: {config.version}")

    print()
    print("Build outputs:")
    print(f"  Screensaver (DerivedData): {config.products_dir / config.screensaver_name} ({saver_size})")
    print(f"  Screensaver (output): {output_saver}")
    print(f"  Screensaver (Resources): {project_saver}")
    print(f"  Screensaver zip: {screensaver_zip}")
    print(f"  App archive: {archive_path}")
    print(f"  App (exported): {exported_app} ({app_size})")
    print()

    if config.notarize:
        print("Notarization: Complete (screensaver, app, and DMG)")
    else:
        print("Notarization: Skipped")

    if release_url:
        print(f"GitHub Release: {release_url}")
    elif config.github_release:
        print("GitHub Release: Failed")
    else:
        print("GitHub Release: Skipped")

    print()
    print(f"Distribution package: {final_dmg} ({dmg_size})")

    print()
    print("To test the app, run:")
    print(f"  open '{exported_app}'")
    print()

    if config.release and not config.notarize:
        stage_flag = " -s" if config.stage else ""
        print_yellow("Note: This is a Release build without notarization.")
        print_yellow(f"To notarize, run: ./build.py -r -n{stage_flag}")
        print()


def main() -> None:
    parser = argparse.ArgumentParser(
        description='infinidream Unified Build Script',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Environment variables (optional overrides):
  DEVELOPER_ID_CERT : Code signing certificate name
  TEAM_ID           : Apple Developer Team ID
  KEYCHAIN_PROFILE  : Notarization keychain profile name
"""
    )

    parser.add_argument('-r', '--release', action='store_true',
                        help='Build in Release mode (default: Debug)')
    parser.add_argument('-s', '--stage', action='store_true',
                        help='Build stage version (default: production)')
    parser.add_argument('-n', '--notarize', action='store_true',
                        help='Enable notarization (requires -r)')
    parser.add_argument('-g', '--github', action='store_true',
                        help='Create GitHub release with tag (requires -v)')
    parser.add_argument('-v', '--version', type=str,
                        help='Version string (e.g., 0.12.0) - used for DMG naming and GitHub release')
    parser.add_argument('--force', action='store_true',
                        help='With -g: release from a working tree with uncommitted changes, and overwrite an '
                             'existing tag/release (destroys existing release notes)')
    parser.add_argument('--sanitize', choices=sorted(SANITIZERS),
                        help='Test build of the app only, Debug and unsigned: asan = AddressSanitizer + '
                             'UndefinedBehaviorSanitizer, tsan = ThreadSanitizer. Builds incrementally '
                             'in build-asan/ or build-tsan/. For the mock-server tests (#871).')
    parser.add_argument('--clean', action='store_true',
                        help='Delete all of build/, compiled code included, and build from scratch. '
                             'Implied by -g. Otherwise the compiled code is kept, so builds are '
                             'incremental; the outputs (exported app, archive, DMG) are always '
                             'removed first.')
    parser.add_argument('--saver', action='store_true',
                        help='Build only the screensaver (not the app) and install it in '
                             '~/Library/Screen Savers. Debug unless -r; -s for stage. Builds '
                             'incrementally in build-saver/, and keeps the first saver it replaces '
                             'in build-saver/original/.')

    args = parser.parse_args()

    config = BuildConfig(args)
    validate_config(config)
    print_build_info(config)

    if config.sanitize:
        check_submodules()
        build_sanitized_app(config)
        return

    if config.saver_only:
        check_submodules()
        build_and_install_saver(config)
        return

    # Remove the outputs (build/<config>/: the screensaver copy, archive, exported app, DMG)
    # so nothing from an older build is packaged. The compiled code in build/DerivedData stays,
    # so Xcode builds incrementally, unless --clean or -g, which start from nothing.
    clean_previous_builds(config.build_dir if config.clean
                          else config.build_dir / config.build_config)

    # Create output directory
    output_dir = config.build_dir / config.build_config
    output_dir.mkdir(parents=True, exist_ok=True)

    check_submodules()
    check_python_requirements()

    # Tag before building so the embedded git revision names this release.
    # If the build fails, drop the tag so a rerun doesn't trip the
    # "tag already exists" check.
    if config.github_release:
        tag_release(config)
    try:
        # Step 1: Build screensaver
        screensaver_path = step1_build_screensaver(config)

        # Copy screensaver to various locations
        output_saver, project_saver, screensaver_zip = copy_screensaver(config, screensaver_path)

        # Step 2: Notarize screensaver
        step2_notarize_screensaver(config, project_saver, screensaver_zip)

        # Step 3: Archive app
        archive_path = step3_archive_app(config)

        # Upload dSYMs to Bugsnag (only for GitHub releases)
        if config.github_release:
            upload_dsyms_to_bugsnag(config, archive_path)

        # Step 4: Export app
        exported_app = step4_export_app(config, archive_path)

        # Step 5: Notarize app
        step5_notarize_app(config, exported_app)

        # Step 6: Create distribution package
        final_dmg = step6_create_distribution(config, exported_app, output_saver)

        # Step 7: GitHub release
        release_url = step7_github_release(config, final_dmg)

    except BaseException:
        if config.github_release:
            print_yellow(f"Build failed; deleting local tag {config.version}")
            run_command(['git', 'tag', '-d', config.version], check=False, capture_output=True)
        raise

    # Print summary
    print_summary(
        config, output_saver, project_saver, screensaver_zip,
        archive_path, exported_app, final_dmg, release_url
    )


if __name__ == '__main__':
    main()
