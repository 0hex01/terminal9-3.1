#!/usr/bin/python3 -I
"""One root-owned, socket-activated broker per pane. Never run a user's shell here."""
import array
import contextlib
import fcntl
import json
import os
from pathlib import Path
import re
import select
import secrets
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

try:
    from netfilterqueue import NetfilterQueue
except ImportError:
    # The deb vendors the module for systems without the distro package;
    # preload its shared library deps from the same private directory.
    import ctypes
    for _lib in ("libmnl.so.0", "libnfnetlink.so.0", "libnetfilter_queue.so.1"):
        with contextlib.suppress(OSError):
            ctypes.CDLL("/usr/libexec/terminal9/vendor/lib/" + _lib,
                        mode=ctypes.RTLD_GLOBAL)
    sys.path.insert(0, "/usr/libexec/terminal9/vendor/python")
    from netfilterqueue import NetfilterQueue

# -I excludes caller-controlled module lookup. Only a root-owned installation
# runs as a service; this also permits execution inside an isolated test sandbox.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from policy import Gate, RULES, nft

BASE = Path("/run/terminal9-network")
CGROUP_ROOT = Path("/sys/fs/cgroup/terminal9")
PASTA = "/usr/bin/pasta"


@contextlib.contextmanager
def pane_dir(*, cgroup=False):
    """Yield a fresh pane-N path under BASE, cleaned up on exit.

    Sequential names (pane-00000001, 2, ...): BASE's pane-* dirs mirror live
    panes, so the lowest-free number is reused and the counter resets when
    the last pane closes. mkdir is the atomic claim — a concurrent alloc
    retries on EEXIST. The name keeps the pane-[a-z0-9_]{8} contract every
    consumer validates (approve.py, launch.py, enter.c).
    """
    used = set()
    for e in os.listdir(BASE):
        m = re.fullmatch(r"pane-([0-9]{8})", e)
        if m:
            used.add(int(m.group(1)))
    n = 1
    while True:
        if n in used:
            n += 1
            continue
        path = BASE / f"pane-{n:08d}"
        try:
            path.mkdir(mode=0o711)
        except FileExistsError:
            n += 1
            continue
        if cgroup:
            # Detached children can keep a previous pane's cgroup alive.
            try:
                (CGROUP_ROOT / path.name.replace("-", "_")).mkdir(parents=True)
            except FileExistsError:
                path.rmdir()
                n += 1
                continue
            except OSError:
                path.rmdir()
                raise
        break
    try:
        if not cgroup:
            # systemd's UMask=0077 strips the traversal bits at mkdir.
            # The user must reach join, whose socket is owner-only (0600).
            path.chmod(0o711)
        yield path
    finally:
        shutil.rmtree(path, ignore_errors=True)


def log(message):
    line = f"{time.strftime('%Y-%m-%d %H:%M:%S')} terminal9-broker[{os.getpid()}]: {message}"
    print(line, file=sys.stderr, flush=True)
    # StandardError=journal is configured, but socket-activated brokers have
    # been observed with stderr not reaching journald; send the record
    # directly as well so failures are always visible via journalctl.
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as journal:
            journal.connect("/dev/log")
            journal.send(line.encode())
    except OSError:
        pass
    try:
        with open(BASE / "broker.log", "a", encoding="utf-8") as handle:
            handle.write(line + "\n")
    except OSError:
        pass


def credentials(s):
    return struct.unpack("3i", s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))


def listener(path, uid):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.bind(str(path))
    os.chmod(path, 0o600)
    os.chown(path, uid, -1)
    s.listen(4)
    return s


def bridge_child(link, nsfile, offline):
    # Keep the host network for pasta's outbound sockets, but confine all its
    # namespace capabilities to a NEW user namespace. Its inner uid 0 maps
    # to the pane owner, not host root for an ordinary desktop session.
    os.unshare(os.CLONE_NEWUSER)
    link.send(b"map")
    if link.recv(8) != b"mapped":
        raise RuntimeError("missing bridge identity mapping")
    os.setresgid(0, 0, 0)
    os.setresuid(0, 0, 0)
    maker = os.fork()
    if not maker:
        try:
            os.unshare(os.CLONE_NEWNET)
            ns = os.open("/proc/self/ns/net", os.O_RDONLY)
            link.sendmsg([b"N"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [ns]))])
        finally:
            os._exit(0)
    os.waitpid(maker, 0)
    if link.recv(8) != b"ready":
        raise RuntimeError("missing firewall readiness")
    link.close()
    if offline:
        while True:
            signal.pause()
    os.closerange(0, 2)
    pasta = PASTA
    vendored = "/usr/libexec/terminal9/vendor/bin/pasta"
    if not os.path.exists(pasta) and os.path.exists(vendored):
        pasta = vendored
    # The broker owns shutdown; pasta need not open and watch the root-owned
    # handle directory after switching to the pane's unprivileged host UID.
    os.execv(pasta, ["pasta", "-f", "--netns-only", "--no-netns-quit", "--config-net",
             "--runas", "0:0", "--no-map-gw", "-t", "none", "-u", "none", "-T", "none",
             "-U", "none", "--netns", str(nsfile)])


def default_route(family):
    return bool(subprocess.check_output(["/usr/sbin/ip", family, "route", "show", "default"]).strip())


def proc_starttime(pid):
    """Field 22 of /proc/<pid>/stat. Paired with the PID from SO_PEERCRED it
    identifies one process instance: a recycled PID has a different starttime,
    so it cannot be filtered by mistake when placed in the pane cgroup."""
    try:
        data = Path(f"/proc/{pid}/stat").read_bytes()
        return int(data.rsplit(b")", 1)[1].split()[19])
    except (OSError, IndexError, ValueError):
        return None


def pidfd_pid(fd):
    """Resolve a received pidfd to its pid via fdinfo. Returns None when the
    fd is not a pidfd, so SCM_RIGHTS callers cannot smuggle plain fds."""
    try:
        with open(f"/proc/self/fdinfo/{fd}") as handle:
            for line in handle:
                if line.startswith("Pid:"):
                    return int(line.split()[1])
    except (OSError, IndexError, ValueError):
        return None
    return None


def proc_uid(pid):
    try:
        return os.stat(f"/proc/{pid}").st_uid
    except OSError:
        return -1


PLUGIN_WINDOW_BINS = {"clientweb-app", "putty-terminal9-app",
                      "ssh-terminal-app"}


def lease_writer_pane_flags(lease):
    """Posture flags declared by the process holding the pane lease's
    write end.

    A terminal9 window hosting a plugin (putty/ssh/clientweb native) holds
    the lease write end and carries TERMINAL9_WINDOW_PLUGIN in its exec
    environ. environ is the exec-time snapshot, so a process cannot
    retrofit markers after the fact; and plugin panes blank them in their
    shell env, so a lease fabricated inside a pane has a writer without
    the markers and still starts gated. The standalone app binaries
    (clientweb-app wipes its environ under CEF) are matched by exe
    basename instead.

    Returns {"plugin": bool, "private": bool, "gate": bool|None}:
      plugin — the writer is a plugin window (marker or known binary)
      private — TERMINAL9_PANE_PRIVATE=1 was declared at exec
      gate — TERMINAL9_PANE_GATE=on/off, or None when undeclared
    A plugin chooses these flags itself: it owns its window's exec environ
    (launcher export or setenv), so any plugin may declare any posture.
    """
    flags = {"plugin": False, "private": False, "gate": None}
    try:
        target = f"pipe:[{os.fstat(lease).st_ino}]"
        pids = os.listdir("/proc")
    except OSError:
        return flags
    marker = b"TERMINAL9_WINDOW_PLUGIN="
    private = b"TERMINAL9_PANE_PRIVATE=1"
    for pid in pids:
        if not pid.isdigit():
            continue
        try:
            entries = os.listdir(f"/proc/{pid}/fd")
        except OSError:
            continue
        for entry in entries:
            try:
                if os.readlink(f"/proc/{pid}/fd/{entry}") != target:
                    continue
                with open(f"/proc/{pid}/fdinfo/{entry}") as handle:
                    mode = int(next(
                        line.split()[1] for line in handle
                        if line.startswith("flags:")), 8)
                if mode & os.O_ACCMODE != os.O_WRONLY:
                    continue
                # Several processes can hold the write end (fd inheritance
                # at fork). Merge declarations from every holder: a pane
                # cannot inject fds into another process, so each holder's
                # environ is still only its own exec-time declaration.
                if os.path.basename(os.readlink(
                        f"/proc/{pid}/exe")) in PLUGIN_WINDOW_BINS:
                    flags["plugin"] = True
                environ = Path(f"/proc/{pid}/environ").read_bytes()
                for field in environ.split(b"\0"):
                    if len(field) > len(marker) and field.startswith(marker):
                        flags["plugin"] = True
                    elif field == private:
                        flags["private"] = True
                    elif field == b"TERMINAL9_PANE_GATE=on":
                        flags["gate"] = True
                    elif field == b"TERMINAL9_PANE_GATE=off":
                        flags["gate"] = False
            except (OSError, StopIteration, ValueError):
                continue
    return flags


def sweep_stale_cgroups():
    """Reap orphaned groups only. A starting pane may still be empty."""
    root = CGROUP_ROOT
    if root.exists():
        for child in root.iterdir():
            if (BASE / child.name.replace("_", "-")).exists():
                continue
            try:
                child.rmdir()
            except OSError:
                pass
    try:
        out = subprocess.check_output(["/usr/sbin/nft", "-j", "list", "tables"],
                                      text=True, stderr=subprocess.DEVNULL)
        tables = json.loads(out).get("nftables", [])
    except Exception:
        return
    for entry in tables:
        name = entry.get("table", {}).get("name", "")
        if (name.startswith("t9cg_") and not (root / name[5:]).exists()
                and not (BASE / name[5:].replace("_", "-")).exists()):
            subprocess.run(["/usr/sbin/nft", "delete", "table", "inet", name],
                           check=False, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)


def run_cgroup(control, lease, pane_pid, pane_start, uid, ram_mode=False,
               vm_mode=False, pane_flags=None):
    """Host-network pane: same approve/deny gate, scoped by cgroupv2 match.

    Loopback is exempt so host-local apps (e.g. mixer -> 127.0.0.1) keep
    working; every other socket owned by the pane's cgroup is queued for
    approval. Inbound connections to pane listeners are dropped, except
    ones arriving on loopback: a GUI app or local server started inside a
    pane must still accept connections from other host-local processes.
    Note that socket cgroupv2 only matches socket-backed packets.

    RAM and VM panes start with outbound approval disabled; plugin-window
    panes open gated like any regular pane (since 2.8.15) — a plugin that
    wants an ungated pane declares TERMINAL9_PANE_GATE=off explicitly.
    but keep the cgroup's non-loopback inbound drop rule. Plugin panes
    print a notice pointing at `terminal9-networkctl enable` so the user
    can turn approval on. VM traffic is NATed by QEMU.

    pane_flags comes from lease_writer_pane_flags(): a plugin declares
    TERMINAL9_PANE_GATE=on|off to pick the gate's initial state and
    TERMINAL9_PANE_PRIVATE=1 to mark the pane private. A private pane
    starts ungated and is kept out of the broker log, and its mode
    socket's `posture` action reports "private" so loaders can extend
    the marking to windows spawned inside it.
    """
    pane_flags = pane_flags or {}
    private = pane_flags.get("private", False)
    # A private pane must not leave a trail in broker.log/journald.
    plog = (lambda message: None) if private else log
    if pane_flags.get("gate") is not None:
        enabled = pane_flags["gate"] and not ram_mode and not vm_mode
    else:
        enabled = not (ram_mode or vm_mode or private)
    gate = Gate(control, enabled=enabled)
    queue = NetfilterQueue()
    bound = False
    for _ in range(16):
        qnum = secrets.randbelow(60000) + 1024
        try:
            queue.bind(qnum, gate.packet, max_len=512, range=128)
            bound = True
            break
        except Exception:
            continue
    if not bound:
        raise RuntimeError("could not bind a NetfilterQueue for the pane")
    mode_path = None
    table = None
    clean_shutdown = False
    with contextlib.ExitStack() as reservation:
        # Hold the name through table and socket cleanup, but serialize only
        # the sweep and claim so concurrent panes can run independently.
        with (BASE / ".allocation.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sweep_stale_cgroups()
            p = reservation.enter_context(pane_dir(cgroup=True))
        pane = p.name
        cgname = pane.replace("-", "_")
        cg_dir = CGROUP_ROOT / cgname
        try:
            if proc_starttime(pane_pid) != pane_start:
                raise RuntimeError("pane process identity changed before cgroup placement")
            # The peer is launch.py; exec preserves the PID through enter/shell.
            (cg_dir / "cgroup.procs").write_text(f"{pane_pid}\n")
            table = f"t9cg_{cgname}"
            match = f'socket cgroupv2 level 2 "terminal9/{cgname}"'
            nft(f"""table inet {table} {{
 chain outbound {{
  type filter hook output priority filter; policy accept;
  oifname "lo" accept
  ct direction reply accept
  ip6 hoplimit 255 icmpv6 type {{ nd-router-solicit, nd-neighbor-solicit, nd-neighbor-advert, nd-redirect }} accept
  {match} meta l4proto {{ tcp, udp, icmp, ipv6-icmp }} queue num {qnum}
  {match} drop
 }}
 chain inbound {{
  type filter hook input priority filter; policy accept;
  iifname "lo" accept
  {match} ct direction reply accept
  {match} drop
 }}
}}""")
            mode_path = BASE / f"mode-cg-{pane}"
            with listener(p/"approve", 0) as admin, listener(mode_path, uid) as mode:
                control.send(json.dumps({"pane": pane, "mode": str(mode_path),
                                         "sandbox": False, "netns": False,
                                         "vm": vm_mode}).encode())
                plog(f"cgroup pane ready pane={pane} queue={qnum}")
                while True:
                    for event in select.select([lease, control, admin, mode, queue.get_fd()],
                                               [], [], .25)[0]:
                        if event == lease:
                            clean_shutdown = True
                            return
                        elif event is control:
                            msg = control.recv(128)
                            if not msg:
                                return
                            try:
                                gate.decide(msg.decode("ascii"), False)  # user can deny, never grant
                            except UnicodeDecodeError:
                                pass  # malformed token; ignore rather than kill the pane
                        elif event is mode:
                            with mode.accept()[0] as client:
                                client.settimeout(1)
                                try:
                                    action, ancillary, flags, _ = client.recvmsg(
                                        16, socket.CMSG_SPACE(4 * 64))
                                    client_uid = credentials(client)[1]
                                    # `join` carries SCM_RIGHTS pidfds of same-uid
                                    # processes that adopt this pane's gate — e.g.
                                    # a plugin window taking network control over
                                    # from the pane that spawned it. pidfds tie the
                                    # move to live processes, not recycled PIDs.
                                    if action == b"join":
                                        if client_uid != uid:
                                            continue
                                        joined = 0
                                        pidfds = array.array("i")
                                        for level, ctype, data in ancillary:
                                            if level == socket.SOL_SOCKET and ctype == socket.SCM_RIGHTS:
                                                pidfds.frombytes(data[:len(data) - len(data) % 4])
                                        for fd in pidfds:
                                            pid = pidfd_pid(fd)
                                            if pid is None or proc_uid(pid) != uid:
                                                os.close(fd)
                                                continue
                                            try:
                                                (cg_dir / "cgroup.procs").write_text(f"{pid}\n")
                                                joined += 1
                                            except OSError:
                                                pass
                                            os.close(fd)
                                        client.send(f"joined {joined}".encode())
                                        continue
                                    if action == b"stats":
                                        client.send(json.dumps(gate.stats).encode())
                                        continue
                                    if action == b"posture":
                                        # Unprivileged, same as `status`: lets a
                                        # plugin loader propagate the pane's
                                        # posture into windows it spawns.
                                        state = "private" if private else \
                                            ("enabled" if gate.enabled else "disabled")
                                        client.send(state.encode())
                                        continue
                                    if action in (b"enable", b"disable") and (
                                            client_uid == 0 or (ram_mode and client_uid == uid)):
                                        gate.set_enabled(action == b"enable")
                                    elif action != b"status":
                                        continue
                                    client.send(b"enabled" if gate.enabled else b"disabled")
                                except OSError:
                                    pass
                        elif event is admin:
                            with admin.accept()[0] as client:
                                client.settimeout(1)
                                if credentials(client)[1] == 0:
                                    try:
                                        token = client.recv(96).decode("ascii")
                                        client.send(b"ok" if gate.decide(token, True) else b"expired")
                                    except (OSError, UnicodeError):
                                        pass
                        else:
                            queue.run(block=False)
                    gate.expire()
        finally:
            plog("cgroup broker shutting down")
            # On a clean lease close the GUI already destroyed the pane (shell
            # exited or the leaf was swapped/closed). cgroup.kill would murder
            # every program the user launched from that pane — cgroup membership
            # is inherited and survives setsid/daemonizing, so dev servers, IDEs
            # and helpers all die with the tab. Only fail closed (kill the pane)
            # when the broker exits abnormally: control loss or an internal error.
            if not clean_shutdown:
                try:
                    kill = cg_dir / "cgroup.kill"
                    if kill.exists():
                        kill.write_text("1")
                except OSError:
                    pass
            for _ in range(30):
                try:
                    cg_dir.rmdir()
                    break
                except OSError:
                    time.sleep(.1)
            if table is not None:
                try:
                    subprocess.run(["/usr/sbin/nft", "delete", "table", "inet", table], check=False)
                except Exception:
                    pass
            if mode_path is not None:
                mode_path.unlink(missing_ok=True)


def run():
    control = socket.fromfd(0, socket.AF_UNIX, socket.SOCK_SEQPACKET)
    pane_pid, uid, gid = credentials(control)
    control.settimeout(5)
    msg, fds, flags, _ = control.recvmsg(16, socket.CMSG_SPACE(4), socket.MSG_CMSG_CLOEXEC)
    sandbox = msg == b"S"
    netns_mode = msg == b"I"
    ram_mode = msg[:1] == b"R" and len(msg) == 9
    cgroup_mode = msg[:1] == b"L" and len(msg) == 9
    vm_mode = msg[:1] == b"V" and len(msg) == 9
    if (not (sandbox or netns_mode or cgroup_mode or ram_mode or vm_mode) or flags & socket.MSG_CTRUNC or
        len(fds) != 1 or
        fds[0][:2] != (socket.SOL_SOCKET, socket.SCM_RIGHTS) or len(fds[0][2]) != 4):
        raise ValueError("invalid pane request")
    pane_start = struct.unpack("<Q", msg[1:])[0] if cgroup_mode or ram_mode or vm_mode else 0
    lease = struct.unpack("i", fds[0][2])[0]
    if not stat.S_ISFIFO(os.fstat(lease).st_mode) or fcntl.fcntl(lease, fcntl.F_GETFL) & os.O_ACCMODE:
        raise ValueError("invalid pane lease")
    pane_flags = lease_writer_pane_flags(lease) if \
        (cgroup_mode or ram_mode or vm_mode) else {}
    if not pane_flags.get("private"):
        log(f"broker starting pid={pane_pid} uid={uid} gid={gid} "
            f"mode={'sandbox' if sandbox else 'netns' if netns_mode else 'ram' if ram_mode else 'vm' if vm_mode else 'cgroup'}")
    if cgroup_mode or ram_mode or vm_mode:
        run_cgroup(control, lease, pane_pid, pane_start, uid,
                   ram_mode=ram_mode, vm_mode=vm_mode,
                   pane_flags=pane_flags)
        return
    # pasta drops to the pane owner before opening its target. Pin the netns
    # in a private mount namespace instead of granting access to root's /proc.
    os.unshare(os.CLONE_NEWNS)
    subprocess.run(["/usr/bin/mount", "--make-rprivate", "/"], check=True)
    # Debian's pasta profile permits netns handles in /tmp; systemd gives this
    # service its own private /tmp. No AppArmor exceptions are needed.
    bridge_dir = tempfile.TemporaryDirectory(prefix="terminal9-bridge-", dir="/tmp")
    os.chmod(bridge_dir.name, 0o711)
    nsfile = Path(bridge_dir.name) / "net"
    nsfile.touch(mode=0o600)
    # The bridge starts on the host side and attaches only after the private
    # namespace, its default-drop firewall and NFQUEUE consumer are ready.
    families = [family for family in ("-4", "-6") if default_route(family)]
    log(f"default routes present: {families or 'none'}")
    if not families and not sandbox:
        raise RuntimeError("host has no default route for the bridge")
    setup, child_link = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    setup.settimeout(6)
    bridge = os.fork()
    if not bridge:
        setup.close()
        try:
            bridge_child(child_link, nsfile, not families)
        except Exception as e:
            print(f"Terminal9 bridge setup: {e}", file=sys.stderr, flush=True)
        os._exit(1)
    child_link.close()
    mode_path = None
    try:
        if setup.recv(8) != b"map":
            raise RuntimeError("bridge could not create its user namespace")
        proc = Path(f"/proc/{bridge}")
        (proc/"setgroups").write_text("deny")
        (proc/"uid_map").write_text(f"0 {uid} 1\n")
        (proc/"gid_map").write_text(f"0 {gid} 1\n")
        setup.send(b"mapped")
        msg, ancillary, flags, _ = setup.recvmsg(1, socket.CMSG_SPACE(4), socket.MSG_CMSG_CLOEXEC)
        if (msg != b"N" or flags & socket.MSG_CTRUNC or len(ancillary) != 1 or
            ancillary[0][:2] != (socket.SOL_SOCKET, socket.SCM_RIGHTS) or len(ancillary[0][2]) != 4):
            raise RuntimeError("bridge could not create its network namespace")
        ns = struct.unpack("i", ancillary[0][2])[0]
        try:
            os.setns(ns, os.CLONE_NEWNET)
        finally:
            os.close(ns)
        subprocess.run(["/usr/bin/mount", "--bind", "/proc/self/ns/net", str(nsfile)], check=True)
        nft(RULES)
        block = ("table inet sandbox_off {\nchain outbound { type filter hook output priority -200; policy drop; }\n"
                 "chain inbound { type filter hook input priority -200; policy drop; }\n}\n")
        net_on, net_request, net_deadline = False, None, 0
        gate = Gate(control)
        queue = NetfilterQueue()
        queue.bind(0, gate.packet, max_len=512, range=128)
        subprocess.run(["/usr/sbin/ip", "link", "set", "lo", "up"], check=True)
        setup.send(b"ready")
        setup.close()
        deadline = time.monotonic() + 6
        while not all(default_route(family) for family in families):
            if (time.monotonic() >= deadline or
                os.waitid(os.P_PID, bridge, os.WEXITED | os.WNOHANG | os.WNOWAIT)):
                raise RuntimeError("bridge did not install the pane default route")
            time.sleep(.05)
        log("pane default routes are ready")
        if sandbox:
            nft(block)
        with pane_dir() as p:
            mode_path = BASE / f"mode-{p.name}"
            with listener(p/"join", uid) as join, listener(p/"approve", 0) as admin, listener(mode_path, uid) as mode:
                control.send(json.dumps({"pane": p.name, "mode": str(mode_path),
                                         "sandbox": sandbox, "netns": netns_mode}).encode())
                log(f"pane ready pane={p.name} mode={mode_path} sandbox={sandbox}")
                registered = False
                while True:
                    if os.waitid(os.P_PID, bridge, os.WEXITED | os.WNOHANG | os.WNOWAIT):
                        raise RuntimeError("network bridge stopped")
                    readers = [lease, control, admin, mode, queue.get_fd()]
                    if not registered:
                        readers.append(join)
                    for event in select.select(readers, [], [], .25)[0]:
                        if event == lease:
                            return
                        elif event is control:
                            msg = control.recv(128)
                            if not msg:
                                return
                            try:
                                token = msg.decode("ascii")
                            except UnicodeDecodeError:
                                continue
                            if token == net_request:
                                net_request = None
                            gate.decide(token, False)  # user can deny, never grant
                        elif event is join:
                            with join.accept()[0] as client:
                                if credentials(client)[1] != uid:
                                    continue
                                ns = os.open("/proc/self/ns/net", os.O_RDONLY)
                                try:
                                    client.sendmsg([b"N"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                                               array.array("i", [ns]))])
                                finally:
                                    os.close(ns)
                            registered = True
                        elif event is mode:
                            with mode.accept()[0] as client:
                                client.settimeout(1)
                                try:
                                    action = client.recv(16)
                                    if sandbox and action in (b"net-on", b"net-off", b"net-status"):
                                        if action == b"net-off":
                                            if net_on:
                                                nft(block)
                                            net_on, net_request = False, None
                                            for t, _, _ in list(gate.pending.values()):
                                                gate.decide(t, False)
                                            gate.allowed.clear()
                                            control.send(b'{"reset_requests":true}')
                                        elif action == b"net-on" and not net_on and not net_request:
                                            if not families:
                                                client.send(b"off (no uplink at startup)")
                                                continue
                                            net_request = secrets.token_hex(24)
                                            net_deadline = time.monotonic()+45
                                            control.send(json.dumps([net_request, "SANDBOX", "network access", None]).encode())
                                        client.send(b"on" if net_on else b"pending" if net_request else b"off")
                                        continue
                                    peer_uid = credentials(client)[1]
                                    # Sandbox panes may toggle their own gate
                                    # without root; other panes still need uid 0.
                                    if action in (b"enable", b"disable") and (
                                            peer_uid == 0 or (sandbox and peer_uid == uid)):
                                        gate.set_enabled(action == b"enable")
                                    elif action not in (b"status", b"posture"):
                                        continue
                                    client.send(b"enabled" if gate.enabled else b"disabled")
                                except OSError:
                                    pass
                        elif event is admin:
                            with admin.accept()[0] as client:
                                client.settimeout(1)
                                if credentials(client)[1] == 0:
                                    try:
                                        token = client.recv(96).decode("ascii")
                                        if sandbox and token == net_request and time.monotonic() < net_deadline:
                                            nft("delete table inet sandbox_off\n")
                                            net_on, net_request = True, None
                                            client.send(b"ok")
                                        else:
                                            client.send(b"ok" if gate.decide(token, True) else b"expired")
                                    except (OSError, UnicodeError):
                                        pass
                        else:
                            queue.run(block=False)
                    gate.expire()
                    if net_request and time.monotonic() >= net_deadline:
                        net_request = None
    finally:
        log("broker shutting down")
        setup.close()
        # Even if a descendant outlives its pane, no bridge or queue consumer
        # remains; the namespace firewall contains no permanent allow rules.
        try:
            os.kill(bridge, signal.SIGTERM)
        except ProcessLookupError:
            pass
        os.waitpid(bridge, 0)
        if mode_path is not None:
            mode_path.unlink(missing_ok=True)
        subprocess.run(["/usr/bin/umount", "-l", str(nsfile)], check=False)
        bridge_dir.cleanup()


if __name__ == "__main__":
    try:
        run()
    except Exception as e:
        log(f"broker failed: {e!r}")
        raise
