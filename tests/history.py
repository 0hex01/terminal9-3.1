#!/usr/bin/python3
"""Exercise the history vault and bundled Bash editor without using a real sudo credential."""
import hashlib
import os
from pathlib import Path
import runpy
import shlex
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

import pexpect
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "terminal9"
HELPER = ROOT / "network/history-helper"


def wait(test):
    until = time.monotonic() + 8
    while time.monotonic() < until:
        if test():
            return
        time.sleep(.03)
    assert test(), "timed out waiting for history operation"


def helper_env(base):
    policy = base / "policy"
    policy.mkdir(parents=True, exist_ok=True)
    manifest = base / "manifest.sha256"
    digest = hashlib.sha256(HELPER.read_bytes()).hexdigest()
    manifest.write_text(f"{digest}  history-helper\n", encoding="utf-8")
    os.chmod(manifest, 0o644)
    return {
        "TERMINAL9_SIGNED_POLICY_DIR": str(policy),
        "TERMINAL9_SIGNED_MANIFEST": str(manifest),
    }


def append_encrypted_history(home, entry):
    env = dict(os.environ, XDG_STATE_HOME=str(home / "state"), **helper_env(home))
    proc = subprocess.Popen([str(BIN), "--history-session"], env=env,
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    token = proc.stdout.readline()
    auth = subprocess.run([HELPER], env=dict(env, SUDO_UID="0"),
                          input=token, check=False)
    assert auth.returncode == 0
    proc.communicate(b"!" + entry + b"\0", timeout=8)
    assert proc.returncode == 0


def read_meta(uid=0):
    meta = Path(f"/var/lib/terminal9/history-keys/{uid}.meta")
    key_id, created = meta.read_text(encoding="ascii").strip().split()
    return key_id, int(created)


def decrypt_vault_blob(blob, uid=0):
    current = Path(f"/var/lib/terminal9/history-keys/{uid}")
    if blob.startswith(b"T9H2"):
        key_id = blob[4:8].hex()
        nonce, payload = blob[8:20], blob[20:]
        active_id, _ = read_meta(uid)
        keypath = current if key_id == active_id else current.with_name(f"{uid}.key.{key_id}")
        key = keypath.read_bytes()
        return AESGCM(key).decrypt(nonce, payload, b"T9H2" + blob[4:8])
    if blob.startswith(b"T9H1"):
        nonce, payload = blob[4:16], blob[16:]
        return AESGCM(current.read_bytes()).decrypt(nonce, payload, b"T9H1")
    raise AssertionError("unknown vault format")


def vault_tests(home):
    env = dict(os.environ, XDG_STATE_HOME=str(home), TERMINAL9_HISTORY_ROTATE_SECONDS="315360000")
    env.update(helper_env(home))
    keypath = Path("/var/lib/terminal9/history-keys/0")
    keypath.parent.mkdir(parents=True, mode=0o700, exist_ok=True)

    def session(*entries, extra_env=None):
        env_now = dict(env)
        if extra_env:
            env_now.update(extra_env)
        p = subprocess.Popen([str(BIN), "--history-session"], env=env_now,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        token = p.stdout.readline()
        helper = subprocess.run([HELPER], env=dict(env_now, SUDO_UID="0"), input=token, check=False)
        payload = b"!" + b"".join(e + b"\0" for e in entries) if helper.returncode == 0 else b""
        out, err = p.communicate(payload, timeout=8)
        return subprocess.CompletedProcess(p.args, p.returncode, out, err)

    def edit(delete, concurrent=None):
        p = subprocess.Popen([str(BIN), "--history-edit-session"], env=env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        token = p.stdout.readline()
        helper = subprocess.run([HELPER], env=dict(env, SUDO_UID="0"),
                                input=token, check=False)
        assert helper.returncode == 0
        p.stdin.write(b"!")
        p.stdin.flush()
        count = int(p.stdout.readline())
        snapshot = []
        for _ in range(count):
            item = bytearray()
            while True:
                c = p.stdout.read(1)
                assert c
                if c == b"\0":
                    break
                item.extend(c)
            snapshot.append(bytes(item))
        if concurrent:
            assert session(concurrent).returncode == 0
        p.stdin.write(b"D" + b",".join(str(i).encode() for i in delete) + b"\n")
        p.stdin.flush()
        result = p.stdout.readline().decode().strip()
        p.stdin.close()
        assert p.wait(timeout=8) in (0, 2)
        return snapshot, result

    def replace_history(replacement, concurrent=None):
        p = subprocess.Popen([str(BIN), "--history-edit-session"], env=env,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        token = p.stdout.readline()
        helper = subprocess.run([HELPER], env=dict(env, SUDO_UID="0"),
                                input=token, check=False)
        assert helper.returncode == 0
        p.stdin.write(b"!")
        p.stdin.flush()
        count = int(p.stdout.readline())
        snapshot = []
        for _ in range(count):
            item = bytearray()
            while True:
                c = p.stdout.read(1)
                assert c
                if c == b"\0":
                    break
                item.extend(c)
            snapshot.append(bytes(item))
        if concurrent:
            assert session(concurrent).returncode == 0
        payload = b"R" + str(len(replacement)).encode() + b"\n"
        payload += b"".join(entry + b"\0" for entry in replacement)
        p.stdin.write(payload)
        p.stdin.flush()
        result = p.stdout.readline().decode().strip()
        p.stdin.close()
        assert p.wait(timeout=8) in (0, 2)
        return snapshot, result

    a, b = b"private first command", b"multiline\nentry"
    assert session(a, b).returncode == 0
    path = home / "terminal9/history.enc"
    data = path.read_bytes()
    assert a not in data and b not in data and data[:4] == b"T9H2"
    assert decrypt_vault_blob(data) == a + b"\0" + b + b"\0"
    assert session().stdout == a + b"\0" + b + b"\0\0"
    others = [f"pane {i}".encode() for i in range(10)]
    with ThreadPoolExecutor(max_workers=5) as pool:
        assert all(r.returncode == 0 for r in pool.map(lambda e: session(e), others))
    assert sorted(session().stdout.split(b"\0")[:-2]) == sorted([a, b, *others])
    snapshot, result = edit([1], b"arrived while history was open")
    assert snapshot[:2] == [a, b] and set(snapshot[2:]) == set(others)
    assert result == "OK"
    saved = session().stdout.split(b"\0")[:-2]
    assert b not in saved and a in saved and b"arrived while history was open" in saved
    assert all(entry in saved for entry in others)

    # Secret-like commands execute but do not persist to encrypted history.
    secret = b"export API_TOKEN=abcdEFGH12345678"
    result = session(secret)
    assert result.returncode == 0 and b"looked like a secret" in result.stderr
    persisted = session().stdout
    assert secret not in persisted and a in persisted

    secret_cases = [
        b"export AWS_ACCESS_KEY_ID=AKIA1234567890ABCDEF",
        b"export AWS_SECRET_ACCESS_KEY='short-dummy-value'",
        b"PASSWORD=x",
        b"deploy --password short",
        b"aws ssm put-parameter --secret-string short",
        b"sshpass -p 'short' ssh alice@example.test",
        b"mysql -ualice -pshort db",
        b"curl --user alice:short-dummy-password https://example.test/",
        b"curl -H 'Authorization: Basic ZHVtbXk6cGFzcw==' https://example.test/",
        b"curl --header 'X-API-Key: short' https://example.test/",
        b"psql 'postgresql://alice:dummy@db.example/app'",
        b"printf '%s' '{\"database_password\":\"x\"}'",
        b"export GITHUB_TOKEN=ghp_1234567890abcdefghijklmnop",
        b"export SERVICE_CREDENTIALS='temporary-dummy-value'",
    ]
    for candidate in secret_cases:
        result = session(candidate)
        assert result.returncode == 0 and b"looked like a secret" in result.stderr, candidate
        assert candidate not in session().stdout

    ordinary_assignment = b"export TOKEN_COUNT=3"
    assert session(ordinary_assignment).returncode == 0
    saved = session().stdout.split(b"\0")[:-2]
    assert ordinary_assignment in saved

    legacy, imported = b"legacy command", b"legacy multiline\ncommand"
    snapshot, result = replace_history([
        legacy, imported, a, b"export API_TOKEN=legacySECRET12345678"])
    assert snapshot == saved
    assert result == "OK 1"
    assert decrypt_vault_blob(path.read_bytes()) == legacy + b"\0" + imported + b"\0" + a + b"\0"
    before_conflict = session().stdout
    snapshot, result = replace_history([b"stale replacement"], b"concurrent append")
    assert snapshot == [legacy, imported, a] and result == "CHANGED"
    after_conflict = session().stdout
    assert b"concurrent append\0" in after_conflict
    assert before_conflict != after_conflict

    before = path.read_bytes()
    old_id, _ = read_meta()
    Path("/var/lib/terminal9/history-keys/0.meta").write_text(f"{old_id} 1\n", encoding="ascii")
    rotated = session(b"after-rotate", extra_env={"TERMINAL9_HISTORY_ROTATE_SECONDS": "1"})
    assert rotated.returncode == 0
    new_id, _ = read_meta()
    assert new_id != old_id
    assert Path(f"/var/lib/terminal9/history-keys/0.key.{old_id}").exists()
    rotated_blob = path.read_bytes()
    assert rotated_blob[:4] == b"T9H2" and rotated_blob[4:8].hex() == new_id
    assert b"after-rotate\0" in decrypt_vault_blob(rotated_blob)
    assert before != rotated_blob

    # Enforcement blocks tampered or unsigned helpers unless explicitly disabled.
    manifest = Path(env["TERMINAL9_SIGNED_MANIFEST"])
    manifest.write_text("0" * 64 + "  history-helper\n", encoding="ascii")
    os.chmod(manifest, 0o644)
    blocked = session(b"blocked-by-signing")
    assert blocked.returncode != 0
    marker = Path(env["TERMINAL9_SIGNED_POLICY_DIR"]) / "unsigned-enforcement.disabled"
    marker.write_text("disabled for test\n", encoding="utf-8")
    assert session(b"allowed-when-disabled").returncode == 0
    marker.unlink()
    env.update(helper_env(home))

    data = path.read_bytes()
    keypath.write_bytes(os.urandom(32))
    assert session(b"new").returncode != 0 and path.read_bytes() == data
    path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    bad = path.read_bytes()
    r = session(b"new")
    assert r.returncode != 0 and not r.stdout and path.read_bytes() == bad
    print("PASS: key rotation, signed-helper enforcement toggle, tamper checks, and secret filtering work")


def editor_tests(home):
    shell = home / "shell"
    shell.mkdir()
    (shell / "blesh").symlink_to(ROOT / "shell/blesh")
    (shell / "terminal9.bashrc").write_bytes((ROOT / "shell/terminal9.bashrc").read_bytes())
    signed = helper_env(home)
    # Only the temporary test copy replaces sudo. The production binary and rc
    # provide no environment override for the credential provider.
    sudo = home / "test-sudo"
    sudo.write_text('''#!/bin/sh
if [ "$1" = -kn ]; then [ -f "$HOME/passwordless" ]; exit $?; fi
if [ "$1" = -K ]; then exit 0; fi
printf 'auth\\n' >> "$HOME/auth.calls"
if [ -e "$HOME/wait-for-esc" ]; then
    printf '%s' "$3" >/dev/tty
    IFS= read -r unused </dev/tty || exit 1
    exit 1
fi
if [ -e "$HOME/denied" ]; then exit 1; fi
exec env SUDO_UID=0 "$5"
''')
    sudo.chmod(0o700)
    (shell / "history.bash").write_text((ROOT / "shell/history.bash").read_text()
                                       .replace("/usr/bin/sudo", shlex.quote(str(sudo)))
                                       .replace("/usr/libexec/terminal9-network/history-helper", str(HELPER)))
    (home / ".bashrc").write_text("PS1='T9> '\nHISTCONTROL=ignoreboth\n")
    legacy = b"printf legacy-ok > old.result\n"
    (home / ".bash_history").write_bytes(legacy)
    env = dict(os.environ, HOME=str(home), TERM="xterm-256color", TERMINAL9_HISTORY_BIN=str(BIN),
               XDG_STATE_HOME=str(home/"state"), XDG_CACHE_HOME=str(home/"cache"),
               XDG_CONFIG_HOME=str(home/"config"), **signed)
    env.pop("HISTFILE", None)
    append_encrypted_history(home, legacy.rstrip(b"\n"))

    def launch():
        child = pexpect.spawn("/bin/bash", ["--rcfile", str(shell/"terminal9.bashrc"), "-i"],
                              env=env, cwd=home, timeout=8)
        child.expect_exact(b"T9> ")
        time.sleep(.3)
        return child

    child = launch()
    try:
        child.send(b"\x1b[A")
        child.expect_exact(b"# history line 2")
        child.send(b"\x03")
        child.expect_exact(b"T9> ")
        child.sendline(b" builtin history > initial.result")
        wait(lambda: (home/"initial.result").exists())
        assert (home/"initial.result").read_bytes().count(b"legacy-ok") == 2
        child.sendline(b"printf encrypted-marker >> recalled.result")
        wait(lambda: (home/"recalled.result").exists())
        child.sendline(b"export API_TOKEN=ABCD1234EFGH5678")
        child.expect_exact(b"may contain a secret")
        child.sendline(b"")
        child.expect_exact(b"was not saved to encrypted history")
        child.sendline(b"export AWS_SECRET_ACCESS_KEY=short-dummy-value")
        child.expect_exact(b"may contain a secret")
        child.sendline(b"")
        child.expect_exact(b"was not saved to encrypted history")
        time.sleep(.3)
        child.sendline(b" builtin history > secret.result")
        wait(lambda: (home/"secret.result").exists())
        recalled = (home/"secret.result").read_bytes()
        assert b"API_TOKEN=ABCD1234EFGH5678" not in recalled
        assert b"AWS_SECRET_ACCESS_KEY=short-dummy-value" not in recalled
        child.send(b"\x1b[A")
        child.expect_exact(b"# history line 3")
        child.send(b"\x03")
        child.expect_exact(b"T9> ")
    finally:
        child.close(force=True)
    vault = home/"state/terminal9/history.enc"
    wait(vault.exists)
    assert b"encrypted-marker" not in vault.read_bytes()

    child = launch()
    try:
        child.sendline(b" builtin history > persisted.result")
        wait(lambda: (home/"persisted.result").exists())
        persisted = (home/"persisted.result").read_bytes()
        assert b"encrypted-marker" in persisted
        assert b"API_TOKEN=ABCD1234EFGH5678" not in persisted
        assert b"AWS_SECRET_ACCESS_KEY=short-dummy-value" not in persisted
        line_numbers = [int(line.split()[0]) for line in persisted.splitlines()
                        if line.split() and line.split()[0].isdigit()]
        assert line_numbers
        child.send(b"\x1b[A")
        child.expect_exact(f"# history line {max(line_numbers)}".encode())
        child.send(b"\r")
        wait(lambda: (home/"recalled.result").read_bytes() == b"encrypted-marker"*2)
        # Accept only the next suggested character ('r') with Right Arrow.
        child.send(b"printf encrypted-marker >> ")
        time.sleep(.4)
        child.send(b"\x1b[C")
        child.sendline(b"est.result")
        wait(lambda: (home/"rest.result").exists())
    finally:
        child.close(force=True)

    before = vault.read_bytes()
    (home/"denied").touch()
    child = launch()
    try:
        child.sendline(b" builtin history > denied.result")
        wait(lambda: (home/"denied.result").exists())
        denied = (home/"denied.result").read_bytes()
        assert b"legacy-ok" in denied and b"encrypted-marker" not in denied
    finally:
        child.close(force=True)
    assert vault.read_bytes() == before and (home/".bash_history").read_bytes() == legacy
    assert (home/"auth.calls").read_bytes().count(b"auth\n") == 3
    (home/"passwordless").touch()
    child = launch()
    try:
        child.sendline(b" builtin history > passwordless.result")
        wait(lambda: (home/"passwordless.result").exists())
        text = (home/"passwordless.result").read_bytes()
        assert b"legacy-ok" in text and b"encrypted-marker" not in text
    finally:
        child.close(force=True)
    assert (home/"auth.calls").read_bytes().count(b"auth\n") == 3
    assert vault.read_bytes() == before
    (home/"passwordless").unlink()
    (home/"wait-for-esc").touch()
    child = pexpect.spawn("/bin/bash", ["--rcfile", str(shell/"terminal9.bashrc"), "-i"],
                          env=env, cwd=home, timeout=8)
    try:
        child.expect_exact(b"press Esc to cancel; sudo password")
        child.send(b"\x1b")
        child.expect_exact(b"T9> ")
        time.sleep(.3)
        child.sendline(b"printf memory-only-marker >> memory-only.result")
        wait(lambda: (home/"memory-only.result").exists())
        child.sendline(b" builtin history > esc.result; stty -a > tty.result")
        wait(lambda: (home/"tty.result").exists() and (home/"tty.result").stat().st_size)
        assert b"legacy-ok" in (home/"esc.result").read_bytes()
        assert b"memory-only-marker" in (home/"esc.result").read_bytes()
        assert b"encrypted-marker" not in (home/"esc.result").read_bytes()
        assert b"intr = ^C;" in (home/"tty.result").read_bytes()
    finally:
        child.close(force=True)
    assert vault.read_bytes() == before
    auth_calls = (home/"auth.calls").read_bytes()
    ram_env = dict(env, TERMINAL9_RAM_SESSION="1", HISTFILE="/dev/null",
                   USER="t9-test", LOGNAME="t9-test")
    child = pexpect.spawn("/bin/bash", ["--rcfile", str(shell/"terminal9.bashrc"), "-i"],
                          env=ram_env, cwd=home, timeout=8)
    try:
        child.expect_exact(b"RAM session; command history stays in this shell's memory")
        child.expect_exact(b"T9> ")
        child.sendline(b"printf ram-mode-history-marker > ram-mode.result")
        wait(lambda: (home/"ram-mode.result").exists())
        child.sendline(b" builtin history > ram-mode.history")
        wait(lambda: (home/"ram-mode.history").exists())
        assert b"ram-mode-history-marker" in (home/"ram-mode.history").read_bytes()
        assert b"legacy-ok" not in (home/"ram-mode.history").read_bytes()
    finally:
        child.close(force=True)
    assert (home/"auth.calls").read_bytes() == auth_calls
    assert vault.read_bytes() == before and (home/".bash_history").read_bytes() == legacy
    print("PASS: pressing Esc cancels without Enter and restores the tty interrupt key")
    print("PASS: authentication requested per session; authenticated scroll includes legacy history, "
          "memory-only and RAM sessions do not persist commands, and restart recall, completion, "
          "redaction, and isolation work")


def legacy_import_tests(home):
    home.mkdir(parents=True, exist_ok=True)
    legacy_file = home / ".bash_history"
    legacy_file.write_text(
        "#1700000000\nprintf legacy-one\n"
        "#1700000001\nprintf legacy-two\n",
        encoding="utf-8")
    namespace = runpy.run_path(str(ROOT / "shell/9history"))
    entries, metadata = namespace["read_legacy_history"](str(legacy_file))
    assert entries == [b"printf legacy-one", b"printf legacy-two"]
    assert metadata and metadata["size"] > 0
    assert namespace["clear_legacy_history"](metadata)
    assert legacy_file.read_bytes() == b""
    legacy_file.write_bytes(b"printf changed\n")
    _, metadata = namespace["read_legacy_history"](str(legacy_file))
    legacy_file.write_bytes(b"printf newer\n")
    assert not namespace["clear_legacy_history"](metadata)
    print("PASS: legacy history is parsed, migration clearing is confirmed and race-checked")


def legacy_cli_tests(home):
    home.mkdir(parents=True, exist_ok=True)
    bin_dir = home / "bin"
    bin_dir.mkdir()
    sudo = bin_dir / "sudo"
    sudo.write_text('''#!/bin/sh
case "$1" in
    -K) exit 0 ;;
    -kn) exit 1 ;;
esac
for arg do helper=$arg; done
exec env SUDO_UID=0 "$helper"
''', encoding="utf-8")
    sudo.chmod(0o700)
    legacy_file = home / ".bash_history"
    legacy_file.write_text(
        "#1700000000\nprintf keep-legacy\n"
        "#1700000001\nprintf delete-legacy\n",
        encoding="utf-8")
    append_encrypted_history(home, b"printf keep-legacy")
    cli = home / "9history"
    cli.write_text((ROOT / "shell/9history").read_text(encoding="utf-8").replace(
        'HELPER = "/usr/libexec/terminal9-network/history-helper"',
        f'HELPER = "{HELPER}"'), encoding="utf-8")
    cli.chmod(0o700)
    env = dict(os.environ, HOME=str(home), PATH=f"{bin_dir}:{os.environ['PATH']}",
               TERM="xterm-256color", TERMINAL9_HISTORY_BIN=str(BIN),
               TERMINAL9_HISTORY_SESSION_ACTIVE="1",
               TERMINAL9_LEGACY_HISTORY_FILE=str(legacy_file),
               XDG_STATE_HOME=str(home / "state"), **helper_env(home))
    child = pexpect.spawn(str(cli), env=env, cwd=home, timeout=10, encoding=None)
    child.setwinsize(24, 120)
    try:
        child.expect_exact(b"1 [legacy]")
        child.expect_exact(b"2 [legacy]")
        child.expect_exact(b"3 [encrypted]")
        child.send(b"\x1bOA")
        time.sleep(.1)
        child.send(b"d")
        time.sleep(.1)
        child.send(b"s")
        time.sleep(.1)
        child.send(b"y")
        child.expect_exact(b"Legacy history encrypted and plaintext file cleared.")
        child.expect(pexpect.EOF)
    finally:
        child.close(force=True)
    assert legacy_file.read_bytes() == b""
    state = home / "state/terminal9/history.enc"
    assert decrypt_vault_blob(state.read_bytes()) == b"printf keep-legacy\0printf keep-legacy\0"
    print("PASS: 9history deletes a selected legacy entry and migrates survivors encrypted")


def clear_all_cli_tests(home):
    home.mkdir(parents=True, exist_ok=True)
    bin_dir = home / "bin"
    bin_dir.mkdir()
    sudo = bin_dir / "sudo"
    sudo.write_text('''#!/bin/sh
case "$1" in
    -K) exit 0 ;;
    -kn) exit 1 ;;
esac
for arg do helper=$arg; done
exec env SUDO_UID=0 "$helper"
''', encoding="utf-8")
    sudo.chmod(0o700)
    legacy_file = home / ".bash_history"
    legacy_file.write_text("printf legacy-one\nprintf legacy-two\n", encoding="utf-8")
    append_encrypted_history(home, b"printf encrypted-entry")
    cli = home / "9history"
    cli.write_text((ROOT / "shell/9history").read_text(encoding="utf-8").replace(
        'HELPER = "/usr/libexec/terminal9-network/history-helper"',
        f'HELPER = "{HELPER}"'), encoding="utf-8")
    cli.chmod(0o700)
    env = dict(os.environ, HOME=str(home), PATH=f"{bin_dir}:{os.environ['PATH']}",
               TERM="xterm-256color", TERMINAL9_HISTORY_BIN=str(BIN),
               TERMINAL9_HISTORY_SESSION_ACTIVE="1",
               TERMINAL9_LEGACY_HISTORY_FILE=str(legacy_file),
               XDG_STATE_HOME=str(home / "state"), **helper_env(home))
    child = pexpect.spawn(str(cli), env=env, cwd=home, timeout=10, encoding=None)
    child.setwinsize(24, 120)
    try:
        child.expect_exact(b"3 [encrypted]")
        child.send(b"c")
        time.sleep(.1)
        child.send(b"y")
        child.expect_exact(b"All history cleared; legacy plaintext file cleared.")
        child.expect(pexpect.EOF)
    finally:
        child.close(force=True)
    assert legacy_file.read_bytes() == b""
    assert not (home / "state/terminal9/history.enc").exists()
    print("PASS: 9history clear-all confirmation removes encrypted and legacy history")


def history_indicator_tests(home):
    home.mkdir(parents=True, exist_ok=True)
    for name in ("config", "cache", "state"):
        (home / name).mkdir()
    (home / ".bashrc").write_text(
        "HISTFILE=/dev/null\n"
        "PS1='T9> '\n"
        "history -s 'printf indicator-ok'\n",
        encoding="utf-8")
    env = dict(os.environ, HOME=str(home), TERM="xterm-256color",
               XDG_CONFIG_HOME=str(home / "config"),
               XDG_CACHE_HOME=str(home / "cache"),
               XDG_STATE_HOME=str(home / "state"))
    env.pop("HISTFILE", None)
    child = pexpect.spawn("/bin/bash", ["--rcfile", str(ROOT / "shell/terminal9.bashrc"), "-i"],
                          env=env, cwd=home, timeout=8, encoding=None)
    child.setwinsize(24, 100)
    try:
        child.expect_exact(b"T9> ")
        child.send(b"\x1b[A")
        child.expect_exact(b"# history line 1")
        child.send(b"\r")
        child.expect_exact(b"indicator-ok")
        child.expect_exact(b"T9> ")
        child.sendline(b'history > "$HOME/history-list"')
        child.expect_exact(b"T9> ")
        saved = (home / "history-list").read_text(encoding="utf-8")
        assert "printf indicator-ok" in saved
        assert "# history line 1" not in saved
    finally:
        child.close(force=True)
    print("PASS: history position annotation is visible while recalling and never enters saved commands")


def signed_toggle_tests(home):
    env = dict(os.environ, TERMINAL9_SIGNED_POLICY_DIR=str(home / "policy"))
    marker = Path(env["TERMINAL9_SIGNED_POLICY_DIR"]) / "unsigned-enforcement.disabled"
    subprocess.run([ROOT / "shell/9signed-off"], env=env, check=True)
    assert marker.exists()
    status = home / 'signed'
    assert status.read_text() == 'disabled\n'
    assert status.stat().st_mode & 0o777 == 0o644
    assert marker.parent.stat().st_mode & 0o777 == 0o700
    subprocess.run([ROOT / "shell/9signed-status"], env=env, check=True, capture_output=True)
    assert subprocess.check_output([ROOT / "shell/9signed-status"], env=env).strip() == b"disabled"
    subprocess.run([ROOT / "shell/9signed-on"], env=env, check=True)
    assert not marker.exists()
    assert status.read_text() == 'enabled\n'
    assert subprocess.check_output([ROOT / "shell/9signed-status"], env=env).strip() == b"enabled"
    print("PASS: signed-artifact enforcement enable/disable commands toggle state")


if __name__ == "__main__":
    if "--isolated" not in sys.argv:
        os.execvp("unshare", ["unshare", "-Urnm", "--", sys.executable, __file__, "--isolated"])
    assert os.getuid() == 0 and int(Path("/proc/self/uid_map").read_text().split()[1]) > 0
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/var/lib"], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        vault_tests(root / "vault")
        legacy_import_tests(root / "legacy")
        legacy_cli_tests(root / "legacy-cli")
        clear_all_cli_tests(root / "clear-all")
        signed_toggle_tests(root / "signed")
        (root / "editor").mkdir()
        editor_tests(root / "editor")
        (root / "history-indicator").mkdir()
        history_indicator_tests(root / "history-indicator")
