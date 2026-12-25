#!/usr/bin/python3 -I
"""VTE child entry point: host-side approval UI, isolated shell as session leader."""
import json
import array
import os
import re
import signal
import socket
import stat
import struct
import subprocess
import sys
import time

LIB = "/usr/libexec/terminal9-network"


def log(message):
    # Routine launch progress goes only to the log file: stderr is the pane's
    # pty, so writing here would print startup noise into the terminal. Errors
    # still reach the user through the exception handler in __main__.
    line = f"{time.strftime('%Y-%m-%d %H:%M:%S')} terminal9-launch[{os.getpid()}]: {message}\n"
    if os.environ.get("TERMINAL9_LAUNCH_DEBUG"):
        try:
            sys.stderr.write(line)
            sys.stderr.flush()
        except Exception:
            pass
    try:
        base = os.environ.get("XDG_STATE_HOME") or os.path.expanduser("~/.local/state")
        path = os.path.join(base, "terminal9", "network.log")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if os.path.exists(path) and os.path.getsize(path) > 1024 * 1024:
            with open(path, "rb") as handle:
                handle.seek(-512 * 1024, os.SEEK_END)
                tail = handle.read()
            with open(path, "wb") as handle:
                handle.write(tail)
        with open(path, "a", encoding="utf-8") as handle:
            handle.write(line)
    except Exception:
        pass


def wait_for_path(path, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path and os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


def monitor(sock, pane):
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk
    # This process shares the pane shell's foreground process group, so tty
    # signals (Ctrl+C, Esc-as-INTR during the sudo prompt, Ctrl+\) would kill
    # it. Its death closes the broker control socket and the broker responds
    # by killing the whole pane cgroup — so ignore catchable signals and let
    # the lease/socket watches below decide when to exit.
    for sig in (signal.SIGINT, signal.SIGQUIT, signal.SIGTERM):
        signal.signal(sig, signal.SIG_IGN)
    pending = []
    active = None
    auth = None
    sock.setblocking(False)

    def deny(token):
        # Closing the dialog is a deny. Use a blocking send with a timeout:
        # the socket is non-blocking for receive(), and a transient full
        # buffer must not kill the monitor (which would teardown the pane).
        # If the send still fails the broker expires the request after 45s
        # and drops the held packets anyway, so the deny still happens.
        try:
            sock.settimeout(2)
            sock.send(token.encode("ascii"))
        except OSError:
            pass
        finally:
            sock.setblocking(False)

    def auth_pending():
        # The history vault pins a flag file per prompting shell (see
        # shell/history.bash) so host approval popups can wait until the
        # password is entered or Esc cancels instead of covering the
        # prompt. Stale flags are dropped once their pid is gone.
        flagdir = os.path.join(
            os.environ.get("XDG_RUNTIME_DIR") or os.environ.get("XDG_STATE_HOME")
                or os.path.join(os.path.expanduser("~"), ".local", "state"),
            "terminal9-authwait")
        try:
            flags = [e.name for e in os.scandir(flagdir) if e.name.isdigit()]
        except OSError:
            return False
        for name in flags:
            pid = int(name)
            try:
                os.kill(pid, 0)
                return True
            except ProcessLookupError:
                try:
                    os.unlink(os.path.join(flagdir, name))
                except OSError:
                    pass
            except PermissionError:
                return True
        return False

    def show():
        nonlocal active
        if active or auth or not pending or auth_pending():
            return
        token, proto, host, port = pending.pop(0)
        active = Gtk.MessageDialog(message_type=Gtk.MessageType.QUESTION,
            buttons=Gtk.ButtonsType.NONE, text=("Enable networking for this sandbox?"
                if proto == "SANDBOX" else "Allow this network destination?"))
        active.set_title("Terminal9 network approval")
        active.format_secondary_text(
            f"{proto}  {host}" + (f"  port {port}" if port is not None else "") +
            f"\n\nApproval requires fresh sudo authentication and lasts only for {pane}.")
        active.add_buttons("Decline", Gtk.ResponseType.CANCEL, "Approve…", Gtk.ResponseType.OK)
        active.set_default_response(Gtk.ResponseType.CANCEL)
        def esc(dialog, event):
            if event.keyval == Gdk.KEY_Escape:
                dialog.response(Gtk.ResponseType.CANCEL)
                return True
            return False
        active.connect("key-press-event", esc)

        def response(dlg, result):
            nonlocal active, auth
            dlg.destroy()
            active = None
            if result != Gtk.ResponseType.OK:
                deny(token)
                show()
                return
            cmd = [f"{LIB}/approve", pane, token]
            env = dict(os.environ, SUDO_ASKPASS=f"{LIB}/askpass")
            try:
                probe = subprocess.run(["/usr/bin/sudo", "-kn", "--", *cmd], env=env,
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    timeout=3)
                if probe.returncode == 0:
                    raise ValueError("sudo does not require a password; refusing approval")
                auth = subprocess.Popen(["/usr/bin/sudo", "-A", "-k", "-p",
                    f"Terminal9: approve {proto} {host}" + (f" port {port}" if port is not None else "")
                    + f" for {pane} (sudo password): ",
                    "--", *cmd], env=env, stdin=subprocess.PIPE, start_new_session=True)
                auth.stdin.write(b"approve\n")
                auth.stdin.close()
            except (OSError, ValueError, subprocess.TimeoutExpired) as e:
                log(f"approval error for {pane}: {e}")
                deny(token)
                show()
                return
            def finished():
                nonlocal auth
                if auth.poll() is None:
                    return True
                if auth.returncode:
                    deny(token)
                auth = None
                show()
                return False
            GLib.timeout_add(100, finished)
        active.connect("response", response)
        active.show_all()

    def receive(_fd, condition):
        if condition & (GLib.IO_HUP | GLib.IO_ERR):
            Gtk.main_quit()
            return False
        data = sock.recv(1024)
        if not data:
            Gtk.main_quit()
            return False
        req = json.loads(data)
        if isinstance(req, dict) and req.get("reset_requests"):
            pending.clear()
            if active:
                active.response(Gtk.ResponseType.CANCEL)
            if auth is not None and auth.poll() is None:
                try:
                    os.killpg(auth.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            return True
        if len(pending) >= 16:
            deny(req[0])
        else:
            pending.append(req)
            show()
        return True

    def pane_closed(fd, condition):
        log(f"monitor pane_closed pane={pane} fd={fd} cond=0x{condition:x}")
        sock.close()
        Gtk.main_quit()
        return False
    GLib.io_add_watch(3, GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, pane_closed)
    GLib.io_add_watch(sock.fileno(), GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, receive)
    # Requests queued behind a pane auth prompt surface on the next tick.
    GLib.timeout_add(400, lambda *_: (show() or True))
    try:
        Gtk.main()
    finally:
        log(f"monitor exiting pane={pane}")
        if auth is not None and auth.poll() is None:
            try:
                os.killpg(auth.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass


def proc_starttime():
    """Field 22 of /proc/self/stat; the broker compares it against the PID it
    sees so a recycled PID cannot be filtered by mistake."""
    try:
        with open("/proc/self/stat", "rb") as handle:
            data = handle.read()
        return int(data.rsplit(b")", 1)[1].split()[19])
    except (OSError, IndexError, ValueError):
        return None


def trusted_systemd_socket_peer(pid):
    """Recognize root's socket-activated broker through a rootless userns.

    In 9ram, bubblewrap maps host root outside the pane's uid namespace, so
    SO_PEERCRED reports the kernel's overflow IDs instead of uid 0. Only
    accept that case for systemd's PID 1 on the read-only RAM root and the
    root-owned Terminal9 socket path.
    """
    if pid != 1 or os.environ.get("TERMINAL9_RAM_SESSION") != "1":
        return False
    try:
        with open("/proc/sys/kernel/overflowuid", encoding="ascii") as handle:
            overflow_uid = int(handle.read())
        with open("/proc/sys/kernel/overflowgid", encoding="ascii") as handle:
            overflow_gid = int(handle.read())
        if not (os.statvfs("/").f_flag & getattr(os, "ST_RDONLY", 1)):
            return False
        with open("/proc/1/comm", encoding="ascii") as handle:
            init_name = handle.read().strip()
        if init_name != "systemd":
            return False
        status = {}
        with open("/proc/1/status", encoding="ascii") as handle:
            for line in handle:
                if line.startswith(("Uid:", "Gid:")):
                    key, values = line.split(":", 1)
                    status[key] = [int(value) for value in values.split()]
        if status.get("Uid") != [overflow_uid] * 4 or status.get("Gid") != [overflow_gid] * 4:
            return False

        run_dir = os.lstat("/run")
        broker_dir = os.lstat("/run/terminal9-network")
        broker_socket = os.lstat("/run/terminal9-network/control")
        if not stat.S_ISDIR(run_dir.st_mode) or not stat.S_ISDIR(broker_dir.st_mode):
            return False
        if not stat.S_ISSOCK(broker_socket.st_mode):
            return False
        if any((entry.st_uid, entry.st_gid) != (overflow_uid, overflow_gid)
               for entry in (run_dir, broker_dir, broker_socket)):
            return False
        if (run_dir.st_mode | broker_dir.st_mode) & 0o022:
            return False
        return True
    except (OSError, ValueError):
        return False


def trusted_broker_peer(pid, uid):
    if uid == 0:
        return True
    if pid != 1:
        return False
    overflow_uid = 65534
    try:
        with open("/proc/sys/kernel/overflowuid", encoding="ascii") as handle:
            overflow_uid = int(handle.read())
    except (OSError, ValueError):
        pass
    return uid == overflow_uid and trusted_systemd_socket_peer(pid)


def exec_ram_shell(args):
    if not args or not args[0].startswith("/"):
        raise RuntimeError("RAM pane requires an absolute shell path")
    directory = os.path.dirname(os.path.realpath(__file__))
    helper = os.path.join(directory, "ram-root.py")
    if not os.path.isfile(helper):
        helper = os.path.join(directory, "ram-root")
    if not os.path.isfile(helper):
        raise RuntimeError("RAM root launcher is missing; reinstall Terminal9")
    os.execv("/usr/bin/python3", ["/usr/bin/python3", "-I", helper, *args])


def cgroup_payload(start, ram_mode=False):
    return (b"R" if ram_mode else b"L") + struct.pack("<Q", start)

def vm_payload(start):
    return b"V" + struct.pack("<Q", start)


def run():
    try:
        os.fstat(3)  # read end of the GUI-owned lease
    except OSError as e:
        raise RuntimeError(f"pane lease fd 3 is missing ({e}); the terminal did not start the network launcher correctly") from e
    flag = sys.argv[1:2]
    sandbox = flag == ["--sandbox"]
    netns = flag == ["--netns"]
    vm_mode = flag in (["--vm"], ["--vm-gui"])
    vm_gui = flag == ["--vm-gui"]
    isolated = sandbox or netns
    ram_mode = os.environ.get("TERMINAL9_RAM_SESSION") == "1" and not (isolated or vm_mode)
    log(f"starting pane launch mode={'sandbox' if sandbox else 'netns' if netns else 'vm' if vm_mode else 'ram' if ram_mode else 'cgroup'} args={sys.argv[1:]!r}")
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    sock.settimeout(10)
    try:
        sock.connect("/run/terminal9-network/control")
    except OSError as e:
        raise RuntimeError(
            "cannot reach the Terminal9 network broker at /run/terminal9-network/control: "
            f"{e}. Install or repair it with 'sudo make install-network' and enable "
            "terminal9-network.socket") from e
    peer_pid, uid, _ = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    if not trusted_broker_peer(peer_pid, uid):
        raise RuntimeError("untrusted network service")
    if uid != 0:
        log("trusted systemd broker peer uses overflow credentials in RAM user namespace")
    if sandbox:
        payload = b"S"
    elif netns:
        payload = b"I"
    elif vm_mode:
        start = proc_starttime()
        if start is None:
            raise RuntimeError("cannot determine the VM process identity for cgroup placement")
        payload = vm_payload(start)
    else:
        start = proc_starttime()
        if start is None:
            raise RuntimeError("cannot determine the pane process identity for cgroup placement")
        payload = cgroup_payload(start, ram_mode=ram_mode)
    sock.sendmsg([payload], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [3]))])
    raw = sock.recv(512)
    if not raw:
        raise RuntimeError("network broker closed before returning a pane")
    reply = json.loads(raw)
    pane = reply.get("pane") if isinstance(reply, dict) else None
    if not isinstance(pane, str) or not re.fullmatch(r"pane-[a-z0-9_]{8}", pane):
        raise RuntimeError(f"network broker returned an invalid pane reply: {reply!r}")
    if sandbox and reply.get("sandbox") is not True:
        raise RuntimeError("sandbox is not supported by the installed broker; reinstall the Terminal9 network helpers")
    if netns and reply.get("netns") is not True:
        raise RuntimeError("network namespaces are not supported by the installed broker; reinstall the Terminal9 network helpers")
    if vm_mode and reply.get("vm") is not True:
        raise RuntimeError("VM networking is not supported by the installed broker; reinstall the Terminal9 network helpers")
    log(f"broker accepted pane={pane} mode={'sandbox' if sandbox else 'netns' if netns else 'vm' if vm_mode else 'ram' if ram_mode else 'cgroup'}")
    if not os.fork():
        try:
            monitor(sock, pane)
        finally:
            os._exit(0)
    sock.close()
    # A graphical Kodachi VM also starts an independently protected host
    # shell. Both broker connections follow the same GUI-owned pane lease.
    if vm_gui and read_sandbox_conf(os.environ.get("TERMINAL9_VM_DIR")).get("guest") == "kodachi":
        os.set_inheritable(3, True)
    else:
        os.close(3)
    log(f"approval monitor started pane={pane}")
    args = sys.argv[2:] if isolated or vm_mode else sys.argv[1:]
    if sandbox:
        mode = reply.get("mode")
        if not isinstance(mode, str) or not re.fullmatch(r"/run/terminal9-network/mode-[a-z0-9_-]+", mode):
            raise RuntimeError(f"network broker returned an invalid sandbox control path: {mode!r}")
        ui = os.environ.get("TERMINAL9_PANE_SOCKET")
        if not ui:
            raise RuntimeError("sandbox pane is missing TERMINAL9_PANE_SOCKET")
        if not wait_for_path(ui, 10.0):
            raise RuntimeError(f"sandbox pane control socket did not appear: {ui}")
        if not os.path.exists(mode):
            raise RuntimeError(f"sandbox network control path is missing: {mode}")
        missing = [path for path in ("/usr/bin/bwrap", "/usr/bin/script", "/bin/bash", f"{LIB}/enter")
                   if not os.path.exists(path)]
        if missing:
            raise RuntimeError("sandbox prerequisites are missing: " + ", ".join(missing))
        workspace = os.environ.get("TERMINAL9_SANDBOX_DIR") or os.environ.get(
            "TERMINAL9_SANDBOX_SHARE")
        conf = read_sandbox_conf(workspace) if workspace else {}
        args = sandbox_command(mode, ui, workspace)
        log(f"sandbox command prepared pane={pane} mode={mode} ui={ui} ws={workspace}")
        if conf.get("net") == "on":
            # The saved sandbox had networking enabled: re-request it so the
            # host-side approval dialog appears again (fresh sudo auth is
            # still required — the sandbox cannot approve itself).
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as m:
                    m.settimeout(5)
                    m.connect(mode)
                    m.sendall(b"net-on")
                    log(f"sandbox net restore reply: {m.recv(64)!r}")
            except OSError as e:
                log(f"sandbox net restore failed: {e}")
    if ram_mode:
        os.environ["TERMINAL9_MODE_SOCK"] = reply["mode"]
        log("RAM pane network is on by default; per-pane inbound isolation remains active")
        exec_ram_shell(args)
        return
    if vm_mode:
        helper = os.path.join(os.path.dirname(os.path.realpath(__file__)), "vm-session.py")
        if not os.path.isfile(helper):
            helper = os.path.join(LIB, "vm-session")
        if not os.path.isfile(helper):
            raise RuntimeError("VM session helper is missing; reinstall Terminal9")
        log(f"exec VM pane={pane} gui={vm_gui} workspace={os.environ.get('TERMINAL9_VM_DIR')}")
        os.execv("/usr/bin/python3", ["/usr/bin/python3", "-I", helper]
                 + (["--gui"] if vm_gui else []))
    if not args or not args[0].startswith("/"):
        raise RuntimeError(f"refusing to execute a non-absolute shell path: {args!r}")
    if isolated:
        if not os.path.exists(f"{LIB}/enter"):
            raise RuntimeError(f"network namespace helper is missing: {LIB}/enter")
        os.environ["TERMINAL9_MODE_SOCK"] = reply["mode"]
        log(f"exec isolated pane shell pane={pane} argv={args!r}")
        # The interactive shell inherits stderr for prompts and diagnostics.
        helper = f"{LIB}/enter"
        os.execv(helper, [helper, pane, *args])
    os.environ["TERMINAL9_MODE_SOCK"] = reply["mode"]
    log(f"exec pane shell pane={pane} argv={args!r}")
    os.execv(args[0], args)


def read_sandbox_conf(workspace):
    # Key=value state file inside the workspace (visible inside the sandbox
    # at /work/sandbox.conf). Written by the GUI and pane-command; unknown
    # keys are preserved so new options can be added without migration.
    conf = {}
    if not workspace:
        return conf
    try:
        with open(os.path.join(workspace, "sandbox.conf"), encoding="utf-8") as handle:
            for line in handle:
                line = line.strip()
                if line and not line.startswith("#") and "=" in line:
                    key, _, value = line.partition("=")
                    conf[key.strip()] = value.strip()
    except OSError:
        pass
    return conf


def sandbox_command(mode, ui, workspace=None):
    # No host home, runtime directory, session bus, agents, display or rc files.
    # Mount only this pane's two control endpoints. Never invoke a host shell.
    args = ["/usr/bin/bwrap", "--unshare-user", "--disable-userns", "--unshare-pid",
            "--unshare-uts", "--unshare-ipc", "--unshare-cgroup-try", "--die-with-parent",
            "--new-session", "--cap-drop", "ALL", "--clearenv", "--ro-bind", "/usr", "/usr",
            "--proc", "/proc", "--dev", "/dev", "--size", "67108864", "--tmpfs", "/tmp"]
    have_ws = bool(workspace and os.path.isdir(workspace))
    if have_ws:
        # The workspace is a real host directory bound at /work, so files,
        # builds and 9install output persist for the pane's lifetime — and
        # across 9save/9open when the directory is kept. Its share/, usr-local/,
        # opt/ and srv/ subdirectories are bound at the matching sandbox paths
        # so installs have somewhere to land.
        for sub in ("share", "usr-local", "opt", "srv"):
            os.makedirs(os.path.join(workspace, sub), exist_ok=True)
        os.makedirs(os.path.join(workspace, "share", "apt"), exist_ok=True)
        args += ["--bind", workspace, "/work",
                 "--bind", os.path.join(workspace, "share"), "/work/share",
                 "--bind", os.path.join(workspace, "usr-local"), "/usr/local",
                 "--bind", os.path.join(workspace, "opt"), "/opt",
                 "--bind", os.path.join(workspace, "srv"), "/srv"]
    else:
        args += ["--size", "67108864", "--tmpfs", "/work",
                 "--dir", "/work/share", "--dir", "/work/share/apt",
                 # Writable system prefixes so installers (make install,
                 # ./configure, pip --prefix, etc.) have real paths to land in.
                 # tmpfs — discarded when the sandbox exits.
                 "--tmpfs", "/usr/local", "--tmpfs", "/opt", "--tmpfs", "/srv"]
    args += ["--tmpfs", "/etc", "--tmpfs", "/var",
            "--ro-bind-try", "/etc/resolv.conf", "/etc/resolv.conf",
            "--ro-bind-try", "/etc/ssl/certs", "/etc/ssl/certs", "--dir", "/run",
            # Read-only host apt metadata so `apt-get --download-only` (via
            # 9apt) can resolve dependencies inside the sandbox. All three are
            # optional: missing pieces just make 9apt fail with apt's own
            # error, never block shell startup.
            "--ro-bind-try", "/etc/apt", "/etc/apt",
            "--ro-bind-try", "/var/lib/apt/lists", "/var/lib/apt/lists",
            "--ro-bind-try", "/var/lib/dpkg/status", "/var/lib/dpkg/status",
            "--ro-bind-try", "/var/lib/terminal9-status", "/var/lib/terminal9-status",
            "--ro-bind", mode, "/run/net", "--ro-bind", ui, "/run/ui"]
    for link in ("bin", "sbin", "lib", "lib64"):
        if os.path.exists("/"+link):
            args.extend(["--ro-bind", "/"+link, "/"+link])
    has_share = have_ws
    args.extend(["--dir", "/commands"])
    for name in ("9private", "9clear", "9sandbox-net", "9save", "9open", "9delete",
                 "9vm", "9vmopen", "9vmdelete"):
        # The packaged helpers may live under /usr/bin instead of LIB. /usr is
        # already read-only inside the sandbox, so a missing optional bind must
        # not prevent the shell from starting.
        args.extend(["--ro-bind-try", LIB+"/pane-command", "/commands/"+name])
    args.extend(["--ro-bind-try", LIB+"/9install", "/commands/9install"])
    args.extend(["--ro-bind-try", LIB+"/9apt", "/commands/9apt"])
    args.extend(["--ro-bind-try", "/usr/local/bin/terminal9-networkctl",
                 "/commands/terminal9-networkctl"])
    args.extend(["--ro-bind-try", "/usr/bin/terminal9-networkctl",
                 "/commands/terminal9-networkctl"])
    args.extend(["--ro-bind-try", LIB+"/terminal9-block", "/commands/terminal9"])
    # Plugin support: bind the user's persistent plugin directory read-only
    # and use the Bash plugin loader as the pane's rcfile so installed
    # plugins load at pane start. Read-only because installs and deletes are
    # host-pane operations — the sandbox must not mutate the host's plugin
    # configuration.
    host_cfg = os.environ.get("XDG_CONFIG_HOME") or os.path.join(
        os.path.expanduser("~"), ".config")
    args.extend(["--ro-bind-try", os.path.join(host_cfg, "terminal9", "plugins"),
                 "/work/.config/terminal9/plugins"])
    plugin_loader = None
    candidates = []
    for root in (os.environ.get("TERMINAL9_RESOURCE_ROOT"),
                 os.environ.get("TERMINAL9_SOURCE_ROOT")):
        if root:
            candidates.append(os.path.join(root, "terminal9-plugins.bash"))
            candidates.append(os.path.join(root, "shell", "terminal9-plugins.bash"))
    candidates += [os.path.join(os.path.dirname(os.path.realpath(__file__)),
                                os.pardir, "shell", "terminal9-plugins.bash"),
                   "/usr/share/terminal9/terminal9-plugins.bash"]
    for candidate in candidates:
        if os.path.isfile(candidate):
            plugin_loader = candidate
            break
    bash_mode = "--noprofile --norc"
    if plugin_loader:
        args.extend(["--ro-bind-try", plugin_loader,
                     "/commands/terminal9-plugins.bash"])
        bash_mode = "--noprofile --rcfile /commands/terminal9-plugins.bash"
    share_host = os.path.join(workspace, "share") if have_ws else ""
    args.extend(["--setenv", "HOME", "/work", "--setenv", "PATH", "/commands:/bin:/usr/bin",
                 "--setenv", "TERM", "xterm-256color", "--setenv", "HISTFILE", "/dev/null",
                 "--setenv", "TERMINAL9_SANDBOX", "1",
                 "--setenv", "TERMINAL9_SANDBOX_CONF", "/work/sandbox.conf",
                 "--setenv", "TERMINAL9_SHARE", "/work/share" if has_share else "",
                 "--setenv", "TERMINAL9_SHARE_HOST", share_host,
                 "--setenv", "TERMINAL9_WORKSPACE_HOST", workspace or "",
                 "--setenv", "PS1", "sandbox:\\w\\$ ", "--setenv", "TERMINAL9_PANE_SOCKET", "/run/ui",
                 # The broker's mode socket is bound at /run/net inside the
                 # sandbox; point the ctl helper at it so `status` works.
                 "--setenv", "TERMINAL9_MODE_SOCK", "/run/net",
                 # The regular pane's plugin scan also covers the resource
                 # root; /usr is already bound read-only inside.
                 "--setenv", "TERMINAL9_RESOURCE_ROOT", "/usr/share/terminal9",
                 "--remount-ro", "/", "--chdir", "/work", "--",
                 "/usr/bin/script", "-qefc", sandbox_banner(has_share) + "exec /bin/bash " + bash_mode + " -i",
                 "/dev/null"])
    return args


def sandbox_banner(has_share):
    # Printed once at shell start so the host-side drop folder can be copied.
    if not has_share:
        return ""
    return ("echo; echo 'Sandbox share folder (host): '\"$TERMINAL9_SHARE_HOST\"; "
            "echo 'Inside this sandbox it is mounted at: /work/share'; echo; ")


if __name__ == "__main__":
    try:
        run()
    except Exception as e:
        log(f"protected pane unavailable: {e}")
        print(f"Terminal9: protected pane unavailable ({e}). No shell was started.", file=sys.stderr)
        if sys.stdin.isatty():
            input("Install or repair the Terminal9 network broker. Press Enter to close.")
        sys.exit(1)
