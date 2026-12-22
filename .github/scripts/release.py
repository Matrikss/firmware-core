#!/usr/bin/env python3

"""Select, verify and package firmware for an existing GitHub release."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile


# Buildable products such as Reference do not automatically qualify for release.
RELEASE_PRODUCTS = {"go", "oneopenair"}
MAX_RELEASE_LENGTH = 16
NUMBER = r"(?:0|[1-9][0-9]*)"
VERSION = rf"{NUMBER}\.{NUMBER}\.{NUMBER}"

# ESP-IDF places esp_app_desc_t after the image and first segment headers.
APP_DESC_OFFSET = 24 + 8
APP_DESC_MAGIC = 0xABCD5432
APP_DESC_PREFIX = struct.Struct("<I12x32s32s")


@dataclass(frozen=True)
class Release:
    product: str
    version: str
    target: str
    commit: str

    @property
    def project(self) -> str:
        return f"airgradient-{self.product}"

    @property
    def asset(self) -> str:
        return f"{self.project}-firmware-{self.version}.zip"


def parse_tag(tag: str) -> tuple[str, str]:
    product, _, version = tag.partition("-v")
    if product not in RELEASE_PRODUCTS:
        raise ValueError(f"Unknown release product: {product}")
    if len(version) > MAX_RELEASE_LENGTH or not re.fullmatch(VERSION, version):
        raise ValueError(f"Invalid release version in tag: {tag}")
    return product, version


def prepare_release(root: Path, tag: str, commit: str) -> Release:
    product, version = parse_tag(tag)

    def git(*args: str) -> str:
        return subprocess.check_output(["git", *args], cwd=root, text=True).strip()

    tag_commit = git("rev-parse", f"refs/tags/{tag}^{{commit}}")
    if git("rev-parse", "HEAD") != commit or tag_commit != commit:
        raise ValueError("Checkout and release tag must match the published commit")
    ancestry = subprocess.run(
        ["git", "merge-base", "--is-ancestor", commit, "refs/remotes/origin/main"],
        cwd=root,
    )
    if ancestry.returncode:
        raise ValueError("Release commit must be on main")

    lockfile = Path("products", product, "dependencies.lock")
    git("ls-files", "--error-unmatch", str(lockfile))
    changes = git("status", "--porcelain", "--untracked-files=no")
    if changes:
        raise ValueError(f"Release requires clean tracked files:\n{changes}")

    # Match the top-level target used by firmware-build.yml.
    lock = (root / lockfile).read_text(encoding="utf-8")
    targets = re.findall(r"^target: (esp32[a-z0-9]*)$", lock, re.MULTILINE)
    if len(targets) != 1:
        raise ValueError(f"Expected one ESP-IDF target in {lockfile}")
    return Release(product, version, targets[0], commit)


def package_release(build: Path, release: Release, output: Path) -> None:
    project = json.loads((build / "project_description.json").read_text(encoding="utf-8"))
    expected = {
        "project_name": release.project,
        "project_version": release.version,
        "target": release.target,
    }
    for key, value in expected.items():
        if project.get(key) != value:
            raise ValueError(f"Expected {key} {value}, got {project.get(key)}")

    app = f"{release.project}.bin"
    merged = f"{release.project}-merge.bin"
    images = (
        app,
        "ota_data_initial.bin",
        "bootloader/bootloader.bin",
        "partition_table/partition-table.bin",
    )
    flash = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    offsets = {name: int(offset, 0) for offset, name in flash["flash_files"].items()}
    factory = (build / merged).read_bytes()
    for name in images:
        image = (build / name).read_bytes()
        if not image or name not in offsets or not factory.startswith(image, offsets[name]):
            raise ValueError(f"Missing or mismatched factory image component: {name}")

    # Check the actual app in addition to CMake's intended version.
    magic, version, project_name = APP_DESC_PREFIX.unpack_from(
        factory, offsets[app] + APP_DESC_OFFSET
    )
    if (
        magic != APP_DESC_MAGIC
        or version.rstrip(b"\0") != release.version.encode()
        or project_name.rstrip(b"\0") != release.project.encode()
    ):
        raise ValueError("Embedded application descriptor does not match the release")

    manifest = {
        "product": release.product,
        "version": release.version,
        "target": release.target,
        "git_commit": release.commit,
        "esp_idf_version": project["git_revision"],
    }
    archive = output / release.asset
    with ZipFile(archive, "w", ZIP_DEFLATED) as bundle:
        for name in (*images, merged):
            bundle.write(build / name, name)
        bundle.writestr("manifest.json", json.dumps(manifest, indent=2) + "\n")

    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    (output / "SHA256SUMS").write_text(f"{digest}  {release.asset}\n", encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("prepare", "package"))
    args = parser.parse_args()
    root = Path.cwd()
    try:
        release = prepare_release(root, os.environ["RELEASE_TAG"], os.environ["GITHUB_SHA"])
        if args.action == "prepare":
            print(f"product={release.product}")
            print(f"target={release.target}")
            print(f"asset={release.asset}")
        else:
            build = root / "products" / release.product / "build"
            package_release(build, release, Path(os.environ["RUNNER_TEMP"]))
    except (KeyError, OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
        print(f"Release failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
