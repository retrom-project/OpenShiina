import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import {fileURLToPath, pathToFileURL} from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, "../..");
const wasmJsPath = path.join(root, "build/wasm/openshiina_wasm.mjs");
const wasmBinPath = path.join(root, "build/wasm/openshiina_wasm.wasm");

test("compiled openshiina_wasm initializes VFS, save isolation, and error reporting", async t => {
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

  wasm._osi_vfs_reset();
  assert.equal(wasm._osi_save_count(), 0);

  // Round-trip isolated save file write/read in WASM VFS
  const pathStr = "save01.dat";
  const payload = new Uint8Array([0x53, 0x41, 0x56, 0x45, 1, 2, 3, 4]);
  const pLen = wasm.lengthBytesUTF8(pathStr) + 1;
  const pPtr = wasm._malloc(pLen);
  const dPtr = wasm._malloc(payload.length);
  wasm.stringToUTF8(pathStr, pPtr, pLen);
  wasm.HEAPU8.set(payload, dPtr);
  wasm._osi_vfs_set_save_file(pPtr, dPtr, payload.length);
  wasm._free(pPtr);
  wasm._free(dPtr);

  assert.equal(wasm._osi_save_count(), 1);
  assert.equal(wasm.UTF8ToString(wasm._osi_save_path(0)), "save01.dat");
  assert.equal(wasm._osi_save_size(0), payload.length);
  const v1 = wasm._osi_save_version(0) >>> 0;
  assert.ok(v1 > 0);
  const outPtr = wasm._osi_save_data(0);
  assert.deepEqual(wasm.HEAPU8.slice(outPtr, outPtr + payload.length), payload);

  // Wasm SIMD128 Scale32Sse + Sprite vector lanes MUST match x86 SSE2 bit-for-bit across 200k vectors
  const vecReport = wasm.UTF8ToString(wasm._osi_check_vector_lanes());
  assert.equal(vecReport, "", `Wasm SIMD vector lane mismatch: ${vecReport}`);

  // Creating engine on empty game folder must fail cleanly with a descriptive error
  const encPtr = wasm._malloc(5);
  wasm.stringToUTF8("auto", encPtr, 5);
  const ok = wasm._osi_create(encPtr);
  wasm._free(encPtr);
  assert.equal(ok, 0);
  const err = wasm.UTF8ToString(wasm._osi_last_error());
  assert.ok(err.length > 0);
  wasm._osi_destroy();
});
