#!/usr/bin/python3
"""Keep the rootless RAM broker exception narrow."""
import json
import os
from pathlib import Path
import tempfile
import struct
import sys
from unittest.mock import Mock, patch

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from network.launch import trusted_broker_peer
from network import launch
from network.policy import Gate


def check_cgroup_reuse():
    with patch.dict(sys.modules, {"netfilterqueue": Mock()}):
        from network import broker
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        root = base / "cgroups"
        root.mkdir()
        live = root / "pane_00000001"
        live.mkdir()
        # A non-empty fixture models the kernel refusing rmdir on a busy group.
        (live / "occupied").touch()
        stale = root / "pane_00000003"
        stale.mkdir()
        tables = json.dumps({"nftables": [
            {"table": {"name": f"t9cg_pane_{n:08d}"}} for n in range(1, 4)
        ]})
        with (patch.object(broker, "BASE", base), patch.object(broker, "CGROUP_ROOT", root),
              patch.object(broker.subprocess, "check_output", return_value=tables),
              patch.object(broker.subprocess, "run") as delete):
            previous = os.umask(0o077)
            try:
                with broker.pane_dir() as pane:
                    assert pane.stat().st_mode & 0o777 == 0o711
            finally:
                os.umask(previous)
            with broker.pane_dir(cgroup=True) as pane:
                assert pane.name == "pane-00000002"
                assert not (base / "pane-00000001").exists()
                broker.sweep_stale_cgroups()
                assert live.exists() and (root / "pane_00000002").exists()
                assert not stale.exists()
                delete.assert_called_once()
                assert delete.call_args.args[0][-1] == "t9cg_pane_00000003"
            assert not pane.exists()
            (live / "occupied").unlink()
            broker.sweep_stale_cgroups()
            with broker.pane_dir(cgroup=True) as pane:
                assert pane.name == "pane-00000001"
    print("PASS: occupied pane skipped, starting pane retained, stale group and table reaped")


def main():
    check_cgroup_reuse()
    assert trusted_broker_peer(123, 0)

    with open("/proc/sys/kernel/overflowuid", encoding="ascii") as handle:
        overflow_uid = int(handle.read())
    with patch("network.launch.trusted_systemd_socket_peer", return_value=True):
        assert trusted_broker_peer(1, overflow_uid)
        assert not trusted_broker_peer(2, overflow_uid)
        assert not trusted_broker_peer(1, overflow_uid + 1)
    with patch("network.launch.trusted_systemd_socket_peer", return_value=False):
        assert not trusted_broker_peer(1, overflow_uid)

    assert launch.cgroup_payload(42, ram_mode=False) == b"L" + struct.pack("<Q", 42)
    assert launch.cgroup_payload(42, ram_mode=True) == b"R" + struct.pack("<Q", 42)
    assert launch.vm_payload(42) == b"V" + struct.pack("<Q", 42)
    assert Gate(Mock()).enabled
    ram_gate = Gate(Mock(), enabled=False)
    assert not ram_gate.enabled
    packet = Mock()
    ram_gate.packet(packet)
    packet.accept.assert_called_once()
    packet.drop.assert_not_called()
    vm_gate = Gate(Mock(), enabled=False)
    assert not vm_gate.enabled
    packet = Mock()
    vm_gate.packet(packet)
    packet.accept.assert_called_once()
    packet.drop.assert_not_called()

    print("PASS: only root or a verified systemd socket peer in RAM userns is trusted")
    print("PASS: RAM and VM panes request broker-scoped network-on mode without approval prompts")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
