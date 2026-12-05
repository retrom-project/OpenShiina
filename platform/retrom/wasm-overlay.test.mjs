import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import {fileURLToPath, pathToFileURL} from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, "../..");
const wasmJsPath = path.join(root, "build/wasm/openshiina_wasm.mjs");
const wasmBinPath = path.join(root, "build/wasm/openshiina_wasm.wasm");
const systemFontPath = path.join(root, "dist/retrom-inputs/font/NotoSansSC.ttf");

/**
 * Generates a minimal, spec-compliant TrueType (.ttf) font containing only two mapped
 * visible square glyphs: U+0041 ('A') and U+4E2D ('中'), plus .notdef (gid 0).
 * Used to prove primary overlayFontPath rendering + per-glyph fallback to built-in NotoSansSC
 * without depending on external font files outside openshiina-source.tar.gz.
 */
function buildMinimalSubsetTtf() {
  const writeU16 = (arr, off, v) => {
    arr[off] = (v >>> 8) & 0xff;
    arr[off + 1] = v & 0xff;
  };
  const writeI16 = (arr, off, v) => writeU16(arr, off, v & 0xffff);
  const writeU32 = (arr, off, v) => {
    arr[off] = (v >>> 24) & 0xff;
    arr[off + 1] = (v >>> 16) & 0xff;
    arr[off + 2] = (v >>> 8) & 0xff;
    arr[off + 3] = v & 0xff;
  };

  // Single simple square glyph (4 on-curve points, 1 contour) shared for gid 1 ('A') and gid 2 ('中')
  const makeSquareGlyph = () => {
    // 10B header + 2B endPtsOfContours + 2B instructionLength + 4B flags + 8B xCoords + 8B yCoords = 34B (pad to 36B)
    const g16 = new Uint8Array(36);
    writeI16(g16, 0, 1);
    writeI16(g16, 2, 100);
    writeI16(g16, 4, 100);
    writeI16(g16, 6, 700);
    writeI16(g16, 8, 700);
    writeU16(g16, 10, 3);
    writeU16(g16, 12, 0);
    // 4 flags (all on-curve, 16-bit signed deltas)
    g16[14] = 0x01;
    g16[15] = 0x01;
    g16[16] = 0x01;
    g16[17] = 0x01;
    // x deltas: +100, +600, 0, -600
    writeI16(g16, 18, 100);
    writeI16(g16, 20, 600);
    writeI16(g16, 22, 0);
    writeI16(g16, 24, -600);
    // y deltas: +100, 0, +600, 0
    writeI16(g16, 26, 100);
    writeI16(g16, 28, 0);
    writeI16(g16, 30, 600);
    writeI16(g16, 32, 0);
    return g16;
  };

  const glyphA = makeSquareGlyph();
  const glyphZhong = makeSquareGlyph();
  const glyf = new Uint8Array(glyphA.length + glyphZhong.length);
  glyf.set(glyphA, 0);
  glyf.set(glyphZhong, glyphA.length);

  // loca (short format, offsets / 2): gid 0 (.notdef empty: 0..0), gid 1 (0..36), gid 2 (36..72)
  const loca = new Uint8Array(8);
  writeU16(loca, 0, 0);
  writeU16(loca, 2, 0);
  writeU16(loca, 4, glyphA.length / 2);
  writeU16(loca, 6, (glyphA.length + glyphZhong.length) / 2);

  // head (54 bytes)
  const head = new Uint8Array(54);
  writeU32(head, 0, 0x00010000); // version
  writeU32(head, 4, 0x00010000); // fontRevision
  writeU32(head, 12, 0x5f0f3cf5); // magicNumber
  writeU16(head, 16, 0x000b); // flags
  writeU16(head, 18, 1000); // unitsPerEm
  writeI16(head, 36, 0); // xMin
  writeI16(head, 38, 0); // yMin
  writeI16(head, 40, 1000); // xMax
  writeI16(head, 42, 1000); // yMax
  writeU16(head, 46, 8); // lowestRecPPEM
  writeI16(head, 48, 2); // fontDirectionHint
  writeI16(head, 50, 0); // indexToLocFormat = 0 (short)

  // hhea (36 bytes)
  const hhea = new Uint8Array(36);
  writeU32(hhea, 0, 0x00010000);
  writeI16(hhea, 4, 880); // ascender
  writeI16(hhea, 6, -120); // descender
  writeU16(hhea, 10, 1000); // advanceWidthMax
  writeU16(hhea, 34, 3); // numberOfHMetrics = 3

  // hmtx (3 * 4 = 12 bytes)
  const hmtx = new Uint8Array(12);
  writeU16(hmtx, 0, 500);
  writeU16(hmtx, 4, 600);
  writeU16(hmtx, 8, 1000);

  // maxp (32 bytes, version 1.0)
  const maxp = new Uint8Array(32);
  writeU32(maxp, 0, 0x00010000);
  writeU16(maxp, 4, 3); // numGlyphs = 3
  writeU16(maxp, 6, 4); // maxPoints
  writeU16(maxp, 8, 1); // maxContours

  // cmap format 4 mapping U+0041 -> gid 1, U+4E2D -> gid 2, sentinel U+FFFF -> gid 0
  // 3 segments (segCount = 3, segCountX2 = 6)
  const segCount = 3;
  const subLen = 14 + 2 + segCount * 8; // 40 bytes
  const cmap = new Uint8Array(4 + 8 + subLen);
  writeU16(cmap, 0, 0); // version
  writeU16(cmap, 2, 1); // numTables
  writeU16(cmap, 4, 3); // platformID = Windows
  writeU16(cmap, 6, 1); // encodingID = Unicode BMP
  writeU32(cmap, 8, 12); // offset to subtable
  let p = 12;
  writeU16(cmap, p, 4); // format 4
  writeU16(cmap, p + 2, subLen);
  writeU16(cmap, p + 4, 0); // language
  writeU16(cmap, p + 6, segCount * 2); // segCountX2 = 6
  writeU16(cmap, p + 8, 4); // searchRange
  writeU16(cmap, p + 10, 1); // entrySelector
  writeU16(cmap, p + 12, 2); // rangeShift
  p += 14;
  // endCode
  writeU16(cmap, p, 0x0041);
  writeU16(cmap, p + 2, 0x4e2d);
  writeU16(cmap, p + 4, 0xffff);
  p += 6;
  writeU16(cmap, p, 0); // reservedPad
  p += 2;
  // startCode
  writeU16(cmap, p, 0x0041);
  writeU16(cmap, p + 2, 0x4e2d);
  writeU16(cmap, p + 4, 0xffff);
  p += 6;
  // idDelta: (code + idDelta) mod 65536 = gid
  writeI16(cmap, p, 1 - 0x0041);
  writeI16(cmap, p + 2, 2 - 0x4e2d);
  writeI16(cmap, p + 4, 1);
  p += 6;
  // idRangeOffset = 0
  writeU16(cmap, p, 0);
  writeU16(cmap, p + 2, 0);
  writeU16(cmap, p + 4, 0);

  // name table (minimal valid empty name table)
  const name = new Uint8Array(6);

  // post table (format 3.0, 32 bytes)
  const post = new Uint8Array(32);
  writeU32(post, 0, 0x00030000);

  const tables = [
    ["cmap", cmap],
    ["glyf", glyf],
    ["head", head],
    ["hhea", hhea],
    ["hmtx", hmtx],
    ["loca", loca],
    ["maxp", maxp],
    ["name", name],
    ["post", post],
  ];

  const headerSize = 12 + tables.length * 16;
  let total = headerSize;
  const offsets = [];
  for (const [, buf] of tables) {
    offsets.push(total);
    total += (buf.length + 3) & ~3;
  }

  const sfnt = new Uint8Array(total);
  writeU32(sfnt, 0, 0x00010000);
  writeU16(sfnt, 4, tables.length);
  writeU16(sfnt, 6, 128);
  writeU16(sfnt, 8, 3);
  writeU16(sfnt, 10, tables.length * 16 - 128);

  const checksum = bytes => {
    let sum = 0;
    for (let i = 0; i < bytes.length; i += 4) {
      const word =
        ((bytes[i] ?? 0) << 24) |
        ((bytes[i + 1] ?? 0) << 16) |
        ((bytes[i + 2] ?? 0) << 8) |
        (bytes[i + 3] ?? 0);
      sum = (sum + (word >>> 0)) >>> 0;
    }
    return sum >>> 0;
  };

  for (let i = 0; i < tables.length; i += 1) {
    const [tag, buf] = tables[i];
    const dir = 12 + i * 16;
    for (let j = 0; j < 4; j += 1) sfnt[dir + j] = tag.charCodeAt(j);
    writeU32(sfnt, dir + 4, checksum(buf));
    writeU32(sfnt, dir + 8, offsets[i]);
    writeU32(sfnt, dir + 12, buf.length);
    sfnt.set(buf, offsets[i]);
  }
  return sfnt;
}

function buildWarc11(entries) {
  const chunks = [new Uint8Array([0x57, 0x41, 0x52, 0x43, 0x20, 0x31, 0x2e, 0x31, 0, 0, 0, 0])];
  let offset = 12;
  const records = [];
  for (const [rawNameBytes, contentBytes] of entries) {
    records.push({rawNameBytes, offset, size: contentBytes.length});
    chunks.push(contentBytes);
    offset += contentBytes.length;
  }
  const indexOffset = offset;
  const encodedIdx = (indexOffset ^ 0xf182ad82) >>> 0;
  const headerView = new DataView(chunks[0].buffer);
  headerView.setUint32(8, encodedIdx, true);

  for (const r of records) {
    const rec = new Uint8Array(40);
    rec.set(r.rawNameBytes.subarray(0, 16), 0);
    const dv = new DataView(rec.buffer);
    dv.setUint32(16, r.offset, true);
    dv.setUint32(20, r.size, true);
    dv.setUint32(24, r.size, true);
    chunks.push(rec);
  }
  const total = chunks.reduce((s, c) => s + c.length, 0);
  const out = new Uint8Array(total);
  let pos = 0;
  for (const c of chunks) {
    out.set(c, pos);
    pos += c.length;
  }
  // WARC 1.1 Decoder::XorIndex XORs each 32-bit LE word of the index with indexOffset.
  const dvOut = new DataView(out.buffer);
  for (let p = indexOffset; p + 4 <= out.length; p += 4) {
    dvOut.setUint32(p, (dvOut.getUint32(p, true) ^ indexOffset) >>> 0, true);
  }
  return out;
}

function buildPk02(entries) {
  const chunks = [new Uint8Array(12)];
  chunks[0].set([0x50, 0x4b, 0x30, 0x32], 0);
  let offset = 12;
  const recs = [];
  for (const [name, contentBytes] of entries) {
    recs.push({nameBytes: new TextEncoder().encode(name), offset, size: contentBytes.length});
    chunks.push(contentBytes);
    offset += contentBytes.length;
  }
  const tableOff = offset;
  for (const r of recs) {
    const row = new Uint8Array(17 + r.nameBytes.length + 1);
    const dv = new DataView(row.buffer);
    dv.setBigUint64(0, BigInt(r.size), true);
    dv.setBigUint64(8, BigInt(r.offset), true);
    row[16] = 0;
    row.set(r.nameBytes, 17);
    chunks.push(row);
    offset += row.length;
  }
  const footerOff = offset;
  const footer = new Uint8Array(32);
  const fdv = new DataView(footer.buffer);
  fdv.setBigUint64(8, BigInt(recs.length), true);
  fdv.setBigUint64(24, BigInt(tableOff), true);
  chunks.push(footer);

  new DataView(chunks[0].buffer).setBigUint64(4, BigInt(footerOff), true);
  const total = chunks.reduce((s, c) => s + c.length, 0);
  const out = new Uint8Array(total);
  let pos = 0;
  for (const c of chunks) {
    out.set(c, pos);
    pos += c.length;
  }
  return out;
}

function withCString(wasm, str, fn) {
  const len = wasm.lengthBytesUTF8(str) + 1;
  const ptr = wasm._malloc(len);
  wasm.stringToUTF8(str, ptr, len);
  try {
    return fn(ptr);
  } finally {
    wasm._free(ptr);
  }
}

test("compiled openshiina_wasm enforces .retrom/** isolation, overlay precedence, and per-glyph CJK fallback", async t => {
  if (!fs.existsSync(wasmJsPath) || !fs.existsSync(wasmBinPath)) {
    t.skip("build/wasm/openshiina_wasm.* not built yet");
    return;
  }
  const {default: createModule} = await import(pathToFileURL(wasmJsPath).href);
  const wasm = await createModule({
    locateFile: name => (name.endsWith(".wasm") ? wasmBinPath : name),
  });

  const enc = new TextEncoder();
  const baseIni = enc.encode("[RIO SHIINA v2.47]\nScn=START.SCN\nWindowWidth=640\nWindowHeight=480\n");
  const ovIni = enc.encode("[RIO SHIINA v2.47]\nScn=START.SCN\nWindowWidth=800\nWindowHeight=600\n");

  // Shift-JIS Japanese scenario sample: "こんにちは、世界です。"
  const jpTxt = new Uint8Array([
    0x82, 0xb1, 0x82, 0xf1, 0x82, 0xc9, 0x82, 0xbf, 0x82, 0xcd, 0x81, 0x41,
    0x90, 0xa2, 0x8a, 0x45, 0x82, 0xc5, 0x82, 0xb7, 0x81, 0x42, 0x0d, 0x0a,
    0x82, 0xa0, 0x82, 0xa2, 0x82, 0xa4, 0x82, 0xa6, 0x82, 0xa8, 0x0d, 0x0a,
  ]);
  // GBK Simplified Chinese scenario sample: "这是一个测试中文补丁覆盖的文本内容，我们来看一下。"
  const gbkTxt = new Uint8Array([
    0xd5, 0xe2, 0xca, 0xc7, 0xd2, 0xbb, 0xb8, 0xf6, 0xb2, 0xe2, 0xca, 0xd4,
    0xd6, 0xd0, 0xce, 0xc4, 0xb2, 0xb9, 0xb6, 0xa1, 0xb8, 0xb2, 0xb8, 0xc7,
    0xb5, 0xc4, 0xce, 0xc4, 0xb1, 0xbe, 0xc4, 0xda, 0xc8, 0xdd, 0xa3, 0xac,
    0xce, 0xd2, 0xc3, 0xc7, 0xc0, 0xb4, 0xbf, 0xb4, 0xd2, 0xbb, 0xcf, 0xc2, 0xa1, 0xa3,
  ]);

  const baseWar = buildWarc11([
    [enc.encode("START.SCN"), new Uint8Array([0, 0, 0, 0])],
    [enc.encode("SCRIPT.TXT"), jpTxt],
  ]);
  const ovPk2 = buildPk02([["SCRIPT.TXT", gbkTxt]]);

  const virtualFiles = [
    {path: "RIO.INI", bytes: baseIni},
    {path: "DATA.WAR", bytes: baseWar},
    {path: ".retrom/launches/chs.json", bytes: enc.encode('{"kind":"SHIINA_RESOURCE_PATCH","version":1}')},
    {path: ".retrom/patches/chs/RIO.INI", bytes: ovIni},
    {path: ".retrom/patches/chs/sjs.pk2", bytes: ovPk2},
    {path: ".retrom/patches/other/RIO.INI", bytes: enc.encode("[RIO SHIINA v2.47]\nWindowWidth=1024\nWindowHeight=768\n")},
  ];

  globalThis.__openshiinaHost = {
    readRange: (fileId, offset, dstPtr, count) => {
      const f = virtualFiles[fileId];
      if (!f || offset < 0 || offset >= f.bytes.length) return 0;
      const take = Math.min(count, f.bytes.length - offset);
      wasm.HEAPU8.set(f.bytes.subarray(offset, offset + take), dstPtr);
      return take;
    },
    onTitle: () => {},
    onShowPointer: () => {},
    messageBox: () => 1,
    editBox: () => null,
    onSaveEvent: () => {},
  };

  // 1) Empty overlayRoots: 100% zero-leak .retrom/** isolation -> base 640x480 + cp932
  wasm._osi_vfs_reset();
  for (const f of virtualFiles) {
    withCString(wasm, f.path, p => wasm._osi_vfs_add_game_file(p, f.bytes.length));
  }
  assert.equal(withCString(wasm, "/game/RIO.INI", p => wasm._osi_vfs_is_file(p)), 1);
  assert.equal(withCString(wasm, "/game/.retrom/launches/chs.json", p => wasm._osi_vfs_is_file(p)), 0);
  assert.equal(withCString(wasm, "/game/.retrom/patches/chs/RIO.INI", p => wasm._osi_vfs_is_file(p)), 0);
  assert.equal(withCString(wasm, "/game/.retrom/patches/chs/sjs.pk2", p => wasm._osi_vfs_is_file(p)), 0);
  assert.equal(withCString(wasm, "/game/.retrom", p => wasm._osi_vfs_is_dir(p)), 0);

  assert.equal(withCString(wasm, "auto", p => wasm._osi_create(p)), 1);
  assert.equal(wasm._osi_width(), 640);
  assert.equal(wasm._osi_height(), 480);
  assert.equal(wasm.UTF8ToString(withCString(wasm, "text_encoding", p => wasm._osi_report(p))), "cp932");
  wasm._osi_destroy();

  // 2) Active overlayRoots = [".retrom/patches/chs"]: overlay RIO.INI (800x600) + PK02 GBK auto-detect,
  //    while .retrom/launches/** and .retrom/patches/other/** remain 100% invisible!
  wasm._osi_vfs_reset();
  assert.equal(withCString(wasm, "../bad", p => wasm._osi_vfs_add_overlay_root(p)), 0);
  assert.equal(withCString(wasm, ".retrom/patches/chs/", p => wasm._osi_vfs_add_overlay_root(p)), 0);
  assert.equal(withCString(wasm, ".retrom/patches/chs", p => wasm._osi_vfs_add_overlay_root(p)), 1);
  for (const f of virtualFiles) {
    withCString(wasm, f.path, p => wasm._osi_vfs_add_game_file(p, f.bytes.length));
  }
  assert.equal(withCString(wasm, "/game/.retrom/patches/chs/RIO.INI", p => wasm._osi_vfs_is_file(p)), 1);
  assert.equal(withCString(wasm, "/game/.retrom/patches/chs", p => wasm._osi_vfs_is_dir(p)), 1);
  assert.equal(withCString(wasm, "/game/.retrom/launches/chs.json", p => wasm._osi_vfs_is_file(p)), 0);
  assert.equal(withCString(wasm, "/game/.retrom/patches/other/RIO.INI", p => wasm._osi_vfs_is_file(p)), 0);
  assert.equal(withCString(wasm, "/game/.retrom", p => wasm._osi_vfs_is_dir(p)), 0);

  assert.equal(withCString(wasm, "auto", p => wasm._osi_create(p)), 1);
  assert.equal(wasm._osi_width(), 800);
  assert.equal(wasm._osi_height(), 600);
  assert.equal(wasm.UTF8ToString(withCString(wasm, "text_encoding", p => wasm._osi_report(p))), "gbk");
  wasm._osi_destroy();

  // 3) overlayFontPath primary font + per-glyph CJK fallback to built-in NotoSansSC
  if (fs.existsSync(systemFontPath)) {
    wasm._osi_vfs_reset();
    const sysFont = fs.readFileSync(systemFontPath);
    const sysPtr = wasm._malloc(sysFont.length);
    wasm.HEAPU8.set(sysFont, sysPtr);
    assert.equal(wasm._osi_font_load(sysPtr, sysFont.length), 1);
    wasm._free(sysPtr);

    // Invalid overlay font bytes must fail closed
    const badPtr = wasm._malloc(16);
    wasm.HEAPU8.fill(0xff, badPtr, badPtr + 16);
    assert.equal(wasm._osi_font_load_overlay(badPtr, 16), 0);
    wasm._free(badPtr);

    // Valid minimal subset TTF containing ONLY 'A' (U+0041) and '中' (U+4E2D)
    const subsetTtf = buildMinimalSubsetTtf();
    const ovPtr = wasm._malloc(subsetTtf.length);
    wasm.HEAPU8.set(subsetTtf, ovPtr);
    assert.equal(wasm._osi_font_load_overlay(ovPtr, subsetTtf.length), 1);
    wasm._free(ovPtr);

    // Covered by overlay font -> Overlay (1)
    assert.equal(wasm._osi_font_probe_char(0x0041, 24), 1, "'A' must render from primary overlay font");
    assert.equal(wasm._osi_font_probe_char(0x4e2d, 24), 1, "'中' must render from primary overlay font");
    // Missing in overlay font -> per-glyph fallback to built-in NotoSansSC System (2) (zero tofu!)
    assert.equal(wasm._osi_font_probe_char(0x3042, 24), 2, "JP hiragana 'あ' must fall back per-glyph to built-in NotoSansSC");
    assert.equal(wasm._osi_font_probe_char(0x6f22, 24), 2, "CJK '漢' missing from overlay must fall back per-glyph to NotoSansSC");
    assert.equal(wasm._osi_font_probe_char(0x300c, 24), 2, "Full-width '「' must fall back per-glyph to NotoSansSC");
    assert.equal(wasm._osi_font_probe_char(0xff0c, 24), 2, "Full-width '，' must fall back per-glyph to NotoSansSC");

    // Resetting VFS clears overlay font so subsequent original sessions never leak overlay faces
    wasm._osi_vfs_reset();
    const sysPtr2 = wasm._malloc(sysFont.length);
    wasm.HEAPU8.set(sysFont, sysPtr2);
    assert.equal(wasm._osi_font_load(sysPtr2, sysFont.length), 1);
    wasm._free(sysPtr2);
    assert.equal(wasm._osi_font_probe_char(0x4e2d, 24), 2, "after reset, '中' must render from system font only");
  }
});
