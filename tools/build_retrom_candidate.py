#!/usr/bin/env python3
"""Build the fixed OpenShiina Web ABI candidate and deterministic corresponding source archive."""
from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FONT_COMMIT = "a85815a42757630ce188fdad368c2dfc444d4773"
FONT_SHA = "a3041811a78c361b1de50f953c805e0244951c21c5bd412f7232ef0d899af0da"
FONT_LICENSE_SHA = "1c05c68c34f9708415aada51f17e1b0092d2cea709bf4a94cd38114f9e73d7d9"


def run(*args, **kwargs):
    return subprocess.run(args, cwd=ROOT, check=True, **kwargs)


def git(*args) -> str:
    if not (ROOT / ".git").exists():
        identity = json.loads((ROOT / ".retrom-source.json").read_text(encoding="utf-8"))
        dirty = identity["dirty"] or source_rows() != identity["rows"]
        return {
            ("branch", "--show-current"): identity["branch"],
            ("rev-parse", "HEAD"): identity["commit"],
            ("status", "--porcelain"): "modified source snapshot" if dirty else "",
        }[args]
    return subprocess.check_output(["git", *args], cwd=ROOT).decode().strip()


def digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def sources() -> list[str]:
    if not (ROOT / ".git").exists():
        return json.loads((ROOT / ".retrom-source.json").read_text(encoding="utf-8"))["files"]
    raw = git("ls-files", "--cached", "--others", "--exclude-standard", "-z")
    return sorted(set(raw.split("\0")) - {""})


def source_rows() -> list[dict]:
    rows = {} if (ROOT / ".git").exists() else {
        r["path"]: r for r in json.loads((ROOT / ".retrom-source.json").read_text(encoding="utf-8"))["rows"]
    }
    for name in sources():
        path = ROOT / name
        if path.is_file():
            rows[name] = {
                "path": name,
                "mode": "100755" if path.stat().st_mode & 0o111 else "100644",
                "sha256": digest(path),
            }
        else:
            rows.pop(name, None)
    return [rows[name] for name in sorted(rows)]


def tree_digest() -> str:
    payload = json.dumps(source_rows(), sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()
    return hashlib.sha256(payload).hexdigest()


def find_existing_font(filename: str, expected_sha: str) -> Path | None:
    alt_names = [filename]
    if filename == "NotoSansSC.ttf":
        alt_names.append("font.ttf")
    elif filename == "OFL.txt":
        alt_names.append("FONT-OFL.txt")
    for parent in ROOT.parents:
        for rel in (
            "project/retrom-core/SystemNNN-Emberfall/dist/retrom-inputs/font",
            "project/retrom-core/ethornell-rs/dist/retrom-inputs/font",
            "project/retrom-core/siglus_rs/dist/retrom-inputs/font",
            "project/retrom-core/yuris-kernel/dist/retrom-inputs/font",
        ):
            for name in alt_names:
                cand = parent / rel / name
                if cand.is_file() and digest(cand) == expected_sha:
                    return cand
        chunks = parent / ".cache/runtime-providers/chunks"
        if chunks.is_dir():
            for name in alt_names:
                for cand in sorted(chunks.glob(f"*/*/*/{name}")):
                    if cand.is_file() and digest(cand) == expected_sha:
                        return cand
    return None


def fetch_verified(url: str, path: Path, expected: str):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        existing = find_existing_font(path.name, expected)
        if existing is not None:
            shutil.copyfile(existing, path)
        else:
            with urllib.request.urlopen(url, timeout=60) as response:
                path.write_bytes(response.read())
    if digest(path) != expected:
        raise ValueError("OPENSHIINA_BUILD_INPUT_HASH_MISMATCH:" + path.name)


def resolve_tool_env() -> dict[str, str]:
    env = dict(os.environ)
    env["SOURCE_DATE_EPOCH"] = "0"
    env["ZERO_AR_DATE"] = "1"
    extra_paths: list[str] = []

    emsdk_root = env.get("EMSDK")
    if not emsdk_root:
        for parent in ROOT.parents:
            for rel in (
                "tools/kirikiroid2-runtime-linux-x64/emsdk-6.0.9",
                "tools/emsdk-6.0.9-linux-x64",
            ):
                cand = parent / rel
                if (cand / "upstream/emscripten/emcmake").is_file():
                    emsdk_root = str(cand)
                    break
            if emsdk_root:
                break
    if emsdk_root:
        emsdk_path = Path(emsdk_root)
        env["EMSDK"] = str(emsdk_path)
        env["EM_CONFIG"] = str(emsdk_path / ".emscripten")
        for sub in ("upstream/emscripten", "upstream/bin"):
            p = emsdk_path / sub
            if p.is_dir():
                extra_paths.append(str(p))

    for parent in ROOT.parents:
        cmake_bin = parent / "tools/cmake-3.31.6-linux-x64/bin"
        if (cmake_bin / "cmake").is_file():
            extra_paths.append(str(cmake_bin))
            break

    if extra_paths:
        env["PATH"] = ":".join(extra_paths) + ":" + env.get("PATH", "")
    return env


def verify_no_native_browser_dialogs() -> None:
    forbidden = re.compile(r"\b(?:window\.|globalThis\.|self\.)?(?:alert|confirm|prompt)\s*\(")
    for path in sorted((ROOT / "platform/retrom").glob("*.mjs")):
        if path.name.endswith(".test.mjs"):
            continue
        text = path.read_text(encoding="utf-8")
        if forbidden.search(text):
            raise ValueError("OPENSHIINA_NATIVE_BROWSER_DIALOG_FORBIDDEN:" + path.name)


def build_input(name: str) -> bool:
    if name.startswith(("platform/retrom/node_modules/", "build/", "dist/")):
        return False
    return (
        name.startswith((
            "native/CMakeLists.txt",
            "native/include/",
            "native/src/",
            "native/third_party/",
            "src/OpenShiina.Core/Data/Formats.Json",
            "src/OpenShiina.Core/Data/ScnOps/",
            "platform/retrom/",
            "tools/build_retrom_",
            ".github/rpg-runtime/",
        ))
        or name in {
            "LICENSE",
            "THIRD-PARTY-NOTICES.md",
            "retrom-fork.json",
            "RETROM.md",
            "AGENTS.md",
            "README.md",
        }
    )


def write_source_archive(output: Path):
    files = [name for name in sources() if build_input(name) and (ROOT / name).is_file()]
    rows = source_rows()
    identity = {
        "files": files,
        "rows": rows,
        "branch": git("branch", "--show-current"),
        "commit": git("rev-parse", "HEAD"),
        "dirty": bool(git("status", "--porcelain")),
    }
    entries: dict[str, tuple[Path | None, bytes | None]] = {
        name: (ROOT / name, None) for name in files
    }
    entries[".retrom-source.json"] = (
        None,
        (json.dumps(identity, sort_keys=True, indent=2) + "\n").encode(),
    )
    with output.open("wb") as raw_file, gzip.GzipFile(
        filename="", mode="wb", fileobj=raw_file, mtime=0
    ) as gz, tarfile.open(fileobj=gz, mode="w|") as tar:
        for name, (path, content) in sorted(entries.items()):
            payload = content if content is not None else path.read_bytes()
            info = tarfile.TarInfo("OpenShiina/" + name)
            info.size = len(payload)
            info.mtime = 0
            info.uid = 0
            info.gid = 0
            info.uname = ""
            info.gname = ""
            info.mode = 0o755 if path and (path.stat().st_mode & 0o111) else 0o644
            tar.addfile(info, io.BytesIO(payload))


def main():
    output = Path(sys.argv[1])
    if not output.is_absolute() or output.is_symlink() or (output.exists() and any(output.iterdir())):
        raise ValueError("OPENSHIINA_EMPTY_ABSOLUTE_OUTPUT_REQUIRED")
    output.mkdir(parents=True, exist_ok=True)

    verify_no_native_browser_dialogs()
    env = resolve_tool_env()

    run("npm", "ci", "--prefix", "platform/retrom", env=env)

    source = tree_digest()
    font_root = ROOT / "dist/retrom-inputs/font"
    font = font_root / "NotoSansSC.ttf"
    font_license = font_root / "OFL.txt"
    fetch_verified(
        f"https://raw.githubusercontent.com/google/fonts/{FONT_COMMIT}/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf",
        font,
        FONT_SHA,
    )
    fetch_verified(
        f"https://raw.githubusercontent.com/google/fonts/{FONT_COMMIT}/ofl/notosanssc/OFL.txt",
        font_license,
        FONT_LICENSE_SHA,
    )

    wasm_build = ROOT / "build/wasm"
    run(
        "emcmake",
        "cmake",
        "-S",
        "platform/retrom/wasm",
        "-B",
        str(wasm_build),
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        env=env,
    )
    jobs = os.environ.get("OPENSHIINA_BUILD_JOBS", str(os.cpu_count() or 6))
    run("cmake", "--build", str(wasm_build), "-j", jobs, env=env)

    run("npm", "test", "--prefix", "platform/retrom", env=env)

    esbuild = str(ROOT / "platform/retrom/node_modules/.bin/esbuild")
    banner = "/*! OpenShiina: GPL-3.0-or-later; see LICENSE, THIRD-PARTY-NOTICES.md and openshiina-source.tar.gz. */"
    for entry, out_name in [("bridge.mjs", "openshiina.mjs"), ("worker.mjs", "openshiina-worker.mjs")]:
        run(
            esbuild,
            "platform/retrom/" + entry,
            "--bundle",
            "--format=esm",
            "--target=es2022",
            "--legal-comments=inline",
            "--minify",
            "--external:module",
            "--external:node:module",
            f"--banner:js={banner}",
            f"--outfile={output / out_name}",
            env=env,
        )

    shutil.copyfile(ROOT / "platform/retrom/audio-worklet.mjs", output / "audio-worklet.mjs")
    shutil.copyfile(wasm_build / "openshiina_wasm.wasm", output / "openshiina.wasm")
    shutil.copyfile(font, output / "font.ttf")
    shutil.copyfile(font_license, output / "FONT-OFL.txt")
    shutil.copyfile(ROOT / "LICENSE", output / "LICENSE")
    shutil.copyfile(ROOT / "THIRD-PARTY-NOTICES.md", output / "THIRD-PARTY-NOTICES.md")
    write_source_archive(output / "openshiina-source.tar.gz")

    if tree_digest() != source:
        raise ValueError("OPENSHIINA_SOURCE_CHANGED_DURING_BUILD")

    descriptor = {
        "schemaVersion": 1,
        "kind": "RETROM_CORE_CANDIDATE_V1",
        "coreId": "openshiina",
        "repository": "https://github.com/retrom-project/OpenShiina",
        "branch": git("branch", "--show-current"),
        "commit": git("rev-parse", "HEAD"),
        "dirty": bool(git("status", "--porcelain")),
        "sourceTreeSha256": source,
        "adapterAbi": "openshiina-host-v1",
        "files": [
            {"filename": p.name, "sizeBytes": p.stat().st_size, "sha256": digest(p)}
            for p in sorted(output.iterdir())
        ],
    }
    (output / "retrom-core-candidate.json").write_text(
        json.dumps(descriptor, sort_keys=True, indent=2) + "\n", encoding="utf-8"
    )


if __name__ == "__main__":
    main()
