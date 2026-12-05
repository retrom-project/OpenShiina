#!/usr/bin/env python3
"""Deterministically pack Formats.Json and ScnOps/*.tsv (zlib-compressed) into embedded_data.cpp."""
from __future__ import annotations

import sys
import zlib
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write("Usage: generate_embedded_data.py <DataDir> <OutCpp>\n")
        return 2
    data_dir = Path(sys.argv[1])
    out_cpp = Path(sys.argv[2])

    entries: list[tuple[str, bytes]] = []
    formats_json = data_dir / "Formats.Json"
    entries.append(("/data/Formats.Json", formats_json.read_bytes()))
    scn_ops_dir = data_dir / "ScnOps"
    for tsv in sorted(scn_ops_dir.glob("*.tsv"), key=lambda p: p.name):
        entries.append((f"/data/ScnOps/{tsv.name}", tsv.read_bytes()))

    blob = bytearray()
    records: list[tuple[str, int, int, int]] = []
    for vpath, raw in entries:
        comp = zlib.compress(raw, level=9)
        off = len(blob)
        blob.extend(comp)
        records.append((vpath, off, len(comp), len(raw)))

    lines: list[str] = [
        "// Auto-generated deterministic embedded data (Formats.Json + ScnOps/*.tsv).",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace openshiina::web {",
        "",
        "struct EmbeddedDataRecord {",
        "    const char* Path;",
        "    size_t Offset;",
        "    size_t CompressedSize;",
        "    size_t RawSize;",
        "};",
        "",
        f"extern const uint8_t kEmbeddedDataBlob[{len(blob)}] = {{",
    ]
    for i in range(0, len(blob), 20):
        chunk = blob[i : i + 20]
        lines.append("    " + ",".join(str(b) for b in chunk) + ",")
    lines.append("};")
    lines.append("")
    lines.append(f"extern const EmbeddedDataRecord kEmbeddedDataRecords[{len(records)}] = {{")
    for vpath, off, csz, rsz in records:
        lines.append(f'    {{"{vpath}", {off}u, {csz}u, {rsz}u}},')
    lines.append("};")
    lines.append(f"extern const size_t kEmbeddedDataCount = {len(records)}u;")
    lines.append("")
    lines.append("} // namespace openshiina::web")
    lines.append("")

    out_cpp.parent.mkdir(parents=True, exist_ok=True)
    text = "\n".join(lines)
    if not out_cpp.exists() or out_cpp.read_text(encoding="utf-8") != text:
        out_cpp.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
