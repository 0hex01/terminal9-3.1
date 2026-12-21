#!/usr/bin/python3
"""Exercise the RAM-session supervisor with a tiny fake Terminal9 executable."""
import os
import hashlib
import runpy
import shutil
import socket
import subprocess
import tempfile
import threading
import time


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HELPER = os.path.join(ROOT, "network", "ram-session.py")


def test_path_bindings(tmp):
    prepare_ram_path = runpy.run_path(HELPER)["prepare_ram_path"]
    host_home = os.path.join(tmp, "host-home")
    ram_home = os.path.join(tmp, "ram-home")
    bin_dir = os.path.join(host_home, "bin")
    cargo_dir = os.path.join(host_home, ".cargo", "bin")
    empty_dir = os.path.join(host_home, "empty")
    os.makedirs(bin_dir, mode=0o755)
    os.makedirs(cargo_dir, mode=0o755)
    os.makedirs(empty_dir, mode=0o755)
    os.makedirs(os.path.join(ram_home, ".local", "bin"))
    os.symlink("/etc", os.path.join(host_home, "exposed-etc"))
    for directory, name, output in (
        (bin_dir, "ram-path-one", "one"),
        (cargo_dir, "ram-path-two", "two"),
    ):
        path = os.path.join(directory, name)
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(f"#!/bin/sh\nprintf '%s' {output!r}\n")
        os.chmod(path, 0o700)

    path_value, bindings = prepare_ram_path(
        f"bin:/usr/bin:{cargo_dir}:/usr/local/bin:bin:{empty_dir}:"
        f"{host_home}/exposed-etc:/usr/bin",
        host_home, ram_home, cwd=host_home,
    )
    try:
        assert len(bindings) == 2
        path_entries = path_value.split(":")
        expected_entries = [
            os.path.join(host_home, ".local", "bin"),
            bindings[0][1],
            "/usr/bin",
            bindings[1][1],
            "/usr/local/bin",
            "/usr/local/sbin",
            "/usr/sbin",
        ]
        assert path_entries == expected_entries, path_entries
        assert bindings[0][1].endswith("/000")
        assert bindings[1][1].endswith("/002")
        command = [
            "/usr/bin/bwrap", "--ro-bind", "/", "/", "--dev", "/dev",
            "--proc", "/proc", "--bind", ram_home, host_home,
        ]
        for source_fd, target in bindings:
            command.extend(["--ro-bind-fd", str(source_fd), target])
        command.extend([
            "--setenv", "PATH", path_value,
            "--setenv", "TEST_BIND", bindings[0][1],
            "--", "/bin/sh", "-c",
            'test "$(ram-path-one)" = one && test "$(ram-path-two)" = two && '
            '! touch "$TEST_BIND/host-write" 2>/dev/null',
        ])
        subprocess.run(command, check=True, timeout=20,
                       pass_fds=tuple(source_fd for source_fd, _ in bindings))
        assert not os.path.exists(os.path.join(bin_dir, "host-write"))
    finally:
        for source_fd, _ in bindings:
            os.close(source_fd)


def test_ram_package_install():
    root_helper = os.path.join(ROOT, "network", "ram-root.py")
    with open("/var/lib/dpkg/status", "rb") as handle:
        host_status = hashlib.sha256(handle.read()).digest()
    with tempfile.TemporaryDirectory(prefix="terminal9-ram-package-", dir="/dev/shm") as tmp, \
            tempfile.TemporaryDirectory(prefix=".ram-host-test-", dir=ROOT) as host_tmp:
        home = os.path.join(tmp, "home")
        package_root = os.path.join(tmp, "package")
        os.makedirs(home, mode=0o700)
        os.makedirs(os.path.join(package_root, "DEBIAN"))
        os.makedirs(os.path.join(package_root, "usr", "bin"))
        package_name = "terminal9-ram-test-" + os.path.basename(tmp).split("-")[-1].replace("_", "a")
        executable_name = package_name
        with open(os.path.join(package_root, "DEBIAN", "control"), "w",
                  encoding="utf-8") as handle:
            handle.write(
                f"Package: {package_name}\n"
                "Version: 1.0\nSection: misc\nPriority: optional\nArchitecture: all\n"
                "Maintainer: Terminal9 tests <tests@example.invalid>\n"
                "Description: disposable RAM package test\n"
            )
        executable = os.path.join(package_root, "usr", "bin", executable_name)
        with open(executable, "w", encoding="utf-8") as handle:
            handle.write("#!/bin/sh\nprintf 'ram-package-ok\\n'\n")
        os.chmod(executable, 0o755)
        postinst = os.path.join(package_root, "DEBIAN", "postinst")
        with open(postinst, "w", encoding="utf-8") as handle:
            handle.write(f"#!/bin/sh\nset -e\nprintf installed > /etc/{package_name}\n")
        os.chmod(postinst, 0o755)
        repo = os.path.join(home, "repository")
        os.makedirs(repo)
        package_path = os.path.join(repo, "test.deb")
        subprocess.run(["dpkg-deb", "--root-owner-group", "--build", package_root, package_path],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(package_path, "rb") as handle:
            payload = handle.read()
        with open(os.path.join(repo, "Packages"), "w") as handle:
            handle.write(
                f"Package: {package_name}\nVersion: 1.0\nArchitecture: all\n"
                "Description: disposable RAM package test\n"
                f"Filename: ./test.deb\nSize: {len(payload)}\n"
                f"SHA256: {hashlib.sha256(payload).hexdigest()}\n\n"
            )
        sentinel = os.path.join(host_tmp, "host-sentinel")
        with open(sentinel, "w") as handle:
            handle.write("host unchanged")
        custom_dir = os.path.join(home, ".terminal9-host-paths", "000")
        os.makedirs(custom_dir)
        with open(os.path.join(custom_dir, "sentinel"), "w") as handle:
            handle.write("custom path unchanged")
        custom_command = os.path.join(custom_dir, "ram-path-probe")
        with open(custom_command, "w") as handle:
            handle.write("#!/bin/sh\nprintf custom-path-ok\n")
        os.chmod(custom_command, 0o755)
        mode_root = os.path.join(home, "mode-sockets")
        os.makedirs(mode_root)
        mode_host_path = os.path.join(mode_root, "mode-cg-test")
        mode_server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        mode_server.bind(mode_host_path)
        mode_server.listen(1)
        mode_server.settimeout(15)
        mode_result = []

        def serve_mode_probe():
            try:
                client, _ = mode_server.accept()
                with client:
                    mode_result.append(client.recv(16))
                    client.sendall(b"ok")
            except OSError as exc:
                mode_result.append(exc)

        mode_thread = threading.Thread(target=serve_mode_probe, daemon=True)
        mode_thread.start()
        env = os.environ.copy()
        env.update({
            "HOME": home,
            "PATH": custom_dir + ":/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
            "TERMINAL9_RAM_SESSION": "1",
            "TERMINAL9_MODE_SOCK": "/run/terminal9-network/mode-cg-test",
        })
        command = [
            "bwrap", "--unshare-net", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc",
            "--bind", home, home, "--ro-bind", custom_dir, custom_dir,
            "--tmpfs", "/run", "--dir", "/run/terminal9-network",
            "--bind", mode_root, "/run/terminal9-network",
            "--", "/usr/bin/python3", "-I", root_helper,
            "/bin/sh", "-exc",
            'test "$(id -u)" = 0; '
            f'test "$(cat "{sentinel}")" = "host unchanged"; '
            f'! sh -c \'echo changed > "{sentinel}"\' 2>/dev/null; '
            'test "$(cat "$HOME/.terminal9-host-paths/000/sentinel")" = "custom path unchanged"; '
            'test "$(ram-path-probe)" = custom-path-ok; '
            'python3 -c \'import os,socket; s=socket.socket(socket.AF_UNIX); '
            's.connect(os.environ["TERMINAL9_MODE_SOCK"]); s.sendall(b"probe"); '
            'assert s.recv(2) == b"ok"\'; '
            '! sh -c \'echo changed > "$HOME/.terminal9-host-paths/000/sentinel"\' 2>/dev/null; '
            'printf "deb [trusted=yes] file:%s/repository ./\\n" "$HOME" > /tmp/ram-sources.list; '
            'apt_test() { sudo apt -o Dir::Etc::sourcelist=/tmp/ram-sources.list '
            '-o Dir::Etc::sourceparts=- "$@"; }; '
            'apt_test update >"$HOME/apt.log" 2>&1; '
            f'apt_test install -y {package_name} >>"$HOME/apt.log" 2>&1; '
            f'test "$({executable_name})" = ram-package-ok; '
            f'test "$(cat /etc/{package_name})" = installed; '
            f"test \"$(dpkg-query -W -f='${{Status}}' {package_name})\" = 'install ok installed'; "
            'test ! -S /run/systemd/private; test ! -S /run/dbus/system_bus_socket; '
            'policy_status=0; policy-rc.d || policy_status=$?; test "$policy_status" = 101; '
            f'apt_test remove -y {package_name} >>"$HOME/apt.log" 2>&1; '
            '! grep -q "chown to root:adm" "$HOME/apt.log"; '
            f'test ! -e /usr/bin/{executable_name}',
        ]
        result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=120)
        mode_thread.join(timeout=16)
        mode_server.close()
        if result.returncode:
            log = os.path.join(home, "apt.log")
            detail = open(log).read()[-4000:] if os.path.isfile(log) else ""
            raise AssertionError(result.stderr + detail)
        assert mode_result == [b"probe"], mode_result
        if os.path.exists(os.path.join("/usr/bin", executable_name)):
            raise AssertionError("RAM package leaked into the host filesystem")
        assert not os.path.exists("/etc/" + package_name)
        with open(sentinel) as handle:
            assert handle.read() == "host unchanged"
        with open(os.path.join(custom_dir, "sentinel")) as handle:
            assert handle.read() == "custom path unchanged"
        assert not list(os.scandir(os.path.join(home, ".cache"))), "RAM layers were not deleted"
    with open("/var/lib/dpkg/status", "rb") as handle:
        assert hashlib.sha256(handle.read()).digest() == host_status, "host dpkg status changed"


def main():
    if not shutil.which("bwrap") or not os.path.exists("/dev/shm"):
        print("SKIP: bubblewrap or /dev/shm unavailable")
        return 0

    with tempfile.TemporaryDirectory(prefix="terminal9-ram-test-") as tmp:
        test_path_bindings(tmp)
        test_ram_package_install()
        source = os.path.join(tmp, "fake-terminal9.c")
        binary = os.path.join(tmp, "fake-terminal9")
        regular_marker = os.path.join(tmp, "regular-reopened")
        source_root = os.path.join(tmp, "source-root")
        os.makedirs(os.path.join(source_root, "network"))
        os.makedirs(os.path.join(source_root, "shell"))
        open(os.path.join(source_root, "network", "launch.py"), "w").close()
        open(os.path.join(source_root, "shell", "terminal9.bashrc"), "w").close()
        with open(source, "w", encoding="utf-8") as handle:
            handle.write(r"""
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--owner") == 0) {
        for (;;) pause();
    }
    if (argc > 1 && strcmp(argv[1], "--ram-instance") == 0) {
        const char *home = getenv("HOME");
        const char *ready = getenv("TERMINAL9_RAM_READY_FILE");
        const char *user = getenv("USER");
        const char *logname = getenv("LOGNAME");
        const char *histfile = getenv("HISTFILE");
        struct statvfs root_info, home_info;
        if (!home || !ready || statvfs("/", &root_info) || statvfs(home, &home_info))
            return 10;
        if (!(root_info.f_flag & ST_RDONLY) || (home_info.f_flag & ST_RDONLY))
            return 11;
        if (!user || !*user || !logname || !*logname ||
            !histfile || strcmp(histfile, "/dev/null"))
            return 14;
        int fd = open(ready, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return 12;
        write(fd, "ready\n", 6);
        close(fd);
        usleep(300000);
        return 0;
    }
    const char *marker = getenv("T9_REGULAR_MARKER");
    if (marker) {
        int fd = open(marker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return 13;
        write(fd, "regular\n", 8);
        close(fd);
    }
    return 0;
}
""")
        subprocess.run(["cc", "-O2", source, "-o", binary], check=True)
        owner = subprocess.Popen([binary, "--owner"], stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        env = os.environ.copy()
        env.pop("TERMINAL9_RAM_SESSION", None)
        env.update({
            "TERM9_OWNER": str(owner.pid),
            "TERMINAL9_BIN": binary,
            "TERMINAL9_SOURCE_ROOT": source_root,
            "T9_REGULAR_MARKER": regular_marker,
        })
        try:
            result = subprocess.run(["/usr/bin/python3", "-I", HELPER], env=env,
                                    capture_output=True, text=True, timeout=60)
            if result.returncode:
                raise AssertionError(result.stderr or result.stdout or "9ram helper failed")
            if owner.poll() is None:
                raise AssertionError("the original Terminal9 process was not stopped")
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not os.path.exists(regular_marker):
                time.sleep(0.05)
            if not os.path.exists(regular_marker):
                raise AssertionError("regular Terminal9 was not reopened after RAM exit")
        finally:
            if owner.poll() is None:
                owner.terminate()
                owner.wait(timeout=5)

    print("PASS: custom PATH mounts stay read-only; RAM APT update/install/run/remove and maintainer scripts work")
    print("PASS: host files/package database unchanged, RAM layers removed, exit reopens regular Terminal9")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
