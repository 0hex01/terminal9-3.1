#!/usr/bin/python3
"""Verify Terminal9 session authentication without invoking real sudo."""
import importlib.util
from pathlib import Path
from unittest.mock import Mock, patch


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "terminal9_session_auth", ROOT / "network" / "session-auth.py")
auth = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(auth)

with patch.object(auth.os, "geteuid", return_value=1000), \
     patch.object(auth.subprocess, "run", return_value=Mock(returncode=0)) as run:
    try:
        auth.verify("9sandbox")
        raise AssertionError("passwordless sudo must not count as verification")
    except RuntimeError as exc:
        assert "does not require a password" in str(exc)
    run.assert_called_once()
    assert run.call_args.args[0] == [
        auth.SUDO, "-n", "-k", "--", "/usr/bin/id", "-u"]

calls = [
    Mock(returncode=1),
    Mock(returncode=0, stderr=""),
    Mock(returncode=0),
]
with patch.object(auth.os, "geteuid", return_value=1000), \
     patch.object(auth.subprocess, "run", side_effect=calls) as run:
    auth.verify("9vm")
assert run.call_count == 3
probe, verify, clear = [call.args[0] for call in run.call_args_list]
assert probe == [auth.SUDO, "-n", "-k", "--", "/usr/bin/id", "-u"]
assert verify[:3] == [auth.SUDO, "-A", "-k"]
assert verify[-3:] == ["--", "/usr/bin/id", "-u"]
assert verify[4].startswith("Enter the password required by sudo")
assert run.call_args_list[1].kwargs["env"]["SUDO_ASKPASS"].endswith("/network/askpass.py")
assert clear == [auth.SUDO, "-k"]

with patch.object(auth.os, "geteuid", return_value=1000), \
     patch.object(auth.subprocess, "run",
                  side_effect=[Mock(returncode=1), Mock(returncode=1, stderr="bad password"),
                               Mock(returncode=0)]) as run:
    try:
        auth.verify("9ram")
        raise AssertionError("rejected password must fail")
    except RuntimeError as exc:
        assert "password verification failed" in str(exc)
    assert run.call_count == 3

print("PASS: protected session checks reject passwordless sudo and clear sudo timestamps")
