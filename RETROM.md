# Retrom OpenShiina Browser Core (`openshiina-host-v1`)

This fork adapts [kagaminehaku/OpenShiina](https://github.com/kagaminehaku/OpenShiina) (`v0.9.1.1`) for Retrom's browser runtime (`retrom-runtime`, adapter `openshiina-web`, ABI `openshiina-host-v1`).

## Architecture

- **Engine core**: Upstream C++20 `native/` (`openshiina_core` + `openshiina_audio` + `openshiina_engine_static`) compiled to WebAssembly with Emscripten `6.0.9` (`-fwasm-exceptions -msimd128 -sUSE_FREETYPE=1`), embedding `Formats.Json` and `ScnOps/*.tsv` (`miniz`-compressed).
- **Generic engine & localization compatibility**:
  - Generic PE executable scheme recovery (`.riox` static unpacking, `CryptKey`, `ShiinaImage`, `Region`, `HelperKey`, and `YPK1` `ExtraCrypt` plugins executed on the ported C++20 `X86Cpu` interpreter).
  - Generic `PK02` + Zstandard overlay container support (`native/src/archives/Pk02Archive.cpp`) mounted ahead of `.WAR` archives based solely on the 4-byte `"PK02"` magic signature.
  - Unified `.retrom/` patch overlay support (`overlayRoots?: string[]`, `overlayFontPath?: string | null` on `openshiina-host-v1`):
    - Zero-leak `.retrom/**` isolation in `bridge.mjs`, `WasmVirtualFs`, and `GameData` (inactive `.retrom/**` and `.retrom/launches/**` are completely invisible).
    - Strict per-tier precedence: active overlay loose files & search paths (`translation/*`, `RIO.INI`, loose scripts/CGs/movies) > active overlay archives (`*.pk2`, replacement & supplemental `*.WAR`) > base archives (`*.WAR`), with earlier `overlayRoots` overriding later ones.
    - Optional `overlayFontPath` loaded via bounded `<= 256 KiB` aligned range reads as the primary FreeType font with per-glyph fallback to built-in `font.ttf` (Noto Sans SC OFL).
    - Preserves original CP932 base `.WAR` member-name lookup under `gbk`/`big5`/`utf8` display modes while keeping script-created save subdirectories strictly sandboxed in `SaveStore`.
  - Unified external VN translation hook (`textHook?: Uint8Array | ArrayBuffer | null` on `openshiina-host-v1`):
    - Strictly parses `RTXTTHK1` binary dictionaries (`native/src/text/TextHook.cpp`) with `by_id` / `by_text` / `speakers` lookup, double-translation guard, ShiinaRio inline control-code & ruby (`$base{ruby}`, `_t!250,.../`) preservation, scenario `.TXT` message-line hooking (preserving `【speaker】` directives in `.TXT` for voice/nameplate lookup while protecting leading `【`/`;`/`$` on translated dialogue via `ScnGaiji`), and direct UTF-8 rendering on `0083`/`0084`/`00A0`/`00A1` + window title + message boxes.
    - Unified 24-character Simplified Chinese coverage probing (`kScCoverageProbe`) with `font_priority` switching in `WebFonts` (`platform/retrom/wasm/WebFonts.cpp`) and variable font `wght=400.0` pinning on bundled `font.ttf` (Noto Sans SC OFL).
  - Generic multi-encoding text support (`auto`, `cp932`, `gbk`, `big5`, `utf8`) with metadata + statistical auto-detection and FreeType Pan-CJK glyph rendering (`font.ttf`, Noto Sans SC OFL).
  - Bounded `<= 256 KiB` on-demand range reads over a SharedArrayBuffer + 32 MiB LRU chunk cache (aligned 1:1 with `retrom-runtime`'s `256 KiB` archive fetch window, including streaming MPEG-1 video/audio playback without eager full-file loads).
  - Isolated in-memory writable save directory (`openshiina-save-files-v1`, strictly deduplicated `slots/` and `global/` namespaces) with self-drawn DOM dialogs mounted inside the player container (zero browser native `alert`/`confirm`/`prompt`).

## Build & Verification

Candidate build (used by Retrom PFB `pfb-core-build CORE=openshiina`):

```bash
.github/rpg-runtime/build-candidate.sh /tmp/openshiina-candidate
```

Release check & verification:

```bash
python3 tools/build_retrom_release.py /tmp/openshiina-release retrom-core-0.9.1.1-r1-rc.1 --check
python3 tools/build_retrom_release.py /tmp/openshiina-release --verify
```

## License

OpenShiina is distributed under the **GNU General Public License v3.0 or later** (`LICENSE`). Every release includes its complete corresponding rebuildable source archive (`openshiina-source.tar.gz`) and third-party notices (`THIRD-PARTY-NOTICES.md`, `FONT-OFL.txt`).
