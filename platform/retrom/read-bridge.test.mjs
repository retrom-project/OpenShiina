import test from "node:test";
import assert from "node:assert/strict";
import {create} from "./bridge.mjs";

const HTTP_BLOCK = 262144;
const MAILBOX_MAX = 16 * HTTP_BLOCK;

function createHarness(fileBytes, readFileImpl) {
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
    arrayBuffer: async () => new ArrayBuffer(16),
  });

  globalThis.Worker = class MockWorker {
    constructor() {
      this.onmessage = null;
      this.onerror = null;
      this.startMsg = null;
      spawnedWorker = this;
    }
    postMessage(msg) {
      if (msg.type === "start") {
        this.startMsg = msg;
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
        files: [{path: "data.war", sizeBytes: fileBytes.byteLength}],
        readFile: readFileImpl,
        workerURL: "mock://worker.mjs",
        wasmURL: "mock://openshiina.wasm",
        audioWorkletURL: "mock://audio.mjs",
        fontURL: "mock://font.ttf",
        identity: "bridge-test",
        ...extra,
      }),
    restore,
  };
}

test("bridge splits multi-MiB reads into <=256 KiB aligned 4-way parallel readFile calls", async () => {
  const totalBytes = MAILBOX_MAX + HTTP_BLOCK * 3 + 12345;
  const source = new Uint8Array(totalBytes);
  for (let i = 0; i < totalBytes; i += 1) {
    source[i] = (i * 131 + (i >> 8) * 17) & 0xff;
  }

  let active = 0;
  let maxActive = 0;
  const calls = [];
  const harness = createHarness(source, async (filePath, offset, length) => {
    assert.equal(filePath, "data.war");
    assert.ok(length >= 1 && length <= HTTP_BLOCK, `read length ${length} exceeded 256 KiB`);
    assert.equal(
      Math.floor(offset / HTTP_BLOCK),
      Math.floor((offset + length - 1) / HTTP_BLOCK),
      `read [${offset}, ${offset + length}) crossed 256 KiB block boundary`,
    );
    calls.push({offset, length});
    active += 1;
    if (active > maxActive) maxActive = active;
    await new Promise(resolve => setTimeout(resolve, 4));
    active -= 1;
    return source.subarray(offset, offset + length);
  });

  try {
    const session = await harness.start();
    const worker = harness.getWorker();
    const readState = new Int32Array(worker.startMsg.readShared, 0, 4);
    const readData = new Uint8Array(worker.startMsg.readShared, 16);

    // 1) Full 4 MiB aligned read (16 blocks) -> 4-way pipelined, exact reassembly
    Atomics.store(readState, 0, 1);
    await worker.onmessage({data: {type: "read", file: 0, offset: 0, length: MAILBOX_MAX}});
    assert.equal(Atomics.load(readState, 0), 2);
    assert.equal(Atomics.load(readState, 1), MAILBOX_MAX);
    assert.equal(calls.length, 16);
    assert.equal(maxActive, 4, "4-way concurrency must saturate all 4 BlockScheduler lanes");
    assert.deepEqual(readData.slice(0, MAILBOX_MAX), source.subarray(0, MAILBOX_MAX));

    // 2) Tail read spanning 3 full blocks + 12,345-byte partial block
    calls.length = 0;
    const tailLen = HTTP_BLOCK * 3 + 12345;
    Atomics.store(readState, 0, 1);
    await worker.onmessage({data: {type: "read", file: 0, offset: MAILBOX_MAX, length: tailLen}});
    assert.equal(Atomics.load(readState, 0), 2);
    assert.equal(Atomics.load(readState, 1), tailLen);
    assert.equal(calls.length, 4);
    assert.equal(calls[3].length, 12345);
    assert.deepEqual(readData.slice(0, tailLen), source.subarray(MAILBOX_MAX, MAILBOX_MAX + tailLen));

    // 3) Single <= 256 KiB read takes fast direct path
    calls.length = 0;
    Atomics.store(readState, 0, 1);
    await worker.onmessage({data: {type: "read", file: 0, offset: HTTP_BLOCK, length: 4096}});
    assert.equal(Atomics.load(readState, 0), 2);
    assert.equal(calls.length, 1);
    assert.deepEqual(readData.slice(0, 4096), source.subarray(HTTP_BLOCK, HTTP_BLOCK + 4096));

    await session.close();
  } finally {
    harness.restore();
  }
});

test("bridge aborts cleanly and reports failure when a parallel read block fails", async () => {
  const source = new Uint8Array(HTTP_BLOCK * 5);
  let failedErr = null;
  const harness = createHarness(source, async (_filePath, offset, length) => {
    await new Promise(resolve => setTimeout(resolve, 2));
    if (offset === HTTP_BLOCK * 2) {
      throw new Error("SIMULATED_RANGE_IO_ERROR");
    }
    return source.subarray(offset, offset + length);
  });

  try {
    const session = await harness.start({
      onFailure: err => {
        failedErr = err;
      },
    });
    const worker = harness.getWorker();
    const readState = new Int32Array(worker.startMsg.readShared, 0, 4);
    Atomics.store(readState, 0, 1);
    await worker.onmessage({data: {type: "read", file: 0, offset: 0, length: HTTP_BLOCK * 5}});
    assert.ok(failedErr, "onFailure must be called");
    assert.match(failedErr.message, /SIMULATED_RANGE_IO_ERROR/);
    // close() transitions readState from -1 to -2
    assert.ok(Atomics.load(readState, 0) < 0);
    await session.close();
  } finally {
    harness.restore();
  }
});
