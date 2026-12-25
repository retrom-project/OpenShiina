import test from "node:test";
import assert from "node:assert/strict";
import vm from "node:vm";
import {create} from "./bridge.mjs";

function createBridgeHarness() {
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
        files: [{path: "RIO.INI", sizeBytes: 4}],
        readFile: async () => new Uint8Array([1, 2, 3, 4]),
        workerURL: "mock://worker.mjs",
        wasmURL: "mock://openshiina.wasm",
        audioWorkletURL: "mock://audio.mjs",
        fontURL: "mock://font.ttf",
        identity: "text-hook-bridge-test",
        ...extra,
      }),
    restore,
  };
}

test("bridge forwards null for absent, null, or empty textHook payloads", async () => {
  const harness = createBridgeHarness();
  try {
    for (const textHook of [undefined, null, new Uint8Array(0), new ArrayBuffer(0)]) {
      const session = await harness.start({textHook});
      assert.equal(harness.getWorker().startMsg.textHook, null);
      await session.close();
    }
  } finally {
    harness.restore();
  }
});

test("bridge clones and transfers Uint8Array subarray and ArrayBuffer textHook without neutering caller", async () => {
  const harness = createBridgeHarness();
  try {
    const backing = new Uint8Array([99, 0x52, 0x54, 0x58, 0x54, 88]);
    const sub = backing.subarray(1, 5);
    const s1 = await harness.start({textHook: sub});
    const w1 = harness.getWorker();
    assert.ok(w1.startMsg.textHook instanceof ArrayBuffer);
    assert.notEqual(w1.startMsg.textHook, backing.buffer);
    assert.deepEqual([...new Uint8Array(w1.startMsg.textHook)], [0x52, 0x54, 0x58, 0x54]);
    assert.ok(w1.startTransfer.includes(w1.startMsg.textHook));
    assert.equal(backing.byteLength, 6);
    await s1.close();

    const rawBuf = new Uint8Array([1, 2, 3, 4]).buffer;
    const s2 = await harness.start({textHook: rawBuf});
    const w2 = harness.getWorker();
    assert.ok(w2.startMsg.textHook instanceof ArrayBuffer);
    assert.notEqual(w2.startMsg.textHook, rawBuf);
    assert.deepEqual([...new Uint8Array(w2.startMsg.textHook)], [1, 2, 3, 4]);
    assert.ok(w2.startTransfer.includes(w2.startMsg.textHook));
    assert.equal(rawBuf.byteLength, 4);
    await s2.close();
  } finally {
    harness.restore();
  }
});

test("bridge accepts cross-realm Uint8Array, DataView, and ArrayBuffer textHook payloads", async () => {
  const harness = createBridgeHarness();
  try {
    const foreignU8 = vm.runInNewContext("new Uint8Array([0x52, 0x54, 0x58, 0x54])");
    const s1 = await harness.start({textHook: foreignU8});
    assert.deepEqual([...new Uint8Array(harness.getWorker().startMsg.textHook)], [0x52, 0x54, 0x58, 0x54]);
    await s1.close();

    const foreignView = vm.runInNewContext("new DataView(new Uint8Array([7, 8, 9, 10]).buffer, 1, 2)");
    const s2 = await harness.start({textHook: foreignView});
    assert.deepEqual([...new Uint8Array(harness.getWorker().startMsg.textHook)], [8, 9]);
    await s2.close();

    const foreignBuf = vm.runInNewContext("new Uint8Array([11, 22, 33]).buffer");
    const s3 = await harness.start({textHook: foreignBuf});
    assert.deepEqual([...new Uint8Array(harness.getWorker().startMsg.textHook)], [11, 22, 33]);
    await s3.close();
  } finally {
    harness.restore();
  }
});

test("bridge rejects invalid textHook types with OPENSHIINA_TEXT_HOOK_INVALID", async () => {
  const harness = createBridgeHarness();
  try {
    for (const bad of ["RTXTTHK1", 12345, {buffer: new ArrayBuffer(4)}, true]) {
      await assert.rejects(() => harness.start({textHook: bad}), /OPENSHIINA_TEXT_HOOK_INVALID/);
    }
  } finally {
    harness.restore();
  }
});
