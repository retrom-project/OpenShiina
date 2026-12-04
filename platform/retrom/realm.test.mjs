import test from "node:test";
import assert from "node:assert/strict";
import vm from "node:vm";
import {SaveStatusSync, errorMessage, isBlobLike, toErrorObject, toUint8ArrayView} from "./realm.mjs";
import {SaveStore} from "./save-store.mjs";

test("toUint8ArrayView accepts cross-realm Uint8Array and subviews without instanceof failure", () => {
  const foreignFull = vm.runInNewContext("new Uint8Array([10, 20, 30, 40, 50])");
  assert.equal(foreignFull instanceof Uint8Array, false);
  const view1 = toUint8ArrayView(foreignFull);
  assert.ok(view1 instanceof Uint8Array);
  assert.deepEqual([...view1], [10, 20, 30, 40, 50]);

  const foreignSub = vm.runInNewContext("new Uint8Array([1, 2, 3, 4, 5, 6]).subarray(2, 5)");
  assert.equal(foreignSub instanceof Uint8Array, false);
  const view2 = toUint8ArrayView(foreignSub);
  assert.ok(view2 instanceof Uint8Array);
  assert.equal(view2.byteLength, 3);
  assert.deepEqual([...view2], [3, 4, 5]);

  assert.equal(toUint8ArrayView(null), null);
  assert.equal(toUint8ArrayView("abc"), null);
  assert.equal(toUint8ArrayView([1, 2, 3]), null);
});

test("toErrorObject and errorMessage preserve cross-realm Error and custom code fields", () => {
  const foreignErr = vm.runInNewContext(`
    const e = new Error("range failed");
    e.code = "CONTENT_IO_UNAVAILABLE";
    e;
  `);
  assert.equal(foreignErr instanceof Error, false);
  const preserved = toErrorObject(foreignErr);
  assert.equal(preserved, foreignErr);
  assert.equal(preserved.code, "CONTENT_IO_UNAVAILABLE");
  assert.equal(errorMessage(foreignErr), "range failed");

  const wrapped = toErrorObject("plain string");
  assert.ok(wrapped instanceof Error);
  assert.equal(wrapped.message, "plain string");
});

test("isBlobLike recognizes cross-realm Blob-like objects and SaveStore accepts cross-realm Uint8Array", () => {
  const fakeBlob = {size: 4, type: "image/png", arrayBuffer: async () => new ArrayBuffer(4)};
  assert.equal(isBlobLike(fakeBlob), true);
  assert.equal(isBlobLike({kind: "rgba", buffer: new ArrayBuffer(4)}), false);

  const store = new SaveStore("cross-realm-scope", null);
  store.markUserInteraction();
  const foreignSave = vm.runInNewContext("new Uint8Array(64).fill(0x5a).subarray(8, 40)");
  assert.equal(foreignSave instanceof Uint8Array, false);
  const res = store.write("save01.dat", foreignSave);
  assert.equal(res.namespace, "slots");
  assert.equal(res.isSavePoint, true);
  const restored = store.restoreFiles();
  assert.equal(restored.length, 1);
  assert.equal(restored[0].bytes.length, 32);
  assert.equal(restored[0].bytes[0], 0x5a);
});

test("Bug #3 repro: SaveStatusSync synchronously clears changed on acknowledge and drops stale worker status", () => {
  const sync = new SaveStatusSync();
  assert.deepEqual(sync.status, {progress: false, revision: "0", changed: false});

  // Worker reports save revision "2" ready to upload
  sync.applyWorkerStatus({progress: true, revision: "2", changed: true});
  assert.deepEqual(sync.status, {progress: true, revision: "2", changed: true});

  // Host uploads revision "2" and immediately calls acknowledge("2") then polls status() synchronously
  sync.acknowledge("2");
  assert.deepEqual(sync.status, {progress: true, revision: "2", changed: false});

  // Stale in-flight worker status for revision "2" with changed:true must NOT re-trigger upload
  sync.applyWorkerStatus({progress: true, revision: "2", changed: true});
  assert.deepEqual(sync.status, {progress: true, revision: "2", changed: false});

  // Subsequent newer save revision "3" must immediately mark changed:true again
  sync.applyWorkerStatus({progress: true, revision: "3", changed: true});
  assert.deepEqual(sync.status, {progress: true, revision: "3", changed: true});
});
