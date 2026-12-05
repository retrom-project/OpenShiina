import test from "node:test";
import assert from "node:assert/strict";
import {SaveStore, bytesEqual, bytesToBase64, countDiffBytes, saveFormat} from "./save-store.mjs";

test("empty SaveStore has no progress and rejects export", () => {
  const store = new SaveStore("digest-1", null);
  assert.deepEqual(store.status(), {progress: false, revision: "0", changed: false});
  assert.throws(() => store.export(), /OPENSHIINA_NO_SAVE/);
});

test("global/system writes never mark progress and never duplicate into slots", () => {
  const store = new SaveStore("digest-1", null);
  store.markUserInteraction();
  const res = store.write("ayal_sys.bin", new Uint8Array([1, 2, 3, 4]));
  assert.equal(res.namespace, "global");
  assert.equal(res.isSavePoint, false);
  assert.equal(store.status().progress, false);
  assert.throws(() => store.export(), /OPENSHIINA_NO_SAVE/);
});

test("per-slot save creates slots/<rel> without duplicating into global/<rel>", () => {
  const store = new SaveStore("digest-1", null);
  store.write("sys.bin", new Uint8Array([10, 20, 30]));
  store.markUserInteraction();
  const res = store.write("SAVE001.DAT", new Uint8Array(2048).fill(7));
  assert.equal(res.namespace, "slots");
  assert.equal(res.isSavePoint, true);
  assert.equal(store.status().progress, true);
  assert.equal(store.status().changed, true);

  const blob = new Blob([new Uint8Array([137, 80, 78, 71])], {type: "image/png"});
  const exported = store.export(blob);
  assert.equal(exported.snapshot.format, saveFormat);
  assert.equal(exported.snapshot.version, 1);
  assert.equal(exported.snapshot.scope, "digest-1");
  assert.equal(exported.screenshot, blob);
  assert.deepEqual(
    exported.snapshot.files.map(f => f.path),
    ["global/sys.bin", "slots/save001.dat"],
  );
  // Strict dedup: no relative path in both namespaces
  const rels = exported.snapshot.files.map(f => f.path.slice(f.path.indexOf("/") + 1));
  assert.equal(new Set(rels).size, rels.length);

  // Subsequent export without a new savePoint returns "UNCHANGED"
  store.acknowledge(exported.revision);
  assert.equal(store.status().changed, false);
  store.write("sys.bin", new Uint8Array([10, 20, 31]));
  const second = store.export();
  assert.equal(second.screenshot, "UNCHANGED");
});

test("monolithic save container distinguishes startup init & tiny read-pointer updates from genuine saves", () => {
  const store = new SaveStore("digest-2", null);
  // 1. Cold startup initializes blank monolithic file (before user interaction)
  const initBytes = new Uint8Array(65536);
  const r0 = store.write("game_save.bin", initBytes);
  assert.equal(r0.namespace, "global");
  assert.equal(r0.isSavePoint, false);
  assert.equal(store.status().progress, false);

  // 2. User interacts and only read-pointer/settings bytes change (< 512 bytes)
  store.markUserInteraction();
  const tinyFlush = initBytes.slice();
  for (let i = 0; i < 64; i += 1) tinyFlush[i] = i + 1;
  const r1 = store.write("game_save.bin", tinyFlush);
  assert.equal(r1.namespace, "global");
  assert.equal(r1.isSavePoint, false);
  assert.equal(store.status().progress, false);

  // 3. Player performs a real save (>= 512 bytes written into slot area) -> upgrades cleanly to slots/
  const saved = tinyFlush.slice();
  for (let i = 4096; i < 8192; i += 1) saved[i] = (i & 0xff) ^ 0x5a;
  const r2 = store.write("game_save.bin", saved);
  assert.equal(r2.namespace, "slots");
  assert.equal(r2.isSavePoint, true);
  assert.equal(store.status().progress, true);
  assert.equal(store.status().changed, true);

  const exported = store.export();
  assert.deepEqual(
    exported.snapshot.files.map(f => f.path),
    ["slots/game_save.bin"],
  );
  store.acknowledge(exported.revision);
  assert.equal(store.status().changed, false);

  // 4. Subsequent tiny read-pointer flush keeps slots/ but does NOT immediately spam changed or savePoint
  const readPtr = saved.slice();
  readPtr[16] ^= 1;
  const r3 = store.write("game_save.bin", readPtr, {now: 1000});
  assert.equal(r3.namespace, "slots");
  assert.equal(r3.isSavePoint, false);
  assert.equal(store.status(1000).changed, false);
  // After 30s throttle, changed becomes true, and export keeps screenshot "UNCHANGED"
  assert.equal(store.status(32000).changed, true);
  assert.equal(store.export().screenshot, "UNCHANGED");
});

test("restore validates namespaces, strict dedup, and restores files cleanly", () => {
  const validSnapshot = {
    format: saveFormat,
    version: 1,
    scope: "digest-3",
    files: [
      {path: "global/sys.bin", data: bytesToBase64(new Uint8Array([1, 2]))},
      {path: "slots/save01.dat", data: bytesToBase64(new Uint8Array([3, 4, 5]))},
    ],
  };
  const restored = new SaveStore("digest-3", validSnapshot);
  assert.equal(restored.status().progress, true);
  assert.equal(restored.status().changed, false);
  assert.equal(restored.restoreFiles().length, 2);

  // Duplicate <rel> across global/ and slots/ MUST be rejected!
  assert.throws(
    () =>
      new SaveStore("digest-3", {
        format: saveFormat,
        version: 1,
        scope: "digest-3",
        files: [
          {path: "global/dup.bin", data: bytesToBase64(new Uint8Array([1]))},
          {path: "slots/dup.bin", data: bytesToBase64(new Uint8Array([2]))},
        ],
      }),
    /OPENSHIINA_SAVE_INVALID/,
  );

  // Unknown namespace MUST be rejected!
  assert.throws(
    () =>
      new SaveStore("digest-3", {
        format: saveFormat,
        version: 1,
        scope: "digest-3",
        files: [{path: "other/x.bin", data: bytesToBase64(new Uint8Array([1]))}],
      }),
    /OPENSHIINA_SAVE_INVALID/,
  );
});

test("mid-upload non-savePoint write does not cause duplicate immediate sync after acknowledge", () => {
  const store = new SaveStore("digest-4", null);
  store.markUserInteraction();
  store.write("save01.dat", new Uint8Array(2048).fill(9), {now: 1000});
  const exported = store.export();
  // While upload of revision 1 is in flight, a tiny global settings write bumps revision to 2
  store.write("sys.bin", new Uint8Array([1, 2, 3]), {now: 1200});
  // Upload finishes and acknowledges revision 1
  store.acknowledge(exported.revision);
  // Must NOT immediately trigger another savePoint sync; respects 30s throttle instead
  assert.equal(store.status(1250).changed, false);
  assert.equal(store.status(32000).changed, true);
});

test("Bug #6 repro: rolling auto/continue buffer written during dialogue advance stays in global and never spams saves", () => {
  const store = new SaveStore("digest-sjs", null);
  store.markUserInteraction();

  // Dialogue advances (0083 ran since user click): game automatically writes rolling continue + system files
  const autoBuf1 = new Uint8Array(4096).fill(0x22);
  const sysBuf1 = new Uint8Array(2048).fill(0x11);
  const r1 = store.write("game_save_103.bin", autoBuf1, {dialogueAdvancedSinceInput: true, now: 1000});
  const r2 = store.write("game_save.bin", sysBuf1, {dialogueAdvancedSinceInput: true, now: 1000});
  assert.equal(r1.namespace, "global");
  assert.equal(r1.isSavePoint, false);
  assert.equal(r2.namespace, "global");
  assert.equal(r2.isSavePoint, false);
  assert.equal(store.status(1000).progress, false);
  assert.equal(store.status(1000).changed, false);

  // Subsequent dialogue clicks rewrite rolling buffer + tiny system header -> STILL 0 progress, 0 uploads!
  const autoBuf2 = new Uint8Array(4096).fill(0x33);
  const sysBuf2 = sysBuf1.slice();
  sysBuf2[0] = 0x99;
  store.write("game_save_103.bin", autoBuf2, {dialogueAdvancedSinceInput: true, now: 2000});
  store.write("game_save.bin", sysBuf2, {dialogueAdvancedSinceInput: true, now: 2000});
  assert.equal(store.status(2000).progress, false);

  // Opening/closing menu tweaks rolling buffer + system file without dialogue advancing -> STILL 0 uploads!
  const autoBuf3 = autoBuf2.slice();
  autoBuf3[10] ^= 0xff;
  store.write("game_save_103.bin", autoBuf3, {dialogueAdvancedSinceInput: false, now: 3000});
  store.write("game_save.bin", sysBuf2, {dialogueAdvancedSinceInput: false, now: 3000});
  assert.equal(store.status(3000).progress, false);

  // Explicit player Save to Slot 1 (dialogue did NOT advance since click!) -> promotes ONLY slot 001 to slots/
  const slot1 = new Uint8Array(4096).fill(0x77);
  const rSlot = store.write("game_save_001.bin", slot1, {dialogueAdvancedSinceInput: false, now: 4000});
  assert.equal(rSlot.namespace, "slots");
  assert.equal(rSlot.isSavePoint, true);
  assert.equal(store.status(4000).progress, true);
  assert.equal(store.status(4000).changed, true);

  const exported = store.export();
  assert.deepEqual(
    exported.snapshot.files.map(f => f.path),
    ["global/game_save.bin", "global/game_save_103.bin", "slots/game_save_001.bin"],
  );
  store.acknowledge(exported.revision);
  assert.equal(store.status(4100).changed, false);

  // After restore on New Launch, restored global/game_save_103.bin remains rolling-auto and never spams!
  const restored = new SaveStore("digest-sjs", exported.snapshot);
  restored.markUserInteraction();
  const afterRestore = restored.write("game_save_103.bin", new Uint8Array(4096).fill(0x44), {
    dialogueAdvancedSinceInput: false,
    now: 5000,
  });
  assert.equal(afterRestore.namespace, "global");
  assert.equal(afterRestore.isSavePoint, false);
  assert.equal(restored.status(5000).changed, false);

  // Bug #6b: even if an explicit-numbered auto file or compressed system/read-flag file (>= 512 B)
  // was once written with dialogueAdvanced=false, observing it during dialogue advance demotes it
  // cleanly to global/ + rollingAutoFiles and keeps it there across subsequent writes and restore.
  const store2 = new SaveStore("digest-demote", null);
  store2.markUserInteraction();
  store2.write("game_save_103.bin", new Uint8Array(2048).fill(1), {dialogueAdvancedSinceInput: false, now: 1000});
  store2.write("game_save.bin", new Uint8Array(4096).fill(1), {dialogueAdvancedSinceInput: false, now: 1000});
  const demoted1 = store2.write("game_save_103.bin", new Uint8Array(2048).fill(2), {dialogueAdvancedSinceInput: true, now: 2000});
  const demoted2 = store2.write("game_save.bin", new Uint8Array(4096).fill(2), {dialogueAdvancedSinceInput: true, now: 2000});
  assert.equal(demoted1.namespace, "global");
  assert.equal(demoted1.isSavePoint, false);
  assert.equal(demoted2.namespace, "global");
  assert.equal(demoted2.isSavePoint, false);
  assert.equal(store2.status(2000).progress, false);
  // Subsequent substantial rewrite of compressed system file with dialogueAdvanced=false still stays in global/!
  const laterSys = store2.write("game_save.bin", new Uint8Array(4096).fill(3), {dialogueAdvancedSinceInput: false, now: 3000});
  assert.equal(laterSys.namespace, "global");
  assert.equal(laterSys.isSavePoint, false);
  assert.equal(store2.status(3000).progress, false);

  // Restoring global/game_save.bin alongside slots/ keeps game_save.bin in rollingAutoFiles!
  const restoredSys = new SaveStore("digest-sjs", exported.snapshot);
  restoredSys.markUserInteraction();
  const sysAfterRestore = restoredSys.write("game_save.bin", new Uint8Array(2048).fill(0x55), {
    dialogueAdvancedSinceInput: false,
    now: 6000,
  });
  assert.equal(sysAfterRestore.namespace, "global");
  assert.equal(sysAfterRestore.isSavePoint, false);
  assert.equal(restoredSys.status(6000).changed, false);
  assert.equal(restoredSys.isLikelyRollingOrGlobal("game_save.bin"), true);
  assert.equal(restoredSys.isLikelyRollingOrGlobal("game_save_103.bin"), true);
  assert.equal(restoredSys.isLikelyRollingOrGlobal("game_save_001.bin"), false);
  assert.equal(restoredSys.isLikelyRollingOrGlobal("ayal_sys.bin"), true);

  // Fast word-aligned equality and early-exit diff counter
  const bufA = new Uint8Array(4099).fill(0x55);
  const bufB = bufA.slice();
  assert.equal(bytesEqual(bufA, bufB), true);
  bufB[4098] = 0x54;
  assert.equal(bytesEqual(bufA, bufB), false);
  for (let i = 0; i < 1000; i += 1) bufB[i] = 0xaa;
  assert.equal(countDiffBytes(bufA, bufB, 512), 512);
  assert.equal(countDiffBytes(bufA, bufB), 1001);
});

test("structural per-slot detection keeps unnumbered companion files in global and blocks title-screen saves", () => {
  const store = new SaveStore("digest-struct", null);
  store.markUserInteraction();

  // Title screen / pre-gameplay (gameplayEpoch === 0) must never create progress savePoints
  const titleWrite = store.write("game_save.bin", new Uint8Array(4096).fill(0x12), {
    dialogueAdvancedSinceInput: false,
    gameplayEpoch: 0,
    now: 500,
  });
  assert.equal(titleWrite.namespace, "global");
  assert.equal(titleWrite.isSavePoint, false);
  assert.equal(store.status(500).progress, false);

  // Rolling auto-save introduces an explicit-numbered slot filename -> marks game structurally per-slot
  const roll = store.write("game_save_103.bin", new Uint8Array(8192).fill(0x34), {
    dialogueAdvancedSinceInput: true,
    gameplayEpoch: 6,
    now: 1000,
  });
  assert.equal(roll.namespace, "global");
  assert.equal(roll.isSavePoint, false);

  // Opening/closing Save Page without saving rewrites compressed companion index (>= 512 B diff)
  // even with dialogueAdvancedSinceInput=false -> MUST stay in global/ with 0 savePoints!
  const menuSys = store.write("game_save.bin", new Uint8Array(4096).fill(0x56), {
    dialogueAdvancedSinceInput: false,
    gameplayEpoch: 6,
    now: 2000,
  });
  assert.equal(menuSys.namespace, "global");
  assert.equal(menuSys.isSavePoint, false);
  assert.equal(store.status(2000).progress, false);
  assert.equal(store.isLikelyRollingOrGlobal("game_save.bin"), true);

  // Same-frame companion-before-slot write (e.g. index file written right before slot 000):
  // notePresentFiles or subsequent explicit slot write guarantees companion stays strictly in global/.
  const store2 = new SaveStore("digest-order", null);
  store2.markUserInteraction();
  store2.notePresentFiles(["game_save.bin", "game_save_000.bin"]);
  const comp = store2.write("game_save.bin", new Uint8Array(1024).fill(0xaa), {
    dialogueAdvancedSinceInput: false,
    gameplayEpoch: 8,
    now: 1000,
  });
  const slot0 = store2.write("game_save_000.bin", new Uint8Array(4096).fill(0xbb), {
    dialogueAdvancedSinceInput: false,
    gameplayEpoch: 8,
    now: 1000,
  });
  assert.equal(comp.namespace, "global");
  assert.equal(comp.isSavePoint, false);
  assert.equal(slot0.namespace, "slots");
  assert.equal(slot0.isSavePoint, true);
  assert.deepEqual(
    store2.export().snapshot.files.map(f => f.path),
    ["global/game_save.bin", "slots/game_save_000.bin"],
  );
});
