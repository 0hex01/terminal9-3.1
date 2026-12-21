#!/usr/bin/python3 -I
"""Restart this Terminal9 window in a disposable, tmpfs-backed environment."""
import grp
import os
import pwd
import select
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time


def fail(message):
    print(f"9ram: {message}", file=sys.stderr)
    return 1


def is_tmpfs(path):
    best = ("", "")
    try:
        with open("/proc/mounts", encoding="utf-8") as mounts:
            for line in mounts:
                fields = line.split()
                mountpoint = fields[1].replace("\\040", " ")
                if path == mountpoint or path.startswith(mountpoint.rstrip("/") + "/"):
                    if len(mountpoint) > len(best[0]):
                        best = (mountpoint, fields[2])
    except OSError:
        return False
    return best[1] == "tmpfs"


def send_status(fd, message):
    try:
        os.write(fd, (message + "\n").encode())
    except OSError:
        pass


def path_is_within(path, directory):
    try:
        return os.path.commonpath((path, directory)) == directory
    except ValueError:
        return False


def prepare_ram_path(original_path, home, ram_home, source_root=None, cwd=None):
    """Keep host PATH entries usable, binding home-relative directories read-only."""
    entries = []
    bindings = []
    seen = set()

    def add(entry, identity=None):
        if not entry:
            return
        identity = identity if identity is not None else os.path.normpath(entry)
        if identity not in seen:
            seen.add(identity)
            entries.append(entry)

    def contains_executable(directory):
        try:
            with os.scandir(directory) as children:
                for child in children:
                    try:
                        if child.is_file(follow_symlinks=True) and os.access(child.path, os.X_OK):
                            return True
                    except OSError:
                        continue
        except OSError:
            return False
        return False

    def private_primary_group(gid):
        if gid != os.getgid():
            return False
        try:
            current_name = pwd.getpwuid(os.getuid()).pw_name
            group = grp.getgrgid(gid)
            primary_users = {entry.pw_uid for entry in pwd.getpwall()
                             if entry.pw_gid == gid}
            return (primary_users <= {os.getuid()} and
                    set(group.gr_mem) <= {current_name})
        except (KeyError, OSError):
            return False

    add(os.path.join(home, ".local", "bin"), ("ram-home", ".local/bin"))
    if source_root:
        add(os.path.join(source_root, "shell"), ("source-root", source_root))

    cwd = os.path.abspath(cwd or os.getcwd())
    home_real = os.path.realpath(home)
    bind_root = os.path.join(ram_home, ".terminal9-host-paths")
    os.makedirs(bind_root, mode=0o700, exist_ok=True)
    flags = (getattr(os, "O_PATH", os.O_RDONLY) | os.O_DIRECTORY |
             os.O_CLOEXEC | getattr(os, "O_NOFOLLOW", 0))
    try:
        for index, entry in enumerate((original_path or "").split(":")):
            candidate = os.path.abspath(entry if os.path.isabs(entry)
                                        else os.path.join(cwd, entry or "."))
            if not os.path.isdir(candidate):
                continue

            resolved = os.path.realpath(candidate)
            home_relative = (path_is_within(candidate, home) or
                             path_is_within(resolved, home_real))
            if home_relative:
                # Don't let a home-relative symlink expose data outside the
                # home, or bind the entire home just because it appears in PATH.
                if not path_is_within(resolved, home_real) or resolved == home_real:
                    continue
                try:
                    info = os.stat(resolved)
                except OSError:
                    continue
                group_writable = bool(info.st_mode & 0o020)
                unsafe_writable = bool(info.st_mode & 0o002) or (
                    group_writable and not private_primary_group(info.st_gid)
                )
                if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or
                        unsafe_writable or not contains_executable(resolved)):
                    continue
                identity = ("home", resolved)
                if identity in seen:
                    continue
                try:
                    source_fd = os.open(resolved, flags)
                except OSError:
                    continue
                name = f"{index:03d}"
                target = os.path.join(home, ".terminal9-host-paths", name)
                os.makedirs(os.path.join(bind_root, name), mode=0o700, exist_ok=True)
                bindings.append((source_fd, target))
                add(target, identity)
            else:
                add(candidate, ("host", resolved))
    except Exception:
        for source_fd, _ in bindings:
            os.close(source_fd)
        raise

    for fallback in ("/usr/local/sbin", "/usr/local/bin", "/usr/sbin",
                     "/usr/bin", "/sbin", "/bin"):
        if os.path.isdir(fallback):
            add(fallback, ("host", os.path.realpath(fallback)))
    return ":".join(entries), bindings


def run_supervisor(status_fd, ram_home, terminal_bin, owner, source_root, original_env):
    user = pwd.getpwuid(os.getuid())
    home = user.pw_dir
    ready_file = os.path.join(ram_home, ".terminal9-ram-ready")
    log_path = os.path.join(ram_home, ".terminal9-ram-launch.log")
    command = [
        "/usr/bin/bwrap", "--die-with-parent", "--ro-bind", "/", "/",
        "--dev", "/dev", "--proc", "/proc",
    ]
    command.extend(["--bind", ram_home, home])
    ram_path, path_bindings = prepare_ram_path(
        original_env.get("PATH", ""), home, ram_home, source_root=source_root,
    )
    for source_fd, target in path_bindings:
        command.extend(["--ro-bind-fd", str(source_fd), target])

    if original_env.get("XAUTHORITY"):
        xauthority = os.path.expanduser(original_env["XAUTHORITY"])
    else:
        xauthority = os.path.join(pwd.getpwuid(os.getuid()).pw_dir, ".Xauthority")
    if xauthority and os.path.isfile(xauthority):
        target = os.path.join(ram_home, ".Xauthority")
        shutil.copyfile(xauthority, target)
        os.chmod(target, 0o600)

    env_values = {
        "HOME": home,
        "USER": user.pw_name or str(os.getuid()),
        "LOGNAME": user.pw_name or str(os.getuid()),
        "PWD": home,
        "PATH": ram_path,
        "SHELL": original_env.get("SHELL", "/bin/bash"),
        "TERM": original_env.get("TERM", "xterm-256color"),
        "HISTFILE": "/dev/null",
        "TMPDIR": f"{home}/.cache/tmp",
        "XDG_CONFIG_HOME": f"{home}/.config",
        "XDG_CACHE_HOME": f"{home}/.cache",
        "XDG_DATA_HOME": f"{home}/.local/share",
        "XDG_STATE_HOME": f"{home}/.local/state",
        "TERMINAL9_RAM_SESSION": "1",
        "TERMINAL9_RAM_READY_FILE": f"{home}/.terminal9-ram-ready",
        "TERMINAL9_BIN": f"{home}/.local/bin/terminal9",
        "TERMINAL9_RESOURCE_ROOT": "/usr/share/terminal9",
        "TERMINAL9_LAUNCHER": "/usr/libexec/terminal9-network/launch",
        "TERMINAL9_RAM_LAUNCHER": "/usr/libexec/terminal9-network/ram-session",
    }
    if source_root:
        env_values.update({
            "TERMINAL9_SOURCE_ROOT": source_root,
            "TERMINAL9_RESOURCE_ROOT": f"{source_root}/shell",
            "TERMINAL9_LAUNCHER": f"{source_root}/network/launch.py",
            "TERMINAL9_RAM_LAUNCHER": f"{source_root}/network/ram-session.py",
        })
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS",
                "XDG_RUNTIME_DIR", "LANG", "LANGUAGE", "LC_ALL", "LC_CTYPE",
                "GDK_BACKEND", "GTK_THEME", "GDK_SCALE", "GDK_DPI_SCALE",
                "PULSE_SERVER"):
        if original_env.get(key):
            env_values[key] = original_env[key]
    if os.path.isfile(os.path.join(ram_home, ".Xauthority")):
        env_values["XAUTHORITY"] = f"{home}/.Xauthority"

    command.extend(["--clearenv"])
    for key, value in env_values.items():
        command.extend(["--setenv", key, value])
    command.extend(["--chdir", home, "--", f"{home}/.local/bin/terminal9", "--ram-instance"])

    with open(log_path, "wb") as log:
        try:
            process = subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=log, close_fds=True,
                pass_fds=tuple(fd for fd, _ in path_bindings),
            )
        except OSError as exc:
            send_status(status_fd, f"ERROR could not start bubblewrap: {exc}")
            shutil.rmtree(ram_home, ignore_errors=True)
            return
        finally:
            for source_fd, _ in path_bindings:
                os.close(source_fd)

        deadline = time.monotonic() + 45
        while time.monotonic() < deadline and process.poll() is None:
            if os.path.isfile(ready_file):
                send_status(status_fd, "READY")
                break
            time.sleep(0.1)
        else:
            process.poll()
            try:
                log.flush()
                with open(log_path, "rb") as errlog:
                    detail = errlog.read(2048).decode(errors="replace").strip()
            except OSError:
                detail = ""
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
            send_status(status_fd, "ERROR RAM Terminal9 did not start" +
                        (f": {detail}" if detail else ""))
            shutil.rmtree(ram_home, ignore_errors=True)
            return

        process.wait()

    # The RAM window is gone. Open the regular Terminal9 again before removing
    # its volatile home directory.
    try:
        subprocess.Popen([terminal_bin], env=original_env, stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         close_fds=True, start_new_session=True)
    except OSError:
        pass
    shutil.rmtree(ram_home, ignore_errors=True)


def main():
    if os.environ.get("TERMINAL9_RAM_SESSION") == "1":
        return fail("already in a RAM session; exit to return to regular Terminal9")
    if not is_tmpfs("/dev/shm"):
        return fail("/dev/shm is not tmpfs; refusing to claim a RAM-backed session")

    terminal_bin = os.environ.get("TERMINAL9_BIN", "")
    owner_text = os.environ.get("TERM9_OWNER", "")
    if not terminal_bin or not os.path.isfile(terminal_bin) or not os.access(terminal_bin, os.X_OK):
        return fail("cannot locate the running Terminal9 executable")
    try:
        owner = int(owner_text)
        running_exe = os.readlink(f"/proc/{owner}/exe")
    except (ValueError, OSError):
        return fail("cannot verify the current Terminal9 window")
    if os.path.realpath(running_exe) != os.path.realpath(terminal_bin):
        return fail("the current window identity did not match; leaving it open")

    uid = os.getuid()
    user_home = pwd.getpwuid(uid).pw_dir
    if not os.path.isdir(user_home):
        return fail("the current user's home directory is unavailable")
    try:
        ram_home = tempfile.mkdtemp(prefix=f"terminal9-ram-{uid}-", dir="/dev/shm")
        os.chmod(ram_home, 0o700)
        for relative in (".config", ".cache/tmp", ".local/bin",
                         ".local/share", ".local/state"):
            os.makedirs(os.path.join(ram_home, relative), mode=0o700, exist_ok=True)
        terminal_copy = os.path.join(ram_home, ".local", "bin", "terminal9")
        shutil.copy2(terminal_bin, terminal_copy)
        os.chmod(terminal_copy, 0o700)
    except OSError as exc:
        if "ram_home" in locals():
            shutil.rmtree(ram_home, ignore_errors=True)
        return fail(f"could not prepare the volatile home: {exc}")

    source_root = os.environ.get("TERMINAL9_SOURCE_ROOT")
    if source_root and not os.path.isfile(os.path.join(source_root, "network", "launch.py")):
        source_root = None
    if source_root:
        try:
            resource_copy = os.path.join(ram_home, ".terminal9-resource")
            os.makedirs(resource_copy, mode=0o700)
            shutil.copytree(os.path.join(source_root, "shell"),
                            os.path.join(resource_copy, "shell"), symlinks=True)
            shutil.copytree(os.path.join(source_root, "network"),
                            os.path.join(resource_copy, "network"), symlinks=True)
            source_root = os.path.join(user_home, ".terminal9-resource")
        except OSError as exc:
            shutil.rmtree(ram_home, ignore_errors=True)
            return fail(f"could not stage this build's RAM resources: {exc}")
    original_env = os.environ.copy()
    read_fd, write_fd = os.pipe()
    pid = os.fork()
    if pid == 0:
        os.close(read_fd)
        if os.fork() > 0:
            os._exit(0)
        try:
            os.setsid()
            null = os.open("/dev/null", os.O_RDWR)
            for fd in (0, 1, 2):
                os.dup2(null, fd)
            if null > 2:
                os.close(null)
            run_supervisor(write_fd, ram_home, terminal_bin, owner, source_root, original_env)
        finally:
            os._exit(0)

    os.close(write_fd)
    ready, _, _ = select.select([read_fd], [], [], 50)
    message = os.read(read_fd, 4096).decode(errors="replace").strip() if ready else ""
    os.close(read_fd)
    if not message.startswith("READY"):
        return fail(message.removeprefix("ERROR ").strip() or "RAM Terminal9 startup timed out")
    try:
        os.kill(owner, signal.SIGUSR1)
    except OSError as exc:
        return fail(f"RAM session started, but could not close the old window: {exc}")
    print("RAM Terminal9 started. Type exit to close it and reopen regular Terminal9.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
