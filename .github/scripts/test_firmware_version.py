#!/usr/bin/env python3

"""Exercise the firmware version resolver with real Git tags and CMake."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


RESOLVER = Path(__file__).resolve().parents[2] / "cmake/firmware_version.cmake"


class FirmwareVersionTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.repo = self.root / "repo"
        (self.repo / "cmake").mkdir(parents=True)
        shutil.copy(RESOLVER, self.repo / "cmake")
        (self.repo / "resolve.cmake").write_text(
            """cmake_minimum_required(VERSION 3.16)
include(cmake/firmware_version.cmake)
ag_resolve_firmware_version(${PRODUCT} ${MODE})
file(WRITE "../version.txt" "${PROJECT_VER}")
""",
            encoding="utf-8",
        )
        self.git("init", "--quiet")
        self.git("config", "user.email", "ci@example.com")
        self.git("config", "user.name", "CI Test")
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "initial")

    def git(self, *args: str) -> str:
        return subprocess.check_output(["git", *args], cwd=self.repo, text=True).strip()

    def short_head(self) -> str:
        return self.git("rev-parse", "HEAD")[:7]

    def version(self, product: str, mode: str = "") -> str:
        subprocess.run(
            ["cmake", f"-DPRODUCT={product}", f"-DMODE={mode}", "-P", "resolve.cmake"],
            cwd=self.repo,
            check=True,
            stdout=subprocess.DEVNULL,
        )
        return (self.root / "version.txt").read_text(encoding="utf-8")

    def test_source_archive_without_git_metadata(self) -> None:
        (self.repo / ".git").rename(self.root / "metadata")
        self.assertEqual(self.version("go"), "0.0.0-unknown")

    def test_products_can_release_at_the_same_commit(self) -> None:
        self.git("tag", "go-v1.4.0")
        self.git("tag", "-a", "oneopenair-v0.1.0", "-m", "OneOpenAir")
        self.assertEqual(self.version("go"), "1.4.0")
        self.assertEqual(self.version("oneopenair"), "0.1.0")

    def test_other_products_tags_do_not_change_the_base_version(self) -> None:
        self.git("tag", "go-v1.4.0")
        self.assertEqual(self.version("oneopenair"), f"0.0.0-g{self.short_head()}")
        self.git("commit", "--quiet", "--allow-empty", "-m", "next")
        self.git("tag", "oneopenair-v0.1.0")
        self.assertEqual(self.version("go"), f"1.4.0-g{self.short_head()}")

    def test_reference_ignores_even_its_own_tags(self) -> None:
        self.git("tag", "reference-v1.0.0")
        self.assertEqual(
            self.version("reference", "DEVELOPMENT_ONLY"),
            f"0.0.0-g{self.short_head()}",
        )

    def test_malformed_tag_cannot_be_split_into_valid_tags(self) -> None:
        self.git("tag", "go-v2.0.0;extra")
        self.assertEqual(self.version("go"), f"0.0.0-g{self.short_head()}")

    def test_invalid_tags_do_not_hide_a_reachable_release(self) -> None:
        self.git("tag", "go-v1.4.0")
        self.git("commit", "--quiet", "--allow-empty", "-m", "next")
        invalid = ("01.0.0", "2.00.1", "2.1.00", "2.1", "2.0.0-rc1", "1234567890123.0.0")
        for version in invalid:
            self.git("tag", f"go-v{version}")
        self.assertEqual(self.version("go"), f"1.4.0-g{self.short_head()}")

    def test_dirty_tag_uses_the_full_31_character_budget(self) -> None:
        self.git("tag", "go-v123456789012.0.0")
        expected = f"123456789012.0.0-g{self.short_head()}-dirty"
        untracked = self.repo / "untracked"
        untracked.touch()
        self.assertEqual(self.version("go"), expected)
        untracked.unlink()
        with (self.repo / "resolve.cmake").open("a", encoding="utf-8") as script:
            script.write("# tracked change\n")
        self.assertEqual(self.version("go"), expected)


if __name__ == "__main__":
    unittest.main()
