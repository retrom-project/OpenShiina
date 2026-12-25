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

// Canonical 24-char SC_COVERAGE_PROBE
const SC_COVERAGE_PROBE = [
  0x8fd9, // 这
  0x4eec, // 们
  0x8bf4, // 说
  0x6ca1, // 没
  0x5bf9, // 对
  0x8ba9, // 让
  0x8fd8, // 还
  0x8fdb, // 进
  0x7ed9, // 给
  0x8fc7, // 过
  0x4f1a, // 会
  0x6765, // 来
  0x7740, // 着
  0x91cc, // 里
  0x4e48, // 么
  0x4e3a, // 为
  0x79cd, // 种
  0x6837, // 样
  0x70b9, // 点
  0x5934, // 头
  0x9cb7, // 鲷
  0x908b, // 邋
  0x9062, // 遢
  0x9aa4, // 骤
];

function encodeRtxtthk1({fontPriority = true, speakers = [], byId = [], byText = []}) {
  const enc = new TextEncoder();
  const sections = [speakers, byId, byText].map(entries =>
    entries.map(([k, v]) => [enc.encode(k), enc.encode(v)]),
  );
  let total = 16;
  for (const sec of sections) {
    total += 4;
    for (const [kb, vb] of sec) total += 8 + kb.length + vb.length;
  }
  const out = new Uint8Array(total);
  out.set(enc.encode("RTXTTHK1"), 0);
  const dv = new DataView(out.buffer);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, fontPriority ? 1 : 0, true);
  let pos = 16;
  for (const sec of sections) {
    dv.setUint32(pos, sec.length, true);
    pos += 4;
    for (const [kb, vb] of sec) {
      dv.setUint32(pos, kb.length, true);
      pos += 4;
      out.set(kb, pos);
      pos += kb.length;
      dv.setUint32(pos, vb.length, true);
      pos += 4;
      out.set(vb, pos);
      pos += vb.length;
    }
  }
  return out;
}

/**
 * Builds a minimal valid TrueType (.ttf) font with a given ASCII family name and a sorted set of
 * BMP codepoints, each mapped to a visible 4-point square contour glyph.
 */
function buildSyntheticTtf(familyName, rawCodepoints, {ascender = 880, descender = -120} = {}) {
  const codepoints = [...new Set(rawCodepoints)].sort((a, b) => a - b);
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

  const makeSquareGlyph = () => {
    const g = new Uint8Array(36);
    writeI16(g, 0, 1);
    writeI16(g, 2, 100);
    writeI16(g, 4, 100);
    writeI16(g, 6, 700);
    writeI16(g, 8, 700);
    writeU16(g, 10, 3);
    writeU16(g, 12, 0);
    g[14] = 0x01;
    g[15] = 0x01;
    g[16] = 0x01;
    g[17] = 0x01;
    writeI16(g, 18, 100);
    writeI16(g, 20, 600);
    writeI16(g, 22, 0);
    writeI16(g, 24, -600);
    writeI16(g, 26, 100);
    writeI16(g, 28, 0);
    writeI16(g, 30, 600);
    writeI16(g, 32, 0);
    return g;
  };

  const numGlyphs = 1 + codepoints.length; // gid 0 = .notdef (empty), gids 1..N = squares
  const sq = makeSquareGlyph();
  const glyf = new Uint8Array(codepoints.length * sq.length);
  for (let i = 0; i < codepoints.length; i += 1) {
    glyf.set(sq, i * sq.length);
  }

  // loca (long format = 4 bytes per entry, indexToLocFormat = 1)
  const loca = new Uint8Array((numGlyphs + 1) * 4);
  writeU32(loca, 0, 0);
  writeU32(loca, 4, 0);
  for (let i = 0; i < codepoints.length; i += 1) {
    writeU32(loca, (i + 2) * 4, (i + 1) * sq.length);
  }

  const head = new Uint8Array(54);
  writeU32(head, 0, 0x00010000);
  writeU32(head, 4, 0x00010000);
  writeU32(head, 12, 0x5f0f3cf5);
  writeU16(head, 16, 0x000b);
  writeU16(head, 18, 1000);
  writeI16(head, 36, 0);
  writeI16(head, 38, 0);
  writeI16(head, 40, 1000);
  writeI16(head, 42, 1000);
  writeU16(head, 46, 8);
  writeI16(head, 48, 2);
  writeI16(head, 50, 1); // long loca

  const hhea = new Uint8Array(36);
  writeU32(hhea, 0, 0x00010000);
  writeI16(hhea, 4, ascender);
  writeI16(hhea, 6, descender);
  writeU16(hhea, 10, 1000);
  writeU16(hhea, 34, numGlyphs);

  const hmtx = new Uint8Array(numGlyphs * 4);
  writeU16(hmtx, 0, 500);
  for (let i = 0; i < codepoints.length; i += 1) {
    writeU16(hmtx, (i + 1) * 4, codepoints[i] > 0xff ? 1000 : 600);
  }

  const maxp = new Uint8Array(32);
  writeU32(maxp, 0, 0x00010000);
  writeU16(maxp, 4, numGlyphs);
  writeU16(maxp, 6, 4);
  writeU16(maxp, 8, 1);

  // cmap format 4 with 1 segment per codepoint + sentinel 0xFFFF
  const segCount = codepoints.length + 1;
  let searchRange = 2;
  let entrySelector = 0;
  while (searchRange * 2 <= segCount * 2) {
    searchRange *= 2;
    entrySelector += 1;
  }
  const rangeShift = segCount * 2 - searchRange;
  const subLen = 14 + 2 + segCount * 8;
  const cmap = new Uint8Array(4 + 8 + subLen);
  writeU16(cmap, 0, 0);
  writeU16(cmap, 2, 1);
  writeU16(cmap, 4, 3);
  writeU16(cmap, 6, 1);
  writeU32(cmap, 8, 12);
  let p = 12;
  writeU16(cmap, p, 4);
  writeU16(cmap, p + 2, subLen);
  writeU16(cmap, p + 4, 0);
  writeU16(cmap, p + 6, segCount * 2);
  writeU16(cmap, p + 8, searchRange);
  writeU16(cmap, p + 10, entrySelector);
  writeU16(cmap, p + 12, rangeShift);
  p += 14;
  for (const cp of codepoints) {
    writeU16(cmap, p, cp);
    p += 2;
  }
  writeU16(cmap, p, 0xffff);
  p += 2;
  writeU16(cmap, p, 0); // reservedPad
  p += 2;
  for (const cp of codepoints) {
    writeU16(cmap, p, cp);
    p += 2;
  }
  writeU16(cmap, p, 0xffff);
  p += 2;
  for (let i = 0; i < codepoints.length; i += 1) {
    writeI16(cmap, p, (i + 1 - codepoints[i]) & 0xffff);
    p += 2;
  }
  writeI16(cmap, p, 1);
  p += 2;
  // idRangeOffset all zero (already 0)

  // name table with platform 3 / encoding 1 (UTF-16BE) + platform 1 / encoding 0 (Mac Roman) for nameID 1
  const macBytes = new Uint8Array(familyName.length);
  const utf16Bytes = new Uint8Array(familyName.length * 2);
  for (let i = 0; i < familyName.length; i += 1) {
    const ch = familyName.charCodeAt(i) & 0x7f;
    macBytes[i] = ch;
    utf16Bytes[i * 2] = 0;
    utf16Bytes[i * 2 + 1] = ch;
  }
  const stringOffset = 6 + 2 * 12;
  const name = new Uint8Array(stringOffset + macBytes.length + utf16Bytes.length);
  writeU16(name, 0, 0);
  writeU16(name, 2, 2);
  writeU16(name, 4, stringOffset);
  // Record 0: Mac Roman, nameID 1
  writeU16(name, 6, 1);
  writeU16(name, 8, 0);
  writeU16(name, 10, 0);
  writeU16(name, 12, 1);
  writeU16(name, 14, macBytes.length);
  writeU16(name, 16, 0);
  // Record 1: Windows Unicode BMP, nameID 1
  writeU16(name, 18, 3);
  writeU16(name, 20, 1);
  writeU16(name, 22, 0x0409);
  writeU16(name, 24, 1);
  writeU16(name, 26, utf16Bytes.length);
  writeU16(name, 28, macBytes.length);
  name.set(macBytes, stringOffset);
  name.set(utf16Bytes, stringOffset + macBytes.length);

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

function withBytes(wasm, bytes, fn) {
  const ptr = wasm._malloc(bytes.length);
  wasm.HEAPU8.set(bytes, ptr);
  try {
    return fn(ptr, bytes.length);
  } finally {
    wasm._free(ptr);
  }
}

test("compiled openshiina_wasm validates RTXTTHK1, pins NotoSansSC wght=400.0, and enforces 24-char SC_COVERAGE_PROBE font_priority", async t => {
  if (!fs.existsSync(wasmJsPath) || !fs.existsSync(wasmBinPath)) {
    t.skip("build/wasm/openshiina_wasm.* not built yet");
    return;
  }
  const {default: createModule} = await import(pathToFileURL(wasmJsPath).href);
  const wasm = await createModule({
    locateFile: name => (name.endsWith(".wasm") ? wasmBinPath : name),
  });

  globalThis.__openshiinaHost = {
    readRange: () => 0,
    onTitle: () => {},
    onShowPointer: () => {},
    messageBox: () => 1,
    editBox: () => null,
    onSaveEvent: () => {},
  };

  assert.equal(wasm._osi_text_hook_abi(), 1);

  // 1) RTXTTHK1 validation in WASM
  wasm._osi_vfs_reset();
  const validHook = encodeRtxtthk1({
    fontPriority: true,
    speakers: [["陽人", "阳人"]],
    byId: [["00PRO_00.TXT:14", "【Retrom实测】鲷鱼烧·邋遢·骤"]],
    byText: [["おはよう", "早上好"]],
  });
  assert.equal(withBytes(wasm, validHook, (p, n) => wasm._osi_text_hook_load(p, n)), 1);
  assert.equal(wasm._osi_text_hook_font_priority(), 1);

  // Malformed payloads fail cleanly and report RTXTTHK1 error
  const badMagic = validHook.slice();
  badMagic[0] = 0x58;
  assert.equal(withBytes(wasm, badMagic, (p, n) => wasm._osi_text_hook_load(p, n)), 0);
  assert.match(wasm.UTF8ToString(wasm._osi_last_error()), /RTXTTHK1/);

  const truncated = validHook.slice(0, validHook.length - 1);
  assert.equal(withBytes(wasm, truncated, (p, n) => wasm._osi_text_hook_load(p, n)), 0);
  assert.match(wasm.UTF8ToString(wasm._osi_last_error()), /RTXTTHK1/);

  // Reset clears text hook + font_priority
  wasm._osi_vfs_reset();
  assert.equal(wasm._osi_text_hook_font_priority(), 0);

  if (!fs.existsSync(systemFontPath)) {
    t.skip("dist/retrom-inputs/font/NotoSansSC.ttf not present yet");
    return;
  }

  // 2) Load real NotoSansSC[wght].ttf -> verify wght=400.0 pinned & 24/24 SC coverage + anomaly string
  const sysFont = fs.readFileSync(systemFontPath);
  assert.equal(withBytes(wasm, sysFont, (p, n) => wasm._osi_font_load(p, n)), 1);
  assert.equal(wasm._osi_font_system_weight(), 400, "variable NotoSansSC must be pinned to wght=400.0");
  assert.equal(withCString(wasm, "", p => wasm._osi_font_family_covers_sc(p)), 1, "NotoSansSC must cover all 24 SC probe chars");

  const anomaly = "【Retrom实测】鲷鱼烧·邋遢·骤";
  for (const ch of anomaly) {
    const cp = ch.codePointAt(0);
    assert.equal(wasm._osi_font_probe_char(cp, 24), 2, `NotoSansSC must render '${ch}' (U+${cp.toString(16)})`);
  }

  // 3) Synthetic game-bundled TTFs (AddMemoryFonts):
  //    a) FullScFont: covers all 24 SC_COVERAGE_PROBE chars + 'A' (lacks '鱼' U+9C7C)
  //    b) JpOnlyFont: covers 'A' + 'あ' (U+3042) + '漢' (U+6F22) + '中' (U+4E2D)
  //    c) SubsetScFont: covers first 20 SC_COVERAGE_PROBE chars ('这'..'头') + '骤' + '鱼' + '烧', missing 鲷/邋/遢
  //    d) MissingOneFont: covers 23/24 SC_COVERAGE_PROBE chars, missing ONLY '鲷' (U+9CB7)
  const fullScTtf = buildSyntheticTtf("FullScFont", [...SC_COVERAGE_PROBE, 0x0041]);
  const jpOnlyTtf = buildSyntheticTtf("JpOnlyFont", [0x0041, 0x3042, 0x4e2d, 0x6f22]);
  const subsetScTtf = buildSyntheticTtf("SubsetScFont", [...SC_COVERAGE_PROBE.slice(0, 20), 0x9aa4, 0x9c7c, 0x70e7]);
  const missingOneTtf = buildSyntheticTtf(
    "MissingOneFont",
    SC_COVERAGE_PROBE.filter(cp => cp !== 0x9cb7),
  );

  assert.equal(withBytes(wasm, fullScTtf, (p, n) => wasm._osi_font_add_memory(p, n)), 1);
  assert.equal(withBytes(wasm, jpOnlyTtf, (p, n) => wasm._osi_font_add_memory(p, n)), 1);
  assert.equal(withBytes(wasm, subsetScTtf, (p, n) => wasm._osi_font_add_memory(p, n)), 1);
  assert.equal(withBytes(wasm, missingOneTtf, (p, n) => wasm._osi_font_add_memory(p, n)), 1);

  assert.equal(withCString(wasm, "FullScFont", p => wasm._osi_font_family_covers_sc(p)), 1);
  assert.equal(withCString(wasm, "JpOnlyFont", p => wasm._osi_font_family_covers_sc(p)), 0);
  assert.equal(withCString(wasm, "SubsetScFont", p => wasm._osi_font_family_covers_sc(p)), 0);
  assert.equal(withCString(wasm, "MissingOneFont", p => wasm._osi_font_family_covers_sc(p)), 0);

  const probeFamily = (fam, cp) => withCString(wasm, fam, p => wasm._osi_font_probe_char_for_family(p, cp, 24));

  // With font_priority = false: game-bundled fonts are always primary for glyphs they contain
  wasm._osi_font_set_priority(0);
  assert.equal(probeFamily("JpOnlyFont", 0x4e2d), 3, "font_priority=false keeps JpOnlyFont primary for '中'");
  assert.equal(probeFamily("SubsetScFont", 0x8fd9), 3, "font_priority=false keeps SubsetScFont primary for '这'");

  // Enable font_priority = true via RTXTTHK1 payload
  assert.equal(withBytes(wasm, validHook, (p, n) => wasm._osi_text_hook_load(p, n)), 1);
  assert.equal(wasm._osi_text_hook_font_priority(), 1);

  // FullScFont covers all 24 probe chars -> PRESERVED as primary (Memory = 3), with host CJK System (2) per-glyph fallback
  for (const cp of [0x8fd9, 0x9cb7, 0x908b, 0x9062, 0x9aa4, 0x0041]) {
    assert.equal(probeFamily("FullScFont", cp), 3, `FullScFont must be preserved under font_priority=true for U+${cp.toString(16)}`);
  }
  assert.equal(probeFamily("FullScFont", 0x9c7c), 2, "missing '鱼' in FullScFont must fall back per-glyph to host CJK System (2)");

  // JpOnlyFont fails SC probe -> SWITCHED to host CJK System (2)
  for (const cp of [0x3042, 0x4e2d, 0x6f22, 0x8fd9, 0x9cb7, 0x908b, 0x9062, 0x9aa4]) {
    assert.equal(probeFamily("JpOnlyFont", cp), 2, `JpOnlyFont must switch to host CJK System (2) for U+${cp.toString(16)}`);
  }

  // SubsetScFont (missing 鲷/邋/遢) fails SC probe -> SWITCHED to host CJK System (2) even for '这' and '骤'!
  for (const cp of [0x8fd9, 0x9c7c, 0x70e7, 0x9cb7, 0x908b, 0x9062, 0x9aa4]) {
    assert.equal(probeFamily("SubsetScFont", cp), 2, `SubsetScFont must switch to host CJK System (2) for U+${cp.toString(16)}`);
  }

  // MissingOneFont (missing only '鲷' U+9CB7) fails SC probe -> SWITCHED to host CJK System (2)
  for (const cp of [0x8fd9, 0x9cb7, 0x908b, 0x9062, 0x9aa4]) {
    assert.equal(probeFamily("MissingOneFont", cp), 2, `MissingOneFont must switch to host CJK System (2) for U+${cp.toString(16)}`);
  }

  // 4) Metric normalization regression: a JP-only bundled font with SourceHanSansJP-like cell metrics
  //    (upem=1000, ascender=1160, descender=-320, cell=1480) requested at height=45 (e.g. Oni ga Kuru)
  //    must STILL normalize em = 45 * 1000 / 1480 ≈ 30.4px when font_priority=true switches glyph
  //    rendering to host NotoSansSC (preventing ~1.45x oversized glyphs colliding in 31px cells).
  const sourceHanLikeJp = buildSyntheticTtf("SourceHanLikeJp", [0x0041, 0x3042, 0x4e2d, 0x6f22], {
    ascender: 1160,
    descender: -320,
  });
  assert.equal(withBytes(wasm, sourceHanLikeJp, (p, n) => wasm._osi_font_add_memory(p, n)), 1);
  assert.equal(withCString(wasm, "SourceHanLikeJp", p => wasm._osi_font_family_covers_sc(p)), 0);
  assert.equal(
    withCString(wasm, "SourceHanLikeJp", p => wasm._osi_font_probe_char_for_family(p, 0x9cb7, 45)),
    2,
    "SourceHanLikeJp must switch to host NotoSansSC under font_priority=true",
  );
  const adv45 = withCString(wasm, "SourceHanLikeJp", p => wasm._osi_font_probe_advance_for_family(p, 0x9cb7, 45));
  assert.ok(
    adv45 >= 28 && adv45 <= 32,
    `SourceHanLikeJp height=45 must normalize to ~30px em (got cell_inc_x=${adv45}, expected 28..32)`,
  );
});
