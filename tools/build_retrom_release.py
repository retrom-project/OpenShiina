#!/usr/bin/env python3
"""Build and verify immutable OpenShiina browser release assets and their complete rebuildable source."""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tarfile
from pathlib import Path

from build_retrom_candidate import ROOT, digest, git, main as build_candidate

ASSETS = (
    "openshiina.mjs",
    "openshiina-worker.mjs",
    "openshiina.wasm",
    "audio-worklet.mjs",
    "font.ttf",
    "LICENSE",
    "FONT-OFL.txt",
    "THIRD-PARTY-NOTICES.md",
)
REPOSITORY = "https://github.com/retrom-project/OpenShiina"
BASELINE = "ee7eab118eb3eb7822d1e5407c52d2b0ae95619d"
TAG_RE = r"retrom-core-0\.9\.1\.1-r[1-9][0-9]*(-rc\.[1-9][0-9]*)?"
MAINT_BRANCH = "retrom/0.9.1.1"


def verify(output: Path) -> None:
    metadata = json.loads((output / "rpg-runtime-release.json").read_text(encoding="utf-8"))
    expected = set(ASSETS) | {"openshiina-source.tar.gz", "rpg-runtime-release.json"}
    if {p.name for p in output.iterdir()} != expected:
        raise ValueError("OPENSHIINA_RELEASE_FILE_SET_INVALID")
    if (
        metadata["schemaVersion"] != 1
        or metadata["repository"] != REPOSITORY
        or not re.fullmatch(TAG_RE, metadata["tag"])
        or metadata["adapterAbi"] != "openshiina-host-v1"
        or metadata["sourceCommits"] != {"engine": BASELINE}
    ):
        raise ValueError("OPENSHIINA_RELEASE_IDENTITY_INVALID")
    rows = metadata["files"] + [metadata["sourceArchive"]]
    if len(rows) != len(ASSETS) + 1 or {r["filename"] for r in rows} != expected - {"rpg-runtime-release.json"}:
        raise ValueError("OPENSHIINA_RELEASE_MANIFEST_INVALID")
    for row in rows:
        path = output / row["filename"]
        if path.stat().st_size != row["sizeBytes"] or digest(path) != row["sha256"]:
            raise ValueError("OPENSHIINA_RELEASE_HASH_MISMATCH: " + row["filename"])
    with tarfile.open(output / "openshiina-source.tar.gz") as archive:
        names = archive.getnames()
        if (
            len(names) != len(set(names))
            or any(
                ".." in Path(name).parts or name.startswith("/") or not name.startswith("OpenShiina/")
                for name in names
            )
        ):
            raise ValueError("OPENSHIINA_SOURCE_ARCHIVE_INVALID")
        identity = json.load(archive.extractfile("OpenShiina/.retrom-source.json"))
        rows_digest = hashlib.sha256(
            json.dumps(identity["rows"], sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()
        ).hexdigest()
        if identity["commit"] != metadata["commit"] or rows_digest != metadata["sourceTreeSha256"]:
            raise ValueError("OPENSHIINA_SOURCE_IDENTITY_MISMATCH")
        for required in (
            "platform/retrom/wasm/CMakeLists.txt",
            "platform/retrom/package.json",
            "platform/retrom/package-lock.json",
            "RETROM.md",
            "retrom-fork.json",
            "tools/build_retrom_candidate.py",
            "tools/build_retrom_release.py",
        ):
            if "OpenShiina/" + required not in names:
                raise ValueError("OPENSHIINA_REBUILD_INPUT_MISSING: " + required)
    print(
        json.dumps(
            {
                "verified": True,
                "tag": metadata["tag"],
                "commit": metadata["commit"],
                "sourceArchiveSha256": metadata["sourceArchive"]["sha256"],
            }
        )
    )


def main() -> None:
    output = Path(sys.argv[1]).resolve()
    if sys.argv[2:] == ["--verify"]:
        verify(output)
        return
    tag = sys.argv[2]
    if git("status", "--porcelain"):
        raise ValueError("OPENSHIINA_CLEAN_SOURCE_REQUIRED")
    if not re.fullmatch(TAG_RE, tag):
        raise ValueError("OPENSHIINA_RELEASE_TAG_INVALID")
    subprocess.run(["git", "merge-base", "--is-ancestor", BASELINE, "HEAD"], cwd=ROOT, check=True)
    if "--check" not in sys.argv:
        reference = os.environ.get("RETROM_RELEASE_TAG_REF", "refs/tags/" + tag)
        if reference not in ("refs/tags/" + tag, "refs/retrom-release/" + tag):
            raise ValueError("OPENSHIINA_RELEASE_TAG_REF_INVALID")
        if git("cat-file", "-t", reference) != "tag" or git("rev-list", "-n", "1", reference) != git("rev-parse", "HEAD"):
            raise ValueError("OPENSHIINA_ANNOTATED_TAG_REQUIRED")
        subprocess.run(["git", "merge-base", "--is-ancestor", "HEAD", MAINT_BRANCH], cwd=ROOT, check=True)
    sys.argv = [sys.argv[0], str(output)]
    build_candidate()
    candidate = json.loads((output / "retrom-core-candidate.json").read_text(encoding="utf-8"))
    (output / "retrom-core-candidate.json").unlink()
    row = lambda name: {"filename": name, "sizeBytes": (output / name).stat().st_size, "sha256": digest(output / name)}
    metadata = {
        "schemaVersion": 1,
        "repository": REPOSITORY,
        "tag": tag,
        "commit": candidate["commit"],
        "adapterAbi": candidate["adapterAbi"],
        "sourceCommits": {"engine": BASELINE},
        "sourceTreeSha256": candidate["sourceTreeSha256"],
        "files": [row(name) for name in ASSETS],
        "sourceArchive": row("openshiina-source.tar.gz"),
        "build": {
            "emsdk": "6.0.9",
            "node": "24.15.0",
            "esbuild": "0.27.0",
        },
    }
    (output / "rpg-runtime-release.json").write_text(
        json.dumps(metadata, sort_keys=True, indent=2) + "\n", encoding="utf-8"
    )
    verify(output)


if __name__ == "__main__":
    main()
