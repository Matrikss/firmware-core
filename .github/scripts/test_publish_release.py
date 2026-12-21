#!/usr/bin/env python3

"""Exercise the publisher against local files and a simulated GitHub CLI."""

from __future__ import annotations

import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import call, patch

from publish_release import publish_release


class PublishReleaseTest(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.bundle = Path(directory.name)
        self.tag = "go-v1.5.0"
        self.asset = "airgradient-go-firmware-1.5.0.zip"
        self.commit = "a" * 40
        self.release = {"id": 123, "body": None, "assets": []}
        self.live_commit = self.commit
        data = b"firmware bundle"
        (self.bundle / self.asset).write_bytes(data)
        (self.bundle / "SHA256SUMS").write_text(
            f"{hashlib.sha256(data).hexdigest()}  {self.asset}\n"
        )
        self.notes = self.bundle / "release-notes.md"
        self.notes.write_text("Generated notes")

        reads = patch("publish_release.subprocess.check_output")
        writes = patch("publish_release.subprocess.run")
        self.read = reads.start()
        self.write = writes.start()
        self.addCleanup(reads.stop)
        self.addCleanup(writes.stop)
        self.upload = call(
            ["gh", "release", "upload", self.tag, self.asset, "SHA256SUMS"],
            cwd=self.bundle,
            check=True,
        )

    def publish(self) -> None:
        self.read.side_effect = [json.dumps(self.release), self.live_commit + "\n"]
        publish_release(self.bundle, "org/repo", self.tag, 123, self.commit, self.asset)

    def test_fills_empty_notes_and_uploads_both_assets(self) -> None:
        self.publish()
        self.assertEqual(
            self.read.call_args_list,
            [
                call(["gh", "api", f"repos/org/repo/releases/tags/{self.tag}"]),
                call(
                    ["gh", "api", f"repos/org/repo/commits/{self.tag}", "--jq", ".sha"],
                    text=True,
                ),
            ],
        )
        edit = call(
            [
                "gh", "api", "--method", "PATCH", "repos/org/repo/releases/123",
                "--field", "body=@release-notes.md", "--silent",
            ],
            cwd=self.bundle,
            check=True,
        )
        self.assertEqual(self.write.call_args_list, [edit, self.upload])

    def test_rejects_replaced_release(self) -> None:
        self.release["id"] = 456
        with self.assertRaisesRegex(ValueError, "Release changed"):
            self.publish()
        self.write.assert_not_called()

    def test_rejects_moved_tag(self) -> None:
        self.live_commit = "b" * 40
        with self.assertRaisesRegex(ValueError, "Tag moved"):
            self.publish()
        self.write.assert_not_called()

    def test_preserves_notes_entered_during_build(self) -> None:
        self.release["body"] = "Edited during the build"
        self.publish()
        self.assertEqual(self.write.call_args_list, [self.upload])

    def test_allows_manual_notes_without_a_generated_file(self) -> None:
        self.notes.unlink()
        self.release["body"] = "Written before publication"
        self.publish()
        self.assertEqual(self.write.call_args_list, [self.upload])

    def test_existing_zip_blocks_both_writes(self) -> None:
        self.release["assets"] = [{"name": self.asset}]
        with self.assertRaisesRegex(ValueError, "already has"):
            self.publish()
        self.write.assert_not_called()

    def test_existing_checksum_blocks_both_writes(self) -> None:
        self.release["assets"] = [{"name": "SHA256SUMS"}]
        with self.assertRaisesRegex(ValueError, "already has"):
            self.publish()
        self.write.assert_not_called()

    def test_corrupt_bundle_fails_before_contacting_github(self) -> None:
        (self.bundle / self.asset).write_bytes(b"corrupt")
        with self.assertRaisesRegex(ValueError, "Checksum"):
            self.publish()
        self.read.assert_not_called()
        self.write.assert_not_called()

    def test_checksum_for_another_filename_is_rejected(self) -> None:
        sums = self.bundle / "SHA256SUMS"
        sums.write_text(sums.read_text().replace(self.asset, "another.zip"))
        with self.assertRaisesRegex(ValueError, "Checksum"):
            self.publish()
        self.write.assert_not_called()

    def test_failed_notes_update_stops_upload(self) -> None:
        self.write.side_effect = subprocess.CalledProcessError(1, "gh")
        with self.assertRaises(subprocess.CalledProcessError):
            self.publish()
        self.write.assert_called_once()
        self.assertIn("PATCH", self.write.call_args.args[0])


if __name__ == "__main__":
    unittest.main()
