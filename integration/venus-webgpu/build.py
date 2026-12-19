#!/usr/bin/env python3
"""Build a side-by-side Mesa Venus ICD for browser GPU acceleration."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

VERSION = "26.3.2"
ARCHIVE_SHA = "a517285df253e605b5f5cb3ed600c2b2d44540e32ce46aa118d244bec89b103d"
PROTOCOL_COMMIT = "ca19b6358d7cc491bc3e4de76f04c6700876a8fa"
PROTOCOL_REMOTE = "https://gitlab.freedesktop.org/virgl/venus-protocol.git"
PATCH = Path(__file__).with_name(f"mesa-{VERSION}.patch").resolve()


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(*command, cwd):
    subprocess.run(command, cwd=cwd, check=True)


def build(archive, output, jobs):
    archive = archive.resolve(strict=True)
    if sha(archive) != ARCHIVE_SHA:
        raise ValueError(f"Mesa {VERSION} archive SHA-256 mismatch")
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    source = output / f"mesa-{VERSION}"
    with tarfile.open(archive, "r:xz") as tar:
        tar.extractall(output, filter="data")
    run("git", "apply", "--check", str(PATCH), cwd=source)
    run("git", "apply", str(PATCH), cwd=source)
    protocol = source / "subprojects/venus-protocol-1.1.3"
    protocol.mkdir()
    run("git", "init", "--quiet", cwd=protocol)
    run("git", "fetch", "--quiet", "--depth", "1", PROTOCOL_REMOTE, PROTOCOL_COMMIT,
        cwd=protocol)
    run("git", "checkout", "--quiet", "--detach", PROTOCOL_COMMIT, cwd=protocol)

    work = output / "build"
    meson = (sys.executable, "-m", "mesonbuild.mesonmain")
    run(*meson, "setup", str(work), str(source), "--wrap-mode=nodownload",
        "-Dbuildtype=release", "-Dplatforms=wayland", "-Dgallium-drivers=[]",
        "-Dvulkan-drivers=virtio", "-Dvulkan-layers=[]", "-Dopengl=false",
        "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled", "-Dllvm=disabled",
        "-Dvideo-codecs=[]", "-Dbuild-tests=false", "-Dvalgrind=disabled",
        "-Dlibunwind=disabled", "-Ddisplay-info=disabled", cwd=source)
    relative = "src/virtio/vulkan/libvulkan_virtio.so"
    run("ninja", "-C", str(work), "-j", str(jobs), relative, cwd=source)
    prefix = output / "prefix"
    prefix.mkdir()
    driver = prefix / "libvulkan_virtio.so"
    shutil.copy2(work / relative, driver)
    symbols = subprocess.check_output(["readelf", "--dyn-syms", "--wide", driver], text=True)
    newer_wayland_symbols = {
        "wl_fixes_interface",
        "wl_display_create_queue_with_name",
        "wl_display_dispatch_queue_timeout",
    }
    for row in symbols.splitlines():
        columns = row.split()
        if (len(columns) >= 8 and columns[4] == "GLOBAL" and columns[6] == "UND"
                and columns[7].split("@")[0] in newer_wayland_symbols):
            raise ValueError(f"Venus requires a newer Wayland runtime: {columns[7]}")
    shutil.copytree(source / "licenses", prefix / "mesa-licenses")
    icd = prefix / "virtio_icd.json"
    icd.write_text(json.dumps({
        "file_format_version": "1.0.0",
        "ICD": {"library_path": "./libvulkan_virtio.so", "api_version": "1.4.0"},
    }, indent=2) + "\n", encoding="utf-8")
    (prefix / "build-manifest.json").write_text(json.dumps({
        "mesa_version": VERSION,
        "wayland_client_abi": "1.22",
        "mesa_archive_sha256": ARCHIVE_SHA,
        "venus_protocol_commit": PROTOCOL_COMMIT,
        "patch_sha256": sha(PATCH),
        "files": {path.name: sha(path) for path in (driver, icd)},
    }, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    build(args.archive, args.output, args.jobs)


if __name__ == "__main__":
    main()
