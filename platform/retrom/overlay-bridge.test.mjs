import test from "node:test";
import assert from "node:assert/strict";
import {create} from "./bridge.mjs";

const HTTP_BLOCK = 262144;

function createOverlayHarness(fileMap, readFileImpl) {
  let spawnedWorker = null;
  const saved = {
    crossOriginIsolated: Object.getOwnPropertyDescriptor(globalThis, "crossOriginIsolated"),
    Worker: globalThis.Worker,
    AudioContext: globalThis.AudioContext,
    AudioWorkletNode: globalThis.AudioWorkletNode,
    fetch: globalThis.fetch,
  };

  Object.defineProperty(globalThis, "crossOriginIsolated", {
    value: true,
    configurable: true,
    writable: true,
  });

  globalThis.AudioContext = class MockAudioContext {
    constructor() {
      this.sampleRate = 44100;
      this.state = "running";
      this.destination = {};
      this.audioWorklet = {addModule: async () => {}};
    }
    createGain() {
      return {gain: {value: 1}, connect() {}, disconnect() {}};
    }
    resume() {
      return Promise.resolve();
    }
    suspend() {
      return Promise.resolve();
    }
    close() {
      return Promise.resolve();
    }
  };

  globalThis.AudioWorkletNode = class MockAudioWorkletNode {
    constructor() {
      this.port = {postMessage() {}};
    }
    connect() {}
    disconnect() {}
  };

  globalThis.fetch = async () => ({
    ok: true,
    arrayBuffer: async () => new Uint8Array([0, 1, 0, 0]).buffer,
  });

  globalThis.Worker = class MockWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
      this.startMsg = null;
      this.startTransfer = null;
      spawnedWorker = this;
    }
    postMessage(msg, transfer) {
      if (msg.type === "start") {
        this.startMsg = msg;
        this.startTransfer = transfer;
        queueMicrotask(() => {
          this.onmessage?.({data: {type: "started", frames: 1, progress: false, revision: "0", changed: false}});
        });
      }
    }
    terminate() {}
  };

  const listeners = new Map();
  const mockTarget = {
    addEventListener(name, fn) {
      listeners.set(name, fn);
    },
    removeEventListener(name) {
      listeners.delete(name);
    },
  };
  const canvas = {
    width: 800,
    height: 600,
    style: {},
    ownerDocument: {defaultView: mockTarget, activeElement: null},
    addEventListener: mockTarget.addEventListener,
    removeEventListener: mockTarget.removeEventListener,
    getBoundingClientRect: () => ({left: 0, top: 0, width: 800, height: 600}),
    transferControlToOffscreen: () => ({}),
  };

  const files = Object.entries(fileMap).map(([p, bytes]) => ({path: p, sizeBytes: bytes.byteLength}));
  const defaultRead = async (filePath, offset, length) => {
    const data = fileMap[filePath];
    assert.ok(data, `unexpected readFile for ${filePath}`);
    return data.subarray(offset, offset + length);
  };

  const restore = () => {
    if (saved.crossOriginIsolated) {
      Object.defineProperty(globalThis, "crossOriginIsolated", saved.crossOriginIsolated);
    } else {
      delete globalThis.crossOriginIsolated;
    }
    globalThis.Worker = saved.Worker;
    globalThis.AudioContext = saved.AudioContext;
    globalThis.AudioWorkletNode = saved.AudioWorkletNode;
    globalThis.fetch = saved.fetch;
  };

  return {
    getWorker: () => spawnedWorker,
    start: (extra = {}) =>
      create({
        canvas,
        files,
        readFile: readFileImpl || defaultRead,
        workerURL: "mock://worker.mjs",
        wasmURL: "mock://openshiina.wasm",
        audioWorkletURL: "mock://audio.mjs",
        fontURL: "mock://font.ttf",
        identity: "overlay-bridge-test",
        ...extra,
      }),
    restore,
  };
}

test("bridge enforces zero-leak .retrom/** isolation when overlayRoots is empty or omitted", async () => {
  const harness = createOverlayHarness({
    "RIO.INI": new Uint8Array([1, 2, 3]),
    "DATA.WAR": new Uint8Array([4, 5, 6, 7]),
    ".retrom/launches/chs.json": new Uint8Array([9, 9]),
    ".retrom/patches/chs/sjs.pk2": new Uint8Array([8, 8, 8]),
    ".retrom/patches/chs/font.ttf": new Uint8Array([7, 7]),
  });
  try {
    const session = await harness.start();
    const worker = harness.getWorker();
    assert.deepEqual(
      worker.startMsg.files.map(f => f.path),
      ["RIO.INI", "DATA.WAR"],
      "all .retrom/** files must be stripped when overlayRoots is omitted",
    );
    assert.deepEqual(worker.startMsg.overlayRoots, []);
    assert.equal(worker.startMsg.overlayFont, null);
    await session.close();
  } finally {
    harness.restore();
  }
});

test("bridge exposes only active overlayRoots and loads overlayFontPath via bounded <=256 KiB chunks", async () => {
  const fontSize = HTTP_BLOCK * 2 + 17321;
  const fontBytes = new Uint8Array(fontSize);
  for (let i = 0; i < fontSize; i += 1) fontBytes[i] = (i * 37 + 11) & 0xff;

  const fontReads = [];
  const fileMap = {
    "RIO.INI": new Uint8Array([1, 2, 3]),
    "DATA.WAR": new Uint8Array([4, 5, 6, 7]),
    ".retrom/launches/chs.json": new Uint8Array([1, 1]),
    ".retrom/patches/chs/sjs.pk2": new Uint8Array([2, 2, 2]),
    ".retrom/patches/chs/font.ttf": fontBytes,
    ".retrom/patches/other/DATA.WAR": new Uint8Array([3, 3]),
  };

  const harness = createOverlayHarness(fileMap, async (filePath, offset, length) => {
    assert.ok(length >= 1 && length <= HTTP_BLOCK, `readFile length ${length} exceeded 256 KiB`);
    assert.equal(
      Math.floor(offset / HTTP_BLOCK),
      Math.floor((offset + length - 1) / HTTP_BLOCK),
      "overlayFontPath read crossed 256 KiB block boundary",
    );
    if (filePath === ".retrom/patches/chs/font.ttf") {
      fontReads.push({offset, length});
    }
    return fileMap[filePath].subarray(offset, offset + length);
  });

  try {
    const session = await harness.start({
      overlayRoots: [".retrom/patches/chs", ".retrom/patches/CHS"],
      overlayFontPath: ".retrom/patches/chs/font.ttf",
    });
    const worker = harness.getWorker();
    assert.deepEqual(worker.startMsg.overlayRoots, [".retrom/patches/chs"]);
    assert.deepEqual(
      worker.startMsg.files.map(f => f.path),
      ["RIO.INI", "DATA.WAR", ".retrom/patches/chs/sjs.pk2", ".retrom/patches/chs/font.ttf"],
      "launches/** and inactive patches/other/** must stay completely hidden",
    );
    assert.equal(fontReads.length, 3, "multi-block overlayFontPath must be read in <=256 KiB chunks");
    assert.ok(worker.startMsg.overlayFont instanceof ArrayBuffer);
    assert.deepEqual(new Uint8Array(worker.startMsg.overlayFont), fontBytes);
    await session.close();
  } finally {
    harness.restore();
  }
});

test("bridge fails closed on invalid overlayRoots and out-of-scope or missing overlayFontPath", async () => {
  const harness = createOverlayHarness({
    "RIO.INI": new Uint8Array([1, 2, 3]),
    ".retrom/launches/chs.json": new Uint8Array([1]),
    ".retrom/patches/chs/font.ttf": new Uint8Array([1, 2, 3, 4]),
    ".retrom/patches/other/font.ttf": new Uint8Array([5, 6, 7, 8]),
  });

  try {
    for (const badRoots of [
      "not-an-array",
      ["../escape"],
      ["/leading"],
      [".retrom/patches/chs/"],
      ["C:drive"],
      [""],
    ]) {
      await assert.rejects(() => harness.start({overlayRoots: badRoots}), /OPENSHIINA_OVERLAY_ROOTS_INVALID/);
    }

    // overlayFontPath under .retrom/** when overlayRoots is empty -> fail closed
    await assert.rejects(
      () => harness.start({overlayRoots: [], overlayFontPath: ".retrom/patches/chs/font.ttf"}),
      /OPENSHIINA_OVERLAY_FONT_INVALID/,
    );

    // overlayFontPath under inactive overlay -> fail closed
    await assert.rejects(
      () => harness.start({overlayRoots: [".retrom/patches/chs"], overlayFontPath: ".retrom/patches/other/font.ttf"}),
      /OPENSHIINA_OVERLAY_FONT_INVALID/,
    );

    // overlayFontPath traversal -> fail closed
    await assert.rejects(
      () => harness.start({overlayRoots: [".retrom/patches/chs"], overlayFontPath: ".retrom/patches/chs/../other/font.ttf"}),
      /OPENSHIINA_OVERLAY_FONT_INVALID/,
    );

    // missing overlayFontPath inside active overlay -> fail closed
    await assert.rejects(
      () => harness.start({overlayRoots: [".retrom/patches/chs"], overlayFontPath: ".retrom/patches/chs/missing.ttf"}),
      /OPENSHIINA_OVERLAY_FONT_NOT_FOUND/,
    );
  } finally {
    harness.restore();
  }
});
