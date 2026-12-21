#!/usr/bin/python3 -I
"""Create a pane-local writable Debian environment in a rootless user namespace."""
import os
import shutil
import signal
import stat
import subprocess
import sys
import tempfile


def write_file(path, content, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(content)
    os.chmod(path, mode)


def directory_layer(source, upper):
    """Copy directory metadata, leaving regular file data in the read-only lower."""
    os.makedirs(upper, mode=0o700)
    for current, directories, _ in os.walk(source, followlinks=False):
        relative = os.path.relpath(current, source)
        target = os.path.join(upper, relative)
        os.makedirs(target, exist_ok=True)
        os.chmod(target, stat.S_IMODE(os.stat(current).st_mode) | 0o700)
        directories[:] = [name for name in directories
                          if not os.path.islink(os.path.join(current, name))]
        for name in directories:
            os.makedirs(os.path.join(target, name), mode=0o700, exist_ok=True)


def prepare_layers(storage):
    roots = ("/usr", "/etc", "/var", "/opt", "/srv",
             "/bin", "/sbin", "/lib", "/lib64")
    mounts = []
    for root in roots:
        if not os.path.isdir(root) or os.path.islink(root):
            continue
        upper = os.path.join(storage, root.lstrip("/"))
        work = upper + "-work"
        directory_layer(root, upper)
        os.mkdir(work, 0o700)
        mounts.extend(["--overlay-src", root, "--overlay", upper, work, root])

    # dpkg opens its existing metadata for writing. Copy it rather than retaining
    # lower-layer files owned by the host's unmapped root.
    database = os.path.join(storage, "var/lib/dpkg")
    shutil.copytree("/var/lib/dpkg", database, dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns("lock", "lock-frontend", "Lock"),
                    copy_function=shutil.copyfile, symlinks=True)
    for name in ("etc/passwd", "etc/group", "var/lib/apt/extended_states"):
        if os.path.isfile("/" + name):
            shutil.copyfile("/" + name, os.path.join(storage, name))
    # APT chowns its terminal log to root:adm. Only GID 0 is mapped in this
    # user namespace, so alias adm to that namespace-local group in the RAM copy.
    group_file = os.path.join(storage, "etc/group")
    with open(group_file, encoding="utf-8") as handle:
        group_lines = handle.read().splitlines()
    found_adm = False
    for index, line in enumerate(group_lines):
        fields = line.split(":")
        if len(fields) >= 4 and fields[0] == "adm":
            fields[2] = "0"
            group_lines[index] = ":".join(fields)
            found_adm = True
    if not found_adm:
        group_lines.append("adm:x:0:")
    write_file(group_file, "\n".join(group_lines) + "\n")
    # Resolver files commonly point into /run, which is private in the pane.
    shutil.copyfile("/etc/resolv.conf", os.path.join(storage, "etc/resolv.conf"))
    for name in ("var/lib/dpkg/lock", "var/lib/dpkg/lock-frontend",
                 "var/lib/dpkg/triggers/Lock", "var/log/dpkg.log",
                 "var/log/apt/history.log", "var/log/apt/term.log",
                 "var/lib/apt/lists/lock", "var/cache/apt/archives/lock",
                 "var/cache/debconf/passwords.dat"):
        path = os.path.join(storage, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w"):
            pass
    # Don't copy user-provided debconf answers or package credentials from disk.
    for name in ("var/cache/debconf/config.dat", "var/cache/debconf/templates.dat"):
        write_file(os.path.join(storage, name), "")
    # Host _apt owns these directories with mode 0700. Do not merge their
    # inaccessible lower contents into the writable root-owned RAM directories.
    for name in ("var/lib/apt/lists/partial", "var/cache/apt/archives/partial"):
        path = os.path.join(storage, name)
        os.makedirs(path, mode=0o700, exist_ok=True)
        os.setxattr(path, "user.overlay.opaque", b"y")
    write_file(os.path.join(storage, "etc/apt/apt.conf.d/zz-terminal9-ram"),
               'APT::Sandbox::User "root";\n'
               '#clear APT::Update::Pre-Invoke;\n'
               '#clear APT::Update::Post-Invoke;\n'
               '#clear APT::Update::Post-Invoke-Success;\n'
               '#clear DPkg::Pre-Invoke;\n'
               '#clear DPkg::Post-Invoke;\n'
               '#clear DPkg::Pre-Install-Pkgs;\n')
    write_file(os.path.join(storage, "usr/sbin/policy-rc.d"),
               "#!/bin/sh\nexit 101\n", 0o755)
    # Every shell command already has UID 0 in this namespace. This compatibility
    # wrapper never invokes a setuid helper and refuses other user identities.
    write_file(os.path.join(storage, "sudo"), """#!/bin/sh
set -eu
[ "$(id -u)" = 0 ] && [ "${TERMINAL9_RAM_ROOT:-}" = 1 ] || exit 126
while [ "$#" -gt 0 ]; do
    case "$1" in
        --) shift; break ;;
        -n|-E|-H) shift ;;
        -u) [ "$#" -ge 2 ] && [ "$2" = root ] || {
            echo 'RAM sudo only supports namespace root.' >&2; exit 2;
        }; shift 2 ;;
        -k|-K|-v) exit 0 ;;
        -*) echo 'Usage: sudo [--] command [arguments...] (RAM namespace only)' >&2; exit 2 ;;
        *) break ;;
    esac
done
[ "$#" -gt 0 ] || exit 2
exec "$@"
""", 0o755)
    return mounts


def root_command(storage, home, shell):
    mounts = prepare_layers(storage)
    bind_fds = []
    command = [
        "/usr/bin/bwrap", "--unshare-user", "--uid", "0", "--gid", "0",
        "--unshare-pid", "--unshare-ipc", "--unshare-uts", "--die-with-parent",
        "--ro-bind", "/", "/", *mounts,
        "--tmpfs", "/tmp", "--tmpfs", "/run", "--tmpfs", "/root",
        "--dev", "/dev", "--proc", "/proc", "--bind", home, home,
        "--dir", "/run/terminal9-ram/bin",
        "--ro-bind", os.path.join(storage, "sudo"), "/run/terminal9-ram/bin/sudo",
    ]

    def bind_readonly(path, destination=None, directory=False):
        flags = getattr(os, "O_PATH", os.O_RDONLY) | os.O_CLOEXEC
        if directory:
            flags |= os.O_DIRECTORY
        flags |= getattr(os, "O_NOFOLLOW", 0)
        fd = os.open(path, flags)
        bind_fds.append(fd)
        command.extend(["--ro-bind-fd", str(fd), destination or path])

    custom_paths = os.path.join(home, ".terminal9-host-paths")
    if os.path.isdir(custom_paths):
        for name in sorted(os.listdir(custom_paths)):
            target = os.path.join(custom_paths, name)
            if os.path.isdir(target) and not os.path.islink(target):
                bind_readonly(target, directory=True)
    # Preserve the existing GUI endpoints, but never expose the system service
    # manager socket. PID isolation also confines direct service-start scripts.
    runtime = os.environ.get("XDG_RUNTIME_DIR")
    if runtime and runtime.startswith("/run/user/") and os.path.isdir(runtime):
        bind_readonly(runtime, directory=True)
    if os.path.isdir("/tmp/.X11-unix"):
        bind_readonly("/tmp/.X11-unix", directory=True)
    mode_path = os.environ.get("TERMINAL9_MODE_SOCK", "")
    if (mode_path.startswith("/run/terminal9-network/mode-cg-") and
            os.path.exists(mode_path) and stat.S_ISSOCK(os.stat(mode_path).st_mode)):
        command.extend(["--dir", "/run/terminal9-network"])
        bind_readonly(mode_path)
    command += [
        "--setenv", "TERMINAL9_RAM_ROOT", "1",
        "--setenv", "PATH", "/run/terminal9-ram/bin:" + os.environ.get(
            "PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"),
        "--setenv", "SYSTEMD_OFFLINE", "1",
        "--unsetenv", "DBUS_SYSTEM_BUS_ADDRESS",
        "--chdir", home, "--", *shell,
    ]
    return command, bind_fds


def main():
    home = os.environ.get("HOME", "")
    if (os.environ.get("TERMINAL9_RAM_SESSION") != "1" or
            not os.path.isabs(home) or
            not os.statvfs("/").f_flag & os.ST_RDONLY):
        print("Terminal9: RAM root requires the read-only RAM session.", file=sys.stderr)
        return 1
    fs_type = subprocess.check_output(
        ["/usr/bin/stat", "-f", "-c", "%T", home], text=True).strip()
    if fs_type != "tmpfs":
        print("Terminal9: RAM home must be tmpfs.", file=sys.stderr)
        return 1
    if len(sys.argv) < 2 or not os.path.isabs(sys.argv[1]):
        print("Terminal9: RAM root requires an absolute shell path.", file=sys.stderr)
        return 1
    base = os.path.join(home, ".cache")
    os.makedirs(base, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="terminal9-root-", dir=base) as storage:
        print("Terminal9: preparing RAM-only package filesystem...", file=sys.stderr)
        command, bind_fds = root_command(storage, home, sys.argv[1:])
        try:
            child = subprocess.Popen(command, pass_fds=tuple(bind_fds))
        finally:
            for fd in bind_fds:
                os.close(fd)

        def stop(signum, frame):
            child.terminate()

        signal.signal(signal.SIGHUP, stop)
        signal.signal(signal.SIGTERM, stop)
        signal.signal(signal.SIGINT, lambda signum, frame: None)
        try:
            return child.wait()
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, shutil.Error, subprocess.SubprocessError) as exc:
        sys.exit(f"Terminal9: RAM package filesystem could not start: {exc}")
