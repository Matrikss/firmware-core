#!/usr/bin/env python3

"""Verify a downloaded firmware bundle and attach it to its published release."""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path


def publish_release(
    bundle: Path, repo: str, tag: str, release_id: int, commit: str, asset: str
) -> None:
    # Only the ZIP produced for this release may satisfy the checksum.
    if Path(asset).name != asset or not asset.endswith(".zip"):
        raise ValueError("Expected a firmware ZIP filename")
    digest = hashlib.sha256((bundle / asset).read_bytes()).hexdigest()
    if (bundle / "SHA256SUMS").read_text(encoding="utf-8") != f"{digest}  {asset}\n":
        raise ValueError(f"Checksum verification failed for {asset}")

    response = subprocess.check_output(["gh", "api", f"repos/{repo}/releases/tags/{tag}"])
    release = json.loads(response)
    if release["id"] != release_id:
        raise ValueError("Release changed during the build")
    current_commit = subprocess.check_output(
        ["gh", "api", f"repos/{repo}/commits/{tag}", "--jq", ".sha"], text=True
    ).strip()
    if current_commit != commit:
        raise ValueError("Tag moved during the build")

    existing = {item["name"] for item in release["assets"]}
    if existing.intersection({asset, "SHA256SUMS"}):
        raise ValueError("Release already has a firmware bundle or checksum file")

    # A maintainer may have edited the release since the build started.
    notes = bundle / "release-notes.md"
    if not release["body"] and notes.is_file() and notes.stat().st_size:
        subprocess.run(
            [
                "gh", "api", "--method", "PATCH", f"repos/{repo}/releases/{release_id}",
                "--field", "body=@release-notes.md", "--silent",
            ],
            cwd=bundle,
            check=True,
        )
    subprocess.run(
        ["gh", "release", "upload", tag, asset, "SHA256SUMS"], cwd=bundle, check=True
    )


def main() -> int:
    try:
        publish_release(
            Path("bundle"),
            os.environ["GH_REPO"],
            os.environ["RELEASE_TAG"],
            int(os.environ["RELEASE_ID"]),
            os.environ["GITHUB_SHA"],
            os.environ["ASSET"],
        )
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"Publication failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
