#!/usr/bin/python3 -I
"""Release Terminal9's per-user VM key only through sudo."""
import os
from pathlib import Path
import secrets
import stat
import sys


KEY_ROOT = Path("/var/lib/terminal9/vm-keys")


def export_key():
    if os.geteuid() != 0:
        raise RuntimeError("VM key helper must be run through sudo")
    raw_uid = os.environ.get("SUDO_UID")
    if not raw_uid or not raw_uid.isdecimal() or int(raw_uid) == 0:
        raise RuntimeError("could not identify the sudo user")
    uid = int(raw_uid)

    KEY_ROOT.mkdir(mode=0o700, parents=True, exist_ok=True)
    root_stat = KEY_ROOT.lstat()
    if not stat.S_ISDIR(root_stat.st_mode) or root_stat.st_uid != 0:
        raise RuntimeError("VM key directory is not root-owned")
    os.chmod(KEY_ROOT, 0o700)

    key_path = KEY_ROOT / f"{uid}.key"
    try:
        fd = os.open(key_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                     getattr(os, "O_NOFOLLOW", 0), 0o600)
    except FileExistsError:
        fd = None
    if fd is not None:
        key = secrets.token_hex(32).encode("ascii")
        try:
            remaining = memoryview(key)
            while remaining:
                remaining = remaining[os.write(fd, remaining):]
            os.fsync(fd)
        finally:
            os.close(fd)
    try:
        info = key_path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != 0 or
                stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1):
            raise RuntimeError("VM key file has unsafe ownership or permissions")
        key = key_path.read_bytes()
    except OSError as exc:
        raise RuntimeError(f"could not read VM key: {exc}") from exc
    if len(key) != 64 or any(c not in b"0123456789abcdef" for c in key):
        raise RuntimeError("VM key file has an invalid format")
    sys.stdout.buffer.write(key)
    sys.stdout.buffer.flush()


def main():
    if sys.argv[1:] != ["export-key"]:
        print("Usage: vm-key-helper export-key", file=sys.stderr)
        return 2
    try:
        export_key()
    except (OSError, RuntimeError) as exc:
        print(f"Terminal9 VM key: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
