"""Small, separate volumes for the disk tests (#903, #603): a RAM disk on the Mac, a VHDX on
Windows, a loop-mounted ext4 image in RAM on Linux, each empty when handed out, to fill up or
to move content to.

    with small_volume.Volumes({"full": 16, "fill": 96}) as volumes:
        path = volumes["full"]      # the volume's root, a Path

On the Mac each is a RAM disk from hdiutil, made for the `with` and ejected after it.

On Windows each is an expandable NTFS VHDX in %LOCALAPPDATA%\\infinidream-test-volumes,
mounted on an empty folder next to it (no drive letter). They stay attached: a test finds
them mounted and only empties them. Attaching needs an administrator, so do this once:

    python small_volume.py --install     one UAC prompt, then never again

It registers two scheduled tasks that attach or detach the volumes as administrator, run
from %ProgramData%\\infinidream-test-volumes, which only administrators can change; they
take no input. A test runs the attach task when a volume is missing, as after a reboot.
Without them, attaching (and --detach) asks each time. --uninstall removes the tasks.

On Linux each is an ext4 image in /dev/shm (so in RAM), owned by the user, attached and
mounted with udisksctl, which needs no password in a local desktop session: it's mounted
under /run/media/<user>/. Made for the `with`, and unmounted and deleted after it. One left
by a test that was killed is cleaned up by the next. Needs udisks2 and e2fsprogs (mkfs.ext4).

Elsewhere there are none: Volumes raises Unavailable, and the caller can take a folder
on a volume the user made (e.g. --volume).
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

MB = 1024 * 1024

# Every volume the tests use, by name, in MB. Windows attaches them all at once, so one
# prompt covers every test; a test asking for one not listed here gets a prompt of its own.
SIZES_MB = {"other": 320, "full": 16, "fill": 96, "cache": 128,
            # Not used by any test: for trying a content folder move by hand, big enough
            # for a few GB of dreams plus the 200 MB a move leaves free.
            "hand": 4096}

WIN_ROOT = Path(os.environ.get("LOCALAPPDATA", ".")) / "infinidream-test-volumes"
# On an NTFS volume's root; neither can be removed, and neither matters to the tests.
WIN_SYSTEM_ENTRIES = {"system volume information", "$recycle.bin"}


class Unavailable(Exception):
    pass


def free_bytes(path):
    return shutil.disk_usage(path).free


class Volumes:
    """The named volumes, of the given sizes in MB, empty."""

    def __init__(self, sizes_mb):
        self.sizes_mb = dict(sizes_mb)
        self.paths = {}
        self._mac_devices = []
        self._linux_volumes = []  # (loop device, image)

    def __getitem__(self, name):
        return self.paths[name]

    def __enter__(self):
        try:
            if sys.platform == "darwin":
                for name, size in self.sizes_mb.items():
                    self.paths[name] = self._mac_ram_disk(name, size)
            elif sys.platform == "win32":
                self.paths = win_volumes(self.sizes_mb)
            elif sys.platform.startswith("linux"):
                linux_clean_stale()
                for name, size in self.sizes_mb.items():
                    self.paths[name] = self._linux_volume(name, size)
            else:
                raise Unavailable("no way to make a small volume on this platform; "
                                  "make one and pass a folder on it")
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def __exit__(self, *exc):
        for device in self._mac_devices:
            subprocess.run(["hdiutil", "detach", device, "-force"], capture_output=True)
        self._mac_devices = []
        for device, image in reversed(self._linux_volumes):
            linux_remove(device, image)
        self._linux_volumes = []
        return False

    def _linux_volume(self, name, size_mb):
        image = LINUX_IMAGES / f"{LINUX_PREFIX}{os.getpid()}-{name}.img"
        with open(image, "wb") as f:
            f.truncate(size_mb * MB)
        # No journal and no reserved blocks, so nearly all of it is free space. At most 16
        # characters of label, which names the mount point.
        label = f"idm{os.getpid() % 100000}{name[:6]}"
        mkfs = subprocess.run([linux_tool("mkfs.ext4"), "-q", "-F", "-m", "0",
                               "-O", "^has_journal", "-L", label,
                               "-E", f"root_owner={os.getuid()}:{os.getgid()}", str(image)],
                              capture_output=True, text=True)
        if mkfs.returncode:
            image.unlink(missing_ok=True)
            raise Unavailable(f"mkfs.ext4 failed: {mkfs.stderr.strip()}")
        setup = udisksctl("loop-setup", "-f", str(image))
        found = re.search(r"as (/dev/loop\d+)", setup.stdout)
        if setup.returncode or not found:
            image.unlink(missing_ok=True)
            raise Unavailable("udisksctl loop-setup failed (it needs udisks2 and a local "
                              f"desktop session): {(setup.stderr or setup.stdout).strip()}")
        device = found.group(1)
        self._linux_volumes.append((device, image))
        mount = linux_mount_point(device, wait=1.0)  # the desktop may mount it by itself
        if not mount:
            mounted = udisksctl("mount", "-b", device)
            mount = linux_mount_point(device, wait=2.0)
            if not mount:
                raise Unavailable(f"udisksctl mount {device} failed: "
                                  f"{(mounted.stderr or mounted.stdout).strip()}")
        root = Path(mount)
        try:
            (root / "lost+found").rmdir()  # empty, and empty is what a test expects
        except OSError:
            pass
        return root

    def _mac_ram_disk(self, name, size_mb):
        attach = subprocess.run(["hdiutil", "attach", "-nomount", f"ram://{size_mb * 2048}"],
                                capture_output=True, text=True)
        if attach.returncode:
            raise Unavailable(f"hdiutil attach failed: {attach.stderr.strip()}")
        device = attach.stdout.split()[0]
        self._mac_devices.append(device)
        volume_name = f"idream-{name}-{os.getpid()}"
        erase = subprocess.run(["diskutil", "erasevolume", "HFS+", volume_name, device],
                               capture_output=True, text=True)
        if erase.returncode:
            raise Unavailable(f"diskutil erasevolume failed: {erase.stderr.strip()}")
        return Path("/Volumes") / volume_name



# Linux.

LINUX_IMAGES = Path("/dev/shm")
LINUX_PREFIX = "infinidream-test-"


def linux_tool(name):
    return shutil.which(name) or next(
        (p for p in (f"/usr/sbin/{name}", f"/sbin/{name}") if os.path.exists(p)), name)


def udisksctl(*args):
    try:
        return subprocess.run(["udisksctl", *args, "--no-user-interaction"],
                              capture_output=True, text=True, timeout=30)
    except FileNotFoundError:
        raise Unavailable("udisksctl not found: install udisks2")


def linux_mount_point(device, wait=0.0):
    deadline = time.monotonic() + wait
    while True:
        found = subprocess.run(["findmnt", "-n", "-o", "TARGET", "-S", device],
                               capture_output=True, text=True).stdout.strip()
        if found or time.monotonic() >= deadline:
            return found.splitlines()[0] if found else ""
        time.sleep(0.1)


def linux_remove(device, image):
    # The client may take a moment to let go of the files once it has quit.
    for _ in range(20):
        if not linux_mount_point(device):
            break
        udisksctl("unmount", "-b", device)
        if not linux_mount_point(device):
            break
        time.sleep(0.5)
    # loop-setup sets autoclear, so unmounting usually frees the loop device already, and
    # deleting it then fails: harmless.
    udisksctl("loop-delete", "-b", device)
    try:
        Path(image).unlink()
    except OSError:
        pass


def linux_clean_stale():
    """Removes the volumes of tests that were killed before they could."""
    for image in glob.glob(str(LINUX_IMAGES / f"{LINUX_PREFIX}*.img")):
        m = re.match(rf"{LINUX_PREFIX}(\d+)-", os.path.basename(image))
        if not m or os.path.exists(f"/proc/{m.group(1)}"):
            continue
        listed = subprocess.run(["losetup", "-n", "-O", "NAME", "-j", image],
                                capture_output=True, text=True).stdout.split()
        for device in listed:
            linux_remove(device, image)
        Path(image).unlink(missing_ok=True)


# Windows.

def _win_files(name, size_mb):
    stem = f"{name}-{size_mb}mb"
    return WIN_ROOT / f"{stem}.vhdx", WIN_ROOT / stem


def _win_mounted(mount):
    if not os.path.ismount(mount):
        return False
    try:
        os.listdir(mount)  # a mount left from before a reboot points at nothing
        return True
    except OSError:
        return False


def _win_empty(mount):
    for entry in Path(mount).iterdir():
        if entry.name.lower() in WIN_SYSTEM_ENTRIES:
            continue
        # A test may have denied writing somewhere (icacls); give it back first.
        subprocess.run(["icacls", str(entry), "/reset", "/T", "/C", "/Q"], capture_output=True)
        if entry.is_dir() and not entry.is_symlink() and not entry.is_junction():
            shutil.rmtree(entry)
        else:
            entry.unlink() if not entry.is_dir() else entry.rmdir()
    # A deleted file's space comes back only once every handle on it is closed, and
    # Defender may still be scanning a big new file: wait until the volume is as empty
    # as when it was made, or the test would find it still full.
    baseline = Path(f"{mount}.baseline")
    if baseline.exists():
        empty = int(baseline.read_text())
        deadline = time.time() + 120
        while shutil.disk_usage(mount).used > empty + MB and time.time() < deadline:
            time.sleep(0.25)
        used = shutil.disk_usage(mount).used
        if used > empty + MB:
            raise Unavailable(f"{mount} still has {(used - empty) // MB} MB in use after "
                              "emptying it")


def win_volumes(sizes_mb):
    """Mounts on the named volumes, each emptied, attaching them all if any isn't."""
    unknown = set(sizes_mb.items()) - set(SIZES_MB.items())
    if unknown:
        raise Unavailable(f"add {dict(unknown)} to SIZES_MB, and reinstall the task if any")
    if not all(_win_mounted(_win_files(n, s)[1]) for n, s in SIZES_MB.items()):
        _win_run("attach")
        for name, size in SIZES_MB.items():
            mount = _win_files(name, size)[1]
            if not _win_mounted(mount):
                raise Unavailable(f"the {name} volume isn't mounted at {mount}; see "
                                  f"{_win_dir() / 'attach.log'}")
            Path(f"{mount}.baseline").write_text(str(shutil.disk_usage(mount).used))
    paths = {}
    for name, size in sizes_mb.items():
        mount = _win_files(name, size)[1]
        _win_empty(mount)
        paths[name] = mount
    return paths


# What runs as administrator. Either the scheduled tasks run it, from a folder only
# administrators can change (no prompt; see --install), or, without them, a UAC prompt.
# It takes no input: it can only make, or remove, the volumes in SIZES_MB.

TASK_DIR = Path(os.environ.get("ProgramData", r"C:\ProgramData")) / "infinidream-test-volumes"
TASK_NAME = "infinidream test volumes"  # + " attach" / " detach"


def _win_task_installed(what):
    return subprocess.run(["schtasks", "/query", "/tn", f"{TASK_NAME} {what}"],
                          capture_output=True).returncode == 0


def _win_dir():
    return TASK_DIR if _win_task_installed("attach") else WIN_ROOT


def _win_scripts(what, folder):
    """{file name: text} for `what` (attach or detach), to run from `folder`; the .cmd
    runs the rest and writes <what>.exit."""
    log = folder / f"{what}.log"
    detach, batch = [], [f'@type nul > "{log}"']
    for name, size in SIZES_MB.items():
        vhdx, mount = _win_files(name, size)
        detach += [f'select vdisk file="{vhdx}" noerr', "detach vdisk noerr"]
    files = {f"{what}-detach.txt": detach}
    batch += [f'@mountvol "{_win_files(n, s)[1]}\\" /D >nul 2>&1' for n, s in SIZES_MB.items()]
    batch.append(f'@diskpart /s "{folder / f"{what}-detach.txt"}" >> "{log}" 2>&1')
    if what == "attach":
        attach = []
        for name, size in SIZES_MB.items():
            vhdx, mount = _win_files(name, size)
            batch += [f'@del /f "{vhdx}" >nul 2>&1', f'@rmdir "{mount}" >nul 2>&1',
                      f'@mkdir "{mount}"']
            attach += [f'create vdisk file="{vhdx}" maximum={size} type=expandable',
                       f'select vdisk file="{vhdx}"', "attach vdisk",
                       "create partition primary",
                       f'format fs=ntfs quick label="idream-{name}"',
                       f'assign mount="{mount}"']
        files["attach.txt"] = attach
        batch.append(f'@diskpart /s "{folder / "attach.txt"}" >> "{log}" 2>&1')
    else:
        batch += [f'@del /f "{_win_files(n, s)[0]}" >nul 2>&1' for n, s in SIZES_MB.items()]
    # Redirect first: in "echo exit=0> file" the "0>" would redirect handle 0.
    batch.append(f'@>"{folder / f"{what}.exit"}" echo exit=%errorlevel%')
    files[f"{what}.cmd"] = batch
    return {name: "".join(f"{line}\r\n" for line in lines) for name, lines in files.items()}


def _win_run(what):
    """Attaches or detaches every test volume, by the task if installed, else with a
    UAC prompt."""
    WIN_ROOT.mkdir(parents=True, exist_ok=True)
    started = time.time()
    if _win_task_installed(what):
        exit_file = TASK_DIR / f"{what}.exit"
        before = exit_file.stat().st_mtime if exit_file.exists() else 0
        print(f"Running the task to {what} the test volumes", flush=True)
        run = subprocess.run(["schtasks", "/run", "/tn", f"{TASK_NAME} {what}"],
                             capture_output=True, text=True)
        if run.returncode:
            raise Unavailable(f"schtasks /run failed: {run.stderr.strip()}")
        while not (exit_file.exists() and exit_file.stat().st_mtime > before):
            if time.time() > started + 180:
                raise Unavailable(f"the {what} task didn't finish; see {TASK_DIR}")
            time.sleep(0.5)
        time.sleep(0.2)  # let the echo finish writing
    else:
        for name, text in _win_scripts(what, WIN_ROOT).items():
            (WIN_ROOT / name).write_text(text)
        exit_file = WIN_ROOT / f"{what}.exit"
        exit_file.unlink(missing_ok=True)
        _win_prompt(WIN_ROOT / f"{what}.cmd",
                    f"{what} the test volumes (python small_volume.py --install ends these)")
        if not exit_file.exists():
            raise Unavailable("it didn't run (UAC declined?)")
    if exit_file.read_text().strip() != "exit=0":
        raise Unavailable(f"diskpart failed; see {exit_file.with_suffix('.log')}")
    print(f"Test volumes {what}ed in {time.time() - started:.0f} s", flush=True)


def _win_prompt(batch, why):
    print(f"Asking for administrator rights to {why} (UAC prompt)", flush=True)
    subprocess.run(["powershell", "-NoProfile", "-Command",
                    f"Start-Process -FilePath cmd.exe -ArgumentList '/c','\"{batch}\"' "
                    "-Verb RunAs -WindowStyle Hidden -Wait"], capture_output=True, text=True)


def win_install():
    """Puts the attach and detach scripts in TASK_DIR, which only administrators can
    change, and registers a task for each that runs it as administrator on demand, so
    the tests never prompt again. One UAC prompt."""
    WIN_ROOT.mkdir(parents=True, exist_ok=True)
    staging = WIN_ROOT / "install"
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir()
    for what in ("attach", "detach"):
        for name, text in _win_scripts(what, TASK_DIR).items():
            (staging / name).write_text(text)
    done = WIN_ROOT / "install.exit"
    done.unlink(missing_ok=True)
    lines = [f'@rmdir /s /q "{TASK_DIR}" >nul 2>&1', f'@mkdir "{TASK_DIR}"',
             # Administrators and SYSTEM only may change it; users may read the logs.
             f'@icacls "{TASK_DIR}" /inheritance:r /grant:r *S-1-5-18:(OI)(CI)F '
             f'*S-1-5-32-544:(OI)(CI)F *S-1-5-32-545:(OI)(CI)RX >nul',
             f'@copy /y "{staging}\\*" "{TASK_DIR}\\" >nul']
    for what in ("attach", "detach"):
        lines.append(f'@schtasks /create /f /tn "{TASK_NAME} {what}" /rl highest '
                     f'/sc once /st 00:00 /sd 01/01/2000 /it '
                     f'/tr "cmd.exe /c \\"{TASK_DIR / f"{what}.cmd"}\\"" >nul')
    lines.append(f'@>"{done}" echo exit=%errorlevel%')
    batch = WIN_ROOT / "install.cmd"
    batch.write_text("".join(f"{line}\r\n" for line in lines))
    _win_prompt(batch, "register the test-volume tasks (the last prompt)")
    shutil.rmtree(staging, ignore_errors=True)
    if not (done.exists() and done.read_text().strip() == "exit=0"
            and _win_task_installed("attach") and _win_task_installed("detach")):
        raise Unavailable("installing the tasks failed (UAC declined?)")
    print(f"Installed the tasks \"{TASK_NAME} attach/detach\"; scripts in {TASK_DIR}")


def win_uninstall():
    WIN_ROOT.mkdir(parents=True, exist_ok=True)
    batch = WIN_ROOT / "uninstall.cmd"
    batch.write_text("".join(f'@schtasks /delete /f /tn "{TASK_NAME} {w}" >nul 2>&1\r\n'
                             for w in ("attach", "detach")) +
                     f'@rmdir /s /q "{TASK_DIR}" >nul 2>&1\r\n')
    _win_prompt(batch, "remove the test-volume tasks")
    print("Removed the tasks" if not _win_task_installed("attach") else "Couldn't remove the tasks")


def win_detach_all():
    _win_run("detach")
    for name, size in SIZES_MB.items():
        Path(f"{_win_files(name, size)[1]}.baseline").unlink(missing_ok=True)
    print(f"Detached the test volumes (their folder is {WIN_ROOT})")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--install", action="store_true",
                       help="register tasks so the tests never ask for administrator rights")
    group.add_argument("--uninstall", action="store_true", help="remove those tasks")
    group.add_argument("--attach", action="store_true", help="attach the test volumes now")
    group.add_argument("--detach", action="store_true", help="detach the test volumes")
    args = parser.parse_args()
    if sys.platform != "win32":
        sys.exit("Windows only: elsewhere the volumes last only as long as a test")
    try:
        if args.install:
            win_install()
        elif args.uninstall:
            win_uninstall()
        elif args.detach:
            win_detach_all()
        else:
            for name, path in win_volumes(SIZES_MB).items():
                print(f"{name}: {path}")
    except Unavailable as error:
        sys.exit(str(error))
