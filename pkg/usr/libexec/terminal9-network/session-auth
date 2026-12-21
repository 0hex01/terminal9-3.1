#!/usr/bin/python3 -I
"""Require a fresh sudo password check before entering a protected session."""
import os
from pathlib import Path
import subprocess
import sys


SUDO = "/usr/bin/sudo"
ALLOWED_SESSIONS = {"9ram", "9vm", "9sandbox"}


def askpass_path():
    directory = Path(__file__).resolve().parent
    for name in ("askpass", "askpass.py"):
        candidate = directory / name
        if candidate.is_file():
            return str(candidate)
    raise RuntimeError("Terminal9 password prompt helper is missing")


def verify(session):
    if session not in ALLOWED_SESSIONS:
        raise ValueError("unknown Terminal9 session")
    if os.geteuid() == 0:
        raise RuntimeError("cannot verify a user password while Terminal9 runs as root")

    env = os.environ.copy()
    env["SUDO_ASKPASS"] = askpass_path()
    env["TERMINAL9_ASKPASS_TITLE"] = "Terminal9 session verification"
    env["TERMINAL9_ASKPASS_NOTICE"] = (
        "Your password is checked by sudo, not saved, and its sudo timestamp is cleared afterward.")
    prompt = f"Enter the password required by sudo to start a {session} session:"

    # A noninteractive success means policy would allow this check without a
    # password, so it cannot satisfy a request for password verification.
    probe = subprocess.run(
        [SUDO, "-n", "-k", "--", "/usr/bin/id", "-u"],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL, timeout=15,
    )
    if probe.returncode == 0:
        raise RuntimeError("sudo does not require a password here; Terminal9 cannot verify one")

    try:
        result = subprocess.run(
            [SUDO, "-A", "-k", "-p", prompt, "--", "/usr/bin/id", "-u"],
            env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE, text=True, timeout=180,
        )
    finally:
        cleared = subprocess.run(
            [SUDO, "-k"], env=env, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15,
        )
        if cleared.returncode != 0:
            raise RuntimeError("could not clear the sudo authentication timestamp")
    if result.returncode != 0:
        detail = result.stderr.strip() if result.stderr else "password prompt canceled or rejected"
        raise RuntimeError(f"password verification failed: {detail}")


def main():
    if len(sys.argv) != 2:
        print("Usage: session-auth.py 9ram|9vm|9sandbox", file=sys.stderr)
        return 2
    try:
        verify(sys.argv[1])
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Terminal9: {exc}", file=sys.stderr)
        return 1
    print("Terminal9: password verified; no sudo ticket was retained.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
