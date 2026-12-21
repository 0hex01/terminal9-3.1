#!/usr/bin/python3
import os
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
LOADER = ROOT / "shell" / "terminal9-plugins.bash"


def plugin(directory, name, body):
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / name
    path.write_text(body)
    return path


def run_loader(env):
    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c", 'source "$1"; printf "%s|%s|%s|%s" '
         '"$PLUGIN_ORDER" "$PLUGIN_VALUE" "$TERMINAL9_PLUGIN_API_VERSION" "$PLUGIN_OVERRIDE"',
         "plugin-test", str(LOADER)],
        env=env, check=True, capture_output=True, text=True,
    )
    return result.stdout


def test_persistent_install_and_delete(root):
    source_file = plugin(
        root / "incoming", "persistent.bash",
        "persistent_plugin_function() { printf 'persistent-ok\\n'; }\n",
    )
    env = os.environ.copy()
    env["HOME"] = str(root / "home")
    env["XDG_CONFIG_HOME"] = str(root / "config")
    env.pop("TERMINAL9_RESOURCE_ROOT", None)
    env.pop("TERMINAL9_SOURCE_ROOT", None)
    env.pop("TERMINAL9_PLUGIN_DIR", None)
    installed = root / "config" / "terminal9" / "plugins" / source_file.name

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; plugin "$2"; list plugins; persistent_plugin_function',
         "plugin-test", str(LOADER), str(source_file)],
        env=env, check=True, capture_output=True, text=True,
    )
    assert installed.is_file(), result.stdout
    assert installed.stat().st_mode & 0o777 == 0o600
    assert "Installed and loaded plugin:" in result.stdout
    assert str(installed) in result.stdout
    assert "persistent-ok" in result.stdout

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; list plugins; persistent_plugin_function',
         "plugin-test", str(LOADER)],
        env=env, check=True, capture_output=True, text=True,
    )
    assert str(installed) in result.stdout
    assert "persistent-ok" in result.stdout

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; delete plugins',
         "plugin-test", str(LOADER)],
        env=env, input="1\ny\n", check=True, capture_output=True, text=True,
    )
    assert not installed.exists()
    assert "Deleted persistent.bash" in result.stdout

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; declare -F persistent_plugin_function >/dev/null && exit 1; '
         'printf "plugin no longer loads\\n"',
         "plugin-test", str(LOADER)],
        env=env, check=True, capture_output=True, text=True,
    )
    assert result.stdout == "plugin no longer loads\n"

def test_updated_active_plugin_is_reloaded(root):
    source_file = plugin(
        root / "incoming", "update.bash", "PLUGIN_VERSION=old\n")
    env = os.environ.copy()
    env["HOME"] = str(root / "home")
    env["XDG_CONFIG_HOME"] = str(root / "config")
    for name in ("TERMINAL9_RESOURCE_ROOT", "TERMINAL9_SOURCE_ROOT",
                 "TERMINAL9_PLUGIN_DIR"):
        env.pop(name, None)

    subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; plugin "$2"',
         "plugin-test", str(LOADER), str(source_file)],
        env=env, check=True, capture_output=True, text=True,
    )
    source_file.write_text("PLUGIN_VERSION=new\n", encoding="utf-8")
    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; plugin "$2"; printf "version=%s\\n" "$PLUGIN_VERSION"',
         "plugin-test", str(LOADER), str(source_file)],
        env=env, input="y\n", check=True, capture_output=True, text=True,
    )
    assert "Updated and reloaded plugin:" in result.stdout
    assert "version=new" in result.stdout


def test_bundle_delete_removes_registered_artifacts(root):
    user = root / "config" / "terminal9" / "plugins"
    plugin(user, "bundle.bash", "bundle_plugin_function() { :; }\n")
    plugin(user, "unrelated.bash", "unrelated_plugin_function() { :; }\n")
    sidecar = plugin(user, "bundle-native.so", "native module")
    helper = plugin(user, "bundle-helper.bin", "helper")
    data_dir = root / "config" / "terminal9" / "plugin-data" / "org.example.bundle"
    data_dir.mkdir(parents=True)
    (data_dir / "settings").write_text("owned data\n")
    manifest = user / "bundle.bash.manifest"
    manifest.write_text(
        "terminal9-plugin-cleanup-v1\n"
        "file bundle-native.so\n"
        "file bundle-helper.bin\n"
        "data org.example.bundle\n",
        encoding="ascii",
    )
    env = os.environ.copy()
    env["HOME"] = str(root / "home")
    env["XDG_CONFIG_HOME"] = str(root / "config")
    for name in ("TERMINAL9_RESOURCE_ROOT", "TERMINAL9_SOURCE_ROOT",
                 "TERMINAL9_PLUGIN_DIR"):
        env.pop(name, None)

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; delete plugins',
         "plugin-test", str(LOADER)],
        env=env, input="1\ny\n", check=True, capture_output=True, text=True,
    )
    assert "registered files/data" in result.stdout
    assert not (user / "bundle.bash").exists()
    assert not manifest.exists()
    assert not sidecar.exists()
    assert not helper.exists()
    assert not data_dir.exists()
    assert (user / "unrelated.bash").is_file()


def test_bundle_manifest_rejects_path_traversal(root):
    user = root / "config" / "terminal9" / "plugins"
    plugin(user, "unsafe.bash", "unsafe_plugin_function() { :; }\n")
    outside = root / "outside.so"
    outside.write_text("do not delete\n", encoding="ascii")
    manifest = user / "unsafe.bash.manifest"
    manifest.write_text(
        "terminal9-plugin-cleanup-v1\nfile ../../outside.so\n",
        encoding="ascii",
    )
    env = os.environ.copy()
    env["HOME"] = str(root / "home")
    env["XDG_CONFIG_HOME"] = str(root / "config")
    for name in ("TERMINAL9_RESOURCE_ROOT", "TERMINAL9_SOURCE_ROOT",
                 "TERMINAL9_PLUGIN_DIR"):
        env.pop(name, None)

    result = subprocess.run(
        ["bash", "--noprofile", "--norc", "-c",
         'source "$1"; delete plugins',
         "plugin-test", str(LOADER)],
        env=env, input="1\n", check=False, capture_output=True, text=True,
    )
    assert result.returncode != 0
    assert "unsafe cleanup entry" in result.stderr
    assert (user / "unsafe.bash").is_file()
    assert manifest.is_file()
    assert outside.is_file()


def test_bundle_cleanup_boundaries(root):
    for scenario in ("symlink-root", "symlink-manifest", "file-is-directory",
                     "symlink-data-root", "orphan", "bundle-symlinks", "cancel"):
        case = root / scenario
        user = case / "config/terminal9/plugins"
        launcher = plugin(user, "bundle.bash", "bundle_loaded() { :; }\n")
        sidecar = plugin(user, "bundle.so", "module")
        outside = plugin(case / "outside", "keep", "keep")
        resources = user / "resources"
        resources.mkdir()
        (resources / "external").symlink_to(outside.parent)
        data_root = user.parent / "plugin-data"
        data_root.mkdir()
        data = data_root / "bundle"
        data.mkdir()
        (data / "settings").write_text("settings")
        manifest = user / "bundle.bash.manifest"
        manifest.write_text("terminal9-plugin-cleanup-v1\nfile bundle.so\n"
                            "dir resources\ndata bundle\n")
        if scenario == "symlink-root":
            moved = case / "moved-plugins"
            user.rename(moved)
            user.symlink_to(moved)
        elif scenario == "symlink-manifest":
            moved = case / "manifest"
            manifest.rename(moved)
            manifest.symlink_to(moved)
        elif scenario == "file-is-directory":
            sidecar.unlink()
            sidecar.mkdir()
        elif scenario == "symlink-data-root":
            moved = case / "moved-data"
            data_root.rename(moved)
            data_root.symlink_to(moved)
        elif scenario == "orphan":
            launcher.unlink()
        elif scenario == "bundle-symlinks":
            sidecar.unlink()
            sidecar.symlink_to(outside)

        env = os.environ.copy()
        env.update(HOME=str(case / "home"), XDG_CONFIG_HOME=str(case / "config"))
        for name in ("TERMINAL9_RESOURCE_ROOT", "TERMINAL9_SOURCE_ROOT",
                     "TERMINAL9_PLUGIN_DIR"):
            env.pop(name, None)
        result = subprocess.run(
            ["bash", "--noprofile", "--norc", "-c",
             'source "$1"; delete plugins; status=$?; '
             '[[ $2 == orphan ]] || declare -F bundle_loaded >/dev/null || exit 99; '
             'exit "$status"', "plugin-test", str(LOADER), scenario],
            env=env, input="1\nn\n" if scenario == "cancel" else "1\ny\n",
            capture_output=True, text=True,
        )
        assert outside.read_text() == "keep", scenario
        if scenario in ("orphan", "bundle-symlinks"):
            assert result.returncode == 0, (scenario, result.stderr)
            assert not launcher.exists()
            assert not manifest.exists()
            assert not sidecar.is_symlink() and not sidecar.exists()
            assert not resources.exists() and not data.exists()
        else:
            assert result.returncode not in (0, 99), (scenario, result.stderr)
            assert launcher.exists() and manifest.exists() and sidecar.exists()


def main():
    with tempfile.TemporaryDirectory(prefix="terminal9-plugins-") as temp:
        root = Path(temp)
        # Exercise plugin installation without prompting for a real password.
        verifier = plugin(root / "bin", "sudo", '#!/bin/sh\n[ "$#" = 1 ] && [ "$1" = -v ]\n')
        verifier.chmod(0o700)
        os.environ["PATH"] = f"{verifier.parent}:{os.environ['PATH']}"
        resource = root / "resource" / "plugins"
        source = root / "source" / "plugins"
        extra = root / "extra"
        user = root / "config" / "terminal9" / "plugins"

        plugin(resource, "10-resource.bash",
               'PLUGIN_ORDER="${PLUGIN_ORDER}R"; PLUGIN_VALUE=resource\n')
        plugin(source, "10-source.bash",
               'PLUGIN_ORDER="${PLUGIN_ORDER}S"; PLUGIN_VALUE=source\n')
        plugin(extra, "10-extra.bash",
               'PLUGIN_ORDER="${PLUGIN_ORDER}E"; PLUGIN_VALUE=extra\n')
        plugin(user, "10-user.bash",
               'PLUGIN_ORDER="${PLUGIN_ORDER}U"; PLUGIN_VALUE=user\n')
        plugin(resource, "override.bash", "PLUGIN_OVERRIDE=resource\n")
        plugin(user, "override.bash", "PLUGIN_OVERRIDE=user\n")

        ignored = plugin(root, "ignored.bash",
                         'PLUGIN_SYMLINK=loaded\n')
        (resource / "20-symlink.bash").symlink_to(ignored)
        (resource / "30-ignored.sh").write_text("PLUGIN_EXTENSION=loaded\n")

        env = os.environ.copy()
        env.update({
            "HOME": str(root / "home"),
            "XDG_CONFIG_HOME": str(root / "config"),
            "TERMINAL9_RESOURCE_ROOT": str(resource.parent),
            "TERMINAL9_SOURCE_ROOT": str(source.parent),
            "TERMINAL9_PLUGIN_DIR": str(extra),
            "PLUGIN_ORDER": "",
            "PLUGIN_VALUE": "",
            "PLUGIN_OVERRIDE": "",
        })
        output = run_loader(env)
        assert output == "RSEU|user|1|user", output

        env["TERMINAL9_PLUGIN_DIR"] = str(resource)
        output = run_loader(env)
        assert output == "RSU|user|1|user", output

        check = subprocess.run(
            ["bash", "--noprofile", "--norc", "-c",
             'source "$1"; [[ ! ${PLUGIN_SYMLINK-} && ! ${PLUGIN_EXTENSION-} ]]',
             "plugin-test", str(LOADER)],
            env=env, check=False,
        )
        assert check.returncode == 0

        test_persistent_install_and_delete(root / "persistent-test")
        test_updated_active_plugin_is_reloaded(root / "plugin-update-test")
        test_bundle_delete_removes_registered_artifacts(root / "bundle-test")
        test_bundle_manifest_rejects_path_traversal(root / "unsafe-test")
        test_bundle_cleanup_boundaries(root / "boundary-test")

    print("Terminal9 plugin loader tests passed")


if __name__ == "__main__":
    main()
