#!/usr/bin/env python3

"""Test release selection and packaging without publishing to GitHub."""

from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import tempfile
import unittest
from dataclasses import replace
from pathlib import Path
from zipfile import ZipFile

from release import Release, package_release, parse_tag, prepare_release


class PrepareReleaseTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.git("init", "--quiet")
        self.git("config", "user.name", "CI Test")
        self.git("config", "user.email", "ci@example.com")
        for product in ("go", "oneopenair"):
            lock = self.root / "products" / product / "dependencies.lock"
            lock.parent.mkdir(parents=True)
            lock.write_text("target: esp32c5\n", encoding="utf-8")
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "initial")
        self.commit = self.git("rev-parse", "HEAD")
        self.git("update-ref", "refs/remotes/origin/main", self.commit)
        self.git("tag", "go-v1.5.0")
        self.git("tag", "-a", "oneopenair-v0.1.0", "-m", "OneOpenAir")

    def git(self, *args: str) -> str:
        return subprocess.check_output(["git", *args], cwd=self.root, text=True).strip()

    def test_tag_selects_one_product_even_when_main_moves_forward(self) -> None:
        self.git("commit", "--quiet", "--allow-empty", "-m", "next")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("checkout", "--quiet", "--detach", self.commit)
        for product, version in (("go", "1.5.0"), ("oneopenair", "0.1.0")):
            release = prepare_release(self.root, f"{product}-v{version}", self.commit)
            self.assertEqual(release, Release(product, version, "esp32c5", self.commit))
            self.assertEqual(release.asset, f"airgradient-{product}-firmware-{version}.zip")

    def test_rejects_invalid_or_unregistered_tags(self) -> None:
        for tag in (
            "reference-v1.0.0",
            "unknown-v1.0.0",
            "v1.0.0",
            "go-v01.0.0",
            "go-v1.2",
            "go-v1.2.3-rc1",
            "oneopenair-v1234567890123.0.0",
        ):
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                parse_tag(tag)

    def test_rejects_commit_outside_main(self) -> None:
        self.git("commit", "--quiet", "--allow-empty", "-m", "unmerged")
        self.git("tag", "go-v1.5.1")
        with self.assertRaisesRegex(ValueError, "on main"):
            prepare_release(self.root, "go-v1.5.1", self.git("rev-parse", "HEAD"))

    def test_rejects_tag_moved_after_publication(self) -> None:
        self.git("commit", "--quiet", "--allow-empty", "-m", "next")
        self.git("tag", "go-v1.5.1")
        self.git("checkout", "--quiet", "--detach", self.commit)
        with self.assertRaisesRegex(ValueError, "published commit"):
            prepare_release(self.root, "go-v1.5.1", self.commit)

    def test_rejects_lockfile_change_and_other_tracked_changes(self) -> None:
        for product in ("go", "oneopenair"):
            lock = self.root / "products" / product / "dependencies.lock"
            lock.write_text("target: esp32c3\n", encoding="utf-8")
            with self.subTest(product=product), self.assertRaisesRegex(ValueError, "tracked"):
                prepare_release(self.root, "go-v1.5.0", self.commit)
            lock.write_text("target: esp32c5\n", encoding="utf-8")

    def test_requires_target_in_selected_product_lockfile(self) -> None:
        lock = self.root / "products/oneopenair/dependencies.lock"
        lock.write_text("version: 2.0.0\n", encoding="utf-8")
        self.git("commit", "--quiet", "-am", "incomplete lockfile")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("tag", "oneopenair-v0.1.1")
        with self.assertRaisesRegex(ValueError, "ESP-IDF target"):
            prepare_release(self.root, "oneopenair-v0.1.1", self.git("rev-parse", "HEAD"))


class PackageReleaseTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.build = self.root / "build"
        self.release = Release("go", "1.5.0", "esp32c5", "a" * 40)
        self.asset = self.root / self.release.asset
        self.images = {
            "bootloader/bootloader.bin": b"boot",
            "partition_table/partition-table.bin": b"table",
            "ota_data_initial.bin": b"ota",
            "airgradient-go.bin": struct.pack(
                "<32xI12x32s32s", 0xABCD5432, b"1.5.0", b"airgradient-go"
            ),
        }
        offsets = {}
        factory = bytearray()
        for name, image in self.images.items():
            path = self.build / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(image)
            offsets[hex(len(factory))] = name
            factory.extend(image)
        self.merged = self.build / "airgradient-go-merge.bin"
        self.merged.write_bytes(factory)
        (self.build / "flasher_args.json").write_text(json.dumps({"flash_files": offsets}))
        project = {
            "project_name": "airgradient-go",
            "project_version": "1.5.0",
            "target": "esp32c5",
            "git_revision": "v5.5.6",
        }
        (self.build / "project_description.json").write_text(json.dumps(project))

    def test_preserves_existing_bundle_layout_and_contents(self) -> None:
        package_release(self.build, self.release, self.root)
        with ZipFile(self.asset) as bundle:
            images = {*self.images, self.merged.name}
            self.assertEqual(set(bundle.namelist()), images | {"manifest.json"})
            for name in images:
                self.assertEqual(bundle.read(name), (self.build / name).read_bytes())

    def test_manifest_and_checksum_identify_the_completed_bundle(self) -> None:
        package_release(self.build, self.release, self.root)
        with ZipFile(self.asset) as bundle:
            self.assertEqual(
                json.loads(bundle.read("manifest.json")),
                {
                    "product": "go",
                    "version": "1.5.0",
                    "target": "esp32c5",
                    "git_commit": "a" * 40,
                    "esp_idf_version": "v5.5.6",
                },
            )
        digest = hashlib.sha256(self.asset.read_bytes()).hexdigest()
        self.assertEqual(
            (self.root / "SHA256SUMS").read_text(), f"{digest}  {self.asset.name}\n"
        )

    def test_rejects_wrong_target_or_version(self) -> None:
        for release in (
            replace(self.release, target="esp32c3"),
            replace(self.release, version="1.5.1"),
        ):
            with self.subTest(release=release), self.assertRaises(ValueError):
                package_release(self.build, release, self.root)

    def test_rejects_wrong_embedded_version_even_when_metadata_matches(self) -> None:
        for path in (self.merged, self.build / "airgradient-go.bin"):
            path.write_bytes(path.read_bytes().replace(b"1.5.0", b"1.4.0"))
        with self.assertRaisesRegex(ValueError, "descriptor"):
            package_release(self.build, self.release, self.root)
        self.assertFalse(self.asset.exists())

    def test_rejects_incomplete_factory_image(self) -> None:
        self.merged.write_bytes(self.merged.read_bytes()[:-1])
        with self.assertRaisesRegex(ValueError, "factory image"):
            package_release(self.build, self.release, self.root)
        self.assertFalse(self.asset.exists())


if __name__ == "__main__":
    unittest.main()
