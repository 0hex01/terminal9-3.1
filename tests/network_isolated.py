#!/usr/bin/python3
"""Integration inside an isolated user, mount and network namespace (see NETWORK.md)."""
import array
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
BASE = Path("/run/terminal9-network")
mapping = Path("/proc/self/uid_map").read_text().split()
assert os.getuid() == 0 and len(mapping) == 3 and mapping[0] == "0" and int(mapping[1]) > 0, \
    "run in a disposable unprivileged user and network namespace"
BASE.mkdir(mode=0o755, exist_ok=True)
control, other = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
lease, gui_fd = os.pipe()
broker = subprocess.Popen([sys.executable, str(ROOT/"network/broker.py")], stdin=other)
other.close()
control.settimeout(6)
control.sendmsg([b"I"], [(socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array("i",[lease]))])
os.close(lease)
daemon = child = None

def recv():
    data = control.recv(1024)
    if not data:
        raise RuntimeError("broker closed before startup/test completed")
    return json.loads(data)

def send(line):
    child.stdin.write(line+"\n")
    child.stdin.flush()

def read():
    assert select.select([child.stdout], [], [], 4)[0], "test client did not respond"
    return child.stdout.readline().strip()

def approve(req):
    # In normal use, sudo invokes this root-only verifier. Here root is the
    # disposable user-namespace identity and only synthetic loopback is used.
    subprocess.run([sys.executable, str(ROOT/"network/approve.py"), pane, req[0]],
                   input=b"approve\n", check=True)

client = """
import errno,socket,sys,select

def listener(family, address):
    server = socket.socket(family, socket.SOCK_DGRAM)
    server.bind((address, 0))
    return server

servers = [listener(socket.AF_INET, '127.0.0.1')]
try:
    servers.append(listener(socket.AF_INET6, '::1'))
except OSError as exc:
    if exc.errno not in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL):
        raise
    print('SKIP: IPv6 loopback unavailable, using a second IPv4 port', file=sys.stderr)
    servers.append(listener(socket.AF_INET, '127.0.0.1'))
print(servers[1].getsockname()[0], *(s.getsockname()[1] for s in servers), flush=True)
for line in sys.stdin:
 if line.startswith('bridge:'):
  s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.sendto(b'bridge-test',('192.0.2.1',int(line.split(':')[1])))
  s.close();print('sent',flush=True);continue
 if line.strip()=='tcp':
  srv=socket.socket();srv.bind(('127.0.0.1',0));srv.listen()
  print(srv.getsockname()[1],flush=True)
  s=socket.socket();s.settimeout(3);s.connect(srv.getsockname())
  conn,_=srv.accept();conn.close();srv.close();s.close()
  print('tcp-ok',flush=True);continue
 i=int(line);server=servers[i];s=socket.socket(server.family,socket.SOCK_DGRAM)
 s.sendto(b'synthetic',server.getsockname());s.close()
 ready=select.select([server],[],[],1.5)[0]
 print('received' if ready and server.recv(32)==b'synthetic' else 'blocked',flush=True)
"""
try:
    info = recv()
    pane = info["pane"]
    route = subprocess.check_output(["/usr/bin/nsenter","-t",str(broker.pid),"-n",
         "/usr/sbin/ip","-4","route","get","208.80.153.224"],text=True)
    assert "via 192.0.2.1" in route,route
    child = subprocess.Popen([str(ROOT/"network/enter"), pane, sys.executable, "-u", "-c", client],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    second_address, *values = read().split()
    ports = list(map(int, values))
    assert len(ports)==2
    send("0"); req=recv(); assert req[1:]==["UDP","127.0.0.1",ports[0]],req
    assert not select.select([child.stdout],[],[],.1)[0]
    approve(req); assert read()=="received"
    send("0"); assert read()=="received" and not select.select([control],[],[],0)[0]
    send("1"); req=recv(); assert req[1:]==["UDP",second_address,ports[1]],req
    control.send(req[0].encode()); assert read()=="blocked"
    send("tcp"); port=int(read()); req=recv(); assert req[1:]==["TCP","127.0.0.1",port],req
    approve(req); assert read()=="tcp-ok"
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
        server.bind(("192.0.2.1",0));port=server.getsockname()[1]
        send(f"bridge:{port}");assert read()=="sent"
        req=recv();assert req[1:]==["UDP","192.0.2.1",port],req
        assert not select.select([server],[],[],.1)[0]
        approve(req);server.settimeout(3);assert server.recv(20)==b"bridge-test"
    def ctl(action):
        return subprocess.check_output(["/usr/bin/nsenter", "-t", str(child.pid), "-n",
            sys.executable, str(ROOT/"network/terminal9-networkctl"), action], text=True,
            env=dict(os.environ, TERMINAL9_MODE_SOCK=info["mode"]))
    assert "approval enabled" in ctl("status")
    assert ctl("posture").strip() == "enabled"
    assert "approval disabled" in ctl("disable") and recv()=={"reset_requests": True}
    send("1");assert read()=="received" and not select.select([control],[],[],0)[0]
    assert "approval enabled" in ctl("enable") and recv()=={"reset_requests": True}
    send("0");req=recv();assert req[1:]==["UDP","127.0.0.1",ports[0]]
    approve(req);assert read()=="received"
    print("PASS: the running pane bypasses approval only until re-enabled")
    os.close(gui_fd);broker.wait(timeout=6)
    send("0"); assert read()=="blocked"
    print("PASS: loopback packets, allow/reuse, decline, TCP connect, lease revocation")
finally:
    control.close()
    if child:
        child.terminate();child.wait(timeout=5)
    if broker.poll() is None:
        broker.terminate();broker.wait(timeout=5)
