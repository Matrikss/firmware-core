#!/usr/bin/env python3

"""Exercise product release notes using local Git history and GitHub fixtures."""

from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from release_notes import affects_product, generate_notes


class ProductPathsTest(unittest.TestCase):
    def test_explicit_products_take_precedence_over_shared_files(self) -> None:
        shared = "components/sensors/driver.cpp"
        go = "products/go/tests/CMakeLists.txt"
        one = "products/oneopenair/main/app.cpp"
        reference = "products/reference/main/main.cpp"
        for paths, expected in (
            ([shared], {"go", "oneopenair"}),
            ([go, shared], {"go"}),
            ([one, shared], {"oneopenair"}),
            ([go, one, shared], {"go", "oneopenair"}),
            ([reference], set()),
            ([reference, shared], {"go", "oneopenair"}),
            ([reference, shared, go], {"go"}),
            ([reference, shared, one], {"oneopenair"}),
            ([".github/workflows/release.yml", "tools/build.py"], set()),
        ):
            with self.subTest(paths=paths):
                actual = {p for p in ("go", "oneopenair") if affects_product(p, paths)}
                self.assertEqual(actual, expected)


class ReleaseNotesTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.git("init", "--quiet", "-b", "main")
        self.git("config", "user.name", "CI Test")
        self.git("config", "user.email", "ci@example.com")
        self.git("commit", "--quiet", "--allow-empty", "-m", "initial")
        self.pulls = []
        self.releases = []

    def git(self, *args: str) -> str:
        return subprocess.check_output(["git", *args], cwd=self.root, text=True).strip()

    def merge(self, number: int, path: str) -> None:
        branch = f"feature-{number}"
        self.git("checkout", "-qb", branch)
        source = self.root / path
        source.parent.mkdir(parents=True, exist_ok=True)
        source.write_text(str(number))
        self.git("add", ".")
        self.git("commit", "--quiet", "-m", "change")
        self.git("checkout", "-q", "main")
        self.git("merge", "-q", "--no-ff", branch, "-m", "merge")
        self.pulls.append({
            "number": number,
            "title": f"Change {number}",
            "merge_commit_sha": self.git("rev-parse", "HEAD"),
        })

    def publish(self, tag: str, day: int) -> dict:
        self.git("tag", tag)
        release = {"tag_name": tag, "published_at": f"2026-01-{day:02}T00:00:00Z"}
        self.releases.append(release)
        return release

    def notes(self, current: dict) -> str:
        with patch("release_notes.github_rows", side_effect=[self.releases, self.pulls]):
            return generate_notes(self.root, "org/repo", "https://github.com/org/repo", current)

    def test_each_product_uses_its_own_published_history(self) -> None:
        self.merge(1, "products/go/main/app.cpp")
        self.publish("go-v1.0.0", 1)
        self.merge(2, "components/sensors/sensor.cpp")
        self.git("tag", "go-v1.0.1")  # Never published.
        self.publish("go-v01.0.2", 2)  # Malformed.
        self.merge(3, "products/oneopenair/main/app.cpp")
        one = self.publish("oneopenair-v0.1.0", 3)
        first = self.notes(one)
        self.assertIn("/pull/2)", first)
        self.assertIn("/pull/3)", first)
        self.assertNotIn("/pull/1)", first)
        self.assertNotIn("/compare/", first)

        self.merge(4, "products/go/main/app.cpp")
        go = self.publish("go-v1.1.0", 4)
        notes = self.notes(go)
        self.assertIn("/compare/go-v1.0.0...go-v1.1.0", notes)
        self.assertIn("/pull/2)", notes)
        self.assertIn("/pull/4)", notes)
        self.assertNotIn("/pull/1)", notes)
        self.assertNotIn("/pull/3)", notes)

    def test_later_and_unreachable_releases_cannot_change_a_rerun(self) -> None:
        self.publish("go-v1.0.0", 1)
        self.git("checkout", "-qb", "side")
        self.git("commit", "--quiet", "--allow-empty", "-m", "side")
        self.publish("go-v1.0.1", 2)
        self.git("checkout", "-q", "main")
        self.merge(5, ".github/workflows/release.yml")
        self.publish("go-v1.0.2", 4)
        self.merge(6, "products/reference/main/app.cpp")
        current = self.publish("go-v1.1.0", 3)
        notes = self.notes(current)
        self.assertIn("/compare/go-v1.0.0...go-v1.1.0", notes)
        self.assertIn("No merged pull requests", notes)

    def test_linear_merge_uses_full_pr_paths_and_escapes_title(self) -> None:
        current = self.publish("go-v1.0.0", 1)
        pull = {
            "number": 7,
            "title": "Fix [display](link)\nsecond line",
            "merge_commit_sha": self.git("rev-parse", "HEAD"),
        }
        files = [{"filename": "shared/new", "previous_filename": "products/go/old"}]
        with patch("release_notes.github_rows", side_effect=[[], [pull], files]):
            notes = generate_notes(self.root, "org/repo", "https://github.com/org/repo", current)
        self.assertIn(r"Fix \[display\](link) second line", notes)
        self.assertIn("[#7](https://github.com/org/repo/pull/7)", notes)


if __name__ == "__main__":
    unittest.main()
