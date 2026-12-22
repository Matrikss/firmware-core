#!/usr/bin/env python3

"""Generate GitHub release notes from merged PRs in one product's history."""

from __future__ import annotations

import json
import os
import re
import subprocess
from pathlib import Path

from release import RELEASE_PRODUCTS, parse_tag
from select_builds import read_changed_paths


def github_rows(endpoint: str, query: str) -> list[dict]:
    # Keep only the required fields, one JSON object per line across all pages.
    result = subprocess.check_output(
        ["gh", "api", "--paginate", endpoint, "--jq", f".[] | {query} | @json"],
        text=True,
    )
    return [json.loads(line) for line in result.split("\n") if line]


def previous_tag(root: Path, current: dict, releases: list[dict]) -> str | None:
    product, _ = parse_tag(current["tag_name"])
    reachable = subprocess.check_output(
        ["git", "tag", "--merged", "HEAD", "--list", f"{product}-v*"],
        cwd=root,
        text=True,
    ).splitlines()
    for release in sorted(releases, key=lambda row: row["published_at"], reverse=True):
        tag = release["tag_name"]
        if tag == current["tag_name"] or tag not in reachable:
            continue
        if release["published_at"] >= current["published_at"]:
            continue
        try:
            parse_tag(tag)
        except ValueError:
            continue
        return tag
    return None


def affects_product(product: str, paths: list[str]) -> bool:
    products = set()
    shared = False
    for path in paths:
        parts = path.split("/", 2)
        if len(parts) == 3 and parts[0] == "products":
            products.add(parts[1])
        elif path.startswith("components/"):
            shared = True
    products.intersection_update(RELEASE_PRODUCTS)
    return product in products if products else shared


def changed_paths(root: Path, repo: str, pr: dict, parents: list[str]) -> list[str]:
    if len(parents) > 1:
        # Compare a merge with its base parent, including both sides of renames.
        return read_changed_paths(root, parents[0], pr["merge_commit_sha"])

    # A rebased PR can span more than the single commit recorded by GitHub.
    files = github_rows(
        f"repos/{repo}/pulls/{pr['number']}/files?per_page=100",
        "{filename, previous_filename}",
    )
    return [name for file in files for name in file.values() if name]


def generate_notes(root: Path, repo: str, url: str, current: dict) -> str:
    tag = current["tag_name"]
    product, _ = parse_tag(tag)
    releases = github_rows(
        f"repos/{repo}/releases?per_page=100",
        "select(.draft == false) | {tag_name, published_at}",
    )
    previous = previous_tag(root, current, releases)
    revision = f"refs/tags/{previous}..HEAD" if previous else "HEAD"
    commits = subprocess.check_output(
        ["git", "rev-list", "--parents", revision], cwd=root, text=True
    )
    pulls = github_rows(
        f"repos/{repo}/pulls?state=closed&per_page=100",
        "select(.merged_at != null) | {number, title, merge_commit_sha}",
    )
    by_commit = {pr["merge_commit_sha"]: pr for pr in pulls}
    changes = []
    for line in commits.splitlines():
        sha, *parents = line.split()
        pr = by_commit.get(sha)
        if not pr:
            continue
        if not affects_product(product, changed_paths(root, repo, pr, parents)):
            continue
        title = " ".join(pr["title"].split())
        title = re.sub(r"([\\`*_\[\]<>])", r"\\\1", title)
        number = pr["number"]
        changes.append(f"- {title} ([#{number}]({url}/pull/{number}))")

    lines = ["## What's Changed", ""]
    lines.extend(changes or ["No merged pull requests matched this product."])
    if previous:
        lines.extend(["", f"[Compare {previous}...{tag}]({url}/compare/{previous}...{tag})"])
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))
    repo = os.environ["GITHUB_REPOSITORY"]
    url = f"{os.environ['GITHUB_SERVER_URL']}/{repo}"
    notes = generate_notes(Path.cwd(), repo, url, event["release"])
    (Path(os.environ["RUNNER_TEMP"]) / "release-notes.md").write_text(notes, encoding="utf-8")
